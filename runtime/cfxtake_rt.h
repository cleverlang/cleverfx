/* Native .cgeo + .cfxtake playback on Metal hardware ray tracing.
 *
 * A `take` statement in a .cfx scene names a CFXT0001 rigid-body take, its geometry and a
 * hidden template mesh primitive that carries the material:
 *
 *   take path "rockfall.cfxtake" geometry "boulders.cgeo" prim 7 [prims 7,8,9,10] [start S] [speed K] [up y|z]
 *
 * `prims` is the take's material table (take(materials = mats(...))): one hidden template mesh
 * primitive per entry. A body's Per-Body Metadata `material_id` picks its template, so one take
 * mixes granite, moss rock, timber and concrete; ids past the table use entry 0. The template's
 * material also lends the body its texture maps (material_maps.h), projected in object space.
 *
 * Geometry is a CGEO0001 file or the built-in procedural "domino_box" / "box". Every .cgeo
 * part becomes one static BLAS whose vertices are re-centred on the part's centre of mass,
 * so the BodyPose48 translation places the COM. Bodies select their part with
 * Per-Body Metadata `mesh_id`. 10,000 dominoes therefore share one BLAS.
 *
 * Each body is one extra TLAS instance after the scene's primitives, written by the
 * cfx_take_instances kernel straight from the mmapped take (MTLBuffer without a copy):
 *   - MTLAccelerationStructureUserIDInstanceDescriptor, userID = template primitive, so
 *     materials and surface patterns come from the scene and per-body data from the instance;
 *   - per-instance packed albedo from Per-Body Metadata `color_rgba_packed_or_seed`
 *     (sRGB RGBA8888 read as the u32 0xRRGGBBAA, as clever-sim writes it; alpha 0 means a
 *     seed, not a colour, and leaves the template material's colour alone);
 *   - shutter motion: two-key motion-instance descriptors from the exact take sample one
 *     film frame earlier, or the BodyPose48 velocity when that sample is hidden or a teleport.
 * Takes are sampled at film time with frame f -> f+1 interpolation (lerp + nlerp).
 * `up y` reads a +Y-up take (clever-sim's convention) into CleverFX's +Z-up world by
 * left-multiplying every body transform with (x, y, z) -> (x, -z, y); part geometry stays
 * in the take's own object space.
 */
#pragma once
#include <fcntl.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cfxtake_shared.h"

typedef struct {
  char magic[8];
  uint32_t version, flags, vertexCount, triCount, meshletCount, partCount, bondCount, reserved0;
  float aabbMin[3], aabbMax[3];
} CgeoHeader;

typedef struct { float px, py, pz, nx, ny, nz, u, v; } CgeoVertex;

typedef struct {
  uint32_t vertOffset, vertCount, triOffset, triCount;
  float boundCx, boundCy, boundCz, boundR;
  int8_t coneAxis[3], coneCutoff;
  uint32_t partId, lodLevel, reserved;
} CgeoMeshlet;

typedef struct {
  uint32_t vertOffset, vertCount, triOffset, triCount;
  float comX, comY, comZ, mass;
  float inertia[3], volume;
  float aabbMin[3];
  uint32_t materialId;
} CgeoPart;

typedef struct {
  uint32_t partA, partB;
  float anchor[3];
  float area, impulseThreshold, flagsF;
} CgeoBond;

typedef struct {
  char magic[8];
  uint32_t version, flags, bodyCount, frameCount, fpsNum, fpsDen, poseStride, meshTableOffset;
  uint64_t frameIndexOffset;
  uint8_t reserved[16];
} CfxtHeader;

typedef struct {
  uint32_t bodyId, meshId, materialId, flags;
  float halfExtents[3];
  uint32_t color; // u32 packed RGBA8888 or palette seed
} CfxtBody;

_Static_assert(sizeof(CgeoHeader) == 64 && offsetof(CgeoHeader, aabbMax) == 52, "CGEO header");
_Static_assert(sizeof(CgeoVertex) == 32 && sizeof(CgeoMeshlet) == 48 && sizeof(CgeoPart) == 64 &&
               sizeof(CgeoBond) == 32 && offsetof(CgeoMeshlet, partId) == 36 &&
               offsetof(CgeoPart, materialId) == 60, "CGEO sections");
_Static_assert(sizeof(CfxtHeader) == 64 && offsetof(CfxtHeader, frameIndexOffset) == 40, "CFXT header");
_Static_assert(sizeof(CfxtBody) == 32 && offsetof(CfxtBody, color) == 28, "CFXT body metadata");
_Static_assert(sizeof(BodyPose48) == 48 && offsetof(BodyPose48, flags) == 44, "BodyPose48");
_Static_assert(sizeof(CfxUserIDInstance) == sizeof(MTLAccelerationStructureUserIDInstanceDescriptor) &&
               offsetof(CfxUserIDInstance, userID) ==
                 offsetof(MTLAccelerationStructureUserIDInstanceDescriptor, userID) &&
               offsetof(CfxUserIDInstance, accelerationStructureIndex) ==
                 offsetof(MTLAccelerationStructureUserIDInstanceDescriptor, accelerationStructureIndex),
               "user-ID instance descriptor");
_Static_assert(sizeof(CfxMotionInstance) == sizeof(MTLAccelerationStructureMotionInstanceDescriptor) &&
               offsetof(CfxMotionInstance, motionEndTime) ==
                 offsetof(MTLAccelerationStructureMotionInstanceDescriptor, motionEndTime),
               "motion instance descriptor");
_Static_assert(MTLAccelerationStructureInstanceOptionOpaque == 4 && MTLMotionBorderModeClamp == 0,
               "Metal instance enums used by cfxtake.metal");

typedef struct {
  const uint8_t *bytes;
  size_t size, mapped;
} CfxMap;

static void cfx_fail(NSString *path, NSString *why) {
  fprintf(stderr, "cleverfx-rt: %s: %s\n", path.fileSystemRepresentation, why.UTF8String);
  exit(1);
}

// Read-only mapping, rounded up to whole pages so Metal can wrap it without a copy.
static CfxMap cfx_map(NSString *path) {
  int fd = open(path.fileSystemRepresentation, O_RDONLY);
  if (fd < 0) cfx_fail(path, @"could not open");
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 64) cfx_fail(path, @"file is shorter than its 64-byte header");
  size_t page = (size_t)getpagesize();
  size_t mapped = ((size_t)st.st_size + page - 1) / page * page;
  void *p = mmap(NULL, mapped, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (p == MAP_FAILED) cfx_fail(path, @"could not map");
  return (CfxMap){p, (size_t)st.st_size, mapped};
}

static size_t cfx_align16(size_t x) { return (x + 15u) & ~(size_t)15u; }

static BOOL cfx_range(size_t offset, size_t count, size_t size, size_t limit) {
  return offset <= limit && (size == 0 || count <= (limit - offset) / size);
}

typedef struct {
  CfxMap map;
  const CgeoHeader *h;
  const CgeoVertex *verts;
  const uint32_t *tris;
  const CgeoPart *parts;
  uint32_t partCount;
  BOOL relative; // triangle indices count from the part's vert_offset
  CgeoPart whole;
} CgeoFile;

static CgeoFile cgeo_open(NSString *path) {
  CgeoFile g = {.map = cfx_map(path)};
  const CgeoHeader *h = g.h = (const CgeoHeader *)g.map.bytes;
  if (memcmp(h->magic, "CGEO0001", 8) || h->version != 1) cfx_fail(path, @"not a CGEO0001 version 1 file");
  size_t at = cfx_align16(sizeof(CgeoHeader));
  size_t size = g.map.size;
  if (!h->vertexCount || !h->triCount || !cfx_range(at, h->vertexCount, sizeof(CgeoVertex), size))
    cfx_fail(path, @"vertex section is empty or outside the file");
  g.verts = (const CgeoVertex *)(g.map.bytes + at);
  at = cfx_align16(at + (size_t)h->vertexCount * sizeof(CgeoVertex));
  if (!cfx_range(at, h->triCount, 12u, size)) cfx_fail(path, @"triangle section is outside the file");
  g.tris = (const uint32_t *)(g.map.bytes + at);
  at = cfx_align16(at + (size_t)h->triCount * 12u);
  if (!cfx_range(at, h->meshletCount, sizeof(CgeoMeshlet), size)) cfx_fail(path, @"meshlet section is outside the file");
  at = cfx_align16(at + (size_t)h->meshletCount * sizeof(CgeoMeshlet));
  if (!cfx_range(at, h->partCount, sizeof(CgeoPart), size)) cfx_fail(path, @"part section is outside the file");
  g.parts = (const CgeoPart *)(g.map.bytes + at);
  at = cfx_align16(at + (size_t)h->partCount * sizeof(CgeoPart));
  if (!cfx_range(at, h->bondCount, sizeof(CgeoBond), size)) cfx_fail(path, @"bond section is outside the file");
  g.partCount = h->partCount;
  if (!g.partCount) { // tolerate a single unpartitioned mesh centred on its bounds
    g.whole = (CgeoPart){0, h->vertexCount, 0, h->triCount,
                         0.5f * (h->aabbMin[0] + h->aabbMax[0]), 0.5f * (h->aabbMin[1] + h->aabbMax[1]),
                         0.5f * (h->aabbMin[2] + h->aabbMax[2]), 1};
    g.parts = &g.whole;
    g.partCount = 1;
  }
  // Indices are global by default. A file whose parts index from their own vertex range
  // is accepted when every index fits that interpretation and not the global one.
  BOOL global = YES, relative = YES;
  for (uint32_t p = 0; p < g.partCount; ++p) {
    const CgeoPart *part = &g.parts[p];
    if ((uint64_t)part->vertOffset + part->vertCount > h->vertexCount ||
        (uint64_t)part->triOffset + part->triCount > h->triCount || !part->triCount)
      cfx_fail(path, [NSString stringWithFormat:@"part %u range is outside the mesh or empty", p]);
    for (size_t k = 3u * part->triOffset; k < 3u * ((size_t)part->triOffset + part->triCount); ++k) {
      uint32_t i = g.tris[k];
      if (i < part->vertOffset || i >= part->vertOffset + part->vertCount) global = NO;
      if (i >= part->vertCount) relative = NO;
    }
  }
  if (!global && !relative) cfx_fail(path, @"triangle indices fall outside their part's vertices");
  g.relative = !global;
  return g;
}

// Procedural built-in geometry as an indexed triangle soup with exact rounded-box normals.
static void cfx_builtin_box(simd_float3 half, float bevel, NSMutableData *verts, NSMutableData *idx) {
  TriBucket b = {0};
  if (bevel > 0) tess_rbox(&b, simd_make_float3(0, 0, 0), half, bevel);
  else tess_box(&b, -half, half);
  simd_float3 inner = simd_max(half - bevel, 0.0f);
  for (uint32_t t = 0; t < b.triCount; ++t) {
    const float *p = b.verts + t * 9u;
    simd_float3 a = simd_make_float3(p[0], p[1], p[2]);
    simd_float3 face = simd_normalize(simd_cross(simd_make_float3(p[3], p[4], p[5]) - a,
                                                 simd_make_float3(p[6], p[7], p[8]) - a));
    for (int k = 0; k < 3; ++k) {
      simd_float3 q = simd_make_float3(p[k * 3], p[k * 3 + 1], p[k * 3 + 2]);
      simd_float3 d = q - simd_clamp(q, -inner, inner);
      simd_float3 n = bevel > 0 && simd_length(d) > 1e-7f ? simd_normalize(d) : face;
      CgeoVertex v = {q.x, q.y, q.z, n.x, n.y, n.z, 0, 0};
      uint32_t i = (uint32_t)(verts.length / sizeof(v));
      [verts appendBytes:&v length:sizeof(v)];
      [idx appendBytes:&i length:sizeof(i)];
    }
  }
  free(b.verts);
}

typedef struct {
  NSString *path, *geometry;
  uint32_t prim, line;
  uint32_t prims[16], primCount; // material table: template primitive per material_id
  float start, speed;
  BOOL yUp;
  CfxMap map;
  const CfxtHeader *h;
  const CfxtBody *bodies;
  const uint64_t *frames;     // frame_count byte offsets (NULL: contiguous after metadata)
  size_t firstFrame;
  double fps;
  uint32_t instanceBase, mask, parts, uniqueTris;
  uint64_t tris;
  id<MTLBuffer> take, bodyTable;
} CfxTake;

typedef struct {
  CfxTake *items;
  uint32_t count, bodies;
  id<MTLComputePipelineState> pso;
} CfxTakeSet;

static size_t cfx_frame_offset(const CfxTake *t, uint32_t f) {
  return t->frames ? (size_t)t->frames[f] : t->firstFrame + (size_t)f * t->h->bodyCount * t->h->poseStride;
}

static void cfx_take_open(CfxTake *t) {
  NSString *path = t->path;
  t->map = cfx_map(path);
  const CfxtHeader *h = t->h = (const CfxtHeader *)t->map.bytes;
  if (memcmp(h->magic, "CFXT0001", 8) || h->version != 1) cfx_fail(path, @"not a CFXT0001 version 1 take");
  if (h->flags & CFXT_DELTA_KEYFRAME32)
    cfx_fail(path, @"keyframe-32 delta takes must be decoded to BodyPose48 frames (flags & 4) first");
  BOOL velocities = (h->flags & CFXT_HAS_VELOCITIES) != 0;
  if (h->poseStride != (velocities ? 48u : 32u))
    cfx_fail(path, @"pose_stride must be 48 with velocities (flags bit 0) or 32 without");
  if (!h->bodyCount || !h->frameCount || !h->fpsNum || !h->fpsDen) cfx_fail(path, @"take has no bodies, frames or rate");
  if (!cfx_range(64, h->bodyCount, sizeof(CfxtBody), t->map.size)) cfx_fail(path, @"body metadata is outside the file");
  t->bodies = (const CfxtBody *)(t->map.bytes + 64);
  t->firstFrame = 64u + (size_t)h->bodyCount * sizeof(CfxtBody);
  if (h->frameIndexOffset) {
    if (h->frameIndexOffset % 8u || !cfx_range((size_t)h->frameIndexOffset, h->frameCount, 8u, t->map.size))
      cfx_fail(path, @"frame index is misaligned or outside the file");
    t->frames = (const uint64_t *)(t->map.bytes + h->frameIndexOffset);
  }
  size_t block = (size_t)h->bodyCount * h->poseStride;
  if (t->map.size > UINT32_MAX) cfx_fail(path, @"takes over 4 GiB are not supported");
  for (uint32_t f = 0; f < h->frameCount; ++f) {
    size_t at = cfx_frame_offset(t, f);
    if (at % 4u || at < 64u || !cfx_range(at, 1, block, t->map.size))
      cfx_fail(path, [NSString stringWithFormat:@"pose block of frame %u is misaligned or outside the file", f]);
  }
  t->fps = (double)h->fpsNum / (double)h->fpsDen;
}

// Parse `take` statements. Paths resolve like mesh paths.
static CfxTakeSet cfx_parse_takes(const char *scenePath, NSString *assetBase) {
  CfxTakeSet set = {0};
  NSString *source = [NSString stringWithContentsOfFile:@(scenePath) encoding:NSUTF8StringEncoding error:NULL];
  if (!source) return set;
  NSMutableArray<NSValue *> *items = [NSMutableArray array];
  CfxTake parsed[64];
  uint32_t line = 0;
  for (NSString *statement in [source componentsSeparatedByString:@"\n"]) {
    ++line;
    NSString *trimmed = [statement stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (![trimmed hasPrefix:@"take "] && ![trimmed hasPrefix:@"take\t"]) continue;
    NSMutableArray<NSString *> *tok = [NSMutableArray array];
    NSScanner *scan = [NSScanner scannerWithString:trimmed];
    scan.charactersToBeSkipped = NSCharacterSet.whitespaceCharacterSet;
    while (!scan.atEnd) {
      NSString *word = nil;
      if ([scan scanString:@"\"" intoString:NULL]) {
        NSMutableString *q = [NSMutableString string];
        scan.charactersToBeSkipped = nil;
        for (;;) {
          NSString *part = nil;
          [scan scanUpToCharactersFromSet:[NSCharacterSet characterSetWithCharactersInString:@"\"\\"] intoString:&part];
          if (part) [q appendString:part];
          if (scan.atEnd) cfx_fail(@(scenePath), @"unterminated take path");
          unichar c = [trimmed characterAtIndex:scan.scanLocation];
          scan.scanLocation += 1;
          if (c == '"') break;
          if (scan.atEnd) cfx_fail(@(scenePath), @"unterminated take path");
          [q appendFormat:@"%C", [trimmed characterAtIndex:scan.scanLocation]];
          scan.scanLocation += 1;
        }
        scan.charactersToBeSkipped = NSCharacterSet.whitespaceCharacterSet;
        word = q;
      } else if (![scan scanUpToCharactersFromSet:NSCharacterSet.whitespaceCharacterSet intoString:&word]) {
        break;
      }
      if ([word hasPrefix:@"#"]) break;
      [tok addObject:word];
    }
    CfxTake t = {.line = line, .prim = UINT32_MAX, .speed = 1};
    NSString *fallback = nil, *fallbackGeometry = nil;
    NSString *(^geometry)(NSString *) = ^NSString *(NSString *value) {
      return [@[@"domino_box", @"box"] containsObject:value] ? value : mesh_path(assetBase, value);
    };
    for (NSUInteger k = 1; k + 1 < tok.count; k += 2) {
      NSString *key = tok[k], *value = tok[k + 1];
      if ([key isEqualToString:@"path"]) t.path = mesh_path(assetBase, value);
      else if ([key isEqualToString:@"geometry"]) t.geometry = geometry(value);
      else if ([key isEqualToString:@"fallback"]) fallback = mesh_path(assetBase, value);
      else if ([key isEqualToString:@"fallbackgeometry"]) fallbackGeometry = geometry(value);
      else if ([key isEqualToString:@"prim"]) t.prim = (uint32_t)value.integerValue;
      else if ([key isEqualToString:@"prims"]) {
        NSArray<NSString *> *ids = [value componentsSeparatedByString:@","];
        if (!ids.count || ids.count > 16)
          cfx_fail(@(scenePath), [NSString stringWithFormat:@"line %u: prims lists 1 to 16 template primitives", line]);
        t.primCount = 0;
        for (NSString *id in ids) t.prims[t.primCount++] = (uint32_t)id.integerValue;
      }
      else if ([key isEqualToString:@"start"]) t.start = value.floatValue;
      else if ([key isEqualToString:@"speed"]) t.speed = value.floatValue;
      else if ([key isEqualToString:@"up"] && ([value isEqualToString:@"y"] || [value isEqualToString:@"z"]))
        t.yUp = [value isEqualToString:@"y"];
      else cfx_fail(@(scenePath), [NSString stringWithFormat:@"line %u: unknown take option %@", line, key]);
    }
    // A scene can name clever-sim's take and a locally generated stand-in for when it is absent.
    if (t.path && fallback && ![NSFileManager.defaultManager fileExistsAtPath:t.path]) {
      fprintf(stderr, "cleverfx-rt: take %s is missing; playing fallback %s\n",
              t.path.fileSystemRepresentation, fallback.fileSystemRepresentation);
      t.path = fallback;
      if (fallbackGeometry) t.geometry = fallbackGeometry;
    }
    if (tok.count % 2 == 0 || !t.path || !t.geometry || t.prim == UINT32_MAX || !(t.speed > 0))
      cfx_fail(@(scenePath), [NSString stringWithFormat:@"line %u: take needs path, geometry, prim and speed > 0", line]);
    if (!t.primCount) t.prims[t.primCount++] = t.prim;
    if (t.prims[0] != t.prim)
      cfx_fail(@(scenePath), [NSString stringWithFormat:@"line %u: prims must start with prim", line]);
    if (items.count == 64) cfx_fail(@(scenePath), @"at most 64 takes per scene");
    parsed[items.count] = t;
    [items addObject:@(line)];
  }
  set.count = (uint32_t)items.count;
  if (set.count) {
    set.items = calloc(set.count, sizeof(CfxTake)); // ARC retains on assignment into zeroed storage
    for (uint32_t i = 0; i < set.count; ++i) set.items[i] = parsed[i];
  }
  return set;
}

// Load every take: one BLAS per geometry part, mesh shading data, and one MeshInfo per body
// (appended to meshInfos after the scene primitives' entries).
static void cfx_takes_build(CfxTakeSet *set, id<MTLDevice> dev, MeshUpload *upload, const uint32_t *sc,
                            NSMutableArray<id<MTLAccelerationStructure>> *blases,
                            NSMutableArray<MTLPrimitiveAccelerationStructureDescriptor *> *descs,
                            NSUInteger *scratchSize, NSMutableData *meshInfos, uint32_t firstInstance,
                            uint64_t *uniqueTris, uint32_t *blasCount) {
  uint32_t next = firstInstance;
  for (uint32_t ti = 0; ti < set->count; ++ti) {
    CfxTake *t = &set->items[ti];
    cfx_take_open(t);
    const CfxtHeader *h = t->h;
    for (uint32_t k = 0; k < t->primCount; ++k)
      if (t->prims[k] >= sc[0] || sc[64u + t->prims[k] * 20u] != HWRT_MESH_TYPE)
        cfx_fail(t->path, @"take prim must name the scene's template mesh primitive");
    uint32_t pb = 64u + t->prim * 20u;
    t->mask = primitive_mask(sc, pb);
    BOOL smooth = bits_f32(sc[pb + 4u + 10u]) != 0;

    // Geometry: parts as (vertex range, triangle range, centre of mass).
    NSMutableData *verts = [NSMutableData data], *idx = [NSMutableData data];
    NSMutableData *partData = [NSMutableData data];
    BOOL builtin = [t->geometry isEqualToString:@"domino_box"] || [t->geometry isEqualToString:@"box"];
    simd_float3 half0 = simd_make_float3(h->bodyCount ? t->bodies[0].halfExtents[0] : 0.5f,
                                         t->bodies[0].halfExtents[1], t->bodies[0].halfExtents[2]);
    CgeoFile g = {0};
    if (builtin) {
      if (!(simd_reduce_min(half0) > 0)) half0 = simd_make_float3(0.024f, 0.008f, 0.048f);
      float bevel = [t->geometry isEqualToString:@"box"] ? 0.0f : 0.14f * simd_reduce_min(half0);
      cfx_builtin_box(half0, bevel, verts, idx);
      CgeoPart part = {0, (uint32_t)(verts.length / sizeof(CgeoVertex)), 0, (uint32_t)(idx.length / 12u)};
      [partData appendBytes:&part length:sizeof(part)];
    } else {
      g = cgeo_open(t->geometry);
      [verts appendBytes:g.verts length:(size_t)g.h->vertexCount * sizeof(CgeoVertex)];
      for (uint32_t p = 0; p < g.partCount; ++p) {
        CgeoPart part = g.parts[p];
        const uint32_t *src = g.tris + 3u * part.triOffset;
        for (uint32_t k = 0; k < 3u * part.triCount; ++k) {
          uint32_t local = g.relative ? src[k] : src[k] - part.vertOffset;
          [idx appendBytes:&local length:4];
        }
        part.triOffset = (uint32_t)(idx.length / 12u) - part.triCount;
        [partData appendBytes:&part length:sizeof(part)];
      }
    }
    const CgeoPart *parts = partData.bytes;
    t->parts = (uint32_t)(partData.length / sizeof(CgeoPart));
    for (uint32_t b = 0; b < h->bodyCount; ++b)
      if (t->bodies[b].meshId >= t->parts)
        cfx_fail(t->path, [NSString stringWithFormat:@"body %u mesh_id %u exceeds the %u geometry parts",
                           b, t->bodies[b].meshId, t->parts]);

    // Upload: centred BLAS positions, shading vertices and triangles, one default surface.
    const CgeoVertex *cv = verts.bytes;
    const uint32_t *ci = idx.bytes;
    NSMutableData *positions = [NSMutableData dataWithLength:verts.length / sizeof(CgeoVertex) * 12u];
    float *pos = positions.mutableBytes;
    uint32_t surface = mesh_surface(upload, t->geometry, nil, nil, UINT32_MAX);
    MeshInfo *partInfo = calloc(t->parts, sizeof(MeshInfo));
    uint32_t blasBase = (uint32_t)blases.count;
    for (uint32_t p = 0; p < t->parts; ++p) {
      const CgeoPart *part = &parts[p];
      simd_float3 com = builtin ? simd_make_float3(0, 0, 0) : simd_make_float3(part->comX, part->comY, part->comZ);
      size_t vertOffset = upload->vertices.length / sizeof(MeshVert);
      size_t triOffset = upload->triangles.length / sizeof(simd_uint4);
      partInfo[p] = (MeshInfo){(uint32_t)triOffset, (uint32_t)vertOffset, -1, -1, -1,
                               MESH_INSTANCE | (smooth ? MESH_SMOOTH : 0), 0, 0};
      [upload->vertices increaseLengthBy:(size_t)part->vertCount * sizeof(MeshVert)];
      [upload->triangles increaseLengthBy:(size_t)part->triCount * sizeof(simd_uint4)];
      MeshVert *mv = (MeshVert *)upload->vertices.mutableBytes + vertOffset;
      simd_uint4 *mt = (simd_uint4 *)upload->triangles.mutableBytes + triOffset;
      for (uint32_t v = 0; v < part->vertCount; ++v) {
        const CgeoVertex *x = &cv[part->vertOffset + v];
        simd_float3 q = simd_make_float3(x->px, x->py, x->pz) - com;
        float *dst = pos + 3u * ((size_t)part->vertOffset + v);
        dst[0] = q.x; dst[1] = q.y; dst[2] = q.z;
        mv[v] = (MeshVert){MTLPackedFloat3Make(q.x, q.y, q.z), MTLPackedFloat3Make(x->nx, x->ny, x->nz),
                           simd_make_float2(x->u, x->v), simd_make_float4(0, 0, 0, 0)};
      }
      for (uint32_t k = 0; k < part->triCount; ++k) {
        const uint32_t *tri = ci + 3u * ((size_t)part->triOffset + k);
        mt[k] = simd_make_uint4(tri[0], tri[1], tri[2], surface);
      }
    }
    id<MTLBuffer> vb = [dev newBufferWithBytes:pos length:MAX(positions.length, 16u) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [dev newBufferWithBytes:ci length:MAX(idx.length, 16u) options:MTLResourceStorageModeShared];
    if (!vb || !ib) cfx_fail(t->geometry, @"could not allocate take BLAS buffers");
    for (uint32_t p = 0; p < t->parts; ++p) {
      MTLAccelerationStructureTriangleGeometryDescriptor *geo = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
      geo.vertexBuffer = vb;
      geo.vertexBufferOffset = (NSUInteger)parts[p].vertOffset * 12u;
      geo.vertexStride = 12;
      geo.indexBuffer = ib;
      geo.indexBufferOffset = (NSUInteger)parts[p].triOffset * 12u;
      geo.indexType = MTLIndexTypeUInt32;
      geo.triangleCount = parts[p].triCount;
      geo.opaque = YES;
      MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
      desc.geometryDescriptors = @[geo];
      desc.usage = MTLAccelerationStructureUsagePreferFastIntersection;
      MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:desc];
      id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
      if (!blas) cfx_fail(t->geometry, @"could not allocate a part BLAS");
      [blases addObject:blas];
      [descs addObject:desc];
      *scratchSize = MAX(*scratchSize, size.buildScratchBufferSize);
      t->uniqueTris += parts[p].triCount;
    }
    *uniqueTris += t->uniqueTris;
    *blasCount += t->parts;

    // Per-body constants and per-instance mesh records with the packed albedo override.
    NSMutableData *table = [NSMutableData dataWithLength:(size_t)h->bodyCount * sizeof(CfxTakeBody)];
    CfxTakeBody *body = table.mutableBytes;
    uint32_t perMaterial[16] = {0};
    for (uint32_t b = 0; b < h->bodyCount; ++b) {
      const CfxtBody *m = &t->bodies[b];
      simd_float3 scale = simd_make_float3(1, 1, 1);
      if (builtin) {
        simd_float3 he = simd_make_float3(m->halfExtents[0], m->halfExtents[1], m->halfExtents[2]);
        if (simd_reduce_min(he) > 0) scale = he / half0;
      }
      uint32_t slot = m->materialId < t->primCount ? m->materialId : 0u;
      perMaterial[slot]++;
      body[b] = (CfxTakeBody){blasBase + m->meshId, scale.x, scale.y, scale.z, t->prims[slot]};
      MeshInfo info = partInfo[m->meshId];
      info.albedo = (m->color & 0xffu) ? m->color : 0u;
      mesh_apply_material_maps(upload, &info, sc, t->prims[slot], YES);
      [meshInfos appendBytes:&info length:sizeof(info)];
      t->tris += parts[m->meshId].triCount;
    }
    free(partInfo);
    t->bodyTable = [dev newBufferWithBytes:table.bytes length:table.length options:MTLResourceStorageModeShared];
    // Zero copy: the mapped take itself is the GPU pose buffer.
    t->take = [dev newBufferWithBytesNoCopy:(void *)t->map.bytes length:t->map.mapped
                                    options:MTLResourceStorageModeShared deallocator:nil];
    if (!t->take) {
      fprintf(stderr, "cleverfx-rt: %s: Metal refused the mapped take; copying it once\n",
              t->path.fileSystemRepresentation);
      t->take = [dev newBufferWithBytes:t->map.bytes length:t->map.size options:MTLResourceStorageModeShared];
    }
    if (!t->bodyTable || !t->take) cfx_fail(t->path, @"could not allocate take buffers");
    if (t->primCount > 1) {
      fprintf(stderr, "cleverfx-rt: take %s: %u-material table, bodies per material:",
              t->path.lastPathComponent.UTF8String, t->primCount);
      for (uint32_t k = 0; k < t->primCount; ++k) fprintf(stderr, " %u", perMaterial[k]);
      fprintf(stderr, "\n");
    }
    t->instanceBase = next;
    next += h->bodyCount;
    set->bodies += h->bodyCount;
  }
}

static void cfx_take_sample(const CfxTake *t, double filmTime, uint32_t *a, uint32_t *b, float *alpha) {
  double x = (filmTime - t->start) * t->speed * t->fps;
  double last = (double)(t->h->frameCount - 1u);
  x = x < 0 ? 0 : x > last ? last : x;
  uint32_t f = (uint32_t)floor(x);
  *a = (uint32_t)cfx_frame_offset(t, f);
  *b = (uint32_t)cfx_frame_offset(t, f + 1u < t->h->frameCount ? f + 1u : f);
  *alpha = (float)(x - f);
}

// Write every take body's instance records for the frame at filmTime. With motion buffers,
// also write two-key instance-motion descriptors covering [filmTime - dt, filmTime].
static void cfx_takes_encode(const CfxTakeSet *set, id<MTLCommandBuffer> cb, id<MTLBuffer> instances,
                             id<MTLBuffer> shading, double filmTime, double dt,
                             id<MTLBuffer> motion, id<MTLBuffer> motionKeys) {
  if (!set || !set->count) return;
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  enc.label = @"CleverFX .cfxtake instances";
  [enc setComputePipelineState:set->pso];
  [enc setBuffer:instances offset:0 atIndex:3];
  [enc setBuffer:shading offset:0 atIndex:4];
  [enc setBuffer:motion ?: instances offset:0 atIndex:5];
  [enc setBuffer:motionKeys ?: shading offset:0 atIndex:6];
  for (uint32_t ti = 0; ti < set->count; ++ti) {
    const CfxTake *t = &set->items[ti];
    CfxTakeFrame fr = {.bodyCount = t->h->bodyCount, .instanceBase = t->instanceBase, .userID = t->prim,
                       .mask = t->mask, .stride = t->h->poseStride, .hasPrev = dt > 0,
                       .flags = (motion ? CFX_TAKE_MOTION : 0u) | (t->yUp ? CFX_TAKE_Y_UP : 0u),
                       .motionBase = t->instanceBase,
                       .dt = (float)(dt * t->speed), .teleport = 0.5f};
    cfx_take_sample(t, filmTime, &fr.cur0, &fr.cur1, &fr.curAlpha);
    cfx_take_sample(t, filmTime - dt, &fr.prev0, &fr.prev1, &fr.prevAlpha);
    [enc setBuffer:t->take offset:0 atIndex:0];
    [enc setBuffer:t->bodyTable offset:0 atIndex:1];
    [enc setBytes:&fr length:sizeof(fr) atIndex:2];
    [enc dispatchThreads:MTLSizeMake(fr.bodyCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  [enc endEncoding];
}
