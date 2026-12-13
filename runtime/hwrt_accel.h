/* Per-primitive Metal BLASes and a TLAS in packed scene primitive order. */
#pragma once
#import <Metal/Metal.h>
#import <simd/simd.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "hwrt_mesh.h"

typedef struct {
  float *verts;      // 3 floats per vertex (non-indexed triangle soup: 9 floats/tri)
  uint32_t triCount;
  uint32_t triCap;
} TriBucket;

static void bucket_push_tri(TriBucket *b, simd_float3 a, simd_float3 c, simd_float3 d) {
  if (b->triCount >= b->triCap) {
    uint32_t nc = b->triCap ? b->triCap * 2u : 1024u;
    b->verts = realloc(b->verts, (size_t)nc * 9u * sizeof(float));
    if (!b->verts) die("could not allocate HW-RT triangles");
    b->triCap = nc;
  }
  float *v = b->verts + (size_t)b->triCount * 9u;
  v[0]=a.x; v[1]=a.y; v[2]=a.z;
  v[3]=c.x; v[4]=c.y; v[5]=c.z;
  v[6]=d.x; v[7]=d.y; v[8]=d.z;
  b->triCount++;
}

static void bucket_push_quad(TriBucket *b, simd_float3 p00, simd_float3 p10, simd_float3 p11, simd_float3 p01) {
  bucket_push_tri(b, p00, p10, p11);
  bucket_push_tri(b, p00, p11, p01);
}

static float bits_f32(uint32_t u) { float x; memcpy(&x, &u, 4); return x; }

static simd_float3 sc_v3(const uint32_t *sc, uint32_t idx) {
  return simd_make_float3(bits_f32(sc[idx]), bits_f32(sc[idx + 1u]), bits_f32(sc[idx + 2u]));
}

static void tess_sphere(TriBucket *b, simd_float3 c, float r) {
  const int NU = 24, NV = 14;
  for (int iv = 0; iv < NV; iv++) {
    float th0 = (float)M_PI * (float)iv / (float)NV;
    float th1 = (float)M_PI * (float)(iv + 1) / (float)NV;
    float s0 = sinf(th0), c0 = cosf(th0), s1 = sinf(th1), c1 = cosf(th1);
    for (int iu = 0; iu < NU; iu++) {
      float ph0 = 2.0f * (float)M_PI * (float)iu / (float)NU;
      float ph1 = 2.0f * (float)M_PI * (float)(iu + 1) / (float)NU;
      simd_float3 p00 = c + r * simd_make_float3(s0 * cosf(ph0), s0 * sinf(ph0), c0);
      simd_float3 p10 = c + r * simd_make_float3(s0 * cosf(ph1), s0 * sinf(ph1), c0);
      simd_float3 p11 = c + r * simd_make_float3(s1 * cosf(ph1), s1 * sinf(ph1), c1);
      simd_float3 p01 = c + r * simd_make_float3(s1 * cosf(ph0), s1 * sinf(ph0), c1);
      if (iv > 0) bucket_push_tri(b, p00, p10, p11);
      if (iv < NV - 1) bucket_push_tri(b, p00, p11, p01);
    }
  }
}

static void tess_box(TriBucket *b, simd_float3 lo, simd_float3 hi) {
  simd_float3 p000 = {lo.x, lo.y, lo.z}, p100 = {hi.x, lo.y, lo.z};
  simd_float3 p010 = {lo.x, hi.y, lo.z}, p110 = {hi.x, hi.y, lo.z};
  simd_float3 p001 = {lo.x, lo.y, hi.z}, p101 = {hi.x, lo.y, hi.z};
  simd_float3 p011 = {lo.x, hi.y, hi.z}, p111 = {hi.x, hi.y, hi.z};
  bucket_push_quad(b, p000, p010, p110, p100); // -Z
  bucket_push_quad(b, p001, p101, p111, p011); // +Z
  bucket_push_quad(b, p000, p100, p101, p001); // -Y
  bucket_push_quad(b, p010, p011, p111, p110); // +Y
  bucket_push_quad(b, p000, p001, p011, p010); // -X
  bucket_push_quad(b, p100, p110, p111, p101); // +X
}

// Exact rounded box tessellation: subdivides flat interior + 4 chamfer rings per edge,
// projecting every bevel vertex strictly onto sdRBox(v) == 0.
static simd_float3 rbox_surf(simd_float3 c, simd_float3 h, float r, simd_float3 raw) {
  simd_float3 inner = simd_max(h - simd_make_float3(r, r, r), simd_make_float3(0.0f, 0.0f, 0.0f));
  simd_float3 clamped = simd_clamp(raw, -inner, inner);
  simd_float3 diff = raw - clamped;
  float dl = simd_length(diff);
  if (dl > 1e-7f) return c + clamped + diff * (r / dl);
  return c + raw;
}

static void tess_rbox(TriBucket *b, simd_float3 c, simd_float3 h, float r) {
  enum { B = 4, N = 2 * B + 1 };
  float ux[2 * B + 2], uy[2 * B + 2], uz[2 * B + 2];
  float hs[3] = { h.x, h.y, h.z };
  float *us[3] = { ux, uy, uz };
  for (int ax = 0; ax < 3; ax++) {
    float hi = hs[ax];
    float rr = fminf(r, hi * 0.99f);
    float inr = hi - rr;
    for (int k = 0; k <= B; k++) {
      float ang = (float)M_PI * 0.5f * (float)k / (float)B; // 0..pi/2
      us[ax][k] = -inr - rr * cosf(ang);
      us[ax][N - k] = inr + rr * cosf(ang);
    }
  }
  for (int face = 0; face < 6; face++) {
    int ax = face / 2;
    float sgn = (face & 1) ? 1.0f : -1.0f;
    int a1 = (ax + 1) % 3, a2 = (ax + 2) % 3;
    for (int i = 0; i < N; i++) {
      for (int j = 0; j < N; j++) {
        float c00[3], c10[3], c11[3], c01[3];
        c00[ax] = c10[ax] = c11[ax] = c01[ax] = sgn * hs[ax];
        c00[a1] = us[a1][i];     c00[a2] = us[a2][j];
        c10[a1] = us[a1][i + 1]; c10[a2] = us[a2][j];
        c11[a1] = us[a1][i + 1]; c11[a2] = us[a2][j + 1];
        c01[a1] = us[a1][i];     c01[a2] = us[a2][j + 1];
        simd_float3 p00 = rbox_surf(c, h, r, simd_make_float3(c00[0], c00[1], c00[2]));
        simd_float3 p10 = rbox_surf(c, h, r, simd_make_float3(c10[0], c10[1], c10[2]));
        simd_float3 p11 = rbox_surf(c, h, r, simd_make_float3(c11[0], c11[1], c11[2]));
        simd_float3 p01 = rbox_surf(c, h, r, simd_make_float3(c01[0], c01[1], c01[2]));
        bucket_push_quad(b, p00, p10, p11, p01);
      }
    }
  }
}

static void tess_cyl(TriBucket *b, simd_float3 a, simd_float3 e, float r) {
  simd_float3 ba = e - a;
  float len = simd_length(ba);
  if (len < 1e-7f) return;
  simd_float3 w = ba / len;
  simd_float3 tmp = (fabsf(w.z) < 0.9f) ? simd_make_float3(0, 0, 1) : simd_make_float3(1, 0, 0);
  simd_float3 u = simd_normalize(simd_cross(tmp, w));
  simd_float3 v = simd_cross(w, u);
  const int N = 24;
  for (int i = 0; i < N; i++) {
    float ph0 = 2.0f * (float)M_PI * (float)i / (float)N;
    float ph1 = 2.0f * (float)M_PI * (float)(i + 1) / (float)N;
    simd_float3 d0 = u * cosf(ph0) + v * sinf(ph0);
    simd_float3 d1 = u * cosf(ph1) + v * sinf(ph1);
    simd_float3 a0 = a + d0 * r, a1 = a + d1 * r;
    simd_float3 e0 = e + d0 * r, e1 = e + d1 * r;
    bucket_push_quad(b, a0, a1, e1, e0);
    bucket_push_tri(b, a, a1, a0);
    bucket_push_tri(b, e, e0, e1);
  }
}

static simd_float3 torus_world(simd_float3 l, uint32_t ax) {
  if (ax == 0u) return simd_make_float3(l.z, l.x, l.y);
  if (ax == 1u) return simd_make_float3(l.y, l.z, l.x);
  return l;
}

static void tess_torus(TriBucket *b, simd_float3 c, uint32_t ax, float R, float r) {
  const int NU = 36, NV = 12;
  for (int iu = 0; iu < NU; iu++) {
    float u0 = 2.0f * (float)M_PI * (float)iu / (float)NU;
    float u1 = 2.0f * (float)M_PI * (float)(iu + 1) / (float)NU;
    for (int iv = 0; iv < NV; iv++) {
      float v0 = 2.0f * (float)M_PI * (float)iv / (float)NV;
      float v1 = 2.0f * (float)M_PI * (float)(iv + 1) / (float)NV;
      float r0 = R + r * cosf(v0), r1 = R + r * cosf(v1);
      float z0 = r * sinf(v0),     z1 = r * sinf(v1);
      simd_float3 p00 = c + torus_world(simd_make_float3(r0 * cosf(u0), r0 * sinf(u0), z0), ax);
      simd_float3 p10 = c + torus_world(simd_make_float3(r0 * cosf(u1), r0 * sinf(u1), z0), ax);
      simd_float3 p11 = c + torus_world(simd_make_float3(r1 * cosf(u1), r1 * sinf(u1), z1), ax);
      simd_float3 p01 = c + torus_world(simd_make_float3(r1 * cosf(u0), r1 * sinf(u0), z1), ax);
      bucket_push_quad(b, p00, p10, p11, p01);
    }
  }
}

static void tess_rect(TriBucket *b, simd_float3 c, simd_float3 u, simd_float3 v) {
  bucket_push_quad(b, c - u - v, c + u - v, c + u + v, c - u + v);
}

static void tess_plane(TriBucket *b, simd_float3 n, float d) {
  simd_float3 nn = simd_normalize(n);
  simd_float3 c = nn * (-d);
  simd_float3 tmp = (fabsf(nn.z) < 0.9f) ? simd_make_float3(0, 0, 1) : simd_make_float3(1, 0, 0);
  simd_float3 u = simd_normalize(simd_cross(tmp, nn)) * 500.0f;
  simd_float3 v = simd_cross(nn, u);
  bucket_push_quad(b, c - u - v, c + u - v, c + u + v, c - u + v);
}

typedef struct {
  simd_float3 pos, rot, scale;
  BOOL visible;
} HwRtPose;

static const HwRtPose hwrt_base_pose = {.scale = {1, 1, 1}, .visible = YES};

typedef struct {
  // Layout matches HwRtInstance in the generated shaders (16-byte SIMD columns).
  simd_float4x3 inverse;
  simd_float3x3 normal;
  simd_float4x3 previous;
  simd_float3 origin;
  uint32_t moved;
} HwRtInstance;
_Static_assert(sizeof(HwRtInstance) == 208 && offsetof(HwRtInstance, moved) == 192, "Metal instance layout");

typedef struct {
  id<MTLAccelerationStructure> tlas;
  id<MTLBuffer> scratch;
  MTLInstanceAccelerationStructureDescriptor *desc[2];
  id<MTLBuffer> bufInstInvXform[2];
  MTLAccelerationStructurePassDescriptor *timedPass[2];
  uint64_t totalTris, uniqueMeshTris;
  uint32_t meshBlases, meshInstances;
  uint32_t primInstances;  // scene primitives; .cfxtake bodies follow them in the TLAS
  uint8_t *hidden;         // per primitive: a take template, never traced itself
  MeshGpu mesh;
  SkinSet skins; // glTF characters: GPU-skinned meshes whose BLASes are refit every frame
} HwRtAccel;

static simd_float3 primitive_origin(const uint32_t *sc, uint32_t p, uint32_t type) {
  simd_float3 a = sc_v3(sc, p);
  if (type == 1u || type == 3u) return (a + sc_v3(sc, p + 3u)) * 0.5f;
  if (type == 5u) return simd_normalize(a) * -bits_f32(sc[p + 3u]);
  return a;
}

static HwRtPose primitive_pose(const uint32_t *sc, uint32_t pb) {
  HwRtPose pose = hwrt_base_pose;
  if (sc[pb] == HWRT_MESH_TYPE) {
    pose.rot = sc_v3(sc, pb + 7u);
    pose.scale = sc_v3(sc, pb + 10u);
    simd_float3 inv = 1.0f / pose.scale;
    if (!isfinite(inv.x) || !isfinite(inv.y) || !isfinite(inv.z))
      die("mesh scale must be invertible");
  }
  return pose;
}

enum { PEN_DISPERSIVE = 1u << 20 }; // host-only primitive flag: a dispersive dielectric

static uint32_t primitive_mask(const uint32_t *sc, uint32_t pb) {
  if (sc[pb + 2u] & 2u) return 0x4u;  // F_NOCAM takes precedence
  if (sc[pb + 2u] & 16u) return 0x8u; // F_NOSHADOW: seen by camera and bounce rays, never by shadow rays
  // Straight-line tinted transmission is a fair shadow for thin glass, but a prism deviates
  // light by tens of degrees. Dispersive glass blocks shadow rays; the light it refracts
  // reaches surfaces only along path-traced (caustic) paths, with its true spectral spread.
  if (sc[pb + 2u] & PEN_DISPERSIVE) return 0x1u;
  return sc[sc[5] + sc[pb + 1u] * 12u] == 2u ? 0x2u : 0x1u;
}

static simd_float3x3 pose_rotation(HwRtPose pose) {
  simd_quatf rx = simd_quaternion(pose.rot.x, simd_make_float3(1, 0, 0));
  simd_quatf ry = simd_quaternion(pose.rot.y, simd_make_float3(0, 1, 0));
  simd_quatf rz = simd_quaternion(pose.rot.z, simd_make_float3(0, 0, 1));
  return simd_matrix3x3(simd_mul(rz, simd_mul(ry, rx)));
}

static simd_float4x3 pose_matrix(simd_float3 origin, HwRtPose pose, simd_float3x3 rotation) {
  return (simd_float4x3){{rotation.columns[0] * pose.scale.x, rotation.columns[1] * pose.scale.y,
                          rotation.columns[2] * pose.scale.z, origin + pose.pos}};
}

static void hwrt_set_instance(const HwRtAccel *hw, int slot, uint32_t pi, simd_float3 origin,
                              uint32_t mask, HwRtPose pose, simd_float4x3 previous) {
  MTLAccelerationStructureUserIDInstanceDescriptor *inst = hw->desc[slot].instanceDescriptorBuffer.contents;
  if (hw->hidden && hw->hidden[pi]) mask = 0u;
  HwRtInstance *shader = hw->bufInstInvXform[slot].contents;
  simd_float3x3 rotation = pose_rotation(pose);
  simd_float4x3 world = pose_matrix(origin, pose, rotation);
  simd_float3x3 normal = {{rotation.columns[0] / pose.scale.x, rotation.columns[1] / pose.scale.y,
                            rotation.columns[2] / pose.scale.z}};
  simd_float3x3 inv = simd_transpose(normal);
  for (int c = 0; c < 4; c++) {
    simd_float3 v = world.columns[c];
    inst[pi].transformationMatrix.columns[c] = MTLPackedFloat3Make(v.x, v.y, v.z);
  }
  inst[pi].options = MTLAccelerationStructureInstanceOptionOpaque;
  inst[pi].mask = pose.visible ? mask : 0u;
  inst[pi].userID = pi; // the shading primitive; take bodies carry their template's index

  shader[pi].inverse = (simd_float4x3){{inv.columns[0], inv.columns[1], inv.columns[2],
                                        -simd_mul(inv, world.columns[3])}};
  shader[pi].normal = normal;
  shader[pi].previous = previous;
  shader[pi].origin = origin;
  shader[pi].moved = simd_any(pose.pos != 0.0f) || simd_any(pose.rot != 0.0f) ||
                     simd_any(pose.scale != 1.0f);
  for (int c = 0; c < 4; c++) {
    if (simd_any(previous.columns[c] != world.columns[c])) shader[pi].moved |= 2u;
  }
}

static void hwrt_encode_tlas(const HwRtAccel *hw, int slot, id<MTLCommandBuffer> cb, BOOL timed) {
  MTLAccelerationStructurePassDescriptor *pass = timed ? hw->timedPass[slot] : nil;
  id<MTLAccelerationStructureCommandEncoder> enc = pass ? [cb accelerationStructureCommandEncoderWithDescriptor:pass]
                                                        : [cb accelerationStructureCommandEncoder];
  [enc buildAccelerationStructure:hw->tlas descriptor:hw->desc[slot]
                     scratchBuffer:hw->scratch scratchBufferOffset:0];
  [enc endEncoding];
}

static void hwrt_setup_timing(HwRtAccel *hw, id<MTLDevice> dev) {
  if (![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) return;
  id<MTLCounterSet> clock = nil;
  for (id<MTLCounterSet> set in dev.counterSets) {
    if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) {
      clock = set;
      break;
    }
  }
  if (!clock) return;
  MTLCounterSampleBufferDescriptor *desc = [MTLCounterSampleBufferDescriptor new];
  desc.counterSet = clock;
  desc.sampleCount = 2;
  desc.storageMode = MTLStorageModeShared;
  for (int slot = 0; slot < 2; slot++) {
    id<MTLCounterSampleBuffer> buffer = [dev newCounterSampleBufferWithDescriptor:desc error:nil];
    if (!buffer) {
      hw->timedPass[0] = nil;
      return;
    }
    MTLAccelerationStructurePassDescriptor *pass = [MTLAccelerationStructurePassDescriptor accelerationStructurePassDescriptor];
    pass.sampleBufferAttachments[0].sampleBuffer = buffer;
    pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
    pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
    hw->timedPass[slot] = pass;
  }
}

static double hwrt_update_ms(const HwRtAccel *hw, int slot, id<MTLCommandBuffer> standaloneUpdate) {
  if (standaloneUpdate) return (standaloneUpdate.GPUEndTime - standaloneUpdate.GPUStartTime) * 1000.0;
  id<MTLCounterSampleBuffer> buffer = hw->timedPass[slot].sampleBufferAttachments[0].sampleBuffer;
  NSData *data = [buffer resolveCounterRange:NSMakeRange(0, 2)];
  const MTLCounterResultTimestamp *samples = data.bytes;
  if (data.length != 2 * sizeof(*samples) || samples[0].timestamp == MTLCounterErrorValue ||
      samples[1].timestamp == MTLCounterErrorValue || samples[1].timestamp <= samples[0].timestamp)
    die("could not measure GPU TLAS update");
  // On Apple silicon Metal's CPU and GPU timestamp samples are in nanoseconds.
  return (double)(samples[1].timestamp - samples[0].timestamp) * 1e-6;
}

#include "cfxtake_rt.h"

static HwRtAccel build_hwrt_accel(id<MTLDevice> dev, id<MTLCommandQueue> queue, const uint32_t *sc,
                                  BOOL streaming, NSArray<NSArray<NSString *> *> *assets, CfxTakeSet *takes,
                                  float skinTime) {
  uint32_t nPrims = sc[0], count = nPrims ? nPrims : 1;
  HwRtAccel out = {0};
  out.primInstances = count;
  if (takes && takes->count) {
    out.hidden = calloc(count, 1);
    for (uint32_t i = 0; i < takes->count; ++i)
      for (uint32_t k = 0; k < takes->items[i].primCount; ++k)
        if (takes->items[i].prims[k] < nPrims) out.hidden[takes->items[i].prims[k]] = 1;
  }
  NSMutableArray<id<MTLAccelerationStructure>> *blases = [NSMutableArray arrayWithCapacity:count];
  NSMutableArray<MTLPrimitiveAccelerationStructureDescriptor *> *descs = [NSMutableArray arrayWithCapacity:count];
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  NSUInteger scratchSize = 0;
  NSMutableData *blasIndices = assets.count ? [NSMutableData dataWithLength:count * sizeof(uint32_t)] : nil;
  uint32_t *blasIndex = blasIndices.mutableBytes;
  NSMutableDictionary<NSString *, NSNumber *> *meshIndices = assets.count ? [NSMutableDictionary dictionary] : nil;
  NSMutableData *meshInfos = assets.count ? [NSMutableData dataWithLength:count * sizeof(MeshInfo)] : nil;
  MeshInfo *infos = meshInfos.mutableBytes;
  MeshUpload meshes = {0};
  out.skins = (SkinSet){.rigs = [NSMutableArray array], .cpuMs = [NSMutableData data], .skinMs = [NSMutableData data],
                        .refitMs = [NSMutableData data]};
  NSMutableArray<MTLAccelerationStructureTriangleGeometryDescriptor *> *skinGeos = [NSMutableArray array];
  if (assets.count) {
    if (dev.argumentBuffersSupport != MTLArgumentBuffersTier2) die("mesh textures require Metal tier 2 argument buffers");
    meshes = (MeshUpload){dev, [NSMutableData data], [NSMutableData data], [NSMutableData data],
                         [NSMutableArray array], [NSMutableDictionary dictionary]};
  }
  // Preserve the original world-coordinate tessellation for static renders. Stream BLASes
  // use the very same triangles translated to the primitive's pivot.
  TriBucket triangles = {0};
  for (uint32_t pi = 0; pi < count; pi++) {
    uint32_t p = 64u + pi * 20u + 4u;
    uint32_t ty = pi < nPrims ? sc[p - 4u] : UINT32_MAX;
    if (ty == HWRT_MESH_TYPE && out.hidden && out.hidden[pi]) {
      // A take template only lends its material: one degenerate triangle, masked out.
      blasIndex[pi] = (uint32_t)blases.count;
      MeshInfo *info = &infos[pi];
      info->vertOffset = (uint32_t)(meshes.vertices.length / sizeof(MeshVert));
      info->triOffset = (uint32_t)(meshes.triangles.length / sizeof(simd_uint4));
      info->albedoTex = info->normalTex = info->roughTex = -1;
      [meshes.vertices increaseLengthBy:3 * sizeof(MeshVert)];
      simd_uint4 tri = simd_make_uint4(0, 1, 2, mesh_surface(&meshes, @"take template", nil, nil, UINT32_MAX));
      [meshes.triangles appendBytes:&tri length:sizeof(tri)];
      float dummy[9] = {0};
      MTLAccelerationStructureTriangleGeometryDescriptor *geo = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
      geo.vertexBuffer = [dev newBufferWithBytes:dummy length:sizeof(dummy) options:MTLResourceStorageModeShared];
      geo.vertexStride = 12;
      geo.triangleCount = 1;
      geo.opaque = YES;
      MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
      desc.geometryDescriptors = @[geo];
      MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:desc];
      id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
      if (!geo.vertexBuffer || !blas) die("could not allocate take template BLAS");
      [blases addObject:blas];
      [descs addObject:desc];
      scratchSize = MAX(scratchSize, size.buildScratchBufferSize);
      continue;
    }
    if (ty == HWRT_MESH_TYPE) {
      uint32_t asset = (uint32_t)bits_f32(sc[p + 9u]);
      if (asset >= assets.count) die("missing mesh asset in scene export");
      NSArray<NSString *> *paths = assets[asset];
      NSString *path = paths[0];
      // Every character instance deforms on its own, so it never shares a BLAS.
      BOOL character = [path rangeOfString:@"?"].location != NSNotFound;
      NSNumber *cached = character ? nil : meshIndices[path];
      if (cached) {
        uint32_t first = cached.unsignedIntValue;
        blasIndex[pi] = blasIndex[first];
        infos[pi] = infos[first];
      } else {
        blasIndex[pi] = (uint32_t)blases.count;
        if (!character) meshIndices[path] = @(pi);
      }
      MeshInfo *info = &infos[pi];
      if (!cached) {
        SkinRig *rig = nil;
        MTLAccelerationStructureTriangleGeometryDescriptor *geo = mesh_geometry(&meshes, path, info, &rig);
        MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        desc.geometryDescriptors = @[geo];
        desc.usage = MTLAccelerationStructureUsagePreferFastIntersection;
        if (rig) desc.usage |= MTLAccelerationStructureUsageRefit;
        MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:desc];
        id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
        if (!blas) die("could not allocate mesh BLAS");
        [blases addObject:blas];
        [descs addObject:desc];
        scratchSize = MAX(scratchSize, size.buildScratchBufferSize);
        if (rig) {
          rig->prim = pi;
          rig->blas = blas;
          rig->desc = desc;
          rig->scratch = [dev newBufferWithLength:MAX(rig->rebuild ? size.buildScratchBufferSize : size.refitScratchBufferSize, 16u)
                                          options:MTLResourceStorageModePrivate];
          if (!rig->scratch) die("could not allocate BLAS refit scratch");
          [out.skins.rigs addObject:rig];
          [skinGeos addObject:geo];
          out.skins.totalVerts += rig->vertCount;
        }
        out.uniqueMeshTris += geo.triangleCount;
        out.meshBlases++;
      }
      MTLAccelerationStructureTriangleGeometryDescriptor *geo =
        (MTLAccelerationStructureTriangleGeometryDescriptor *)descs[blasIndex[pi]].geometryDescriptors[0];
      info->albedoTex = mesh_texture(&meshes, paths[1], nil, nil, nil, YES, paths[1].length != 0);
      info->normalTex = mesh_texture(&meshes, paths[2], nil, nil, nil, NO, paths[2].length != 0);
      info->roughTex = mesh_texture(&meshes, paths[3], nil, nil, nil, NO, paths[3].length != 0);
      info->flags = MESH_INSTANCE | (bits_f32(sc[p + 10u]) != 0 ? MESH_SMOOTH : 0) |
                    (info->roughTex >= 0 ? MESH_ROUGH_RED : 0);
      mesh_apply_material_maps(&meshes, info, sc, pi, NO);
      info->triangleCount = (uint32_t)geo.triangleCount; // the light tree walks emissive meshes by triangle
      out.totalTris += geo.triangleCount;
      out.meshInstances++;
      continue;
    }
    if (blasIndex) blasIndex[pi] = (uint32_t)blases.count;
    simd_float3 a = pi < nPrims ? sc_v3(sc, p) : (simd_float3){0};
    triangles.triCount = 0;
    if (ty == 0u)      tess_sphere(&triangles, a, bits_f32(sc[p + 3u]));
    else if (ty == 1u) tess_box(&triangles, a, sc_v3(sc, p + 3u));
    else if (ty == 2u) tess_rbox(&triangles, a, sc_v3(sc, p + 3u), bits_f32(sc[p + 6u]));
    else if (ty == 3u) tess_cyl(&triangles, a, sc_v3(sc, p + 3u), bits_f32(sc[p + 6u]));
    else if (ty == 4u) tess_torus(&triangles, a, sc[p + 3u], bits_f32(sc[p + 4u]), bits_f32(sc[p + 5u]));
    else if (ty == 5u) tess_plane(&triangles, a, bits_f32(sc[p + 3u]));
    else if (ty == 6u) tess_rect(&triangles, a, sc_v3(sc, p + 3u), sc_v3(sc, p + 6u));

    out.totalTris += triangles.triCount;
    MTLAccelerationStructureTriangleGeometryDescriptor *geo = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    if (triangles.triCount) {
      if (streaming) {
        simd_float3 origin = primitive_origin(sc, p, ty);
        for (size_t i = 0; i < 9u * (size_t)triangles.triCount; i += 3u) {
          triangles.verts[i] -= origin.x;
          triangles.verts[i + 1u] -= origin.y;
          triangles.verts[i + 2u] -= origin.z;
        }
      }
      geo.vertexBuffer = [dev newBufferWithBytes:triangles.verts
                                          length:triangles.triCount * 9u * sizeof(float)
                                         options:MTLResourceStorageModeShared];
      geo.triangleCount = triangles.triCount;
    } else {
      float dummy[9] = {0};
      geo.vertexBuffer = [dev newBufferWithBytes:dummy length:sizeof(dummy) options:MTLResourceStorageModeShared];
      geo.triangleCount = 1;
    }
    if (!geo.vertexBuffer) die("could not allocate HW-RT vertices");
    geo.vertexStride = 3 * sizeof(float);
    geo.opaque = YES;

    MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    desc.geometryDescriptors = @[geo];
    desc.usage = MTLAccelerationStructureUsagePreferFastIntersection;
    MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:desc];
    id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
    if (!blas) die("could not allocate BLAS");
    [blases addObject:blas];
    [descs addObject:desc];
    scratchSize = MAX(scratchSize, size.buildScratchBufferSize);
  }
  free(triangles.verts);
  uint32_t total = count;
  if (takes && takes->count) {
    if (!assets.count) die("takes need a template mesh primitive");
    cfx_takes_build(takes, dev, &meshes, sc, blases, descs, &scratchSize, meshInfos, count,
                    &out.uniqueMeshTris, &out.meshBlases);
    total += takes->bodies;
    for (uint32_t i = 0; i < takes->count; ++i) out.totalTris += takes->items[i].tris;
    out.meshInstances += takes->bodies;
  }
  if (assets.count) out.mesh = mesh_upload(&meshes, mesh_buffer(dev, meshInfos));
  if (out.skins.rigs.count) {
    // Characters: the BLAS reads positions straight from the shared shading vertices (48-byte
    // MeshVert stride), which skin_deform rewrites in place; one write feeds shading and refit.
    NSError *error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:cfx_metallib_path(@"cleverfx_skinning.metallib")] error:&error];
    id<MTLFunction> fn = [lib newFunctionWithName:@"skin_deform"];
    out.skins.pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;
    if (!out.skins.pso) die(error.localizedDescription.UTF8String ?: "could not load skin_deform");
    for (NSUInteger k = 0; k < out.skins.rigs.count; ++k) {
      SkinRig *rig = out.skins.rigs[k];
      MTLAccelerationStructureTriangleGeometryDescriptor *geo = skinGeos[k];
      geo.vertexBuffer = out.mesh.vertices;
      geo.vertexBufferOffset = (NSUInteger)rig->vertOffset * sizeof(MeshVert);
      geo.vertexStride = sizeof(MeshVert);
      skin_rig_upload(rig, dev);
      skin_write_frame(rig, 0, skinTime);
    }
    // Build each character's BLAS from its first animated pose, not the bind pose.
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    skin_dispatch(&out.skins, enc, out.mesh.vertices, 0);
    [enc endEncoding];
    skin_setup_timing(&out.skins, dev);
  }

  id<MTLBuffer> scratch = [dev newBufferWithLength:MAX(scratchSize, 1u) options:MTLResourceStorageModePrivate];
  if (!scratch) die("could not allocate BLAS scratch buffer");
  for (NSUInteger pi = 0; pi < blases.count; pi++) {
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:blases[pi] descriptor:descs[pi] scratchBuffer:scratch scratchBufferOffset:0];
    [enc endEncoding];
  }
  for (int slot = 0; slot < 2; slot++) {
    MTLInstanceAccelerationStructureDescriptor *desc = [MTLInstanceAccelerationStructureDescriptor descriptor];
    desc.instancedAccelerationStructures = blases;
    desc.instanceCount = total;
    desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
    desc.instanceDescriptorBuffer = [dev newBufferWithLength:total * sizeof(MTLAccelerationStructureUserIDInstanceDescriptor)
                                                     options:MTLResourceStorageModeShared];
    desc.usage = MTLAccelerationStructureUsagePreferFastBuild;
    out.desc[slot] = desc;
    out.bufInstInvXform[slot] = [dev newBufferWithLength:total * sizeof(HwRtInstance) options:MTLResourceStorageModeShared];
    if (!desc.instanceDescriptorBuffer || !out.bufInstInvXform[slot]) die("could not allocate TLAS instance buffers");
    MTLAccelerationStructureUserIDInstanceDescriptor *inst = desc.instanceDescriptorBuffer.contents;
    for (uint32_t pi = 0; pi < count; pi++) {
      uint32_t pb = 64u + pi * 20u;
      simd_float3 origin = pi < nPrims && (streaming || sc[pb] == HWRT_MESH_TYPE)
                            ? primitive_origin(sc, pb + 4u, sc[pb]) : (simd_float3){0};
      uint32_t mask = pi < nPrims ? primitive_mask(sc, pb) : 0u;
      HwRtPose pose = pi < nPrims ? primitive_pose(sc, pb) : hwrt_base_pose;
      simd_float4x3 base = pose_matrix(origin, pose, pose_rotation(pose));
      inst[pi].accelerationStructureIndex = blasIndex ? blasIndex[pi] : pi;
      hwrt_set_instance(&out, slot, pi, origin, mask, pose, base);
    }
  }

  MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:out.desc[0]];
  out.tlas = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
  out.scratch = [dev newBufferWithLength:MAX(size.buildScratchBufferSize, 1u) options:MTLResourceStorageModePrivate];
  if (!out.tlas || !out.scratch) die("could not allocate TLAS");
  if (takes && takes->count)
    for (int slot = 0; slot < 2; slot++)
      cfx_takes_encode(takes, cb, out.desc[slot].instanceDescriptorBuffer, out.bufInstInvXform[slot],
                       0.0, 0.0, nil, nil);
  hwrt_encode_tlas(&out, 0, cb, NO);
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) die(cb.error.localizedDescription.UTF8String ?: "HW-RT build failed");
  if (streaming || (takes && takes->count)) hwrt_setup_timing(&out, dev);
  return out;
}

static void bind_hwrt(id<MTLComputeCommandEncoder> enc, const HwRtAccel *hw, int slot) {
  [enc setAccelerationStructure:hw->tlas atBufferIndex:4];
  [enc setBuffer:hw->bufInstInvXform[slot] offset:0 atIndex:5];
  for (id<MTLAccelerationStructure> blas in hw->desc[slot].instancedAccelerationStructures)
    [enc useResource:blas usage:MTLResourceUsageRead];
  if (hw->mesh.arguments) mesh_bind(enc, &hw->mesh);
}
