/* CleverFX v2 render profiles: fast | final | path.
 *
 *   fast   1 spp, bounces capped to 1 diffuse / 1 glossy / 4 transmission / 4 total, fast OIDN:
 *          interactive previs.
 *   final  4-8 spp of the full path tracer (the scene's own bounce budget), adaptive sampling
 *          off, high-quality zero-copy Metal OIDN. Two opt-in stages implement the v2 hybrid
 *          as specified: --bounce-cap D,G (1-bounce secondary rays) and --atrous N, the
 *          symmetric, exactly energy-conserving firefly-excess exchange in fx_bridge.metal,
 *          gated by object ID, roughness, dot(n, n_tap)^32, plane distance and albedo.
 *          Both are off by default: against 128-spp references they lowered PSNR (the cap
 *          removes energy; any spatial pre-filter makes OIDN keep correlated noise as detail).
 *          See BENCH_SESSION_FINAL.md.
 *   path   the unbiased path tracer, unchanged (reference / high spp).
 */
#pragma once

typedef enum { PROFILE_PATH = 0, PROFILE_FAST = 1, PROFILE_FINAL = 2 } RenderProfile;

static RenderProfile profile_parse(const char *name) {
  if (!strcmp(name, "path")) return PROFILE_PATH;
  if (!strcmp(name, "fast")) return PROFILE_FAST;
  if (!strcmp(name, "final")) return PROFILE_FINAL;
  die("--profile must be fast, final or path");
  return PROFILE_PATH;
}

static const char *profile_name(RenderProfile p) {
  return p == PROFILE_FAST ? "fast" : p == PROFILE_FINAL ? "final" : "path";
}

// Scene header words 30..33 hold the diffuse, glossy, transmission and total bounce limits
// (uint32). A cap only lowers a limit; UINT32_MAX keeps the scene's value.
typedef struct { uint32_t diffuse, glossy, transmission, total; } BounceCap;

static const BounceCap BOUNCE_KEEP = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };

static BounceCap profile_default_cap(RenderProfile p) {
  if (p == PROFILE_FAST) return (BounceCap){ 1u, 1u, 4u, 4u };
  return BOUNCE_KEEP;
}

static void profile_cap_bounces(uint32_t *scene, BounceCap cap) {
  const uint32_t c[4] = { cap.diffuse, cap.glossy, cap.transmission, cap.total };
  for (int i = 0; i < 4; i++) if (scene[30 + i] > c[i]) scene[30 + i] = c[i];
}

// "D,G" or "D,G,T,TOTAL"
static BounceCap profile_parse_cap(const char *text) {
  BounceCap cap = BOUNCE_KEEP;
  int n = sscanf(text, "%u,%u,%u,%u", &cap.diffuse, &cap.glossy, &cap.transmission, &cap.total);
  if (n != 2 && n != 4) die("--bounce-cap needs D,G or D,G,T,TOTAL");
  return cap;
}

typedef struct {
  float pos[4], right[4], up[4], fwd[4];
  float tx, ty, shiftX, shiftY;
  uint32_t w, h, mask, pad;
} PickParams;

typedef struct {
  float pos[4], right[4], up[4], fwd[4];
  float tx, ty, shiftX, shiftY;
  uint32_t w, h, step, pad0;
  float sigmaNormal, roughTol, sigmaPlane, sigmaAlbedo, sigmaLum, specLo, specHi, outlierRatio;
} AtrousParams;

typedef struct {
  id<MTLComputePipelineState> pick, atrous, sum, flagsPso;
  id<MTLBuffer> ids, hitT, tmp, excess, partial[2];
  uint32_t w, h, levels;
  AtrousParams tune;
} HybridFx;

static float env_float(const char *name, float fallback) {
  const char *v = getenv(name);
  return v && *v ? (float)atof(v) : fallback;
}

static HybridFx hybrid_make(id<MTLDevice> dev, uint32_t w, uint32_t h, uint32_t levels) {
  HybridFx fx = {0};
  NSString *lib = @"out/build/cleverfx_fx_bridge.metallib";
  fx.pick = load_pso(dev, lib, @"cleverfx_pick_ids");
  fx.atrous = load_pso(dev, lib, @"cleverfx_atrous_exchange");
  fx.sum = load_pso(dev, lib, @"cleverfx_sum_rgb");
  fx.flagsPso = load_pso(dev, lib, @"cleverfx_firefly_excess");
  size_t npix = (size_t)w * h;
  fx.ids = [dev newBufferWithLength:npix * sizeof(uint16_t) options:MTLResourceStorageModeShared];
  fx.hitT = [dev newBufferWithLength:npix * sizeof(float) options:MTLResourceStorageModePrivate];
  fx.tmp = [dev newBufferWithLength:npix * 3 * sizeof(float) options:MTLResourceStorageModePrivate];
  fx.excess = [dev newBufferWithLength:npix * 3 * sizeof(float) options:MTLResourceStorageModePrivate];
  for (int k = 0; k < 2; k++)
    fx.partial[k] = [dev newBufferWithLength:((npix + 255) / 256) * sizeof(float) options:MTLResourceStorageModeShared];
  if (!fx.ids || !fx.hitT || !fx.tmp || !fx.excess || !fx.partial[0] || !fx.partial[1]) die("could not allocate hybrid buffers");
  fx.w = w;
  fx.h = h;
  fx.levels = levels;
  // Defaults chosen against 128-spp references (BENCH_SESSION_FINAL.md); CFX_ATROUS_* override.
  fx.tune.sigmaNormal = env_float("CFX_ATROUS_NORMAL", 32.0f);
  fx.tune.roughTol = env_float("CFX_ATROUS_ROUGH", 0.1f);
  fx.tune.sigmaPlane = env_float("CFX_ATROUS_PLANE", 1.0f);
  fx.tune.sigmaAlbedo = env_float("CFX_ATROUS_ALBEDO", 0.1f);
  fx.tune.sigmaLum = env_float("CFX_ATROUS_LUM", 0.0f); // 0: no luminance stop (fireflies must spread)
  fx.tune.outlierRatio = env_float("CFX_ATROUS_OUTLIER", 4.0f);
  fx.tune.specLo = env_float("CFX_ATROUS_SPEC_LO", 0.02f);
  fx.tune.specHi = env_float("CFX_ATROUS_SPEC_HI", 0.20f);
  return fx;
}

// The camera frame as written into the scene header by write_cam_to_scene.
static void hybrid_camera(const uint32_t *sc, float pos[4], float right[4], float up[4], float fwd[4],
                          float *tx, float *ty, float *sx, float *sy) {
  for (int i = 0; i < 3; i++) {
    pos[i] = bits_f32(sc[8 + i]);
    right[i] = bits_f32(sc[11 + i]);
    up[i] = bits_f32(sc[14 + i]);
    fwd[i] = bits_f32(sc[17 + i]);
  }
  pos[3] = right[3] = up[3] = fwd[3] = 0.0f;
  *tx = bits_f32(sc[22]);
  *ty = bits_f32(sc[23]);
  *sx = bits_f32(sc[57]);
  *sy = bits_f32(sc[58]);
}

static void hybrid_encode_pick(id<MTLCommandBuffer> cb, const HybridFx *fx, id<MTLAccelerationStructure> tlas,
                               NSArray<id<MTLAccelerationStructure>> *blases, const uint32_t *sc) {
  PickParams pp = {0};
  hybrid_camera(sc, pp.pos, pp.right, pp.up, pp.fwd, &pp.tx, &pp.ty, &pp.shiftX, &pp.shiftY);
  pp.w = fx->w;
  pp.h = fx->h;
  pp.mask = 0x1u | 0x2u | 0x8u; // camera-visible instances (not F_NOCAM)
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:fx->pick];
  [enc setAccelerationStructure:tlas atBufferIndex:0];
  for (id<MTLAccelerationStructure> blas in blases) [enc useResource:blas usage:MTLResourceUsageRead];
  [enc setBytes:&pp length:sizeof(pp) atIndex:1];
  [enc setBuffer:fx->ids offset:0 atIndex:2];
  [enc setBuffer:fx->hitT offset:0 atIndex:3];
  [enc dispatchThreads:MTLSizeMake(fx->w, fx->h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [enc endEncoding];
}

static void hybrid_encode_sum(id<MTLCommandBuffer> cb, const HybridFx *fx, id<MTLBuffer> rgb, int which) {
  uint32_t count = fx->w * fx->h;
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:fx->sum];
  [enc setBuffer:rgb offset:0 atIndex:0];
  [enc setBuffer:fx->partial[which] offset:0 atIndex:1];
  [enc setBytes:&count length:sizeof(count) atIndex:2];
  [enc dispatchThreadgroups:MTLSizeMake((count + 255) / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  [enc endEncoding];
}

static double hybrid_read_sum(const HybridFx *fx, int which) {
  const float *p = fx->partial[which].contents;
  double s = 0.0;
  for (uint32_t i = 0; i < (fx->w * fx->h + 255) / 256; i++) s += p[i];
  return s;
}

// Multi-scale exchange (steps 1, 2, 4, ...) on the unpacked linear color, in place via `tmp`.
// An odd level count ends with one plain copy back so the OIDN color binding never changes.
static void hybrid_encode_atrous(id<MTLCommandBuffer> cb, const HybridFx *fx, id<MTLBuffer> color,
                                 id<MTLBuffer> gbuf, const uint32_t *sc) {
  AtrousParams ap = fx->tune;
  hybrid_camera(sc, ap.pos, ap.right, ap.up, ap.fwd, &ap.tx, &ap.ty, &ap.shiftX, &ap.shiftY);
  ap.w = fx->w;
  ap.h = fx->h;
  id<MTLBuffer> src = color, dst = fx->tmp;
  for (uint32_t level = 0; level < fx->levels; level++) {
    ap.step = 1u << level;
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:fx->flagsPso];
    [enc setBuffer:src offset:0 atIndex:0];
    [enc setBuffer:fx->excess offset:0 atIndex:1];
    [enc setBytes:&ap length:sizeof(ap) atIndex:2];
    [enc dispatchThreads:MTLSizeMake(fx->w, fx->h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc setComputePipelineState:fx->atrous];
    [enc setBuffer:src offset:0 atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBuffer:gbuf offset:0 atIndex:2];
    [enc setBuffer:fx->ids offset:0 atIndex:3];
    [enc setBuffer:fx->hitT offset:0 atIndex:4];
    [enc setBytes:&ap length:sizeof(ap) atIndex:5];
    [enc setBuffer:fx->excess offset:0 atIndex:6];
    [enc dispatchThreads:MTLSizeMake(fx->w, fx->h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
    id<MTLBuffer> t = src; src = dst; dst = t;
  }
  if (src != color) {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:color destinationOffset:0 size:(NSUInteger)fx->w * fx->h * 12u];
    [blit endEncoding];
  }
}
