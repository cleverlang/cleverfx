// Executes the pure-CleverLang v3 kernels (out/gpu/*.metallib from tools/gpu_gate.sh) on the
// local Metal device and checks them against the legacy hand-written kernels and CPU references:
//   adapters   cos/sin/atan2/acos/exp/log/tanh/atanh vs libm, udiv/umod exact, f16 exact
//   take       takeInstances vs runtime/cfxtake.metal cfx_take_instances (random poses, Z-up and
//              Y-up, motion on): instance descriptors, shading transforms, motion keys; plus
//              per-body material_id lookup and the sub-frame shutter endpoints
//   skin       skinDeform vs runtime/skinning.metal skin_deform (morphs, 4-bone LBS, cofactor normals)
//   sort       wfSortCount/Scan/Scatter vs a CPU stable counting sort (dead paths dropped)
//   post       packOidn (RGB and XYZ), gradeFilm, adaptEvalTiles, tonemapBgra, tonemapTexBgra vs
//              runtime/fx_bridge.metal
//   agx        AgX display transform on a grey ramp: black, monotonic, neutral
//   adaptive   adaptDilateTiles/adaptCompactTiles vs CPU + legacy, then adaptive wfBegin/wfGenerate
//   shading    shadingSelfTest: closed forms, ranges, lightSample/lightPdf consistency
//   wavefront  a full wave (generate, 6 bounces of intersect/sort/shade/shadow, resolve) on a
//              lit ground plane with an area light and sun-sky: finite, lit, deterministic
// Build and run: tools/gpu_exec_test.sh
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int failures = 0;

#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static uint32_t rngState = 0x12345678u;
static uint32_t rnd(void) { rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5; return rngState; }
static float frand(float a, float b) { return a + (b - a) * (rnd() >> 8) * (1.0f / 16777216.0f); }

static id<MTLLibrary> lib(NSString *path) {
  NSError *e = nil;
  id<MTLLibrary> l = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&e];
  if (!l) { fprintf(stderr, "cannot load %s: %s\n", path.UTF8String, e.description.UTF8String); exit(2); }
  return l;
}
static id<MTLComputePipelineState> pso(id<MTLLibrary> l, NSString *name) {
  NSError *e = nil;
  id<MTLFunction> f = [l newFunctionWithName:name];
  if (!f) { fprintf(stderr, "missing function %s\n", name.UTF8String); exit(2); }
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:f error:&e];
  if (!p) { fprintf(stderr, "pipeline %s: %s\n", name.UTF8String, e.description.UTF8String); exit(2); }
  return p;
}
static id<MTLBuffer> buf(size_t bytes) {
  id<MTLBuffer> b = [dev newBufferWithLength:bytes ? bytes : 16 options:MTLResourceStorageModeShared];
  memset(b.contents, 0, b.length);
  return b;
}
static id<MTLBuffer> bufFrom(const void *p, size_t bytes) {
  id<MTLBuffer> b = buf(bytes);
  memcpy(b.contents, p, bytes);
  return b;
}
typedef void (^Bind)(id<MTLComputeCommandEncoder>);
static void runGroups(id<MTLComputePipelineState> p, MTLSize groups, MTLSize tg, Bind bind) {
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:p];
  bind(enc);
  [enc dispatchThreadgroups:groups threadsPerThreadgroup:tg];
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.error) { fprintf(stderr, "GPU error: %s\n", cb.error.description.UTF8String); exit(3); }
}
static void run1D(id<MTLComputePipelineState> p, uint32_t threads, uint32_t tg, Bind bind) {
  runGroups(p, MTLSizeMake((threads + tg - 1) / tg, 1, 1), MTLSizeMake(tg, 1, 1), bind);
}
static void run2D(id<MTLComputePipelineState> p, uint32_t w, uint32_t h, Bind bind) {
  runGroups(p, MTLSizeMake((w + 7) / 8, (h + 7) / 8, 1), MTLSizeMake(8, 8, 1), bind);
}

// ---------------------------------------------------------------- acceleration structures
typedef struct { id<MTLAccelerationStructure> tlas; NSArray *blas; } Accel;
static id<MTLAccelerationStructure> buildAS(MTLAccelerationStructureDescriptor *d) {
  MTLAccelerationStructureSizes s = [dev accelerationStructureSizesWithDescriptor:d];
  id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:s.accelerationStructureSize];
  id<MTLBuffer> scratch = [dev newBufferWithLength:MAX(s.buildScratchBufferSize, 16) options:MTLResourceStorageModePrivate];
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
  [e buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
  [e endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  return as;
}
// meshes: arrays of (float positions xyz, uint32 indices); one identity instance per mesh.
static Accel makeAccel(int meshCount, const float **pos, const uint32_t *vcount, const uint32_t **idx, const uint32_t *tcount) {
  NSMutableArray *bl = [NSMutableArray array];
  for (int m = 0; m < meshCount; m++) {
    MTLAccelerationStructureTriangleGeometryDescriptor *g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    g.vertexBuffer = bufFrom(pos[m], vcount[m] * 12);
    g.vertexStride = 12;
    g.indexBuffer = bufFrom(idx[m], tcount[m] * 12);
    g.indexType = MTLIndexTypeUInt32;
    g.triangleCount = tcount[m];
    g.opaque = YES;
    MTLPrimitiveAccelerationStructureDescriptor *pd = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    pd.geometryDescriptors = @[g];
    [bl addObject:buildAS(pd)];
  }
  id<MTLBuffer> inst = buf(sizeof(MTLAccelerationStructureInstanceDescriptor) * meshCount);
  MTLAccelerationStructureInstanceDescriptor *d = inst.contents;
  for (int m = 0; m < meshCount; m++) {
    for (int c = 0; c < 4; c++) d[m].transformationMatrix.columns[c] = MTLPackedFloat3Make(c == 0, c == 1, c == 2);
    d[m].options = MTLAccelerationStructureInstanceOptionOpaque;
    d[m].mask = 0xFF;
    d[m].accelerationStructureIndex = m;
  }
  MTLInstanceAccelerationStructureDescriptor *td = [MTLInstanceAccelerationStructureDescriptor descriptor];
  td.instancedAccelerationStructures = bl;
  td.instanceCount = meshCount;
  td.instanceDescriptorBuffer = inst;
  Accel a = {buildAS(td), bl};
  return a;
}
static void bindAccel(id<MTLComputeCommandEncoder> e, Accel a, NSUInteger index) {
  [e setAccelerationStructure:a.tlas atBufferIndex:index];
  for (id<MTLAccelerationStructure> b in a.blas) [e useResource:b usage:MTLResourceUsageRead];
}

// ---------------------------------------------------------------- v3 records (types.clvr)
typedef struct { float px, py, pz, qx, qy, qz, qw, vx, vy, vz, scale; uint32_t flags; } BodyPose48;
typedef struct { uint32_t bodyId, meshId, materialId, flags; float hx, hy, hz; uint32_t color; } CfxtBody;
typedef struct { uint32_t blas; float sx, sy, sz; uint32_t userID; } TakeBody;
typedef struct {
  uint32_t bodyCount, instanceBase, userID, mask, stride, cur0, cur1, prev0, prev1, hasPrev, flags, motionBase;
  float curAlpha, prevAlpha, dt, teleport;
} TakeFrame;
typedef struct { float time; uint32_t materialBase, materialCount, flags, vertexBase, triBase, partCount, pad; } TakeShutter;
typedef struct { uint32_t vertOffset, vertCount, triOffset, triCount; float com[4], inertia[4], aabbMin[3]; uint32_t materialId; } CgeoPart;
typedef struct { uint32_t triOffset, vertOffset, materialId, flags, tint, userID, lightIndex, moved; } InstanceShade;
typedef struct { float px, py, pz, nx, ny, nz, u, v, tx, ty, tz, tw; } MeshVert;
typedef struct { uint32_t i0, i1, i2, surface; } MeshTri;
typedef struct { float t; uint32_t instance, prim; float u, v; uint32_t key; } HitGpu;
typedef struct {
  uint32_t kind, flags, pattern, texMode;
  float col[3], rough, aux[3], ior, strength, coatRough, bumpAmp, bumpScale, metallic, abbe, filmNm, filmIor,
      filmVar, waveAmp, waveScale, flowSpeed, rectA[4], rectB[4], texScale, triSharpness, normalScale, slopeLo,
      slopeHi, heightBlend, emitScale, reserved;
} MaterialGpu;
typedef struct {
  uint32_t kind, flags, primitive, pad;
  float rad[3], power, c[3], radius, u[3], invArea, v[3], boundR, n[3], pad1;
} LightGpu;
typedef struct {
  uint32_t width, height, samples, first, seed, firstTile, tilesPerWave, tilesX, maxDepth, rrDepth, lightCount, flags,
      maxDiffuse, maxGlossy, maxTransmit, risCandidates;
  float pos[3], lensRadius, right[3], focus, up[3], tanX, fwd[3], tanY, shiftX, shiftY, aspect, shutter;
  float pPos[3], pLensRadius, pRight[3], pFocus, pUp[3], pTanX, pFwd[3], pTanY, pShiftX, pShiftY, pAspect, clampLimit;
  float animTime, rayOffset, exposure;
  uint32_t stride;
} FrameUniforms;
typedef struct {
  uint32_t flags, hdriWidth, hdriHeight, pad0;
  float sun[3], sunCos, solar[3], solarExposure, turbidity, clouds, hdriRot, hdriStrength, haze[3], hazeDensity,
      hazeFalloff, sunScatter, hazeTintOn, hazeLimit, zenith[3], pad1, nadir[3], pad2, env[3], pad3;
} SkyUniforms;
typedef struct { float o[3], time, d[3], lambda, t[3], prevPdf, l[3], lightSum, pp[3], pn[3]; uint32_t flags, pixel, sample, alive; } PathState;
typedef struct { float inv[4][4], nrm[3][4], prev[4][4], origin[4]; uint32_t moved, pad[3]; } HwRtInstance;
_Static_assert(sizeof(MaterialGpu) == 160, "MaterialGpu");
_Static_assert(sizeof(LightGpu) == 96, "LightGpu");
_Static_assert(sizeof(FrameUniforms) == 240, "FrameUniforms");
_Static_assert(sizeof(SkyUniforms) == 144, "SkyUniforms");
_Static_assert(sizeof(PathState) == 104, "PathState");
_Static_assert(sizeof(HwRtInstance) == 208, "HwRtInstance");
_Static_assert(sizeof(TakeShutter) == 32, "TakeShutter");
_Static_assert(sizeof(CgeoPart) == 64, "CgeoPart");

static float maxRelDiff(const float *a, const float *b, size_t n, size_t *where) {
  float m = 0.0f;
  for (size_t i = 0; i < n; i++) {
    float d = fabsf(a[i] - b[i]) / fmaxf(1.0f, fmaxf(fabsf(a[i]), fabsf(b[i])));
    if (!(d <= m)) { m = d; if (where) *where = i; }
  }
  return m;
}

// ---------------------------------------------------------------- 1. adapters
static void testAdapters(id<MTLLibrary> L) {
  printf("adapters\n");
  float tri[9] = {-1, -1, 5, 1, -1, 5, 0, 1, 5};
  uint32_t ti[3] = {0, 1, 2};
  const float *p[1] = {tri}; const uint32_t *ix[1] = {ti}; uint32_t vc[1] = {3}, tc[1] = {1};
  Accel a = makeAccel(1, p, vc, ix, tc);
  id<MTLBuffer> out = buf(4104 * 4), outU = buf(8192 * 4);
  run1D(pso(L, @"cs_entry_adapterSelfTest"), 1024, 64, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:out offset:0 atIndex:0]; [e setBuffer:outU offset:0 atIndex:1]; bindAccel(e, a, 2);
  });
  const float *f = out.contents;
  const uint32_t *u = outU.contents;
  double ec = 0, es = 0, ea = 0, eacos = 0;
  int udivBad = 0, f16Bad = 0;
  uint32_t maxDivisor = 0;
  for (uint32_t i = 0; i < 1024; i++) {
    double t = i * (1.0 / 1024.0), x = (t - 0.5) * 50.265484;
    ec = fmax(ec, fabs(f[i * 4] - cos(x)));
    es = fmax(es, fabs(f[i * 4 + 1] - sin(x)));
    double at = atan2((double)f[i * 4 + 1], (double)f[i * 4] * 0.7);
    double da = fabs(f[i * 4 + 2] - at);
    if (da > M_PI) da = fabs(da - 2 * M_PI);
    ea = fmax(ea, da);
    eacos = fmax(eacos, fabs(f[i * 4 + 3] - acos(t * 2.0 - 1.0)));
    uint32_t aa = i * 2654435u + 17u, bb = (i & 63u) + 1u;
    if (u[i * 4] != aa / bb || u[i * 4 + 1] != aa % bb) udivBad++;
    const uint32_t *w4 = u + 4096 + i * 4;
    if (w4[1] == 0 || w4[2] != w4[0] / w4[1] || w4[3] != w4[0] % w4[1]) udivBad++;
    if (w4[1] > maxDivisor) maxDivisor = w4[1];
    __fp16 h; uint16_t bits = (uint16_t)(i * 64u); memcpy(&h, &bits, 2);
    float hv = (float)h;
    if ((bits & 0x7c00) == 0x7c00) hv = (bits & 0x8000) ? -65504.0f : 65504.0f;
    if (u[i * 4 + 2] != (uint32_t)(hv * 4096.0f + 1048576.0f)) f16Bad++;
  }
  const float *tail = f + 4096;
  printf("  max |cos err| %.2e  |sin err| %.2e  |atan2 err| %.2e  |acos err| %.2e\n", ec, es, ea, eacos);
  printf("  exp(1) %.7f  ln(10) %.7f  tanh(.5) %.7f  atanh(.5) %.7f  trace t %.4f\n", tail[0], tail[1], tail[2], tail[3], tail[7]);
  CHECK(ec < 1e-5 && es < 1e-5, "cos/sin error");
  CHECK(ea < 2e-5 && eacos < 2e-4, "atan2/acos error");
  CHECK(fabs(tail[0] - M_E) < 2e-6 && fabs(tail[1] - log(10.0)) < 2e-6, "exp/log");
  CHECK(fabs(tail[2] - tanh(0.5)) < 2e-6 && fabs(tail[3] - atanh(0.5)) < 2e-6, "tanh/atanh");
  CHECK(fabsf(tail[4] - 1.0f) < 1e-6 && tail[6] == 1.0f, "cross/finite");
  CHECK(fabsf(tail[7] - 5.0f) < 1e-4, "traceScene distance %f", tail[7]);
  printf("  udiv/umod: 2048 cases, full-range dividends, divisors up to %u: %d wrong\n", maxDivisor, udivBad);
  CHECK(udivBad == 0 && maxDivisor == 0x7fffffffu, "udiv/umod mismatches %d", udivBad);
  CHECK(f16Bad == 0, "f16 decode mismatches %d", f16Bad);
}

// ---------------------------------------------------------------- 2. take instances
static void randomQuat(float *q) {
  float x = frand(-1, 1), y = frand(-1, 1), z = frand(-1, 1), w = frand(-1, 1), n = sqrtf(x * x + y * y + z * z + w * w);
  q[0] = x / n; q[1] = y / n; q[2] = z / n; q[3] = w / n;
}
static void testTake(id<MTLLibrary> L, id<MTLLibrary> legacy, uint32_t flags) {
  printf("take (flags %u: %s%s)\n", flags, flags & 1 ? "motion " : "", flags & 2 ? "Y-up" : "Z-up");
  enum { B = 300 };
  const uint32_t base = 5, mbase = 3;
  size_t block = B * 48, metaOff = 64, cur0 = 64 + B * 32, cur1 = cur0 + block, prev0 = cur1 + block, prev1 = prev0 + block;
  id<MTLBuffer> take = buf(prev1 + block);
  CfxtBody *meta = (CfxtBody *)((char *)take.contents + metaOff);
  for (uint32_t i = 0; i < B; i++) meta[i] = (CfxtBody){i, rnd() % 3, rnd() % 9, 0, 1, 1, 1, rnd() | 0xffu};
  for (int k = 0; k < 4; k++) {
    BodyPose48 *ps = (BodyPose48 *)((char *)take.contents + cur0 + k * block);
    for (uint32_t i = 0; i < B; i++) {
      BodyPose48 *p = &ps[i];
      srand(i * 7 + 1);
      float jitter = k >= 2 ? (i % 17 == 0 ? 9.0f : 0.05f) : 0.02f;
      p->px = (i % 23) - 11.0f + frand(-jitter, jitter); p->py = (i % 13) * 0.5f + frand(-jitter, jitter);
      p->pz = (i % 7) + frand(-jitter, jitter);
      float q[4]; randomQuat(q); p->qx = q[0]; p->qy = q[1]; p->qz = q[2]; p->qw = q[3];
      p->vx = frand(-3, 3); p->vy = frand(-3, 3); p->vz = frand(-3, 3);
      p->scale = frand(0.5f, 2.0f);
      p->flags = (rnd() % 10) ? 1u : 0u;
    }
  }
  TakeBody bodies[B];
  for (uint32_t i = 0; i < B; i++) bodies[i] = (TakeBody){rnd() % 4, frand(0.2f, 3), frand(0.2f, 3), frand(0.2f, 3), 7u + meta[i].materialId};
  TakeFrame fr = {B, base, 7, 0xff, 48, (uint32_t)cur0, (uint32_t)cur1, (uint32_t)prev0, (uint32_t)prev1, 1, flags, mbase,
                  0.3f, 0.6f, 1.0f / 24.0f, 1.0f};
  TakeShutter sh = {1.0f, 2, 5, 4, 100, 200, 3, 0};
  CgeoPart parts[3];
  memset(parts, 0, sizeof parts);
  for (int i = 0; i < 3; i++) { parts[i].vertOffset = 10 * i; parts[i].triOffset = 20 * i; }
  id<MTLBuffer> bodyBuf = bufFrom(bodies, sizeof bodies), frBuf = bufFrom(&fr, sizeof fr), shBuf = bufFrom(&sh, sizeof sh);
  id<MTLBuffer> partBuf = bufFrom(parts, sizeof parts);
  size_t ni = base + B + 4, nm = mbase + B + 4;
  id<MTLBuffer> instL = buf(ni * 68), shadL = buf(ni * 208), motL = buf(nm * 44), keyL = buf(nm * 24 * 4);
  id<MTLBuffer> instV = buf(ni * 68), shadV = buf(ni * 208), motV = buf(nm * 44), keyV = buf(nm * 24 * 4);
  id<MTLBuffer> shade = buf(ni * 32);
  run1D(pso(legacy, @"cfx_take_instances"), B, 64, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:take offset:0 atIndex:0]; [e setBuffer:bodyBuf offset:0 atIndex:1]; [e setBuffer:frBuf offset:0 atIndex:2];
    [e setBuffer:instL offset:0 atIndex:3]; [e setBuffer:shadL offset:0 atIndex:4]; [e setBuffer:motL offset:0 atIndex:5];
    [e setBuffer:keyL offset:0 atIndex:6];
  });
  id<MTLComputePipelineState> v3 = pso(L, @"cs_entry_takeInstances");
  Bind bindV3 = ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:take offset:cur0 atIndex:0]; [e setBuffer:take offset:cur1 atIndex:1];
    [e setBuffer:take offset:prev0 atIndex:2]; [e setBuffer:take offset:prev1 atIndex:3];
    [e setBuffer:bodyBuf offset:0 atIndex:4]; [e setBuffer:take offset:metaOff atIndex:5];
    [e setBuffer:frBuf offset:0 atIndex:6]; [e setBuffer:shBuf offset:0 atIndex:7];
    [e setBuffer:instV offset:0 atIndex:8]; [e setBuffer:shadV offset:0 atIndex:9]; [e setBuffer:motV offset:0 atIndex:10];
    [e setBuffer:keyV offset:0 atIndex:11]; [e setBuffer:shade offset:0 atIndex:12]; [e setBuffer:partBuf offset:0 atIndex:13];
  };
  run1D(v3, B, 64, bindV3);
  size_t w = 0;
  // Instance descriptors: 12 transform floats then 5 words.
  float di = 0; int wordBad = 0;
  for (uint32_t i = 0; i < B; i++) {
    const char *a = (const char *)instL.contents + (base + i) * 68, *b = (const char *)instV.contents + (base + i) * 68;
    di = fmaxf(di, maxRelDiff((const float *)a, (const float *)b, 12, &w));
    if (memcmp(a + 48, b + 48, 20)) wordBad++;
  }
  // Shading transforms: compare the float3 lanes (skip SIMD padding) and the moved word.
  float ds = 0; int movedBad = 0;
  for (uint32_t i = 0; i < B; i++) {
    const HwRtInstance *a = (const HwRtInstance *)((const char *)shadL.contents + (base + i) * 208);
    const HwRtInstance *b = (const HwRtInstance *)((const char *)shadV.contents + (base + i) * 208);
    for (int c = 0; c < 4; c++) { ds = fmaxf(ds, maxRelDiff(a->inv[c], b->inv[c], 3, &w)); ds = fmaxf(ds, maxRelDiff(a->prev[c], b->prev[c], 3, &w)); }
    for (int c = 0; c < 3; c++) ds = fmaxf(ds, maxRelDiff(a->nrm[c], b->nrm[c], 3, &w));
    if (a->moved != b->moved) movedBad++;
  }
  float dk = 0; int motBad = 0;
  if (flags & 1) {
    dk = maxRelDiff((const float *)keyL.contents + mbase * 24, (const float *)keyV.contents + mbase * 24, B * 24, &w);
    motBad = memcmp((const char *)motL.contents + mbase * 44, (const char *)motV.contents + mbase * 44, B * 44) != 0;
  }
  int matBad = 0;
  const InstanceShade *s = shade.contents;
  for (uint32_t i = 0; i < B; i++) {
    uint32_t want = 2 + (meta[i].materialId < 5 ? meta[i].materialId : 0);
    if (s[base + i].materialId != want || s[base + i].tint != meta[i].color || s[base + i].userID != bodies[i].userID ||
        s[base + i].vertOffset != 100 + 10 * meta[i].meshId || s[base + i].triOffset != 200 + 20 * meta[i].meshId) matBad++;
  }
  printf("  instance xform max rel diff %.2e, words mismatched %d; shading xform %.2e, moved mismatched %d; "
         "motion keys %.2e, motion descriptors %s; material lookups wrong %d\n",
         di, wordBad, ds, movedBad, dk, motBad ? "DIFFER" : "identical", matBad);
  CHECK(di < 2e-6 && wordBad == 0, "instance descriptors differ from cfxtake.metal");
  CHECK(ds < 2e-5 && movedBad == 0, "shading transforms differ from cfxtake.metal");
  CHECK(dk < 2e-6 && !motBad, "motion records differ from cfxtake.metal");
  CHECK(matBad == 0, "per-body material_id lookup");
  // Sub-frame shutter: time 0 places the instance at the shutter-open key.
  ((TakeShutter *)shBuf.contents)->time = 0.0f;
  run1D(v3, B, 64, bindV3);
  float d0 = 0;
  for (uint32_t i = 0; i < B; i++) {
    const float *m = (const float *)((const char *)instV.contents + (base + i) * 68);
    const HwRtInstance *a = (const HwRtInstance *)((const char *)shadL.contents + (base + i) * 208);
    float prev[12];
    for (int c = 0; c < 4; c++) for (int r = 0; r < 3; r++) prev[c * 3 + r] = a->prev[c][r];
    d0 = fmaxf(d0, maxRelDiff(m, prev, 12, &w));
  }
  printf("  shutter time 0 vs shutter-open transform: max rel diff %.2e\n", d0);
  CHECK(d0 < 1e-4, "sub-frame shutter at time 0 must equal the shutter-open transform");
}

// ---------------------------------------------------------------- 3. skinning
typedef struct { float pos[4], nrm[4], tan[4]; uint32_t joints[4]; float weights[4]; uint32_t morphStart, morphCount, pad0, pad1; } SkinIn;
static void testSkin(id<MTLLibrary> L, id<MTLLibrary> legacy) {
  printf("skin\n");
  enum { N = 5000, J = 64, W = 8 };
  SkinIn *vin = calloc(N, sizeof(SkinIn));
  float (*deltas)[8] = calloc(N * 3, 32);
  uint32_t nd = 0;
  for (uint32_t i = 0; i < N; i++) {
    SkinIn *v = &vin[i];
    for (int k = 0; k < 3; k++) { v->pos[k] = frand(-1, 1); v->nrm[k] = frand(-1, 1); v->tan[k] = frand(-1, 1); }
    v->tan[3] = (i & 1) ? (i & 2 ? 1.0f : -1.0f) : 0.0f;
    float ws = 0;
    for (int k = 0; k < 4; k++) { v->joints[k] = rnd() % J; v->weights[k] = (k > 0 && rnd() % 3 == 0) ? 0 : frand(0.1f, 1); ws += v->weights[k]; }
    for (int k = 0; k < 4; k++) v->weights[k] /= ws;
    v->morphStart = nd; v->morphCount = rnd() % 4;
    for (uint32_t m = 0; m < v->morphCount; m++, nd++) {
      for (int k = 0; k < 3; k++) { deltas[nd][k] = frand(-0.1f, 0.1f); deltas[nd][4 + k] = frand(-0.2f, 0.2f); }
      deltas[nd][3] = (float)(rnd() % (W + 2)); // includes out-of-range slots
    }
  }
  float pal[J][16];
  for (uint32_t j = 0; j < J; j++) {
    float q[4]; randomQuat(q);
    float x = q[0], y = q[1], z = q[2], ww = q[3], s[3] = {frand(0.5f, 2), frand(0.5f, 2), frand(0.5f, 2)};
    float r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y + z * ww), 2 * (x * z - y * ww)},
                     {2 * (x * y - z * ww), 1 - 2 * (x * x + z * z), 2 * (y * z + x * ww)},
                     {2 * (x * z + y * ww), 2 * (y * z - x * ww), 1 - 2 * (x * x + y * y)}};
    for (int c = 0; c < 3; c++) { for (int k = 0; k < 3; k++) pal[j][c * 4 + k] = r[c][k] * s[c]; pal[j][c * 4 + 3] = 0; }
    pal[j][12] = frand(-2, 2); pal[j][13] = frand(-2, 2); pal[j][14] = frand(-2, 2); pal[j][15] = 1;
  }
  float weights[W];
  for (uint32_t k = 0; k < W; k++) weights[k] = (k == 3) ? 0.0f : frand(-1, 1);
  uint32_t params[4] = {N, 7, W, 0};
  MeshVert *init = calloc(N + 7, sizeof(MeshVert));
  for (uint32_t i = 0; i < N + 7; i++) { init[i].u = frand(0, 1); init[i].v = frand(0, 1); init[i].tx = 0.25f; init[i].ty = 0.5f; init[i].tz = 0.75f; init[i].tw = 1; }
  id<MTLBuffer> bin = bufFrom(vin, N * sizeof(SkinIn)), bd = bufFrom(deltas, (nd ? nd : 1) * 32), bp = bufFrom(pal, sizeof pal);
  id<MTLBuffer> bw = bufFrom(weights, sizeof weights), bpar = bufFrom(params, sizeof params);
  id<MTLBuffer> outL = bufFrom(init, (N + 7) * 48), outV = bufFrom(init, (N + 7) * 48);
  run1D(pso(legacy, @"skin_deform"), N, 64, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bin offset:0 atIndex:0]; [e setBuffer:bd offset:0 atIndex:1]; [e setBuffer:bp offset:0 atIndex:2];
    [e setBuffer:bw offset:0 atIndex:3]; [e setBuffer:outL offset:0 atIndex:4]; [e setBuffer:bpar offset:0 atIndex:5];
  });
  run1D(pso(L, @"cs_entry_skinDeform"), N, 64, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bin offset:0 atIndex:0]; [e setBuffer:bd offset:0 atIndex:1]; [e setBuffer:bp offset:0 atIndex:2];
    [e setBuffer:bw offset:0 atIndex:3]; [e setBuffer:outV offset:0 atIndex:4]; [e setBuffer:bpar offset:0 atIndex:5];
  });
  size_t w = 0;
  float d = maxRelDiff(outL.contents, outV.contents, (N + 7) * 12, &w);
  printf("  %u vertices, %u morph deltas: max rel diff vs skinning.metal %.2e (word %zu)\n", N, nd, d, w);
  CHECK(d < 1e-5, "skinDeform differs from skinning.metal");
  free(vin); free(deltas); free(init);
}

// ---------------------------------------------------------------- 4. material-ID sort
static void testSort(id<MTLLibrary> W) {
  printf("sort\n");
  const uint32_t N = 300001, G = (N + 127) / 128;
  HitGpu *hits = calloc(N, sizeof(HitGpu));
  uint32_t *q = calloc(N, 4);
  uint32_t ctl[64] = {N, G};
  for (uint32_t i = 0; i < N; i++) {
    uint32_t r = rnd() % 100;
    hits[i].key = r < 10 ? 16 : r < 25 ? 15 : (r < 60 ? rnd() % 3 : rnd() % 15);
    hits[i].instance = i;
    q[i] = N - 1 - i;
  }
  id<MTLBuffer> bh = bufFrom(hits, N * sizeof(HitGpu)), bq = bufFrom(q, N * 4), bc = bufFrom(ctl, sizeof ctl);
  id<MTLBuffer> ranks = buf(N * 4), counts = buf(G * 16 * 4), sq = buf(N * 4), sh = buf(N * sizeof(HitGpu));
  runGroups(pso(W, @"cs_entry_wfSortCount"), MTLSizeMake(G, 1, 1), MTLSizeMake(128, 1, 1), ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bh offset:0 atIndex:4]; [e setBuffer:bc offset:0 atIndex:5]; [e setBuffer:ranks offset:0 atIndex:6];
    [e setBuffer:counts offset:0 atIndex:7];
  });
  runGroups(pso(W, @"cs_entry_wfSortScan"), MTLSizeMake(1, 1, 1), MTLSizeMake(256, 1, 1), ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bc offset:0 atIndex:5]; [e setBuffer:counts offset:0 atIndex:7];
  });
  runGroups(pso(W, @"cs_entry_wfSortScatter"), MTLSizeMake(G, 1, 1), MTLSizeMake(128, 1, 1), ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bq offset:0 atIndex:3]; [e setBuffer:bh offset:0 atIndex:4]; [e setBuffer:bc offset:0 atIndex:5];
    [e setBuffer:ranks offset:0 atIndex:6]; [e setBuffer:counts offset:0 atIndex:7]; [e setBuffer:sq offset:0 atIndex:8];
    [e setBuffer:sh offset:0 atIndex:9];
  });
  // CPU stable counting sort.
  uint32_t cnt[16] = {0}, start[16], live = 0;
  for (uint32_t i = 0; i < N; i++) if (hits[i].key < 16) cnt[hits[i].key]++;
  for (int b = 0; b < 16; b++) { start[b] = live; live += cnt[b]; }
  uint32_t *ref = calloc(live, 4), pos[16];
  memcpy(pos, start, sizeof pos);
  for (uint32_t i = 0; i < N; i++) if (hits[i].key < 16) ref[pos[hits[i].key]++] = q[i];
  const uint32_t *c = bc.contents, *got = sq.contents;
  const HitGpu *gh = sh.contents;
  int bad = 0, hitBad = 0, bucketBad = 0;
  for (uint32_t i = 0; i < live; i++) {
    if (got[i] != ref[i]) bad++;
    if (gh[i].instance != N - 1 - got[i]) hitBad++;
  }
  for (int b = 0; b < 16; b++) if (c[16 + b] != start[b] || c[32 + b] != cnt[b]) bucketBad++;
  printf("  %u paths, %u groups: live %u (ref %u), order mismatches %d, hit mismatches %d, bucket table errors %d, "
         "shade args (%u,%u,%u,%u)\n", N, G, c[2], live, bad, hitBad, bucketBad, c[8], c[9], c[10], c[11]);
  CHECK(c[2] == live && bad == 0 && hitBad == 0 && bucketBad == 0, "material sort differs from a stable counting sort");
  CHECK(c[8] == (live + 127) / 128 && c[11] == live, "shade dispatch arguments");
  free(hits); free(q); free(ref);
}

// ---------------------------------------------------------------- 5. post
static void testPost(id<MTLLibrary> P, id<MTLLibrary> legacy) {
  printf("post\n");
  const uint32_t w = 128, h = 64, n = w * h, w4 = w / 4, h4 = h / 4;
  float *rgb = malloc(n * 12), *gbuf = malloc(n * 64), *bloom = malloc(w4 * h4 * 12), *streak = malloc(w4 * h4 * 12);
  for (uint32_t i = 0; i < n * 3; i++) rgb[i] = frand(0, 1) * frand(0, 1) * 4.0f;
  for (uint32_t i = 0; i < n * 16; i++) gbuf[i] = frand(-1, 1);
  for (uint32_t i = 0; i < w4 * h4 * 3; i++) { bloom[i] = frand(0, 2); streak[i] = frand(0, 2); }
  id<MTLBuffer> bRgb = bufFrom(rgb, n * 12), bG = bufFrom(gbuf, n * 64), bB = bufFrom(bloom, w4 * h4 * 12), bS = bufFrom(streak, w4 * h4 * 12);
  // packOidn vs cleverfx_unpack_oidn / cleverfx_unpack_oidn_xyz
  for (int xyz = 0; xyz < 2; xyz++) {
    struct { uint32_t w, h; float invSpp, nearPlane, exposure; } lp = {w, h, 0.25f, 0.1f, 1.0f};
    struct { uint32_t w, h; float invSpp, nearPlane, exposure; uint32_t tiled, xyz, pad; } vp = {w, h, 0.25f, 0.1f, 1.0f, 1, (uint32_t)xyz, 0};
    id<MTLBuffer> lc = buf(n * 12), la = buf(n * 12), ln = buf(n * 12), vc = buf(n * 12), va = buf(n * 12), vn = buf(n * 12);
    id<MTLBuffer> lpb = bufFrom(&lp, sizeof lp), vpb = bufFrom(&vp, sizeof vp);
    run2D(pso(legacy, xyz ? @"cleverfx_unpack_oidn_xyz" : @"cleverfx_unpack_oidn"), w, h, ^(id<MTLComputeCommandEncoder> e) {
      [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:bG offset:0 atIndex:1]; [e setBuffer:lc offset:0 atIndex:2];
      [e setBuffer:la offset:0 atIndex:3]; [e setBuffer:ln offset:0 atIndex:4]; [e setBuffer:lpb offset:0 atIndex:5];
    });
    run2D(pso(P, @"cs_entry_packOidn"), w, h, ^(id<MTLComputeCommandEncoder> e) {
      [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:bG offset:0 atIndex:1]; [e setBuffer:vc offset:0 atIndex:2];
      [e setBuffer:va offset:0 atIndex:3]; [e setBuffer:vn offset:0 atIndex:4]; [e setBuffer:vpb offset:0 atIndex:5];
    });
    size_t wh = 0;
    float dc = maxRelDiff(lc.contents, vc.contents, n * 3, &wh), da = maxRelDiff(la.contents, va.contents, n * 3, &wh),
          dn = maxRelDiff(ln.contents, vn.contents, n * 3, &wh);
    printf("  packOidn%s: colour %.2e albedo %.2e normal %.2e\n", xyz ? " (XYZ)" : "", dc, da, dn);
    CHECK(dc < 3e-5 && da < 3e-5 && dn == 0, "packOidn differs from fx_bridge");
  }
  // gradeFilm vs cleverfx_grade_film (BGRA8 texture vs packed words)
  struct { uint32_t w, h, w4, h4; float exposure; uint32_t radius, horizontal, seed; } lg = {w, h, w4, h4, 1.3f, 2, 1, 11};
  struct { uint32_t w, h, w4, h4; float exposure; uint32_t radius, horizontal, seed, tonemap; float bloom, streak, vignette,
           saturation, grain, p0, p1; } vg = {w, h, w4, h4, 1.3f, 2, 1, 11, 0, 0.22f, 0.14f, 0.42f, 1.06f, 0.022f, 0, 0};
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
  id<MTLBuffer> lgb = bufFrom(&lg, sizeof lg), vgb = bufFrom(&vg, sizeof vg), vout = buf(n * 4);
  run2D(pso(legacy, @"cleverfx_grade_film"), w, h, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:bB offset:0 atIndex:1]; [e setBuffer:bS offset:0 atIndex:2];
    [e setBuffer:lgb offset:0 atIndex:3]; [e setTexture:tex atIndex:0];
  });
  run2D(pso(P, @"cs_entry_gradeFilm"), w, h, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:bB offset:0 atIndex:1]; [e setBuffer:bS offset:0 atIndex:2];
    [e setBuffer:vout offset:0 atIndex:3]; [e setBuffer:vgb offset:0 atIndex:4];
  });
  uint8_t *lb = malloc(n * 4);
  [tex getBytes:lb bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  const uint8_t *vb = vout.contents;
  int maxd = 0, over1 = 0;
  for (uint32_t i = 0; i < n * 4; i++) { int d = abs((int)lb[i] - (int)vb[i]); if (d > maxd) maxd = d; if (d > 1) over1++; }
  printf("  gradeFilm vs cleverfx_grade_film: max byte diff %d, bytes off by more than 1: %d of %u\n", maxd, over1, n * 4);
  CHECK(maxd <= 2 && over1 * 1000 < (int)(n * 4), "gradeFilm differs from fx_bridge");
  // tonemapBgra / tonemapTexBgra vs cleverfx_tonemap_buf_bgra / cleverfx_tonemap_bgra (ACES)
  {
    struct { uint32_t w, h; float invSpp, nearPlane, exposure; } tp = {w, h, 1, 0.1f, 0.8f};
    id<MTLBuffer> tpb = bufFrom(&tp, sizeof tp), outB = buf(n * 4), outT = buf(n * 4);
    vg.exposure = 0.8f; vg.tonemap = 0;
    id<MTLBuffer> vgb2 = bufFrom(&vg, sizeof vg);
    MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:NO];
    hd.usage = MTLTextureUsageShaderRead;
    hd.storageMode = MTLStorageModeShared;
    id<MTLTexture> hdr = [dev newTextureWithDescriptor:hd];
    __fp16 *half4s = malloc(n * 8);
    for (uint32_t i = 0; i < n; i++) { for (int c = 0; c < 3; c++) half4s[i * 4 + c] = (__fp16)rgb[i * 3 + c]; half4s[i * 4 + 3] = 1; }
    [hdr replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:half4s bytesPerRow:w * 8];
    id<MTLTexture> lt1 = [dev newTextureWithDescriptor:td], lt2 = [dev newTextureWithDescriptor:td];
    run2D(pso(legacy, @"cleverfx_tonemap_buf_bgra"), w, h, ^(id<MTLComputeCommandEncoder> e) {
      [e setBuffer:bRgb offset:0 atIndex:0]; [e setTexture:lt1 atIndex:0]; [e setBuffer:tpb offset:0 atIndex:1];
    });
    run2D(pso(legacy, @"cleverfx_tonemap_bgra"), w, h, ^(id<MTLComputeCommandEncoder> e) {
      [e setTexture:hdr atIndex:0]; [e setTexture:lt2 atIndex:1]; [e setBuffer:tpb offset:0 atIndex:0];
    });
    run2D(pso(P, @"cs_entry_tonemapBgra"), w, h, ^(id<MTLComputeCommandEncoder> e) {
      [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:outB offset:0 atIndex:1]; [e setBuffer:vgb2 offset:0 atIndex:2];
    });
    run2D(pso(P, @"cs_entry_tonemapTexBgra"), w, h, ^(id<MTLComputeCommandEncoder> e) {
      [e setTexture:hdr atIndex:0]; [e setBuffer:outT offset:0 atIndex:1]; [e setBuffer:vgb2 offset:0 atIndex:2];
    });
    uint8_t *l1 = malloc(n * 4), *l2 = malloc(n * 4);
    [lt1 getBytes:l1 bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    [lt2 getBytes:l2 bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    int m1 = 0, m2 = 0;
    for (uint32_t i = 0; i < n * 4; i++) {
      m1 = MAX(m1, abs((int)l1[i] - (int)((uint8_t *)outB.contents)[i]));
      m2 = MAX(m2, abs((int)l2[i] - (int)((uint8_t *)outT.contents)[i]));
    }
    printf("  tonemapBgra vs cleverfx_tonemap_buf_bgra: max byte diff %d; tonemapTexBgra vs cleverfx_tonemap_bgra: %d\n", m1, m2);
    CHECK(m1 <= 1 && m2 <= 1, "tonemap kernels differ from fx_bridge");
    free(half4s); free(l1); free(l2);
  }
  // adaptEvalTiles vs cleverfx_adapt_eval_tiles
  float *odd = malloc(n * 12);
  uint32_t *counts = malloc(n * 8);
  // Noise amplitude varies by band of rows so some tiles converge and some do not.
  for (uint32_t i = 0; i < n * 3; i++) { float amp = 0.03f * (float)(((i / 3) / (w * 4)) % 8); odd[i] = rgb[i] * frand(1 - amp, 1 + amp); }
  for (uint32_t i = 0; i < n; i++) { counts[2 * i] = 4 + rnd() % 4; counts[2 * i + 1] = 4 + rnd() % 4; }
  struct { uint32_t w, h, nextN, nextIsEven, tpg; float threshold, exposure; } la2 = {w, h, 4, 1, 64, 0.05f, 1.0f};
  struct { uint32_t w, h, nextN, nextIsEven, tpg; float threshold, exposure; uint32_t tilesX; } va2 = {w, h, 4, 1, 64, 0.05f, 1.0f, w / 8};
  id<MTLBuffer> bo = bufFrom(odd, n * 12), bcnt = bufFrom(counts, n * 8), fl = buf(n / 32 * 4), fv = buf(n / 32 * 4);
  id<MTLBuffer> lab = bufFrom(&la2, sizeof la2), vab = bufFrom(&va2, sizeof va2);
  run1D(pso(legacy, @"cleverfx_adapt_eval_tiles"), n, 32, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:bo offset:0 atIndex:1]; [e setBuffer:bcnt offset:0 atIndex:2];
    [e setBuffer:fl offset:0 atIndex:3]; [e setBuffer:lab offset:0 atIndex:4];
  });
  run1D(pso(P, @"cs_entry_adaptEvalTiles"), n, 32, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bRgb offset:0 atIndex:0]; [e setBuffer:bo offset:0 atIndex:1]; [e setBuffer:bcnt offset:0 atIndex:2];
    [e setBuffer:fv offset:0 atIndex:3]; [e setBuffer:vab offset:0 atIndex:4];
  });
  int flagBad = 0, active = 0;
  for (uint32_t t = 0; t < n / 32; t++) { flagBad += ((uint32_t *)fl.contents)[t] != ((uint32_t *)fv.contents)[t]; active += ((uint32_t *)fv.contents)[t]; }
  printf("  adaptEvalTiles vs cleverfx_adapt_eval_tiles: %d of %u tile flags differ (%d active)\n", flagBad, n / 32, active);
  CHECK(flagBad == 0 && active > 0 && active < (int)(n / 32), "adaptive tile flags differ (or the case is degenerate)");
  free(rgb); free(gbuf); free(bloom); free(streak); free(lb); free(odd); free(counts);
}

// ---------------------------------------------------------------- 6. wavefront end to end
static void setv(float *d, float x, float y, float z) { d[0] = x; d[1] = y; d[2] = z; }
static void norm3(float *v) { float n = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); v[0] /= n; v[1] /= n; v[2] /= n; }
static id<MTLTexture> tex2D(MTLPixelFormat f, uint32_t w, uint32_t h, const void *bytes, uint32_t bpp) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  d.usage = MTLTextureUsageShaderRead;
  d.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [dev newTextureWithDescriptor:d];
  [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:bytes bytesPerRow:w * bpp];
  return t;
}
static uint32_t gLightCount = 1, gSpp = 4;
static float gEmit = 10;
static double renderWave(id<MTLLibrary> W, float *image, uint32_t *bouncesRun) {
  const uint32_t w = 64, h = 64, spp = gSpp;
  rngState = 0x9e3779b9u; // identical blue noise on every run
  // Ground (two triangles, z = 0), one-sided area light (z = 3, facing down) and a tilted
  // terrain block (cliff wall) shaded with the triplanar material.
  float ground[12] = {-10, -10, 0, 10, -10, 0, 10, 10, 0, -10, 10, 0};
  uint32_t gi[6] = {0, 1, 2, 0, 2, 3};
  float light[12] = {-0.5f, -0.5f, 3, 0.5f, -0.5f, 3, 0.5f, 0.5f, 3, -0.5f, 0.5f, 3};
  uint32_t li[6] = {0, 2, 1, 0, 3, 2};
  float cliff[12] = {-2, 1, 0, 2, 1, 0, 2, 1.6f, 2.5f, -2, 1.6f, 2.5f};
  uint32_t ci[6] = {0, 2, 1, 0, 3, 2};
  const float *pos[3] = {ground, light, cliff};
  const uint32_t *idx[3] = {gi, li, ci};
  uint32_t vc[3] = {4, 4, 4}, tc[3] = {2, 2, 2};
  Accel a = makeAccel(3, pos, vc, idx, tc);
  MeshVert verts[12];
  MeshTri tris[6];
  memset(verts, 0, sizeof verts);
  for (int m = 0; m < 3; m++) {
    for (int v = 0; v < 4; v++) {
      MeshVert *mv = &verts[m * 4 + v];
      mv->px = pos[m][v * 3]; mv->py = pos[m][v * 3 + 1]; mv->pz = pos[m][v * 3 + 2];
      mv->nz = m == 1 ? -1 : 1; mv->u = (v == 1 || v == 2); mv->v = (v >= 2);
    }
    for (int t = 0; t < 2; t++) tris[m * 2 + t] = (MeshTri){idx[m][t * 3], idx[m][t * 3 + 1], idx[m][t * 3 + 2], 0};
  }
  InstanceShade inst[3] = {{0, 0, 0, 1, 0, 0, 0xffffff, 0}, {2, 4, 1, 1, 0, 0, 0, 0}, {4, 8, 2, 1 | 8, 0, 0, 0xffffff, 0}};
  HwRtInstance xf[3];
  memset(xf, 0, sizeof xf);
  for (int m = 0; m < 3; m++) for (int c = 0; c < 3; c++) { xf[m].inv[c][c] = 1; xf[m].nrm[c][c] = 1; xf[m].prev[c][c] = 1; xf[m].moved = 1; }
  MaterialGpu mats[3];
  memset(mats, 0, sizeof mats);
  mats[0] = (MaterialGpu){.kind = 3, .col = {0.6f, 0.6f, 0.6f}, .rough = 0.5f, .ior = 1.5f, .coatRough = 0.1f};
  mats[1] = (MaterialGpu){.kind = 4, .aux = {gEmit, gEmit, gEmit}, .emitScale = 1};
  mats[2] = (MaterialGpu){.kind = 9, .col = {1, 1, 1}, .rough = 1, .ior = 1.5f, .rectA = {0, 0, 0.5f, 1}, .rectB = {0.5f, 0, 0.5f, 1},
                          .texScale = 0.5f, .triSharpness = 4, .normalScale = 1, .slopeLo = 0.6f, .slopeHi = 0.85f, .heightBlend = 0.5f};
  LightGpu L0 = {.kind = 2, .rad = {10, 10, 10}, .power = 10, .c = {0, 0, 3}, .radius = 0, .u = {0.5f, 0, 0}, .invArea = 1,
                 .v = {0, -0.5f, 0}, .boundR = 0.71f, .n = {0, 0, -1}};
  FrameUniforms f;
  memset(&f, 0, sizeof f);
  f.width = w; f.height = h; f.samples = spp; f.first = 0; f.seed = 3; f.firstTile = 0; f.tilesPerWave = w * h / 32; f.tilesX = w / 8;
  f.maxDepth = 8; f.rrDepth = 3; f.lightCount = gLightCount; f.flags = 2; f.maxDiffuse = 4; f.maxGlossy = 4; f.maxTransmit = 8; f.risCandidates = 4;
  float eye[3] = {0, -6, 2}, fwd[3] = {0, 6, -1.5f}, up0[3] = {0, 0, 1};
  norm3(fwd);
  float right[3] = {fwd[1] * up0[2] - fwd[2] * up0[1], fwd[2] * up0[0] - fwd[0] * up0[2], fwd[0] * up0[1] - fwd[1] * up0[0]};
  norm3(right);
  float up[3] = {right[1] * fwd[2] - right[2] * fwd[1], right[2] * fwd[0] - right[0] * fwd[2], right[0] * fwd[1] - right[1] * fwd[0]};
  memcpy(f.pos, eye, 12); memcpy(f.right, right, 12); memcpy(f.up, up, 12); memcpy(f.fwd, fwd, 12);
  memcpy(f.pPos, eye, 12); memcpy(f.pRight, right, 12); memcpy(f.pUp, up, 12); memcpy(f.pFwd, fwd, 12);
  f.tanX = f.tanY = f.pTanX = f.pTanY = 0.6f; f.focus = f.pFocus = 6; f.rayOffset = 0.0005f; f.exposure = 1;
  SkyUniforms s;
  memset(&s, 0, sizeof s);
  s.flags = 1 | 4;
  setv(s.sun, 0.4f, 0.3f, 0.866f); norm3(s.sun);
  s.sunCos = cosf(0.6f * (float)M_PI / 180.0f);
  setv(s.solar, 1, 0.95f, 0.9f); s.solarExposure = 1; s.turbidity = 2.5f; s.clouds = 0.3f;
  s.hazeDensity = 0.002f; s.hazeFalloff = 0.1f; s.sunScatter = 0.3f; s.hazeLimit = 2000;
  setv(s.zenith, 0.3f, 0.5f, 0.9f); setv(s.nadir, 0.1f, 0.1f, 0.1f);

  const uint32_t P = w * h * spp;
  id<MTLBuffer> frame = bufFrom(&f, sizeof f), sky = bufFrom(&s, sizeof s), paths = buf(P * sizeof(PathState));
  id<MTLBuffer> qA = buf(P * 4), qB = buf(P * 4), hits = buf(P * sizeof(HitGpu)), control = buf(64 * 4), ranks = buf(P * 4);
  id<MTLBuffer> counts = buf((P / 128 + 1) * 16 * 4), sortedHits = buf(P * sizeof(HitGpu)), shadows = buf(P * 2 * 48);
  id<MTLBuffer> bInst = bufFrom(inst, sizeof inst), bXf = bufFrom(xf, sizeof xf), bTris = bufFrom(tris, sizeof tris);
  id<MTLBuffer> bMats = bufFrom(mats, sizeof mats), bLights = bufFrom(&L0, sizeof L0), accum = buf(w * h * 12);
  id<MTLBuffer> adaptiveTiles = buf(16), adaptiveArgs = buf(16), bVerts = bufFrom(verts, sizeof verts), gbuf = buf(w * h * 64);
  uint8_t bn[32 * 32 * 2];
  for (int i = 0; i < 32 * 32 * 2; i++) bn[i] = (uint8_t)(rnd() >> 24);
  uint8_t atlas[4 * 4 * 4];
  for (int i = 0; i < 16; i++) {
    int x = i % 4;
    atlas[i * 4 + 0] = x < 2 ? 150 : 90; atlas[i * 4 + 1] = x < 2 ? 140 : 110; atlas[i * 4 + 2] = x < 2 ? 130 : 80; atlas[i * 4 + 3] = 255;
  }
  uint8_t flatN[4 * 4 * 4], orm[4 * 4 * 4], hdr[4] = {128, 128, 128, 255};
  for (int i = 0; i < 16; i++) { flatN[i * 4] = 128; flatN[i * 4 + 1] = 128; flatN[i * 4 + 2] = 255; flatN[i * 4 + 3] = 255;
                                 orm[i * 4] = 255; orm[i * 4 + 1] = 200; orm[i * 4 + 2] = 0; orm[i * 4 + 3] = 255; }
  id<MTLTexture> tBn = tex2D(MTLPixelFormatRG8Unorm, 32, 32, bn, 2), tAlb = tex2D(MTLPixelFormatRGBA8Unorm, 4, 4, atlas, 4);
  id<MTLTexture> tNrm = tex2D(MTLPixelFormatRGBA8Unorm, 4, 4, flatN, 4), tOrm = tex2D(MTLPixelFormatRGBA8Unorm, 4, 4, orm, 4);
  id<MTLTexture> tHdr = tex2D(MTLPixelFormatRGBA8Unorm, 1, 1, hdr, 4);
  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
  sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
  id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

  __block id<MTLBuffer> queueCur = qA, queueNext = qB;
  Bind all = ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:frame offset:0 atIndex:0]; [e setBuffer:sky offset:0 atIndex:1]; [e setBuffer:paths offset:0 atIndex:2];
    [e setBuffer:queueCur offset:0 atIndex:3]; [e setBuffer:hits offset:0 atIndex:4]; [e setBuffer:control offset:0 atIndex:5];
    [e setBuffer:ranks offset:0 atIndex:6]; [e setBuffer:counts offset:0 atIndex:7]; [e setBuffer:queueNext offset:0 atIndex:8];
    [e setBuffer:sortedHits offset:0 atIndex:9]; [e setBuffer:shadows offset:0 atIndex:10]; bindAccel(e, a, 11);
    [e setBuffer:bInst offset:0 atIndex:12]; [e setBuffer:bXf offset:0 atIndex:13]; [e setBuffer:bTris offset:0 atIndex:14];
    [e setSamplerState:smp atIndex:15]; [e setBuffer:bMats offset:0 atIndex:16]; [e setBuffer:bLights offset:0 atIndex:17];
    [e setBuffer:accum offset:0 atIndex:18]; [e setBuffer:adaptiveTiles offset:0 atIndex:19];
    [e setBuffer:adaptiveArgs offset:0 atIndex:20]; [e setTexture:tBn atIndex:21]; [e setTexture:tAlb atIndex:22];
    [e setTexture:tNrm atIndex:23]; [e setTexture:tOrm atIndex:24]; [e setTexture:tHdr atIndex:25];
    [e setBuffer:bVerts offset:0 atIndex:26]; [e setBuffer:gbuf offset:0 atIndex:27];
  };
  NSDictionary *k = @{};
  NSArray *names = @[@"wfBegin", @"wfGenerate", @"wfIntersect", @"wfSortCount", @"wfSortScan", @"wfSortScatter", @"wfShade",
                     @"wfTraceShadow", @"wfAdvance", @"wfResolve", @"wfPrimaryGbuf"];
  NSMutableDictionary *ps = [NSMutableDictionary dictionary];
  for (NSString *n in names) ps[n] = pso(W, [@"cs_entry_" stringByAppendingString:n]);
  (void)k;
  // Indirect dispatch through the control words, as the host will run it.
  void (^indirect)(NSString *, NSUInteger, NSUInteger) = ^(NSString *n, NSUInteger offset, NSUInteger tg) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:ps[n]];
    all(e);
    [e dispatchThreadgroupsWithIndirectBuffer:control indirectBufferOffset:offset threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) { fprintf(stderr, "GPU error in %s: %s\n", n.UTF8String, cb.error.description.UTF8String); exit(3); }
  };
  runGroups(ps[@"wfBegin"], MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1), all);
  indirect(@"wfGenerate", 16, 128);
  uint32_t b = 0;
  for (; b < 6; b++) {
    if (((uint32_t *)control.contents)[0] == 0) break;
    indirect(@"wfIntersect", 16, 128);
    indirect(@"wfSortCount", 16, 128);
    runGroups(ps[@"wfSortScan"], MTLSizeMake(1, 1, 1), MTLSizeMake(256, 1, 1), all);
    indirect(@"wfSortScatter", 16, 128);
    indirect(@"wfShade", 32, 128);
    indirect(@"wfTraceShadow", 32, 128);
    runGroups(ps[@"wfAdvance"], MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1), all);
    id<MTLBuffer> t = queueCur; queueCur = queueNext; queueNext = t;
  }
  *bouncesRun = b;
  indirect(@"wfResolve", 48, 64);
  run2D(ps[@"wfPrimaryGbuf"], w, h, all);
  // Untile into image (pixel order).
  const float *acc = accum.contents;
  double sum = 0;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++) {
      uint32_t t = ((y / 4) * (w / 8) + x / 8) * 32 + (y & 3) * 8 + (x & 7);
      for (int c = 0; c < 3; c++) { image[(y * w + x) * 3 + c] = acc[t * 3 + c] / spp; sum += acc[t * 3 + c] / spp; }
    }
  const float *g = gbuf.contents;
  uint32_t hitsG = 0;
  for (uint32_t i = 0; i < w * h; i++) hitsG += g[i * 16 + 15] > 0.5f;
  printf("  G-buffer: %u of %u pixels hit geometry\n", hitsG, w * h);
  CHECK(hitsG > w * h / 4, "primary G-buffer should see the ground");
  return sum / (w * h * 3);
}
static void testWavefront(id<MTLLibrary> W, const char *ppm) {
  printf("wavefront\n");
  const uint32_t n = 64 * 64 * 3;
  float *a = malloc(n * 4), *b = malloc(n * 4);
  uint32_t bounces = 0;
  double meanA = renderWave(W, a, &bounces), meanB = renderWave(W, b, &bounces);
  int nonFinite = 0, differ = 0;
  for (uint32_t i = 0; i < n; i++) { nonFinite += !isfinite(a[i]); differ += a[i] != b[i]; }
  printf("  %u bounces, mean radiance %.4f, non-finite %d, run-to-run differing values %d\n", bounces, meanA, nonFinite, differ);
  // Energy: the area light reached by NEE + MIS (light in the list) and by BSDF sampling alone
  // (light not in the list) must agree in expectation.
  gSpp = 32;
  float *c = malloc(n * 4);
  gLightCount = 1;
  double withNee = renderWave(W, c, &bounces);
  gLightCount = 0;
  double bsdfOnly = renderWave(W, c, &bounces);
  gEmit = 0;
  double noLight = renderWave(W, c, &bounces);
  gLightCount = 1; gSpp = 4; gEmit = 10;
  double share = withNee - noLight;
  printf("  energy, 32 spp: mean with light NEE+MIS %.4f, BSDF sampling only %.4f, light off %.4f;\n"
         "  area-light contribution %.4f vs %.4f (rel diff %.2f%%)\n",
         withNee, bsdfOnly, noLight, share, bsdfOnly - noLight, 100.0 * fabs(withNee - bsdfOnly) / (bsdfOnly - noLight));
  CHECK(share > 0.1 * withNee && fabs(withNee - bsdfOnly) < 0.03 * (bsdfOnly - noLight), "NEE/MIS energy differs from BSDF-only estimate");
  free(c);
  CHECK(nonFinite == 0 && meanA > 0.01 && meanA < 100.0, "wavefront radiance out of range");
  CHECK(differ == 0 && meanA == meanB, "wavefront is not deterministic");
  FILE *fp = fopen(ppm, "wb");
  if (fp) {
    fprintf(fp, "P6\n64 64\n255\n");
    for (uint32_t i = 0; i < n; i++) {
      float v = a[i] / (1.0f + a[i]);
      fputc((int)(255.0f * powf(fminf(fmaxf(v, 0), 1), 1.0f / 2.2f) + 0.5f), fp);
    }
    fclose(fp);
  }
  free(a); free(b);
}

// ---------------------------------------------------------------- 8. adaptive tiles -> wavefront
// adaptDilateTiles + adaptCompactTiles vs the CPU and vs cleverfx_adapt_compact_tiles (as a set:
// the legacy list order is atomic-dependent), then wfBegin/wfGenerate in adaptive mode must
// generate exactly the active tiles, each with all of its samples.
static void testAdaptive(id<MTLLibrary> P, id<MTLLibrary> W, id<MTLLibrary> legacy) {
  printf("adaptive\n");
  const uint32_t w = 128, h = 64, n = w * h, tw = w / 8, th = h / 4, tiles = tw * th, spp = 3;
  uint32_t *flags = calloc(tiles, 4);
  for (uint32_t t = 0; t < tiles; t++) flags[t] = (rnd() % 100) < 6;
  uint32_t *keep = calloc(tiles, 4), *list = calloc(tiles, 4), nKeep = 0;
  for (uint32_t t = 0; t < tiles; t++) {
    int tx = t % tw, ty = t / tw;
    for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
      int ny = MIN(MAX(ty + dy, 0), (int)th - 1), nx = MIN(MAX(tx + dx, 0), (int)tw - 1);
      keep[t] |= flags[ny * tw + nx];
    }
    if (keep[t]) list[nKeep++] = t;
  }
  struct { uint32_t w, h, nextN, nextIsEven, tpg; float threshold, exposure; uint32_t tilesX; } ap = {w, h, 4, 1, 64, 0.05f, 1, tw};
  struct { uint32_t w, h, nextN, nextIsEven, tpg; float threshold, exposure; } lp = {w, h, 4, 1, 64, 0.05f, 1};
  id<MTLBuffer> bFlags = bufFrom(flags, tiles * 4), cntV = buf(n * 8), cntL = buf(n * 8), keepV = buf(tiles * 4);
  id<MTLBuffer> activeV = buf(tiles * 4), activeL = buf(tiles * 4), indV = buf(16), indL = buf(16);
  id<MTLBuffer> apb = bufFrom(&ap, sizeof ap), lpb = bufFrom(&lp, sizeof lp);
  run1D(pso(P, @"cs_entry_adaptDilateTiles"), n, 64, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bFlags offset:0 atIndex:0]; [e setBuffer:cntV offset:0 atIndex:1]; [e setBuffer:keepV offset:0 atIndex:2];
    [e setBuffer:apb offset:0 atIndex:3];
  });
  runGroups(pso(P, @"cs_entry_adaptCompactTiles"), MTLSizeMake(1, 1, 1), MTLSizeMake(256, 1, 1), ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:keepV offset:0 atIndex:0]; [e setBuffer:activeV offset:0 atIndex:1]; [e setBuffer:indV offset:0 atIndex:2];
    [e setBuffer:apb offset:0 atIndex:3];
  });
  run1D(pso(legacy, @"cleverfx_adapt_compact_tiles"), n, 64, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:bFlags offset:0 atIndex:0]; [e setBuffer:cntL offset:0 atIndex:1]; [e setBuffer:activeL offset:0 atIndex:2];
    [e setBuffer:indL offset:0 atIndex:3]; [e setBuffer:lpb offset:0 atIndex:4];
  });
  const uint32_t *av = activeV.contents, *al = activeL.contents, *iv = indV.contents, *il = indL.contents;
  int listBad = 0, setBad = 0;
  for (uint32_t i = 0; i < nKeep; i++) listBad += av[i] != list[i];
  uint8_t *seen = calloc(tiles, 1);
  for (uint32_t i = 0; i < il[3] && i < tiles; i++) seen[al[i]] = 1;
  for (uint32_t t = 0; t < tiles; t++) setBad += seen[t] != (keep[t] != 0);
  int countsBad = memcmp(cntV.contents, cntL.contents, n * 8) != 0;
  printf("  %u of %u tiles kept: ordered list mismatches %d; vs legacy tile set %d differ, legacy count %u; "
         "bufCounts %s; indirect (%u,%u,%u,%u)\n", nKeep, tiles, listBad, setBad, il[3], countsBad ? "DIFFER" : "identical",
         iv[0], iv[1], iv[2], iv[3]);
  CHECK(nKeep > 0 && nKeep < tiles, "degenerate adaptive case");
  CHECK(listBad == 0 && setBad == 0 && il[3] == nKeep && !countsBad, "adaptive compaction differs");
  CHECK(iv[3] == nKeep * 32 && iv[0] == (nKeep * 32 + 63) / 64, "adaptive indirect arguments");
  // Feed the wavefront.
  FrameUniforms f;
  memset(&f, 0, sizeof f);
  f.width = w; f.height = h; f.samples = spp; f.first = 10; f.tilesPerWave = 100000; f.tilesX = tw; f.flags = 1;
  setv(f.right, 1, 0, 0); setv(f.up, 0, 0, 1); setv(f.fwd, 0, 1, 0); f.tanX = f.tanY = 0.5f; f.focus = 1;
  id<MTLBuffer> frame = bufFrom(&f, sizeof f), control = buf(256), paths = buf(n * spp * sizeof(PathState)), q = buf(n * spp * 4);
  uint8_t bn[16 * 16 * 2] = {0};
  id<MTLTexture> tBn = tex2D(MTLPixelFormatRG8Unorm, 16, 16, bn, 2);
  Bind bind = ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:frame offset:0 atIndex:0]; [e setBuffer:paths offset:0 atIndex:2]; [e setBuffer:q offset:0 atIndex:3];
    [e setBuffer:control offset:0 atIndex:5]; [e setBuffer:activeV offset:0 atIndex:19]; [e setBuffer:indV offset:0 atIndex:20];
    [e setTexture:tBn atIndex:21];
  };
  runGroups(pso(W, @"cs_entry_wfBegin"), MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1), bind);
  const uint32_t *c = control.contents;
  run1D(pso(W, @"cs_entry_wfGenerate"), c[0], 128, bind);
  uint32_t *hits = calloc(n, 4);
  int outside = 0, sampleBad = 0;
  const PathState *ps = paths.contents;
  for (uint32_t j = 0; j < c[0]; j++) {
    uint32_t x = ps[j].pixel & 0xffff, y = ps[j].pixel >> 16, t = (y / 4) * tw + x / 8;
    if (x >= w || y >= h || !keep[t]) outside++; else hits[y * w + x]++;
    uint32_t s = (j >> 5) % spp;
    if (ps[j].sample != f.first + s || !ps[j].alive) sampleBad++;
  }
  int coverage = 0;
  for (uint32_t i = 0; i < n; i++) coverage += hits[i] != (keep[((i / w) / 4) * tw + (i % w) / 8] ? spp : 0);
  printf("  wfBegin/wfGenerate adaptive: %u paths (want %u), resolve pixels %u, outside active set %d, "
         "pixels with wrong sample count %d, bad sample index %d\n", c[0], nKeep * 32 * spp, c[15], outside, coverage, sampleBad);
  CHECK(c[0] == nKeep * 32 * spp && c[15] == nKeep * 32 && outside == 0 && coverage == 0 && sampleBad == 0,
        "adaptive wave generation");
  free(flags); free(keep); free(list); free(seen); free(hits);
}

// ---------------------------------------------------------------- 9. AgX display transform
static void testAgx(id<MTLLibrary> P) {
  printf("agx\n");
  const uint32_t w = 256, h = 1, n = w * h;
  float *ramp = malloc(n * 12);
  for (uint32_t i = 0; i < n; i++) { float v = i == 0 ? 0.0f : exp2f(-12.0f + 18.0f * i / (n - 1)); ramp[i * 3] = ramp[i * 3 + 1] = ramp[i * 3 + 2] = v; }
  struct { uint32_t w, h, w4, h4; float exposure; uint32_t radius, horizontal, seed, tonemap; float b, s, v, sat, g, p0, p1; } gp =
      {w, h, 1, 1, 1.0f, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
  id<MTLBuffer> in = bufFrom(ramp, n * 12), out = buf(n * 4), gpb = bufFrom(&gp, sizeof gp);
  run2D(pso(P, @"cs_entry_tonemapBgra"), w, h, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:in offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1]; [e setBuffer:gpb offset:0 atIndex:2];
  });
  const uint8_t *o = out.contents;
  int nonMono = 0, grey = 0;
  for (uint32_t i = 1; i < n; i++) for (int ch = 0; ch < 3; ch++) nonMono += o[i * 4 + ch] < o[(i - 1) * 4 + ch];
  for (uint32_t i = 0; i < n; i++) grey = MAX(grey, MAX(abs(o[i * 4] - o[i * 4 + 1]), abs(o[i * 4 + 1] - o[i * 4 + 2])));
  printf("  grey ramp 2^-12..2^6: black -> %u, 0.18 -> %u, 2^6 -> %u, non-monotonic steps %d, max channel spread %d\n",
         o[0], o[(uint32_t)((log2f(0.18f) + 12.0f) / 18.0f * (n - 1)) * 4], o[(n - 1) * 4], nonMono, grey);
  CHECK(o[0] <= 2 && nonMono == 0 && o[(n - 1) * 4] > 200 && grey <= 2, "AgX: black, monotonic, neutral greys");
  free(ramp);
}

// ---------------------------------------------------------------- 7. shading library self test
// Values with a closed form are compared with it; the rest must be finite and in range.
static void testShading(id<MTLLibrary> S) {
  printf("shading\n");
  float tri[9] = {-50, -50, 0, 50, -50, 0, 0, 50, 0};
  uint32_t ti[3] = {0, 1, 2};
  const float *p[1] = {tri}; const uint32_t *ix[1] = {ti}; uint32_t vc[1] = {3}, tc[1] = {1};
  Accel a = makeAccel(1, p, vc, ix, tc);
  MaterialGpu m[4];
  memset(m, 0, sizeof m);
  m[0] = (MaterialGpu){.kind = 7, .col = {0.7f, 0.5f, 0.3f}, .rough = 0.4f, .ior = 1.5f, .metallic = 0.3f};
  m[1] = (MaterialGpu){.kind = 8, .col = {0.2f, 0.5f, 0.1f}, .rough = 0.5f, .aux = {0.3f, 0.6f, 0.1f}, .ior = 1.45f, .strength = 1};
  m[2] = (MaterialGpu){.kind = 9, .col = {1, 1, 1}, .rough = 1, .rectA = {0, 0, 0.5f, 1}, .rectB = {0.5f, 0, 0.5f, 1},
                       .texScale = 0.5f, .triSharpness = 4, .normalScale = 1, .slopeLo = 0.6f, .slopeHi = 0.85f, .heightBlend = 0.5f};
  LightGpu L[4];
  memset(L, 0, sizeof L);
  L[0] = (LightGpu){.kind = 2, .rad = {5, 5, 5}, .power = 5, .c = {0, 0, 3}, .u = {0.5f, 0, 0}, .invArea = 1, .v = {0, -0.5f, 0},
                    .boundR = 0.71f, .n = {0, 0, -1}};
  SkyUniforms sk;
  memset(&sk, 0, sizeof sk);
  sk.flags = 1 | 4; setv(sk.sun, 0.4f, 0.3f, 0.866f); norm3(sk.sun); sk.sunCos = cosf(0.6f * (float)M_PI / 180.0f);
  setv(sk.solar, 1, 0.95f, 0.9f); sk.solarExposure = 1; sk.turbidity = 2.5f; sk.clouds = 0.3f;
  sk.hazeDensity = 0.002f; sk.hazeFalloff = 0.1f; sk.sunScatter = 0.3f; sk.hazeLimit = 2000;
  setv(sk.zenith, 0.3f, 0.5f, 0.9f); setv(sk.nadir, 0.1f, 0.1f, 0.1f);
  FrameUniforms f;
  memset(&f, 0, sizeof f);
  f.width = 1920; f.height = 1080; f.seed = 9;
  setv(f.pos, 0, -5, 3); setv(f.right, 1, 0, 0); setv(f.up, 0, 0.6f, 0.8f); setv(f.fwd, 0, 0.8f, -0.6f);
  f.tanX = 0.7f; f.tanY = 0.4f; f.focus = 5; f.lensRadius = 0.05f; f.aspect = 16.0f / 9.0f;
  uint8_t bn[32 * 32 * 2], at[4 * 4 * 4];
  for (int i = 0; i < (int)sizeof bn; i++) bn[i] = (uint8_t)(i * 37);
  for (int i = 0; i < (int)sizeof at; i++) at[i] = (uint8_t)(100 + i);
  id<MTLTexture> tBn = tex2D(MTLPixelFormatRG8Unorm, 32, 32, bn, 2), tAt = tex2D(MTLPixelFormatRGBA8Unorm, 4, 4, at, 4);
  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
  sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
  id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
  id<MTLBuffer> out = buf(64 * 4), bm = bufFrom(m, sizeof m), bl = bufFrom(L, sizeof L), bs = bufFrom(&sk, sizeof sk), bf = bufFrom(&f, sizeof f);
  run1D(pso(S, @"cs_entry_shadingSelfTest"), 1, 1, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:out offset:0 atIndex:0]; [e setTexture:tBn atIndex:1]; [e setTexture:tAt atIndex:2];
    [e setSamplerState:smp atIndex:3]; [e setBuffer:bm offset:0 atIndex:4]; [e setBuffer:bl offset:0 atIndex:5];
    [e setBuffer:bs offset:0 atIndex:6]; [e setBuffer:bf offset:0 atIndex:7]; bindAccel(e, a, 8);
  });
  const float *o = out.contents;
  const double ref[10] = {M_SQRT1_2, M_SQRT1_2, 0.75 * M_PI, M_E, M_LN10, 142857, 1, -8, 1.5168, 0};
  double worst = 0;
  for (int i = 0; i < 9; i++) worst = fmax(worst, fabs(o[i] - ref[i]) / fmax(1.0, fabs(ref[i])));
  worst = fmax(worst, fabs(o[39] - M_PI / 3));
  int nonFinite = 0;
  for (int i = 0; i < 40; i++) nonFinite += !isfinite(o[i]);
  printf("  closed-form values: max rel err %.2e; non-finite outputs %d\n", worst, nonFinite);
  printf("  hero lambda(0.5) %.2f nm, Airy film R (%.4f %.4f %.4f), GGX pdf %.4f, leaf pdf %.4f, frosted weight %.4f,\n"
         "  terrain luminance %.4f n.z %.4f, light pdf %.4f/%.4f, sky luminance %.4f, sun pdf %.1f, haze T %.4f, trace t %.4f\n",
         o[9], o[10], o[11], o[12], o[13], o[15], o[16], o[21], o[22], o[24], o[26], o[27], o[28], o[29], o[31]);
  CHECK(worst < 2e-6, "closed-form shading values");
  CHECK(nonFinite == 0, "non-finite shading outputs");
  CHECK(o[9] > 380 && o[9] < 780, "hero wavelength median");
  CHECK(o[10] >= 0 && o[10] <= 1 && o[11] >= 0 && o[11] <= 1 && o[12] >= 0 && o[12] <= 1, "Airy reflectance in [0,1]");
  CHECK(o[13] > 0 && o[24] > 0 && o[29] > 0 && o[29] <= 1 && fabsf(o[38] - 3.0f) < 1e-6f && o[15] > 0, "pdfs / transmittance / clamp (sum capped at 3 x limit)");
  CHECK(fabsf(o[24] - o[26]) <= 1e-3f * fmaxf(o[24], 1), "lightSample pdf must equal lightPdf for the same direction");
  CHECK(o[31] > 0 && o[31] < 1000, "camera ray must hit the ground");
}

int main(int argc, const char **argv) {
  @autoreleasepool {
    if (argc < 3) { fprintf(stderr, "usage: %s OUT_GPU_DIR LEGACY_DIR\n", argv[0]); return 2; }
    NSString *o = @(argv[1]), *lg = @(argv[2]);
    dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 2; }
    queue = [dev newCommandQueue];
    printf("device: %s\n", dev.name.UTF8String);
    testAdapters(lib([o stringByAppendingPathComponent:@"adapters.metallib"]));
    id<MTLLibrary> ds = lib([o stringByAppendingPathComponent:@"dynamic_scene.metallib"]);
    id<MTLLibrary> takeL = lib([lg stringByAppendingPathComponent:@"take.metallib"]);
    testTake(ds, takeL, 1);
    testTake(ds, takeL, 3);
    testTake(ds, takeL, 0);
    testSkin(ds, lib([lg stringByAppendingPathComponent:@"skinning.metallib"]));
    id<MTLLibrary> wf = lib([o stringByAppendingPathComponent:@"wavefront.metallib"]);
    testSort(wf);
    testPost(lib([o stringByAppendingPathComponent:@"post.metallib"]), lib([lg stringByAppendingPathComponent:@"fx_bridge.metallib"]));
    testAgx(lib([o stringByAppendingPathComponent:@"post.metallib"]));
    testAdaptive(lib([o stringByAppendingPathComponent:@"post.metallib"]), wf,
                 lib([lg stringByAppendingPathComponent:@"fx_bridge.metallib"]));
    testShading(lib([o stringByAppendingPathComponent:@"shading.metallib"]));
    testWavefront(wf, [[o stringByAppendingPathComponent:@"exec_wavefront.ppm"] UTF8String]);
    printf(failures ? "gpu_exec_test: %d FAILED\n" : "gpu_exec_test: all checks passed\n", failures);
  }
  return failures ? 1 : 0;
}
