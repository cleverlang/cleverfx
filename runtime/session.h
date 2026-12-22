/* cleverfx-rt --session: a persistent, warm still renderer.
 *
 * One JSON request per line on stdin, one JSON reply per request on stdout (stdout is reserved
 * for replies; everything else goes to stderr). The MTLDevice, pipeline states, the Metal OIDN
 * device and filter, HDRI textures, frame buffers and a BLAS cache stay alive across requests.
 *
 *   {"id":1,"op":"render","scene":"/abs/scene.cfx","asset_dir":"/abs","out":"/abs/a.png",
 *    "w":1920,"h":1080,"profile":"final","spp":4,"view":{"pos":[..],"target":[..],"lens":35},
 *    "exposure":1,"continue_from":0,"supersedes":0}
 *   Optional render keys: "oidn_space":"auto|rgb|xyz" (auto = XYZ for dispersion or thin films),
 *   "overlay":false (skip the scene's 2D layer), "t" and "duration" (seconds; the overlay's time
 *   and the length auto-progress bars use). Scenes with take(...) or character(...) are refused
 *   (film renderer only).
 *   {"id":2,"op":"pick","x":960,"y":540}
 *   {"id":3,"op":"stats"}            {"id":4,"op":"quit"}
 *
 * Every render reports the reuse tier it needed:
 *   reused        same scene words and acceleration structures (camera / exposure / post only)
 *   updated       materials, lights or sky changed: new scene words, zero BLAS or TLAS work
 *   rebuilt_tlas  only instance transforms changed: the TLAS was rebuilt over cached BLASes
 *   reloaded      new geometry: only the BLASes whose local shape is not cached were built
 *
 * BLASes are built pivot-relative (as for streamed animation) and keyed by local shape, so a
 * moved object only changes its TLAS instance even if the packed primitive order changes.
 * `view` overrides the scene camera for that request only. `continue_from` adds samples to a
 * previous render with the same scene, view, size and profile. `supersedes` cancels a queued
 * request, or an in-flight one between sample chunks.
 */
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#import <ImageIO/ImageIO.h>
#include "fastpng.h"

typedef struct {
  id<MTLDevice> dev;
  id<MTLCommandQueue> queue;
  NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *psos;
  // OIDN, recreated only when the size or quality changes
  OIDNH oidnDev, filter, filters[3]; // filters by quality: fast, balanced, high
  uint32_t fw, fh;
  int fq;
  // frame buffers at (w, h)
  uint32_t w, h;
  id<MTLBuffer> acc, gbuf, col, alb, nrm, den, trap, tiles, indirect;
  id<MTLTexture> bgra;
  HybridFx hybrid;
  // scene
  NSString *scenePath, *assetDir, *irText;
  uint32_t *words;      // exported scene words (camera from the scene)
  id<MTLBuffer> sceneBuf;
  PenStreamCam baseCam;
  BOOL hasMeshes, plainGlass;
  Optics optics;
  LightTree emptyTree;
  id<MTLBuffer> emptyReservoir;
  uint64_t sceneVersion;
  NSData *order;        // packed index -> source ordinal (lazy)
  // acceleration
  HwRtAccel hw;
  NSMutableArray<id<MTLAccelerationStructure>> *blases;
  NSMutableDictionary<NSString *, NSNumber *> *blasByKey;
  NSMutableDictionary<NSString *, NSData *> *meshByKey; // geometry key -> MeshInfo (offsets)
  MeshUpload upload;
  BOOL uploadDirty;
  NSData *lastInstances; // instance descriptors of the live TLAS
  uint64_t blasBuilt, blasReused, tlasBuilds;
  // progressive accumulation
  long long lastRenderId;
  NSString *accKey;
  uint32_t accSpp;
  BOOL haveFrame;
  // 2D overlay for the loaded scene, rebuilt when the scene or the frame size changes
  Overlay2D overlay;
  uint64_t overlayVersion;
} Session;

static Session S;

// ------------------------------------------------------------------ request queue

static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
static NSMutableArray<NSDictionary *> *q_items;
static BOOL q_eof;
static _Atomic long long g_inflight = -1, g_cancel = -1;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_reply;

static void session_reply(NSDictionary *reply) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:reply options:0 error:NULL];
  pthread_mutex_lock(&out_lock);
  fwrite(data.bytes, 1, data.length, g_reply);
  fputc('\n', g_reply);
  fflush(g_reply);
  pthread_mutex_unlock(&out_lock);
}

// The launcher's session front hands over one request at a time, so it reports a superseded one by
// creating CFX_CANCEL_DIR/cancel.ID as soon as the newer request arrives.
static BOOL cancel_marked(long long rid) {
  const char *dir = getenv("CFX_CANCEL_DIR");
  char path[1200];
  if (!dir || snprintf(path, sizeof path, "%s/cancel.%lld", dir, rid) >= (int)sizeof path) return NO;
  return access(path, F_OK) == 0;
}

static id request_id(NSDictionary *r) { return r[@"id"] ?: [NSNull null]; }

static void *session_reader(void *unused) {
  (void)unused;
  char *line = NULL;
  size_t cap = 0;
  while (getline(&line, &cap, stdin) > 0) @autoreleasepool {
    NSData *data = [NSData dataWithBytes:line length:strlen(line)];
    id msg = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    if (![msg isKindOfClass:NSDictionary.class]) {
      session_reply(@{@"id": [NSNull null], @"ok": @NO, @"error": @"invalid JSON request"});
      continue;
    }
    NSNumber *sup = msg[@"supersedes"];
    pthread_mutex_lock(&q_lock);
    if ([sup isKindOfClass:NSNumber.class]) {
      long long target = sup.longLongValue;
      for (NSUInteger i = 0; i < q_items.count; i++) {
        if ([q_items[i][@"id"] isKindOfClass:NSNumber.class] && [q_items[i][@"id"] longLongValue] == target) {
          session_reply(@{@"id": q_items[i][@"id"], @"ok": @NO, @"cancelled": @YES, @"superseded_by": request_id(msg)});
          [q_items removeObjectAtIndex:i];
          break;
        }
      }
      if (atomic_load(&g_inflight) == target) atomic_store(&g_cancel, target);
    }
    [q_items addObject:msg];
    pthread_cond_signal(&q_cond);
    pthread_mutex_unlock(&q_lock);
  }
  free(line);
  pthread_mutex_lock(&q_lock);
  q_eof = YES;
  pthread_cond_signal(&q_cond);
  pthread_mutex_unlock(&q_lock);
  return NULL;
}

static NSDictionary *session_next(void) {
  pthread_mutex_lock(&q_lock);
  while (!q_items.count && !q_eof) pthread_cond_wait(&q_cond, &q_lock);
  NSDictionary *item = nil;
  if (q_items.count) {
    item = q_items[0];
    [q_items removeObjectAtIndex:0];
  }
  pthread_mutex_unlock(&q_lock);
  return item;
}

// ------------------------------------------------------------------ warm resources

static id<MTLComputePipelineState> session_pso(NSString *lib, NSString *fn) {
  NSString *key = [NSString stringWithFormat:@"%@|%@", lib, fn];
  id<MTLComputePipelineState> pso = S.psos[key];
  if (!pso) S.psos[key] = pso = load_pso(S.dev, lib, fn);
  return pso;
}

static void session_frame_buffers(uint32_t w, uint32_t h) {
  if (S.w == w && S.h == h) return;
  size_t npix = (size_t)w * h, rgb = npix * 3 * sizeof(float);
  S.acc = [S.dev newBufferWithLength:rgb options:MTLResourceStorageModePrivate];
  S.gbuf = [S.dev newBufferWithLength:npix * 16 * sizeof(float) options:MTLResourceStorageModePrivate];
  S.col = [S.dev newBufferWithLength:rgb options:MTLResourceStorageModeShared];
  S.alb = [S.dev newBufferWithLength:rgb options:MTLResourceStorageModeShared];
  S.nrm = [S.dev newBufferWithLength:rgb options:MTLResourceStorageModeShared];
  S.den = [S.dev newBufferWithLength:rgb options:MTLResourceStorageModeShared];
  if (!S.acc || !S.gbuf || !S.col || !S.alb || !S.nrm || !S.den) die("could not allocate session frame buffers");
  S.bgra = make_tex(S.dev, MTLPixelFormatBGRA8Unorm, w, h,
                    MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                    MTLStorageModeShared);
  overlay_release(&S.overlay); // its layer is sized to the frame
  S.hybrid = hybrid_make(S.dev, w, h, 2);
  S.w = w;
  S.h = h;
  S.fw = 0; // the OIDN filter images point at the old buffers
  S.haveFrame = NO;
  S.accKey = nil;
}

static void session_oidn(uint32_t w, uint32_t h, int q) {
  if (!S.oidnDev) {
    oidn_load();
    const void *qPtr = (__bridge const void *)S.queue;
    S.oidnDev = pOidnNewMetalDevice(&qPtr, 1);
    oidn_check(S.oidnDev);
    pOidnCommitDevice(S.oidnDev);
    oidn_check(S.oidnDev);
  }
  if (S.fw != w || S.fh != h) {
    for (int k = 0; k < 3; k++) {
      if (S.filters[k]) pOidnReleaseFilter(S.filters[k]);
      S.filters[k] = NULL;
    }
    S.fw = w;
    S.fh = h;
  }
  S.fq = q;
  if ((S.filter = S.filters[q - 4])) return;
  OIDNH bCol = pOidnNewSharedBufferFromMetal(S.oidnDev, (__bridge void *)S.col);
  OIDNH bAlb = pOidnNewSharedBufferFromMetal(S.oidnDev, (__bridge void *)S.alb);
  OIDNH bNrm = pOidnNewSharedBufferFromMetal(S.oidnDev, (__bridge void *)S.nrm);
  OIDNH bOut = pOidnNewSharedBufferFromMetal(S.oidnDev, (__bridge void *)S.den);
  oidn_check(S.oidnDev);
  S.filter = pOidnNewFilter(S.oidnDev, "RT");
  pOidnSetFilterImage(S.filter, "color", bCol, 3, w, h, 0, 0, 0);
  pOidnSetFilterImage(S.filter, "albedo", bAlb, 3, w, h, 0, 0, 0);
  pOidnSetFilterImage(S.filter, "normal", bNrm, 3, w, h, 0, 0, 0);
  pOidnSetFilterImage(S.filter, "output", bOut, 3, w, h, 0, 0, 0);
  pOidnSetFilterBool(S.filter, "hdr", 1);
  pOidnSetFilterBool(S.filter, "cleanAux", 1);
  pOidnSetFilterInt(S.filter, "quality", q);
  pOidnCommitFilter(S.filter);
  oidn_check(S.oidnDev);
  pOidnReleaseBuffer(bCol);
  pOidnReleaseBuffer(bAlb);
  pOidnReleaseBuffer(bNrm);
  pOidnReleaseBuffer(bOut);
  S.filters[q - 4] = S.filter;
}

// ------------------------------------------------------------------ acceleration cache

static NSString *fkey(float x) { return [NSString stringWithFormat:@"%.6g", fabsf(x) < 1e-12f ? 0.0f : x]; }

static NSString *mesh_file_key(NSString *path) {
  // A `file.glb#part` selector (see mesh_path) names a file plus a material filter: stat the file,
  // keep the fragment in the key so each part caches its own BLAS.
  NSRange hash = [path rangeOfString:@"#" options:NSBackwardsSearch];
  NSString *file = hash.location == NSNotFound ? path : [path substringToIndex:hash.location];
  NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:file error:NULL];
  if (!attrs) mesh_error(path, @"mesh file is missing");
  return [NSString stringWithFormat:@"%@|%@|%.6f", path, attrs[NSFileSize],
          [attrs[NSFileModificationDate] timeIntervalSince1970]];
}

// The primitive's shape relative to its pivot: equal keys mean an identical pivot-relative BLAS.
static NSString *shape_key(const uint32_t *sc, uint32_t pi, NSArray<NSArray<NSString *> *> *assets) {
  uint32_t pb = 64u + pi * PEN_PRIM_WORDS, p = pb + 4u, ty = sc[pb];
  if (ty == HWRT_MESH_TYPE) {
    uint32_t asset = (uint32_t)bits_f32(sc[p + 9u]);
    if (asset >= assets.count) die("missing mesh asset in scene export");
    return [@"mesh|" stringByAppendingString:mesh_file_key(assets[asset][0])];
  }
  simd_float3 a = sc_v3(sc, p), o = primitive_origin(sc, p, ty);
  NSMutableString *key = [NSMutableString stringWithFormat:@"%u", ty];
  float local[9] = {0};
  int n = 0;
  if (ty == 0u) { local[0] = bits_f32(sc[p + 3u]); n = 1; }
  else if (ty == 1u || ty == 3u) {
    simd_float3 b = sc_v3(sc, p + 3u);
    simd_float3 la = a - o, lb = b - o;
    local[0] = la.x; local[1] = la.y; local[2] = la.z; local[3] = lb.x; local[4] = lb.y; local[5] = lb.z;
    local[6] = ty == 3u ? bits_f32(sc[p + 6u]) : 0.0f;
    n = 7;
  } else if (ty == 2u) {
    for (int k = 0; k < 4; k++) local[k] = bits_f32(sc[p + 3u + k]);
    n = 4;
  } else if (ty == 4u) {
    local[0] = (float)sc[p + 3u]; local[1] = bits_f32(sc[p + 4u]); local[2] = bits_f32(sc[p + 5u]);
    n = 3;
  } else if (ty == 5u) {
    local[0] = a.x; local[1] = a.y; local[2] = a.z; local[3] = bits_f32(sc[p + 3u]);
    n = 4;
  } else if (ty == 6u) {
    for (int k = 0; k < 6; k++) local[k] = bits_f32(sc[p + 3u + k]);
    n = 6;
  }
  for (int k = 0; k < n; k++) [key appendFormat:@"|%@", fkey(local[k])];
  return key;
}

static uint32_t session_blas(const uint32_t *sc, uint32_t pi, NSArray<NSArray<NSString *> *> *assets,
                             NSString *key, MeshInfo *info, id<MTLCommandBuffer> cb, id<MTLBuffer> __strong *scratch) {
  NSNumber *hit = S.blasByKey[key];
  uint32_t pb = 64u + pi * PEN_PRIM_WORDS, p = pb + 4u, ty = sc[pb];
  if (ty == HWRT_MESH_TYPE) {
    // Per-instance mesh info: geometry offsets are cached with the BLAS, textures by path.
    NSArray<NSString *> *paths = assets[(uint32_t)bits_f32(sc[p + 9u])];
    if (hit) {
      memcpy(info, S.meshByKey[key].bytes, sizeof(*info));
    }
    MTLAccelerationStructureTriangleGeometryDescriptor *geo = nil;
    if (!hit) geo = mesh_geometry(&S.upload, paths[0], info, NULL);
    info->albedoTex = mesh_texture(&S.upload, paths[1], nil, nil, nil, YES, paths[1].length != 0);
    info->normalTex = mesh_texture(&S.upload, paths[2], nil, nil, nil, NO, paths[2].length != 0);
    info->roughTex = mesh_texture(&S.upload, paths[3], nil, nil, nil, NO, paths[3].length != 0);
    info->flags = MESH_INSTANCE | (bits_f32(sc[p + 10u]) != 0 ? MESH_SMOOTH : 0) |
                  (info->roughTex >= 0 ? MESH_ROUGH_RED : 0);
    mesh_apply_material_maps(&S.upload, info, sc, pi, NO);
    if (hit) { S.blasReused++; return hit.unsignedIntValue; }
    info->triangleCount = (uint32_t)geo.triangleCount;
    S.uploadDirty = YES;
    S.meshByKey[key] = [NSData dataWithBytes:info length:sizeof(*info)];
    S.hw.uniqueMeshTris += geo.triangleCount;
    MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    desc.geometryDescriptors = @[geo];
    desc.usage = MTLAccelerationStructureUsagePreferFastIntersection;
    MTLAccelerationStructureSizes size = [S.dev accelerationStructureSizesWithDescriptor:desc];
    id<MTLAccelerationStructure> blas = [S.dev newAccelerationStructureWithSize:size.accelerationStructureSize];
    if (*scratch == nil || (*scratch).length < size.buildScratchBufferSize)
      *scratch = [S.dev newBufferWithLength:MAX(size.buildScratchBufferSize, 256u) options:MTLResourceStorageModePrivate];
    if (!blas || !*scratch) die("could not allocate mesh BLAS");
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:blas descriptor:desc scratchBuffer:*scratch scratchBufferOffset:0];
    [enc endEncoding];
    [S.blases addObject:blas];
    S.blasBuilt++;
    return (uint32_t)(S.blasByKey[key] = @(S.blases.count - 1)).unsignedIntValue;
  }
  memset(info, 0, sizeof(*info));
  if (hit) { S.blasReused++; return hit.unsignedIntValue; }
  TriBucket tri = {0};
  simd_float3 a = sc_v3(sc, p);
  if (ty == 0u)      tess_sphere(&tri, a, bits_f32(sc[p + 3u]));
  else if (ty == 1u) tess_box(&tri, a, sc_v3(sc, p + 3u));
  else if (ty == 2u) tess_rbox(&tri, a, sc_v3(sc, p + 3u), bits_f32(sc[p + 6u]));
  else if (ty == 3u) tess_cyl(&tri, a, sc_v3(sc, p + 3u), bits_f32(sc[p + 6u]));
  else if (ty == 4u) tess_torus(&tri, a, sc[p + 3u], bits_f32(sc[p + 4u]), bits_f32(sc[p + 5u]));
  else if (ty == 5u) tess_plane(&tri, a, bits_f32(sc[p + 3u]));
  else if (ty == 6u) tess_rect(&tri, a, sc_v3(sc, p + 3u), sc_v3(sc, p + 6u));
  simd_float3 origin = primitive_origin(sc, p, ty);
  MTLAccelerationStructureTriangleGeometryDescriptor *geo = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
  if (tri.triCount) {
    for (size_t i = 0; i < 9u * (size_t)tri.triCount; i += 3u) {
      tri.verts[i] -= origin.x;
      tri.verts[i + 1u] -= origin.y;
      tri.verts[i + 2u] -= origin.z;
    }
    geo.vertexBuffer = [S.dev newBufferWithBytes:tri.verts length:tri.triCount * 9u * sizeof(float)
                                         options:MTLResourceStorageModeShared];
    geo.triangleCount = tri.triCount;
  } else {
    float dummy[9] = {0};
    geo.vertexBuffer = [S.dev newBufferWithBytes:dummy length:sizeof(dummy) options:MTLResourceStorageModeShared];
    geo.triangleCount = 1;
  }
  free(tri.verts);
  geo.vertexStride = 3 * sizeof(float);
  geo.opaque = YES;
  MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
  desc.geometryDescriptors = @[geo];
  desc.usage = MTLAccelerationStructureUsagePreferFastIntersection;
  MTLAccelerationStructureSizes size = [S.dev accelerationStructureSizesWithDescriptor:desc];
  id<MTLAccelerationStructure> blas = [S.dev newAccelerationStructureWithSize:size.accelerationStructureSize];
  if (*scratch == nil || (*scratch).length < size.buildScratchBufferSize)
    *scratch = [S.dev newBufferWithLength:MAX(size.buildScratchBufferSize, 256u) options:MTLResourceStorageModePrivate];
  if (!blas || !*scratch) die("could not allocate BLAS");
  id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
  [enc buildAccelerationStructure:blas descriptor:desc scratchBuffer:*scratch scratchBufferOffset:0];
  [enc endEncoding];
  [S.blases addObject:blas];
  S.blasBuilt++;
  return (uint32_t)(S.blasByKey[key] = @(S.blases.count - 1)).unsignedIntValue;
}

// Rebuild the instance list over cached BLASes; returns BLAS builds and whether the TLAS changed.
static void session_accel(const uint32_t *sc, NSArray<NSArray<NSString *> *> *assets,
                          uint32_t *built, BOOL *tlasChanged, double *tlasMs) {
  uint32_t n = MAX(sc[0], 1u);
  uint64_t before = S.blasBuilt;
  id<MTLCommandBuffer> cb = [S.queue commandBuffer];
  id<MTLBuffer> scratch = nil;
  NSMutableData *infos = [NSMutableData dataWithLength:n * sizeof(MeshInfo)];
  // UserID descriptors: shading reads user_instance_id (the primitive), as in the film renderer.
  NSMutableData *inst = [NSMutableData dataWithLength:n * sizeof(MTLAccelerationStructureUserIDInstanceDescriptor)];
  NSMutableData *shader = [NSMutableData dataWithLength:n * sizeof(HwRtInstance)];
  uint32_t *blasIdx = calloc(n, sizeof(uint32_t));
  S.hw.totalTris = 0;
  S.hw.meshInstances = 0;
  for (uint32_t pi = 0; pi < sc[0]; pi++) {
    NSString *key = shape_key(sc, pi, assets);
    blasIdx[pi] = session_blas(sc, pi, assets, key, (MeshInfo *)infos.mutableBytes + pi, cb, &scratch);
    if (sc[64u + pi * PEN_PRIM_WORDS] == HWRT_MESH_TYPE) S.hw.meshInstances++;
  }
  if (!sc[0]) {
    // An empty scene still needs one (empty) instance to bind.
    float dummy[9] = {0};
    NSString *key = @"empty";
    if (!S.blasByKey[key]) {
      MTLAccelerationStructureTriangleGeometryDescriptor *geo = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
      geo.vertexBuffer = [S.dev newBufferWithBytes:dummy length:sizeof(dummy) options:MTLResourceStorageModeShared];
      geo.vertexStride = 12;
      geo.triangleCount = 1;
      MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
      desc.geometryDescriptors = @[geo];
      MTLAccelerationStructureSizes size = [S.dev accelerationStructureSizesWithDescriptor:desc];
      id<MTLAccelerationStructure> blas = [S.dev newAccelerationStructureWithSize:size.accelerationStructureSize];
      scratch = [S.dev newBufferWithLength:MAX(size.buildScratchBufferSize, 256u) options:MTLResourceStorageModePrivate];
      id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
      [enc buildAccelerationStructure:blas descriptor:desc scratchBuffer:scratch scratchBufferOffset:0];
      [enc endEncoding];
      [S.blases addObject:blas];
      S.blasByKey[key] = @(S.blases.count - 1);
    }
    blasIdx[0] = S.blasByKey[key].unsignedIntValue;
  }
  *built = (uint32_t)(S.blasBuilt - before);

  // Instance descriptors, written through hwrt_set_instance into fresh buffers.
  MTLInstanceAccelerationStructureDescriptor *desc = [MTLInstanceAccelerationStructureDescriptor descriptor];
  desc.instancedAccelerationStructures = [S.blases copy];
  desc.instanceCount = n;
  desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
  desc.instanceDescriptorBuffer = [S.dev newBufferWithLength:inst.length options:MTLResourceStorageModeShared];
  desc.usage = MTLAccelerationStructureUsagePreferFastBuild;
  id<MTLBuffer> xform = [S.dev newBufferWithLength:shader.length options:MTLResourceStorageModeShared];
  if (!desc.instanceDescriptorBuffer || !xform) die("could not allocate TLAS instance buffers");
  HwRtAccel tmp = S.hw;
  tmp.hidden = NULL; // sessions do not play .cfxtake bodies: every primitive is its own instance
  tmp.desc[0] = desc;
  tmp.bufInstInvXform[0] = xform;
  MTLAccelerationStructureUserIDInstanceDescriptor *d = desc.instanceDescriptorBuffer.contents;
  for (uint32_t pi = 0; pi < n; pi++) {
    uint32_t pb = 64u + pi * PEN_PRIM_WORDS;
    BOOL real = pi < sc[0];
    simd_float3 origin = real ? primitive_origin(sc, pb + 4u, sc[pb]) : (simd_float3){0};
    HwRtPose pose = real ? primitive_pose(sc, pb) : hwrt_base_pose;
    simd_float4x3 world = pose_matrix(origin, pose, pose_rotation(pose));
    d[pi].accelerationStructureIndex = blasIdx[pi];
    hwrt_set_instance(&tmp, 0, pi, origin, real ? primitive_mask(sc, pb) : 0u, pose, world);
  }
  free(blasIdx);
  NSData *now = [NSData dataWithBytes:d length:inst.length];
  BOOL infosChanged = !S.hw.mesh.instances || S.hw.mesh.instances.length != infos.length ||
                      memcmp(S.hw.mesh.instances.contents, infos.bytes, infos.length);
  *tlasChanged = !S.hw.tlas || *built || ![now isEqualToData:S.lastInstances] ||
                 S.hw.desc[0].instancedAccelerationStructures.count != S.blases.count;
  if (S.hasMeshes && (S.uploadDirty || infosChanged || !S.hw.mesh.arguments)) {
    id<MTLBuffer> instances = mesh_buffer(S.dev, infos);
    if (S.uploadDirty || !S.hw.mesh.arguments) S.hw.mesh = mesh_upload(&S.upload, instances);
    else S.hw.mesh.instances = instances;
    S.uploadDirty = NO;
  }
  S.hw.primInstances = n;
  if (*tlasChanged) {
    S.hw.desc[0] = desc;
    S.hw.bufInstInvXform[0] = xform;
    MTLAccelerationStructureSizes size = [S.dev accelerationStructureSizesWithDescriptor:desc];
    if (!S.hw.tlas || S.hw.tlas.size < size.accelerationStructureSize)
      S.hw.tlas = [S.dev newAccelerationStructureWithSize:size.accelerationStructureSize * 2];
    if (!S.hw.scratch || S.hw.scratch.length < size.buildScratchBufferSize)
      S.hw.scratch = [S.dev newBufferWithLength:MAX(size.buildScratchBufferSize * 2, 256u) options:MTLResourceStorageModePrivate];
    if (!S.hw.tlas || !S.hw.scratch) die("could not allocate TLAS");
    hwrt_encode_tlas(&S.hw, 0, cb, NO);
    S.lastInstances = now;
    S.tlasBuilds++;
  } else {
    // Same instances: keep the live TLAS; refresh the shader-side transforms anyway (identical).
    S.hw.bufInstInvXform[0] = xform;
  }
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) die(cb.error.localizedDescription.UTF8String ?: "BLAS/TLAS build failed");
  *tlasMs = *tlasChanged ? (cb.GPUEndTime - cb.GPUStartTime) * 1000.0 : 0.0;
}

// ------------------------------------------------------------------ scene load + tier

static const char *TIERS[] = { "reused", "updated", "rebuilt_tlas", "reloaded" };

static int session_load(NSString *scene, NSString *assetDir, NSMutableDictionary *tele) {
  double t0 = now_s();
  NSError *error = nil;
  NSString *ir = [NSString stringWithContentsOfFile:scene encoding:NSUTF8StringEncoding error:&error];
  if (!ir) @throw [NSException exceptionWithName:@"cfx" reason:[@"cannot read scene: " stringByAppendingString:scene] userInfo:nil];
  if (![assetDir isKindOfClass:NSString.class] || !assetDir.length)
    assetDir = [scene isEqualToString:S.scenePath] ? S.assetDir : scene.stringByDeletingLastPathComponent;
  if (S.words && [ir isEqualToString:S.irText] && [scene isEqualToString:S.scenePath] &&
      [assetDir isEqualToString:S.assetDir]) {
    tele[@"scene_ms"] = @(round((now_s() - t0) * 1e4) / 10);
    return 0;
  }
  NSData *exported = export_scene(scene.fileSystemRepresentation, 1920, 1080, 4, NO);
  size_t camBytes = 2 * sizeof(PenCam), sceneBytes = PEN_SCENE_WORDS * sizeof(uint32_t);
  if (exported.length < sceneBytes + camBytes)
    @throw [NSException exceptionWithName:@"cfx" reason:@"scene export failed (check the IR with ./cleverfx inspect)" userInfo:nil];
  double tExport = now_s();
  uint32_t *words = malloc(sceneBytes);
  memcpy(words, exported.bytes, sceneBytes);
  PenCam cam0;
  memcpy(&cam0, (const char *)exported.bytes + sceneBytes, sizeof(cam0));
  BOOL hasMeshes = exported.length > sceneBytes + camBytes;
  const char *sbEnv = getenv("CFX_SANDBOX");
  if (sbEnv && strcmp(sbEnv, "0") != 0) {
    cfx_sandbox_configure(YES, assetDir, scene.stringByDeletingLastPathComponent);
  }
  NSArray *assets = hasMeshes ? mesh_paths(exported, sceneBytes + camBytes, assetDir) : @[];
  material_maps_parse(scene.fileSystemRepresentation, assetDir);
  // Take playback (.cfxtake bodies) is a film-renderer feature; a session would trace the template only.
  NSError *takeErr = nil;
  NSRegularExpression *takeLine = [NSRegularExpression regularExpressionWithPattern:@"^\\s*take\\s" options:NSRegularExpressionAnchorsMatchLines error:&takeErr];
  if ([takeLine firstMatchInString:ir options:0 range:NSMakeRange(0, ir.length)])
    @throw [NSException exceptionWithName:@"cfx" reason:@"scenes with take(...) render with ./cleverfx render, not the session daemon" userInfo:nil];
  // Characters (character(...): a `.glb?rig=1...` mesh path) are skinned per film frame; a session
  // never runs skin_deform, so it would trace the bind pose.
  if ([ir rangeOfString:@"?rig=1"].location != NSNotFound)
    @throw [NSException exceptionWithName:@"cfx" reason:@"scenes with character(...) render with ./cleverfx render, not the session daemon" userInfo:nil];
  // Optics first: dispersive glass sets PEN_DISPERSIVE, which the instance masks below read.
  Optics optics = parse_optics(scene.fileSystemRepresentation, assetDir.fileSystemRepresentation, words, S.dev, NO);
  if (optics.defaults.flags & OPT_GLASSFX) {
    const OpticsSurface *table = optics.surface.contents;
    for (uint32_t pi = 0; pi < words[0]; pi++)
      if (table[pi].abbe > 0.0f) words[64u + pi * PEN_PRIM_WORDS + 2u] |= PEN_DISPERSIVE;
  }

  int tier = 0;
  // Header words 8..23 and 36..59 are per-frame camera state; anything else changing is an update.
  if (S.words) {
    for (uint32_t i = 0; i < PEN_SCENE_WORDS && !tier; i++) {
      if ((i >= 8 && i <= 23) || (i >= 36 && i <= 59) || (i >= 61 && i <= 63)) continue;
      if (words[i] != S.words[i]) tier = 1;
    }
  } else {
    tier = 3;
  }
  if (S.hasMeshes != hasMeshes && S.words) S.hw.mesh = (MeshGpu){0};
  S.hasMeshes = hasMeshes;
  S.plainGlass = !hasMeshes && !scene_has_water_waves(words);
  uint32_t built = 0;
  BOOL tlasChanged = NO;
  double tlasMs = 0.0;
  if (tier || !S.hw.tlas) {
    session_accel(words, assets, &built, &tlasChanged, &tlasMs);
    if (built) tier = 3;
    else if (tlasChanged) tier = MAX(tier, 2);
  }
  double tAccel = now_s();
  free(S.words);
  S.words = words;
  S.irText = ir;
  S.scenePath = scene;
  S.assetDir = assetDir;
  S.baseCam = (PenStreamCam){.base = cam0, .shift = {bits_f32(words[57]), bits_f32(words[58])},
                             .bokeh = bits_f32(words[59]), .roll = bits_f32(words[62])};
  S.optics = optics;
  overlay_release(&S.overlay); // re-read from the new IR on the next render
  S.order = nil;
  S.sceneVersion++;
  S.accKey = nil;
  if (!S.sceneBuf) S.sceneBuf = [S.dev newBufferWithLength:sceneBytes options:MTLResourceStorageModeShared];
  tele[@"scene_ms"] = @(round((now_s() - t0) * 1e4) / 10);
  tele[@"export_ms"] = @(round((tExport - t0) * 1e4) / 10);
  tele[@"accel_ms"] = @(round((tAccel - tExport) * 1e4) / 10);
  tele[@"blas_built"] = @(built);
  tele[@"tlas_rebuilt"] = @(tlasChanged);
  if (tlasChanged) tele[@"tlas_gpu_ms"] = @(round(tlasMs * 1000) / 1000);
  return tier;
}

// ------------------------------------------------------------------ render

static float jnum(NSDictionary *d, NSString *k, float fallback) {
  id v = d[k];
  return [v isKindOfClass:NSNumber.class] ? [v floatValue] : fallback;
}

static BOOL jvec(NSDictionary *d, NSString *k, float *out, int n) {
  NSArray *a = d[k];
  if (![a isKindOfClass:NSArray.class]) return NO;
  if ((int)a.count != n) @throw [NSException exceptionWithName:@"cfx" reason:[k stringByAppendingString:@" has the wrong length"] userInfo:nil];
  for (int i = 0; i < n; i++) {
    if (![a[i] isKindOfClass:NSNumber.class]) @throw [NSException exceptionWithName:@"cfx" reason:[k stringByAppendingString:@" must hold numbers"] userInfo:nil];
    out[i] = [a[i] floatValue];
  }
  return YES;
}

static PenStreamCam session_camera(NSDictionary *view) {
  PenStreamCam c = S.baseCam;
  if (![view isKindOfClass:NSDictionary.class]) return c;
  float v[3];
  BOOL movedTarget = NO;
  if (jvec(view, @"pos", v, 3)) { c.base.px = v[0]; c.base.py = v[1]; c.base.pz = v[2]; }
  if (jvec(view, @"target", v, 3)) { c.base.tx = v[0]; c.base.ty = v[1]; c.base.tz = v[2]; movedTarget = YES; }
  if (jvec(view, @"focus", v, 3)) { c.base.fx = v[0]; c.base.fy = v[1]; c.base.fz = v[2]; }
  else if (movedTarget) { c.base.fx = c.base.tx; c.base.fy = c.base.ty; c.base.fz = c.base.tz; }
  c.base.lensMm = jnum(view, @"lens", c.base.lensMm);
  c.base.fstop = jnum(view, @"fstop", c.base.fstop);
  c.roll = jnum(view, @"roll", c.roll);
  c.bokeh = jnum(view, @"bokeh", c.bokeh);
  jvec(view, @"shift", c.shift, 2);
  if (!(c.base.lensMm > 0)) @throw [NSException exceptionWithName:@"cfx" reason:@"view.lens must be positive" userInfo:nil];
  return c;
}

static void session_write_image(NSString *path, uint32_t w, uint32_t h) {
  size_t bpr = (size_t)w * 4;
  NSMutableData *pixels = [NSMutableData dataWithLength:bpr * h];
  [S.bgra getBytes:pixels.mutableBytes bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  NSString *ext = path.pathExtension.lowercaseString;
  if ([ext isEqualToString:@"ppm"]) {
    NSMutableData *out = [NSMutableData dataWithData:[[NSString stringWithFormat:@"P6\n%u %u\n255\n", w, h]
                                                       dataUsingEncoding:NSASCIIStringEncoding]];
    NSMutableData *rgb = [NSMutableData dataWithLength:(size_t)w * h * 3];
    const uint8_t *s = pixels.bytes;
    uint8_t *d = rgb.mutableBytes;
    for (size_t i = 0; i < (size_t)w * h; i++) { d[i * 3] = s[i * 4 + 2]; d[i * 3 + 1] = s[i * 4 + 1]; d[i * 3 + 2] = s[i * 4]; }
    [out appendData:rgb];
    if (![out writeToFile:path atomically:YES]) @throw [NSException exceptionWithName:@"cfx" reason:@"could not write PPM" userInfo:nil];
    return;
  }
  if ([ext isEqualToString:@"png"]) {
    NSData *png = png_encode_bgra(pixels.bytes, w, h, bpr);
    if (!png || ![png writeToFile:path atomically:NO])
      @throw [NSException exceptionWithName:@"cfx" reason:[@"could not write PNG " stringByAppendingString:path] userInfo:nil];
    return;
  }
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
  CGImageRef image = CGImageCreate(w, h, 8, 32, bpr, cs, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
                                   provider, NULL, false, kCGRenderingIntentDefault);
  CFStringRef type = [ext isEqualToString:@"jpg"] || [ext isEqualToString:@"jpeg"] ? CFSTR("public.jpeg") : CFSTR("public.png");
  CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], type, 1, NULL);
  BOOL ok = dest != NULL;
  if (dest) {
    NSDictionary *props = @{(__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @0.92};
    CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)props);
    ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
  }
  CGImageRelease(image);
  CGDataProviderRelease(provider);
  CGColorSpaceRelease(cs);
  if (!ok) @throw [NSException exceptionWithName:@"cfx" reason:[@"could not write image " stringByAppendingString:path] userInfo:nil];
}

static NSDictionary *session_render(NSDictionary *r) {
  double t0 = now_s();
  long long rid = [r[@"id"] isKindOfClass:NSNumber.class] ? [r[@"id"] longLongValue] : -1;
  NSMutableDictionary *tele = [NSMutableDictionary dictionary];
  NSString *scene = r[@"scene"];
  if (![scene isKindOfClass:NSString.class] && !S.words)
    @throw [NSException exceptionWithName:@"cfx" reason:@"render needs a scene path" userInfo:nil];
  int tier = [scene isKindOfClass:NSString.class] ? session_load(scene, r[@"asset_dir"], tele) : 0;

  uint32_t w = (uint32_t)jnum(r, @"w", 1920), h = (uint32_t)jnum(r, @"h", 1080);
  if (w < 8 || h < 8 || w > 8192 || h > 8192) @throw [NSException exceptionWithName:@"cfx" reason:@"w and h must be 8..8192" userInfo:nil];
  NSString *profileName = r[@"profile"] ?: @"final";
  if (![@[@"fast", @"final", @"path"] containsObject:profileName])
    @throw [NSException exceptionWithName:@"cfx" reason:@"profile must be fast, final or path" userInfo:nil];
  RenderProfile profile = profile_parse(profileName.UTF8String);
  uint32_t spp = (uint32_t)jnum(r, @"spp", profile == PROFILE_FAST ? 1 : profile == PROFILE_FINAL ? 4 : 32);
  BounceCap cap = profile_default_cap(profile);
  NSArray *capReq = r[@"bounce_cap"];
  if ([capReq isKindOfClass:NSArray.class]) {
    if (capReq.count != 2 && capReq.count != 4)
      @throw [NSException exceptionWithName:@"cfx" reason:@"bounce_cap needs [D, G] or [D, G, T, TOTAL]" userInfo:nil];
    uint32_t *dst[4] = { &cap.diffuse, &cap.glossy, &cap.transmission, &cap.total };
    cap = BOUNCE_KEEP;
    for (NSUInteger i = 0; i < capReq.count; i++) *dst[i] = [capReq[i] unsignedIntValue];
  }
  if (spp < 1 || spp > 4096) @throw [NSException exceptionWithName:@"cfx" reason:@"spp must be 1..4096" userInfo:nil];
  NSString *q = r[@"oidn_q"] ?: (profile == PROFILE_FAST ? @"fast" : @"high");
  int oidnQ = [q isEqualToString:@"fast"] ? 4 : [q isEqualToString:@"balanced"] ? 5 : 6;
  BOOL denoise = ![r[@"denoiser"] isEqual:@"none"];
  float exposure = jnum(r, @"exposure", 1.0f);
  uint32_t levels = (uint32_t)jnum(r, @"atrous", 0);
  NSString *space = r[@"oidn_space"] ?: @"auto";
  if (![@[@"auto", @"rgb", @"xyz"] containsObject:space])
    @throw [NSException exceptionWithName:@"cfx" reason:@"oidn_space must be auto, rgb or xyz" userInfo:nil];
  BOOL oidnXyz = denoise && ([space isEqualToString:@"xyz"] || ([space isEqualToString:@"auto"] && S.optics.spectral));
  BOOL wantOverlay = ![r[@"overlay"] isEqual:@NO];
  double overlayT = jnum(r, @"t", 0.0f);
  NSString *out = r[@"out"];
  if (![out isKindOfClass:NSString.class]) @throw [NSException exceptionWithName:@"cfx" reason:@"render needs an out path" userInfo:nil];

  session_frame_buffers(w, h);
  if (denoise) session_oidn(w, h, oidnQ);
  S.hybrid.levels = levels;

  PenStreamCam cam = session_camera(r[@"view"]);
  uint32_t *sc = S.sceneBuf.contents;
  memcpy(sc, S.words, PEN_SCENE_WORDS * sizeof(uint32_t));
  profile_cap_bounces(sc, cap);
  sc[61] = 0;
  simd_float4x4 w2v, v2c;
  write_cam_to_scene(sc, cam, cam, w, h, 0.0f, 0.0f, 0, 0.05f, &w2v, &v2c);

  // Progressive accumulation key: everything that changes the per-sample estimate.
  NSString *accKey = [NSString stringWithFormat:@"%llu|%u|%u|%@|%u.%u.%u.%u|%@", S.sceneVersion, w, h, profileName,
                      sc[30], sc[31], sc[32], sc[33],
                      [[NSJSONSerialization dataWithJSONObject:([r[@"view"] isKindOfClass:NSDictionary.class] ? r[@"view"] : @{})
                                                       options:NSJSONWritingSortedKeys error:NULL]
                        base64EncodedStringWithOptions:0]];
  id cont = r[@"continue_from"];
  uint32_t first = 0;
  if ([cont isKindOfClass:NSNumber.class]) {
    if ([cont longLongValue] != S.lastRenderId || ![accKey isEqualToString:S.accKey])
      @throw [NSException exceptionWithName:@"cfx" reason:@"continue_from must name the previous render with the same scene, view, size and profile" userInfo:nil];
    first = S.accSpp;
  }

  BOOL optics = S.optics.defaults.flags != 0;
  id<MTLComputePipelineState> pso = optics ? session_pso(wavefront_library(S.hasMeshes, YES), @"cfx_optics_trace")
    : session_pso(S.hasMeshes ? @"out/build/cleverfx_rt_mesh.metallib" :
                  S.plainGlass ? @"out/build/cleverfx_rt_plain.metallib" : @"out/build/cleverfx_rt_hwrt.metallib",
                  @"clever_metal_cleverfx_rt___rt__renderPass_k0");
  id<MTLComputePipelineState> gbufPso = session_pso(
      S.hasMeshes ? @"out/build/cleverfx_gbuf_mesh.metallib" :
      S.plainGlass ? @"out/build/cleverfx_gbuf_plain.metallib" : @"out/build/cleverfx_gbuf_hwrt.metallib",
      @"clever_metal_cleverfx_rt___rt__renderPrimaryGbuf_k2");
  OpticsFrame frameOptics = optics_frame(&S.optics, cam, 0.0f, w, h, nil);
  frameOptics.tree = &S.emptyTree;
  frameOptics.restirFinal = S.emptyReservoir;
  NSUInteger tg = MIN((NSUInteger)64, pso.maxTotalThreadsPerThreadgroup);

  double tTrace0 = now_s();
  uint32_t done = 0, chunk = profile == PROFILE_PATH ? 16u : spp;
  atomic_store(&g_inflight, rid);
  while (done < spp) {
    if (rid >= 0 && (atomic_load(&g_cancel) == rid || cancel_marked(rid))) {
      atomic_store(&g_inflight, -1);
      S.accKey = nil;
      return @{@"id": r[@"id"], @"ok": @NO, @"cancelled": @YES, @"spp_done": @(done)};
    }
    uint32_t m = MIN(chunk, spp - done);
    id<MTLCommandBuffer> cb = [S.queue commandBuffer];
    for (uint32_t k = 0; k < m;) {
      uint32_t n = MIN(8u, m - k);
      encode_trace_pass(cb, pso, NULL, &S.hw, optics ? &frameOptics : NULL, 0, S.sceneBuf, S.acc, S.trap,
                        S.tiles, S.indirect, NO, w, h, first + done + k, n, 1u, tg);
      k += n;
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) die(cb.error.localizedDescription.UTF8String ?: "GPU trace failed");
    done += m;
  }
  atomic_store(&g_inflight, -1);
  double tTrace = now_s();

  id<MTLCommandBuffer> cb = [S.queue commandBuffer];
  {
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:gbufPso];
    [enc setBuffer:S.gbuf offset:0 atIndex:0];
    [enc setBuffer:S.sceneBuf offset:0 atIndex:1];
    uint64_t caps[3] = { 0ull, w, h };
    [enc setBytes:caps length:sizeof(caps) atIndex:2];
    [enc setBuffer:S.trap offset:0 atIndex:3];
    bind_hwrt(enc, &S.hw, 0);
    [enc dispatchThreads:MTLSizeMake((NSUInteger)w * h, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
  }
  {
    PackParams pp = { w, h, 1.0f / (float)(first + spp), 0.05f, exposure };
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:session_pso(@"out/build/cleverfx_fx_bridge.metallib",
                                             oidnXyz ? @"cleverfx_unpack_oidn_xyz" : @"cleverfx_unpack_oidn")];
    [enc setBuffer:S.acc offset:0 atIndex:0];
    [enc setBuffer:S.gbuf offset:0 atIndex:1];
    [enc setBuffer:S.col offset:0 atIndex:2];
    [enc setBuffer:S.alb offset:0 atIndex:3];
    [enc setBuffer:S.nrm offset:0 atIndex:4];
    [enc setBytes:&pp length:sizeof(pp) atIndex:5];
    [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
  }
  hybrid_encode_pick(cb, &S.hybrid, S.hw.tlas, S.hw.desc[0].instancedAccelerationStructures, sc);
  BOOL atrous = profile == PROFILE_FINAL && levels > 0;
  BOOL audit = [r[@"energy_audit"] boolValue];
  if (atrous) {
    if (audit) hybrid_encode_sum(cb, &S.hybrid, S.col, 0);
    hybrid_encode_atrous(cb, &S.hybrid, S.col, S.gbuf, sc);
    if (audit) hybrid_encode_sum(cb, &S.hybrid, S.col, 1);
  }
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) die(cb.error.localizedDescription.UTF8String ?: "GPU guides failed");
  if (atrous && audit) {
    double before = hybrid_read_sum(&S.hybrid, 0), after = hybrid_read_sum(&S.hybrid, 1);
    tele[@"energy_before"] = @(before);
    tele[@"energy_after"] = @(after);
    tele[@"energy_rel_err"] = @(fabs(after - before) / fmax(fabs(before), 1e-30));
  }
  double tGuides = now_s();

  if (denoise) {
    pOidnExecuteFilterAsync(S.filter);
    pOidnSyncDevice(S.oidnDev);
    oidn_check(S.oidnDev);
  }
  double tDenoise = now_s();
  id<MTLCommandBuffer> cb2 = [S.queue commandBuffer];
  if (oidnXyz) { // OIDN ran in white-normalized XYZ: back to linear Rec.709 before the tonemap
    uint32_t size[2] = { w, h };
    id<MTLComputeCommandEncoder> enc = [cb2 computeCommandEncoder];
    [enc setComputePipelineState:session_pso(@"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_xyz_to_rec709")];
    [enc setBuffer:S.den offset:0 atIndex:0];
    [enc setBytes:size length:sizeof(size) atIndex:1];
    [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
  }
  {
    PackParams tp = { w, h, 1.0f, 0.05f, exposure };
    id<MTLComputeCommandEncoder> enc = [cb2 computeCommandEncoder];
    [enc setComputePipelineState:session_pso(@"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_tonemap_buf_bgra")];
    [enc setBuffer:denoise ? S.den : S.col offset:0 atIndex:0];
    [enc setTexture:S.bgra atIndex:0];
    [enc setBytes:&tp length:sizeof(tp) atIndex:1];
    [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
  }
  double tOverlay0 = now_s(), overlayMs = -1.0;
  if (wantOverlay) {
    if (S.overlayVersion != S.sceneVersion || S.overlay.width != w || S.overlay.height != h) {
      overlay_release(&S.overlay);
      S.overlay = overlay_create(S.dev, S.scenePath.fileSystemRepresentation, w, h, (float)jnum(r, @"duration", 0.0f));
      S.overlayVersion = S.sceneVersion;
    }
    S.overlay.duration = (float)jnum(r, @"duration", 0.0f);
    if (overlay_raster(&S.overlay, S.dev, 0, nil, overlayT)) overlay_encode(&S.overlay, cb2, S.bgra, 0);
    if (S.overlay.items.count) overlayMs = (now_s() - tOverlay0) * 1000.0;
  }
  [cb2 commit];
  [cb2 waitUntilCompleted];
  double tTone = now_s();
  session_write_image(out, w, h);
  double tEnd = now_s();

  S.lastRenderId = rid;
  S.accKey = accKey;
  S.accSpp = first + spp;
  S.haveFrame = YES;
  NSMutableDictionary *ms = [@{
    @"total": @(round((tEnd - t0) * 1e4) / 10), @"trace": @(round((tTrace - tTrace0) * 1e4) / 10),
    @"guides": @(round((tGuides - tTrace) * 1e4) / 10), @"denoise": @(round((tDenoise - tGuides) * 1e4) / 10),
    @"tonemap": @(round((tTone - tDenoise) * 1e4) / 10), @"encode": @(round((tEnd - tTone) * 1e4) / 10),
  } mutableCopy];
  if (overlayMs >= 0) ms[@"overlay_raster"] = @(round(overlayMs * 1e4) / 1e4);
  for (NSString *k in @[@"scene_ms", @"export_ms", @"accel_ms"]) if (tele[k]) ms[[k substringToIndex:k.length - 3]] = tele[k];
  NSMutableDictionary *reply = [@{
    @"id": r[@"id"] ?: [NSNull null], @"ok": @YES, @"tier": @(TIERS[tier]), @"out": out, @"w": @(w), @"h": @(h),
    @"profile": profileName, @"spp": @(spp), @"spp_total": @(first + spp), @"ms": ms,
    @"bounces": @[@(sc[30]), @(sc[31]), @(sc[32]), @(sc[33])],
    @"oidn_space": denoise ? (oidnXyz ? @"xyz" : @"rgb") : @"none",
  } mutableCopy];
  for (NSString *k in @[@"blas_built", @"tlas_rebuilt", @"tlas_gpu_ms", @"energy_before", @"energy_after", @"energy_rel_err"])
    if (tele[k]) reply[k] = tele[k];
  return reply;
}

// ------------------------------------------------------------------ pick

static NSDictionary *session_pick(NSDictionary *r) {
  if (!S.haveFrame) @throw [NSException exceptionWithName:@"cfx" reason:@"pick needs a rendered frame" userInfo:nil];
  int x = (int)jnum(r, @"x", -1), y = (int)jnum(r, @"y", -1);
  if (x < 0 || y < 0 || x >= (int)S.w || y >= (int)S.h)
    @throw [NSException exceptionWithName:@"cfx" reason:@"pick x, y must be inside the last frame" userInfo:nil];
  const uint16_t *ids = S.hybrid.ids.contents;
  uint16_t id = ids[(size_t)y * S.w + x];
  if (id == 0xFFFF) return @{@"id": r[@"id"] ?: [NSNull null], @"ok": @YES, @"hit": @NO, @"sky": @YES};
  if (!S.order) {
    S.order = S.hasMeshes ? stream_source_order(S.words[0])
                          : stream_primitive_order(S.scenePath.fileSystemRepresentation, S.words, 1920, 1080, 4);
  }
  const uint32_t *order = S.order.bytes;
  uint32_t source = UINT32_MAX;
  for (uint32_t i = 0; i < S.words[0]; i++) if (order[i] == id) { source = i; break; }
  // Pixel extent of the picked object in the pick buffer.
  uint32_t x0 = S.w, y0 = S.h, x1 = 0, y1 = 0, count = 0;
  for (uint32_t yy = 0; yy < S.h; yy++) {
    const uint16_t *row = ids + (size_t)yy * S.w;
    for (uint32_t xx = 0; xx < S.w; xx++) {
      if (row[xx] != id) continue;
      if (xx < x0) x0 = xx;
      if (xx > x1) x1 = xx;
      if (yy < y0) y0 = yy;
      if (yy > y1) y1 = yy;
      count++;
    }
  }
  return @{@"id": r[@"id"] ?: [NSNull null], @"ok": @YES, @"hit": @YES, @"object_index": @(source),
           @"gpu_index": @(id), @"bbox_px": @[@(x0), @(y0), @(x1 + 1), @(y1 + 1)],
           @"coverage_pct": @(100.0 * count / ((double)S.w * S.h))};
}

static int session_main(int argc, char **argv) {
  (void)argc; (void)argv;
  @autoreleasepool {
    int replyFd = dup(STDOUT_FILENO);
    if (replyFd < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) die("could not reserve stdout for replies");
    g_reply = fdopen(replyFd, "w");
    double t0 = now_s();
    S.dev = MTLCreateSystemDefaultDevice();
    if (!S.dev || !S.dev.supportsRaytracing) die("session needs a Metal device with hardware ray tracing");
    S.emptyTree = build_light_tree(S.dev, (uint32_t[66]){0}, NULL, 0);
    S.emptyReservoir = [S.dev newBufferWithLength:sizeof(RestirReservoir) options:MTLResourceStorageModeShared];
    S.queue = [S.dev newCommandQueue];
    S.queue.label = @"CleverFX session";
    S.psos = [NSMutableDictionary dictionary];
    S.blases = [NSMutableArray array];
    S.blasByKey = [NSMutableDictionary dictionary];
    S.meshByKey = [NSMutableDictionary dictionary];
    S.upload = (MeshUpload){S.dev, [NSMutableData data], [NSMutableData data], [NSMutableData data],
                            [NSMutableArray array], [NSMutableDictionary dictionary]};
    S.lastRenderId = -1;
    g_hdri_cache = [NSMutableDictionary dictionary];
    S.trap = [S.dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    memset(S.trap.contents, 0, 16);
    S.tiles = [S.dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    uint32_t lin[4] = { 0u, 1u, 1u, 0xFFFFFFFFu };
    S.indirect = [S.dev newBufferWithBytes:lin length:sizeof(lin) options:MTLResourceStorageModeShared];
    // Warm the fixed pipelines before the first request.
    for (NSString *fn in @[@"cleverfx_unpack_oidn", @"cleverfx_tonemap_buf_bgra"])
      session_pso(@"out/build/cleverfx_fx_bridge.metallib", fn);
    q_items = [NSMutableArray array];
    pthread_t reader;
    pthread_create(&reader, NULL, session_reader, NULL);
    session_reply(@{@"id": [NSNull null], @"ok": @YES, @"ready": @YES, @"device": S.dev.name,
                    @"startup_ms": @(round((now_s() - t0) * 1e4) / 10)});
    for (;;) @autoreleasepool {
      NSDictionary *r = session_next();
      if (!r) break;
      NSString *op = r[@"op"];
      NSDictionary *reply = nil;
      @try {
        if ([op isEqual:@"render"]) reply = session_render(r);
        else if ([op isEqual:@"pick"]) reply = session_pick(r);
        else if ([op isEqual:@"stats"]) {
          reply = @{@"id": request_id(r), @"ok": @YES, @"blas_cached": @(S.blases.count), @"blas_built": @(S.blasBuilt),
                    @"blas_reused": @(S.blasReused), @"tlas_builds": @(S.tlasBuilds), @"psos": @(S.psos.count),
                    @"hdri_cached": @(g_hdri_cache.count), @"scene_version": @(S.sceneVersion)};
        } else if ([op isEqual:@"quit"]) {
          session_reply(@{@"id": request_id(r), @"ok": @YES, @"bye": @YES});
          break;
        } else {
          reply = @{@"id": request_id(r), @"ok": @NO, @"error": [NSString stringWithFormat:@"unknown op %@", op]};
        }
      } @catch (NSException *e) {
        reply = @{@"id": request_id(r), @"ok": @NO, @"error": e.reason ?: @"error"};
      }
      if (reply) session_reply(reply);
    }
    for (int k = 0; k < 3; k++) if (S.filters[k]) pOidnReleaseFilter(S.filters[k]);
    if (S.oidnDev) pOidnReleaseDevice(S.oidnDev);
    fclose(g_reply);
  }
  return 0;
}
