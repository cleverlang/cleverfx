/* Heterogeneous volumes: CFXV0001 (.cfxvol) density-grid takes and procedural impact dust puffs.
 *
 * Scene statements (renderer-owned; the core skips them):
 *
 *   volume path "dust.cfxvol" [density D] [albedo R G B] [g G] [ms M] [pos X Y Z]
 *          [start S] [speed K] [up y|z] [fallback "other.cfxvol"]
 *   dustpuffs [density D] [albedo R G B] [g G] [ms M] [res N] [freq F] [path "dust_puffs.json"]
 *   dustpuff pos X Y Z [time T] [radius R] [density D] [rise U] [drift X Y] [growth G] [life L]
 *
 * CFXV0001 (CLEVERFX_V3_CONTRACT.md 1.B): 64-byte header (magic, version 1, flags, nx, ny, nz,
 * frame_count, fps_num, fps_den, aabb_min[3], aabb_max[3]), then frame_count frames of
 * nx*ny*nz voxels (x fastest, z slowest) of f16 density in m^-1, or f16 density + f16
 * temperature interleaved per voxel when flags bit 1 is set. Flags bit 2 marks a Z-up AABB;
 * unset, the grid is +Y up and is mapped into CleverFX's Z-up world as (x, y, z) -> (x, -z, y),
 * the same change of basis as `take ... up y`.
 *
 * The file is mmapped and wrapped in a no-copy MTLBuffer. Every film frame, a GPU blit copies
 * the two take frames that bracket the film time straight from that buffer into a pair of
 * MTLTextureType3D R16Float (RG16Float with temperature) textures, and the path tracer blends
 * them (temporal interpolation). Only frames that changed are copied. A majorant pass then
 * bounds every 8^3-voxel cell for Woodcock tracking.
 *
 * Dust puffs are evaluated by a GPU kernel into a grid over their whole lifetime's extent,
 * once per film frame, and then render exactly like a .cfxvol volume.
 */
#pragma once
#include "volume_shared.h"

typedef struct {
  char magic[8];
  uint32_t version, flags, nx, ny, nz, frameCount, fpsNum, fpsDen;
  float aabbMin[3], aabbMax[3];
} CfxvHeader;

_Static_assert(sizeof(CfxvHeader) == 64 && offsetof(CfxvHeader, nx) == 16 && offsetof(CfxvHeader, frameCount) == 28 &&
               offsetof(CfxvHeader, aabbMin) == 40 && offsetof(CfxvHeader, aabbMax) == 52, "CFXV0001 header");
_Static_assert(sizeof(VolumeGrid) == 144 && sizeof(VolumeUniforms) == 32 + VOL_MAX * 144, "volume uniforms layout");
_Static_assert(sizeof(DustPuff) == 64 && sizeof(DustBake) == 48 && sizeof(VolumeMajorantParams) == 48, "dust layouts");

enum { CFXV_F16_DENSITY = 1u, CFXV_TEMPERATURE = 2u, CFXV_Z_UP = 4u };

typedef struct {
  BOOL puffs;
  NSString *path;
  uint32_t line;
  float density, albedo[3], g, ms, offset[3], start, speed, frequency;
  int up;                              // -1: from the file's flags, 0: z, 1: y
  uint32_t res;
  // grid
  CfxMap map;
  const CfxvHeader *h;
  size_t frameBytes;
  uint32_t voxelBytes;
  double fps;
  id<MTLBuffer> file;
  id<MTLTexture> tex[2];
  int64_t loaded[2];                   // take frame held by each texture (-1 = none)
  BOOL majorantValid, majorantTwo;
  uint32_t dims[3], cells[3], majorantBase;
  float toGrid[12], bmin[3], bmax[3], voxel;
  // dust puffs
  NSMutableData *puffList;
  float bakeOrigin[3], bakeStep;
} CfxVolume;

typedef struct {
  CfxVolume items[VOL_MAX];
  uint32_t count, majorantCount, ring;
  id<MTLComputePipelineState> majorantPso, bakePso;
  id<MTLBuffer> majorant, puffRing[3];
  uint64_t blits, bakes;
  VolumeUniforms frame;                // uniforms of the most recently encoded frame
} VolumeSet;

static void vol_fail(const char *scene, uint32_t line, NSString *why) {
  fprintf(stderr, "cleverfx-rt: %s:%u: %s\n", scene, line, why.UTF8String);
  exit(1);
}

static BOOL vol_numbers(NSArray<NSString *> *t, NSUInteger at, float *out, NSUInteger n) {
  if (at + n > t.count) return NO;
  for (NSUInteger j = 0; j < n; ++j) {
    const char *p = t[at + j].UTF8String;
    char *end;
    out[j] = strtof(p, &end);
    if (p == end || *end || !isfinite(out[j])) return NO;
  }
  return YES;
}

static void vol_puff_defaults(DustPuff *p) {
  *p = (DustPuff){.pos = {0, 0, 0, 0}, .drift = {0, 0, 0, 0.5f}, .shape = {1.2f, 1.0f, 1.6f, 3.5f}};
}

static void vol_add_puff(CfxVolume *v, DustPuff p) {
  uint32_t n = (uint32_t)(v->puffList.length / sizeof(DustPuff));
  // A stable per-puff noise offset, so neighbouring puffs never billow identically.
  uint32_t h = (n + 1u) * 0x9e3779b9u;
  for (int k = 0; k < 3; ++k) {
    h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12;
    p.seed[k] = (float)(h & 0xffffu) * (1.0f / 65536.0f) * 97.0f;
  }
  [v->puffList appendBytes:&p length:sizeof(p)];
}

// The puff table JSON: a list (or {"puffs": [...]}, {"impacts": [...]}) of objects with
// pos|position [x, y, z], time|t, and optional radius, density, rise, drift [x, y], growth,
// life. An entry with `impulse` (N s) and no radius is sized from it.
static void vol_load_puff_json(CfxVolume *v, NSString *path, const char *scene) {
  NSData *data = [NSData dataWithContentsOfFile:path];
  id root = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
  if ([root isKindOfClass:NSDictionary.class]) root = root[@"puffs"] ?: root[@"impacts"];
  if (![root isKindOfClass:NSArray.class])
    vol_fail(scene, v->line, [@"dust puff table is not a JSON list of puffs: " stringByAppendingString:path]);
  float (^num)(NSDictionary *, NSArray *, float) = ^float(NSDictionary *e, NSArray *keys, float fallback) {
    for (NSString *k in keys) if ([e[k] isKindOfClass:NSNumber.class]) return [e[k] floatValue];
    return fallback;
  };
  for (NSDictionary *e in root) {
    if (![e isKindOfClass:NSDictionary.class]) continue;
    NSArray *pos = e[@"pos"] ?: e[@"position"] ?: e[@"world_pos"];
    if (![pos isKindOfClass:NSArray.class] || pos.count < 3) continue;
    DustPuff p;
    vol_puff_defaults(&p);
    for (int k = 0; k < 3; ++k) p.pos[k] = [pos[k] floatValue];
    p.pos[3] = num(e, @[@"time", @"t"], 0);
    float impulse = num(e, @[@"impulse", @"impulse_magnitude"], -1);
    float radius = num(e, @[@"radius"], impulse > 0 ? 0.7f + 0.45f * log10f(1.0f + impulse / 400.0f) : p.shape[0]);
    p.shape[0] = fmaxf(radius, 0.05f);
    p.shape[1] = num(e, @[@"density"], p.shape[1]);
    p.shape[2] = num(e, @[@"growth"], p.shape[2]);
    p.shape[3] = num(e, @[@"life"], p.shape[3]);
    p.drift[3] = num(e, @[@"rise"], p.drift[3]);
    NSArray *drift = e[@"drift"];
    if ([drift isKindOfClass:NSArray.class] && drift.count >= 2) {
      p.drift[0] = [drift[0] floatValue];
      p.drift[1] = [drift[1] floatValue];
    }
    if (v->puffList.length / sizeof(DustPuff) >= VOL_PUFF_MAX)
      vol_fail(scene, v->line, [NSString stringWithFormat:@"at most %d dust puffs", VOL_PUFF_MAX]);
    vol_add_puff(v, p);
  }
}

static VolumeSet volume_parse(const char *scenePath, NSString *assetBase) {
  VolumeSet set = {0};
  NSString *source = [NSString stringWithContentsOfFile:@(scenePath) encoding:NSUTF8StringEncoding error:NULL];
  if (!source) return set;
  CfxVolume *field = NULL;
  uint32_t line = 0;
  NSMutableArray<NSString *> *pendingJson = [NSMutableArray array];
  for (NSString *statement in [source componentsSeparatedByString:@"\n"]) {
    ++line;
    NSArray<NSString *> *t = optics_tokens(statement);
    NSString *kind = t.firstObject;
    if (!kind || !([kind isEqualToString:@"volume"] || [kind isEqualToString:@"dustpuffs"] ||
                   [kind isEqualToString:@"dustpuff"])) continue;
    BOOL puffLine = [kind isEqualToString:@"dustpuff"];
    CfxVolume *v = NULL;
    if ([kind isEqualToString:@"volume"] || !field) {
      if (set.count == VOL_MAX) vol_fail(scenePath, line, [NSString stringWithFormat:@"at most %d volumes", VOL_MAX]);
      v = &set.items[set.count++];
      *v = (CfxVolume){.line = line, .density = 1, .albedo = {0.78f, 0.70f, 0.60f}, .g = 0.55f, .ms = 0.6f,
                       .speed = 1, .up = -1, .res = 128, .frequency = 1.1f, .loaded = {-1, -1}};
      if (![kind isEqualToString:@"volume"]) {
        v->puffs = YES;
        v->puffList = [NSMutableData data];
        field = v;
      }
    }
    if (puffLine) {
      DustPuff p;
      vol_puff_defaults(&p);
      BOOL hasPos = NO;
      for (NSUInteger k = 1; k < t.count; ++k) {
        NSString *key = t[k];
        float *dest = NULL;
        NSUInteger n = 1;
        if ([key isEqualToString:@"pos"]) { dest = p.pos; n = 3; hasPos = YES; }
        else if ([key isEqualToString:@"time"]) dest = &p.pos[3];
        else if ([key isEqualToString:@"radius"]) dest = &p.shape[0];
        else if ([key isEqualToString:@"density"]) dest = &p.shape[1];
        else if ([key isEqualToString:@"growth"]) dest = &p.shape[2];
        else if ([key isEqualToString:@"life"]) dest = &p.shape[3];
        else if ([key isEqualToString:@"rise"]) dest = &p.drift[3];
        else if ([key isEqualToString:@"drift"]) { dest = p.drift; n = 2; }
        if (!dest || !vol_numbers(t, k + 1, dest, n)) vol_fail(scenePath, line, [@"bad dustpuff option " stringByAppendingString:key]);
        k += n;
      }
      if (!hasPos || p.shape[0] <= 0 || p.shape[1] < 0 || p.shape[3] <= 0)
        vol_fail(scenePath, line, @"dustpuff needs pos, radius > 0, density >= 0 and life > 0");
      if (field->puffList.length / sizeof(DustPuff) >= VOL_PUFF_MAX)
        vol_fail(scenePath, line, [NSString stringWithFormat:@"at most %d dust puffs", VOL_PUFF_MAX]);
      vol_add_puff(field, p);
      continue;
    }
    if (!v) v = field; // a second `dustpuffs` statement updates the one field
    NSString *fallback = nil;
    for (NSUInteger k = 1; k < t.count; ++k) {
      NSString *key = t[k];
      float *dest = NULL;
      NSUInteger n = 1;
      if ([key isEqualToString:@"path"] && k + 1 < t.count) {
        NSString *p = mesh_path(assetBase, t[++k]);
        if (v->puffs) [pendingJson addObject:p];
        else v->path = p;
        continue;
      }
      if ([key isEqualToString:@"fallback"] && k + 1 < t.count && !v->puffs) { fallback = mesh_path(assetBase, t[++k]); continue; }
      if ([key isEqualToString:@"up"] && k + 1 < t.count && !v->puffs) {
        NSString *axis = t[++k];
        if (![axis isEqualToString:@"y"] && ![axis isEqualToString:@"z"]) vol_fail(scenePath, line, @"up must be y or z");
        v->up = [axis isEqualToString:@"y"];
        continue;
      }
      float res = 0;
      if ([key isEqualToString:@"density"]) dest = &v->density;
      else if ([key isEqualToString:@"albedo"]) { dest = v->albedo; n = 3; }
      else if ([key isEqualToString:@"g"]) dest = &v->g;
      else if ([key isEqualToString:@"ms"]) dest = &v->ms;
      else if ([key isEqualToString:@"pos"] && !v->puffs) { dest = v->offset; n = 3; }
      else if ([key isEqualToString:@"start"] && !v->puffs) dest = &v->start;
      else if ([key isEqualToString:@"speed"] && !v->puffs) dest = &v->speed;
      else if ([key isEqualToString:@"res"] && v->puffs) dest = &res;
      else if ([key isEqualToString:@"freq"] && v->puffs) dest = &v->frequency;
      if (!dest || !vol_numbers(t, k + 1, dest, n))
        vol_fail(scenePath, line, [NSString stringWithFormat:@"bad %@ option %@", kind, key]);
      if (dest == &res) {
        if (res < 16 || res > 256 || res != floorf(res)) vol_fail(scenePath, line, @"res must be an integer 16..256");
        v->res = (uint32_t)res;
      }
      k += n;
    }
    if (!v->puffs && !v->path) vol_fail(scenePath, line, @"volume needs a path");
    if (!v->puffs && fallback && ![NSFileManager.defaultManager fileExistsAtPath:v->path]) {
      fprintf(stderr, "cleverfx-rt: volume %s is missing; playing fallback %s\n",
              v->path.fileSystemRepresentation, fallback.fileSystemRepresentation);
      v->path = fallback;
    }
    if (v->density < 0 || v->g <= -0.99f || v->g >= 0.99f || v->ms < 0 || v->ms > 1 || !(v->speed > 0) ||
        fminf(v->albedo[0], fminf(v->albedo[1], v->albedo[2])) < 0 || fmaxf(v->albedo[0], fmaxf(v->albedo[1], v->albedo[2])) > 1)
      vol_fail(scenePath, line, @"volume density >= 0, albedo in 0..1, g in (-0.99, 0.99), ms in 0..1, speed > 0");
  }
  for (NSString *json in pendingJson) vol_load_puff_json(field, json, scenePath);
  if (field && !field->puffList.length) vol_fail(scenePath, field->line, @"dustPuffs has no puffs");
  return set;
}

static void vol_set_grid_map(CfxVolume *v, const float A[3][3], const float off[3], const float lo[3],
                             const float hi[3]) {
  // grid_k = n_k / (hi_k - lo_k) * (A_k . (p - off) - lo_k)
  for (int k = 0; k < 3; ++k) {
    float s = (float)v->dims[k] / (hi[k] - lo[k]);
    float dotOff = A[k][0] * off[0] + A[k][1] * off[1] + A[k][2] * off[2];
    for (int j = 0; j < 3; ++j) v->toGrid[k * 4 + j] = s * A[k][j];
    v->toGrid[k * 4 + 3] = -s * (dotOff + lo[k]);
  }
  // World bounds of the grid box: p = A^T q + off over the eight corners.
  for (int k = 0; k < 3; ++k) { v->bmin[k] = INFINITY; v->bmax[k] = -INFINITY; }
  for (int c = 0; c < 8; ++c) {
    float q[3] = {(c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2]};
    for (int k = 0; k < 3; ++k) {
      float p = A[0][k] * q[0] + A[1][k] * q[1] + A[2][k] * q[2] + off[k];
      v->bmin[k] = fminf(v->bmin[k], p);
      v->bmax[k] = fmaxf(v->bmax[k], p);
    }
  }
  v->voxel = INFINITY;
  for (int k = 0; k < 3; ++k) {
    v->voxel = fminf(v->voxel, (hi[k] - lo[k]) / (float)v->dims[k]);
    v->cells[k] = (v->dims[k] + VOL_CELL - 1) / VOL_CELL;
  }
}

static id<MTLTexture> vol_texture(id<MTLDevice> dev, MTLPixelFormat format, const uint32_t dims[3], BOOL writable) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor new];
  d.textureType = MTLTextureType3D;
  d.pixelFormat = format;
  d.width = dims[0];
  d.height = dims[1];
  d.depth = dims[2];
  d.storageMode = MTLStorageModePrivate;
  d.usage = MTLTextureUsageShaderRead | (writable ? MTLTextureUsageShaderWrite : 0);
  return [dev newTextureWithDescriptor:d];
}

static void vol_open_grid(CfxVolume *v, id<MTLDevice> dev, const char *scene) {
  NSString *path = v->path;
  if (![NSFileManager.defaultManager fileExistsAtPath:path])
    vol_fail(scene, v->line, [@"volume file does not exist: " stringByAppendingString:path]);
  v->map = cfx_map(path);
  const CfxvHeader *h = v->h = (const CfxvHeader *)v->map.bytes;
  if (memcmp(h->magic, "CFXV0001", 8) || h->version != 1) cfx_fail(path, @"not a CFXV0001 version 1 volume");
  if (!(h->flags & CFXV_F16_DENSITY)) cfx_fail(path, @"flags bit 0 (f16 density) must be set");
  if (h->flags & ~7u) cfx_fail(path, @"unknown CFXV0001 flags (bits 0-2 are defined)");
  if (!h->nx || !h->ny || !h->nz || h->nx > 2048 || h->ny > 2048 || h->nz > 2048)
    cfx_fail(path, @"grid dimensions must be 1..2048");
  if (!h->frameCount || !h->fpsNum || !h->fpsDen) cfx_fail(path, @"volume has no frames or frame rate");
  for (int k = 0; k < 3; ++k)
    if (!(h->aabbMax[k] > h->aabbMin[k]) || !isfinite(h->aabbMin[k]) || !isfinite(h->aabbMax[k]))
      cfx_fail(path, @"aabb_max must exceed aabb_min on every axis");
  v->voxelBytes = (h->flags & CFXV_TEMPERATURE) ? 4u : 2u;
  v->frameBytes = (size_t)h->nx * h->ny * h->nz * v->voxelBytes;
  if (!cfx_range(64, h->frameCount, v->frameBytes, v->map.size))
    cfx_fail(path, [NSString stringWithFormat:@"%u frames of %ux%ux%u voxels do not fit in the file",
                    h->frameCount, h->nx, h->ny, h->nz]);
  v->fps = (double)h->fpsNum / (double)h->fpsDen;
  v->dims[0] = h->nx; v->dims[1] = h->ny; v->dims[2] = h->nz;
  BOOL zUp = v->up >= 0 ? v->up == 0 : (h->flags & CFXV_Z_UP) != 0;
  // World (Z-up) -> file frame: identity, or the inverse of (x, y, z) -> (x, -z, y).
  const float ident[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  const float fromYUp[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
  vol_set_grid_map(v, zUp ? ident : fromYUp, v->offset, h->aabbMin, h->aabbMax);
  v->file = [dev newBufferWithBytesNoCopy:(void *)v->map.bytes length:v->map.mapped
                                  options:MTLResourceStorageModeShared deallocator:nil];
  if (!v->file) {
    fprintf(stderr, "cleverfx-rt: %s: Metal refused the mapped volume; copying it once\n", path.fileSystemRepresentation);
    v->file = [dev newBufferWithBytes:v->map.bytes length:v->map.size options:MTLResourceStorageModeShared];
  }
  MTLPixelFormat format = v->voxelBytes == 4 ? MTLPixelFormatRG16Float : MTLPixelFormatR16Float;
  for (int k = 0; k < 2; ++k) v->tex[k] = vol_texture(dev, format, v->dims, NO);
  if (!v->file || !v->tex[0] || !v->tex[1]) cfx_fail(path, @"could not allocate volume textures");
}

// The puff field's grid covers every puff over its visible life (four e-foldings).
static void vol_open_puffs(CfxVolume *v, id<MTLDevice> dev) {
  const DustPuff *p = v->puffList.bytes;
  uint32_t n = (uint32_t)(v->puffList.length / sizeof(DustPuff));
  float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY}, ground = INFINITY;
  for (uint32_t i = 0; i < n; ++i) {
    float life = fmaxf(p[i].shape[3], 0.05f), r0 = p[i].shape[0];
    for (int s = 0; s <= 8; ++s) {
      float age = life * 4.0f * s / 8.0f;
      float r = r0 * (0.3f + 0.7f * (1 - expf(-age * 4))) * (1 + p[i].shape[2] * fminf(age / life, 3.0f));
      float c[3] = {p[i].pos[0] + p[i].drift[0] * age, p[i].pos[1] + p[i].drift[1] * age,
                    p[i].pos[2] + p[i].drift[3] * life * (1 - expf(-age / life)) + 0.45f * r};
      float reach = 1.6f * r * 1.15f;
      for (int k = 0; k < 3; ++k) {
        lo[k] = fminf(lo[k], c[k] - reach);
        hi[k] = fmaxf(hi[k], c[k] + reach);
      }
    }
    ground = fminf(ground, p[i].pos[2]);
  }
  lo[2] = fmaxf(lo[2], ground - 0.5f); // dust kicked off a surface never sinks far below it
  float longest = fmaxf(hi[0] - lo[0], fmaxf(hi[1] - lo[1], hi[2] - lo[2]));
  float step = longest / (float)v->res;
  for (int k = 0; k < 3; ++k) {
    v->dims[k] = MAX(8u, MIN(256u, (uint32_t)ceilf((hi[k] - lo[k]) / step)));
    hi[k] = lo[k] + v->dims[k] * step;
    v->bakeOrigin[k] = lo[k];
  }
  v->bakeStep = step;
  const float ident[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  const float zero[3] = {0, 0, 0};
  vol_set_grid_map(v, ident, zero, lo, hi);
  v->tex[0] = v->tex[1] = vol_texture(dev, MTLPixelFormatR16Float, v->dims, YES);
  if (!v->tex[0]) die("could not allocate the dust puff grid");
}

static void volume_load(VolumeSet *set, id<MTLDevice> dev, const char *scene) {
  if (!set->count) return;
  NSError *error = nil;
  id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:cfx_metallib_path(@"cleverfx_volume.metallib")] error:&error];
  id<MTLFunction> major = [lib newFunctionWithName:@"cfx_volume_majorant"];
  id<MTLFunction> bake = [lib newFunctionWithName:@"cfx_volume_bake_puffs"];
  set->majorantPso = major ? [dev newComputePipelineStateWithFunction:major error:&error] : nil;
  set->bakePso = bake ? [dev newComputePipelineStateWithFunction:bake error:&error] : nil;
  if (!set->majorantPso || !set->bakePso) die(error.localizedDescription.UTF8String ?: "could not load cleverfx_volume.metallib");
  uint32_t cells = 0;
  for (uint32_t i = 0; i < set->count; ++i) {
    CfxVolume *v = &set->items[i];
    if (v->puffs) vol_open_puffs(v, dev);
    else vol_open_grid(v, dev, scene);
    v->majorantBase = cells;
    cells += v->cells[0] * v->cells[1] * v->cells[2];
  }
  set->majorantCount = cells;
  set->majorant = [dev newBufferWithLength:MAX(cells, 1u) * sizeof(float) options:MTLResourceStorageModePrivate];
  for (int k = 0; k < 3; ++k)
    set->puffRing[k] = [dev newBufferWithLength:VOL_PUFF_MAX * sizeof(DustPuff) options:MTLResourceStorageModeShared];
  if (!set->majorant || !set->puffRing[2]) die("could not allocate volume buffers");
}

static void vol_encode_majorant(VolumeSet *set, CfxVolume *v, id<MTLComputeCommandEncoder> enc, BOOL twoFrames) {
  VolumeMajorantParams mp = {{v->dims[0], v->dims[1], v->dims[2], v->majorantBase},
                             {v->cells[0], v->cells[1], v->cells[2], twoFrames ? 1u : 0u}, {v->density}};
  [enc setComputePipelineState:set->majorantPso];
  [enc setTexture:v->tex[0] atIndex:0];
  [enc setTexture:v->tex[1] atIndex:1];
  [enc setBytes:&mp length:sizeof(mp) atIndex:0];
  [enc setBuffer:set->majorant offset:0 atIndex:1];
  [enc dispatchThreads:MTLSizeMake(v->cells[0], v->cells[1], v->cells[2]) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
}

static void vol_blit(VolumeSet *set, CfxVolume *v, id<MTLBlitCommandEncoder> blit, int slot, int64_t frame) {
  const CfxvHeader *h = v->h;
  [blit copyFromBuffer:v->file
          sourceOffset:64u + (NSUInteger)frame * v->frameBytes
     sourceBytesPerRow:(NSUInteger)h->nx * v->voxelBytes
   sourceBytesPerImage:(NSUInteger)h->nx * h->ny * v->voxelBytes
            sourceSize:MTLSizeMake(h->nx, h->ny, h->nz)
             toTexture:v->tex[slot]
      destinationSlice:0
      destinationLevel:0
     destinationOrigin:MTLOriginMake(0, 0, 0)];
  v->loaded[slot] = frame;
  set->blits++;
}

// Encode the frame's volume work into cb (before the trace) and fill set->frame.
static void volume_encode(VolumeSet *set, id<MTLCommandBuffer> cb, double filmTime) {
  VolumeUniforms *u = &set->frame;
  memset(u, 0, sizeof(*u));
  if (!set->count) return;
  u->count = set->count;
  float alpha[VOL_MAX] = {0};
  BOOL needMajorant[VOL_MAX] = {NO}, two[VOL_MAX] = {NO};
  id<MTLBlitCommandEncoder> blit = nil;
  for (uint32_t i = 0; i < set->count; ++i) {
    CfxVolume *v = &set->items[i];
    if (v->puffs) { needMajorant[i] = YES; continue; }
    double x = (filmTime - v->start) * v->speed * v->fps, last = v->h->frameCount - 1.0;
    x = x < 0 ? 0 : x > last ? last : x;
    int64_t f0 = (int64_t)floor(x), f1 = MIN(f0 + 1, (int64_t)last);
    alpha[i] = f1 == f0 ? 0.0f : (float)(x - f0);
    if (v->loaded[0] != f0 && v->loaded[1] == f0) { // the old B becomes A: one copy per frame
      id<MTLTexture> t = v->tex[0]; v->tex[0] = v->tex[1]; v->tex[1] = t;
      int64_t l = v->loaded[0]; v->loaded[0] = v->loaded[1]; v->loaded[1] = l;
      v->majorantValid = NO;
    }
    if (v->loaded[0] != f0 || (alpha[i] > 0 && v->loaded[1] != f1)) {
      if (!blit) { blit = [cb blitCommandEncoder]; blit.label = @"CleverFX .cfxvol frames"; }
      if (v->loaded[0] != f0) vol_blit(set, v, blit, 0, f0);
      if (alpha[i] > 0 && v->loaded[1] != f1) vol_blit(set, v, blit, 1, f1);
      v->majorantValid = NO;
    }
    two[i] = alpha[i] > 0;
    if (!v->majorantValid || two[i] != v->majorantTwo) needMajorant[i] = YES;
  }
  if (blit) [blit endEncoding];
  id<MTLComputeCommandEncoder> enc = nil;
  for (uint32_t i = 0; i < set->count; ++i) {
    CfxVolume *v = &set->items[i];
    if (!needMajorant[i]) continue;
    if (!enc) { enc = [cb computeCommandEncoder]; enc.label = @"CleverFX volume prep"; }
    if (v->puffs) {
      // Only the puffs alive at this film time are baked.
      const DustPuff *all = v->puffList.bytes;
      uint32_t n = (uint32_t)(v->puffList.length / sizeof(DustPuff)), active = 0;
      id<MTLBuffer> ring = set->puffRing[set->ring++ % 3u];
      DustPuff *dst = ring.contents;
      for (uint32_t k = 0; k < n; ++k) {
        float age = (float)filmTime - all[k].pos[3];
        if (age > 0 && age < 5.0f * fmaxf(all[k].shape[3], 0.05f)) dst[active++] = all[k];
      }
      DustBake bake = {{v->bakeOrigin[0], v->bakeOrigin[1], v->bakeOrigin[2], (float)filmTime},
                       {v->bakeStep, v->bakeStep, v->bakeStep, v->frequency},
                       {v->dims[0], v->dims[1], v->dims[2], active}};
      [enc setComputePipelineState:set->bakePso];
      [enc setTexture:v->tex[0] atIndex:0];
      [enc setBytes:&bake length:sizeof(bake) atIndex:0];
      [enc setBuffer:ring offset:0 atIndex:1];
      [enc dispatchThreads:MTLSizeMake(v->dims[0], v->dims[1], v->dims[2]) threadsPerThreadgroup:MTLSizeMake(8, 8, 4)];
      set->bakes++;
    }
    vol_encode_majorant(set, v, enc, two[i]);
    v->majorantValid = YES;
    v->majorantTwo = two[i];
  }
  if (enc) [enc endEncoding];
  for (uint32_t i = 0; i < set->count; ++i) {
    CfxVolume *v = &set->items[i];
    VolumeGrid *g = &u->grid[i];
    for (int k = 0; k < 3; ++k) for (int j = 0; j < 4; ++j) g->toGrid[k][j] = v->toGrid[k * 4 + j];
    memcpy(g->boundsMin, v->bmin, sizeof(v->bmin));
    memcpy(g->boundsMax, v->bmax, sizeof(v->bmax));
    g->boundsMin[3] = alpha[i];
    g->boundsMax[3] = v->density;
    memcpy(g->albedo, v->albedo, sizeof(v->albedo));
    g->albedo[3] = v->g;
    for (int k = 0; k < 3; ++k) { g->dims[k] = (float)v->dims[k]; g->cells[k] = v->cells[k]; }
    g->dims[3] = v->ms;
    g->cells[3] = v->majorantBase;
    g->voxel[0] = v->voxel;
    g->voxel[1] = v->puffs ? 1.0f : 0.0f;
  }
}

static id<MTLTexture> g_vol_dummy_tex;
static id<MTLBuffer> g_vol_dummy_buf;

// Bind the frame's volume uniforms, majorants and textures (1-voxel stand-ins without volumes:
// every optics kernel declares them).
static void bind_volumes(id<MTLComputeCommandEncoder> enc, const VolumeSet *set, const VolumeUniforms *u) {
  static const VolumeUniforms none = {0};
  if (!g_vol_dummy_tex) {
    uint32_t one[3] = {1, 1, 1};
    g_vol_dummy_tex = vol_texture(enc.device, MTLPixelFormatR16Float, one, NO);
    g_vol_dummy_buf = [enc.device newBufferWithLength:16 options:MTLResourceStorageModePrivate];
  }
  BOOL live = set && set->count;
  [enc setBytes:live ? u : &none length:sizeof(VolumeUniforms) atIndex:VOL_UNIFORMS_SLOT];
  [enc setBuffer:live ? set->majorant : g_vol_dummy_buf offset:0 atIndex:VOL_MAJORANT_SLOT];
  for (uint32_t i = 0; i < VOL_MAX; ++i)
    for (uint32_t k = 0; k < 2; ++k)
      [enc setTexture:live && i < set->count ? set->items[i].tex[k] : g_vol_dummy_tex
              atIndex:VOL_TEXTURE_BASE + 2 * i + k];
}

static int vol_cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

// CFX_VOLUME_BENCH=1: time the per-frame volume preparation (frame blits, puff bake, majorants)
// alone, one command buffer per film frame, before the film renders.
static void volume_bench(VolumeSet *set, id<MTLDevice> dev, uint32_t fps, uint32_t frames) {
  id<MTLCommandQueue> q = [dev newCommandQueue];
  uint32_t n = MAX(frames, 2u);
  double *ms = calloc(n, sizeof(double)), sum = 0;
  for (uint32_t k = 0; k < n; ++k) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    volume_encode(set, cb, (double)k / (double)MAX(fps, 1u));
    [cb commit];
    [cb waitUntilCompleted];
    ms[k] = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
    sum += ms[k];
  }
  qsort(ms, n, sizeof(double), vol_cmp_double);
  fprintf(stderr, "cleverfx-rt: volume prep over %u frames (GPU ms/frame): mean %.3f  median %.3f  p95 %.3f  max %.3f"
          "  (%llu frame blits, %llu puff bakes)\n", n, sum / n, ms[n / 2], ms[(n * 95) / 100], ms[n - 1],
          set->blits, set->bakes);
  free(ms);
  for (uint32_t i = 0; i < set->count; ++i) {
    set->items[i].loaded[0] = set->items[i].loaded[1] = -1;
    set->items[i].majorantValid = NO;
  }
  set->blits = set->bakes = 0;
}
