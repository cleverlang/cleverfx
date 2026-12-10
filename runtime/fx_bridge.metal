// Thin Metal 4 adapter shaders bridging CleverLang's GPU path-tracer buffers directly into:
//   1. MetalFX Temporal Denoised Scaler textures (zero CPU copies)
//   2. Zero-copy Metal OIDN 2.5 buffers via oidnNewSharedBufferFromMetal (zero CPU copies)
//   3. IOSurface CVPixelBuffer BGRA8 textures for VideoToolbox Hardware HEVC (zero CPU copies)
#include <metal_stdlib>
using namespace metal;

struct PackParams {
  uint w;
  uint h;
  float invSpp;
  float nearPlane;
  float exposure;
};

static inline uint pixelToTileIdx(uint x, uint y, uint w, uint h) {
  if ((w % 8u) == 0u && (h % 4u) == 0u) {
    uint tw = w / 8u;
    uint t = (y / 4u) * tw + (x / 8u);
    uint k = (y & 3u) * 8u + (x & 7u);
    return t * 32u + k;
  }
  return y * w + x;
}

// Pack CleverLang's tiled radiance + 16-float G-buffer -> private MetalFX textures
kernel void cleverfx_pack_mfx(
    device const float* tiledAcc [[buffer(0)]],
    device const float* gbuf     [[buffer(1)]],
    constant PackParams& p       [[buffer(2)]],
    texture2d<half, access::write>  texColor   [[texture(0)]],
    texture2d<float, access::write> texDepth   [[texture(1)]],
    texture2d<half, access::write>  texMotion  [[texture(2)]],
    texture2d<half, access::write>  texDiffAlb [[texture(3)]],
    texture2d<half, access::write>  texSpecAlb [[texture(4)]],
    texture2d<half, access::write>  texNormal  [[texture(5)]],
    texture2d<half, access::write>  texRough   [[texture(6)]],
    texture2d<half, access::write>  texReact   [[texture(7)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint ti = pixelToTileIdx(gid.x, gid.y, p.w, p.h) * 3u;
  float3 col = float3(tiledAcc[ti], tiledAcc[ti + 1u], tiledAcc[ti + 2u]) * p.invSpp;
  col = clamp(col, float3(0.0f), float3(60000.0f));
  texColor.write(half4(half3(col), half(1.0h)), gid);

  uint gi = (gid.y * p.w + gid.x) * 16u;
  float3 diffA = float3(gbuf[gi + 0u], gbuf[gi + 1u], gbuf[gi + 2u]);
  float3 specA = float3(gbuf[gi + 3u], gbuf[gi + 4u], gbuf[gi + 5u]);
  float3 nrm   = float3(gbuf[gi + 6u], gbuf[gi + 7u], gbuf[gi + 8u]);
  float rough  = clamp(gbuf[gi + 9u], 0.0f, 1.0f);
  float depthZ = gbuf[gi + 10u];
  float2 mv    = float2(gbuf[gi + 11u], gbuf[gi + 12u]);
  float react  = clamp(gbuf[gi + 14u], 0.0f, 1.0f);
  float hitF   = gbuf[gi + 15u];

  float revZ = (hitF > 0.5f && depthZ > 1e-4f) ? clamp(p.nearPlane / depthZ, 0.0f, 1.0f) : 0.0f;

  texDepth.write(float4(revZ, 0.0f, 0.0f, 1.0f), gid);
  texMotion.write(half4(half2(mv), 0.0h, 0.0h), gid);
  texDiffAlb.write(half4(half3(clamp(diffA, 0.0f, 1.0f)), 1.0h), gid);
  texSpecAlb.write(half4(half3(clamp(specA, 0.0f, 1.0f)), 1.0h), gid);
  texNormal.write(half4(half3(nrm), 1.0h), gid);
  texRough.write(half4(half(rough), 0.0h, 0.0h, 1.0h), gid);
  texReact.write(half4(half(react), 0.0h, 0.0h, 1.0h), gid);
}

// Unpack CleverLang's tiled radiance + 4-spp AA G-buffer directly into zero-copy Metal OIDN buffers
kernel void cleverfx_unpack_oidn(
    device const float* tiledAcc [[buffer(0)]],
    device const float* gbuf     [[buffer(1)]],
    device float*       outCol   [[buffer(2)]],
    device float*       outAlb   [[buffer(3)]],
    device float*       outNrm   [[buffer(4)]],
    constant PackParams& p       [[buffer(5)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint pix = gid.y * p.w + gid.x;
  uint o = pix * 3u;
  uint ti = pixelToTileIdx(gid.x, gid.y, p.w, p.h) * 3u;
  float3 col = float3(tiledAcc[ti], tiledAcc[ti + 1u], tiledAcc[ti + 2u]) * p.invSpp;
  col = max(col, float3(0.0f));
  outCol[o + 0u] = col.x;
  outCol[o + 1u] = col.y;
  outCol[o + 2u] = col.z;

  uint gi = pix * 16u;
  float3 alb = clamp(float3(gbuf[gi + 0u] + gbuf[gi + 3u],
                            gbuf[gi + 1u] + gbuf[gi + 4u],
                            gbuf[gi + 2u] + gbuf[gi + 5u]), 0.0f, 1.0f);
  outAlb[o + 0u] = alb.x;
  outAlb[o + 1u] = alb.y;
  outAlb[o + 2u] = alb.z;

  outNrm[o + 0u] = gbuf[gi + 6u];
  outNrm[o + 1u] = gbuf[gi + 7u];
  outNrm[o + 2u] = gbuf[gi + 8u];
}

// ACES Filmic (Narkowicz) + sRGB transfer directly into BGRA8 IOSurface texture for VideoToolbox
static inline float3 aces_srgb(float3 x) {
  x = max(x, float3(0.0f));
  float3 a = clamp(x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f), 0.0f, 1.0f);
  float3 lo = a * 12.92f;
  float3 hi = 1.055f * pow(a, float3(1.0f / 2.4f)) - 0.055f;
  return select(hi, lo, a <= 0.0031308f);
}

kernel void cleverfx_tonemap_bgra(
    texture2d<half, access::read>  inHdr   [[texture(0)]],
    texture2d<half, access::write> outBgra [[texture(1)]],
    constant PackParams& p                 [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  float3 c = float3(inHdr.read(gid).rgb) * p.exposure;
  float3 s = aces_srgb(c);
  outBgra.write(half4(half3(s), 1.0h), gid);
}

struct StabParams {
  uint w;
  uint h;
  float alpha;     // temporal history weight (0 on frame 0, e.g. 0.72 on subsequent frames)
  float exposure;
};

static inline float3 rgb_to_ycocg(float3 c) {
  return float3(
     0.25f * c.r + 0.5f * c.g + 0.25f * c.b,
     0.5f  * c.r              - 0.5f  * c.b,
    -0.25f * c.r + 0.5f * c.g - 0.25f * c.b);
}

static inline float3 ycocg_to_rgb(float3 y) {
  return float3(
    y.x + y.y - y.z,
    y.x       + y.z,
    y.x - y.y - y.z);
}

// Karis reversible HDR compression so bright highlights don't distort neighborhood variance
static inline float3 karis_fwd(float3 c) {
  float l = max(c.r, max(c.g, c.b));
  return c / (1.0f + max(l, 0.0f));
}
static inline float3 karis_inv(float3 c) {
  float l = clamp(max(c.r, max(c.g, c.b)), 0.0f, 0.9999f);
  return c / (1.0f - l);
}

static inline float3 load_rgb(device const float* buf, uint w, uint h, int x, int y) {
  uint cx = (uint)clamp(x, 0, (int)w - 1);
  uint cy = (uint)clamp(y, 0, (int)h - 1);
  uint o = (cy * w + cx) * 3u;
  return max(float3(buf[o], buf[o + 1u], buf[o + 2u]), float3(0.0f));
}

// Fused Motion-Compensated YCoCg Variance-Clamped Temporal Stabilizer + ACES Filmic Tonemapper
kernel void cleverfx_temporal_tonemap(
    device const float*            curRgb  [[buffer(0)]],
    device const float*            prevRgb [[buffer(1)]],
    device const float*            gbuf    [[buffer(2)]],
    device float*                  outRgb  [[buffer(3)]],
    constant StabParams&           p       [[buffer(4)]],
    texture2d<half, access::write> outBgra [[texture(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint pix = gid.y * p.w + gid.x;
  uint o = pix * 3u;
  float3 cur = max(float3(curRgb[o], curRgb[o + 1u], curRgb[o + 2u]), float3(0.0f));
  float3 result = cur;

  if (p.alpha > 0.001f) {
    uint gi = pix * 16u;
    float mvx = gbuf[gi + 11u];
    float mvy = gbuf[gi + 12u];
    float px = (float)gid.x + mvx;
    float py = (float)gid.y + mvy;

    if (px >= 0.0f && px <= (float)(p.w - 1u) && py >= 0.0f && py <= (float)(p.h - 1u)) {
      // Bilinear sample of previous stabilized frame in Karis-compressed space (avoids highlight ringing)
      int x0 = (int)floor(px);
      int y0 = (int)floor(py);
      float fx = px - (float)x0;
      float fy = py - (float)y0;
      float3 h00 = karis_fwd(load_rgb(prevRgb, p.w, p.h, x0,     y0));
      float3 h10 = karis_fwd(load_rgb(prevRgb, p.w, p.h, x0 + 1, y0));
      float3 h01 = karis_fwd(load_rgb(prevRgb, p.w, p.h, x0,     y0 + 1));
      float3 h11 = karis_fwd(load_rgb(prevRgb, p.w, p.h, x0 + 1, y0 + 1));
      float3 histK = mix(mix(h00, h10, fx), mix(h01, h11, fx), fy);
      float3 histY = rgb_to_ycocg(histK);

      // 3x3 spatial neighborhood mean & variance in Karis-YCoCg (Salvi 2016)
      float3 m1 = float3(0.0f);
      float3 m2 = float3(0.0f);
      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          float3 sY = rgb_to_ycocg(karis_fwd(load_rgb(curRgb, p.w, p.h, (int)gid.x + dx, (int)gid.y + dy)));
          m1 += sY;
          m2 += sY * sY;
        }
      }
      float3 mu = m1 * (1.0f / 9.0f);
      float3 sig = sqrt(max(m2 * (1.0f / 9.0f) - mu * mu, float3(0.0f)));
      // Tight clamp prevents ghosting/trailing while erasing frame-to-frame OIDN boiling
      float3 lo = mu - 1.5f * sig;
      float3 hi = mu + 1.5f * sig;
      float3 clampedY = clamp(histY, lo, hi);

      float3 curY = rgb_to_ycocg(karis_fwd(cur));
      float3 blendedK = max(ycocg_to_rgb(mix(curY, clampedY, p.alpha)), float3(0.0f));
      result = karis_inv(blendedK);
    }
  }

  outRgb[o + 0u] = result.x;
  outRgb[o + 1u] = result.y;
  outRgb[o + 2u] = result.z;

  float3 s = aces_srgb(result * p.exposure);
  outBgra.write(half4(half3(s), 1.0h), gid);
}

kernel void cleverfx_tonemap_buf_bgra(
    device const float*            inRgb   [[buffer(0)]],
    texture2d<half, access::write> outBgra [[texture(0)]],
    constant PackParams& p                 [[buffer(1)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint o = (gid.y * p.w + gid.x) * 3u;
  float3 c = float3(inRgb[o], inRgb[o + 1u], inRgb[o + 2u]) * p.exposure;
  float3 s = aces_srgb(c);
  outBgra.write(half4(half3(s), 1.0h), gid);
}

// =========================================================================
// GPU Stream-Compacted Adaptive Sampling (Even/Odd Monte Carlo Error + 3x3)
// =========================================================================

struct AdaptParams {
  uint  w;
  uint  h;
  uint  nextN;
  uint  nextIsEven;
  uint  tpg;
  float threshold;
  float exposure;
};

// Zero odd accumulator, reset frame sample sum, and initialize per-pixel sample counts before pass 0 & pass 1
kernel void cleverfx_adapt_init(
    device float*       bufOdd     [[buffer(0)]],
    device uint2*       bufCounts  [[buffer(1)]],
    device atomic_uint* sumSamples [[buffer(2)]],
    constant AdaptParams& p        [[buffer(3)]],
    uint gid [[thread_position_in_grid]]) {
  if (gid == 0u) atomic_store_explicit(sumSamples, 0u, memory_order_relaxed);
  uint npix = p.w * p.h;
  if (gid >= npix) return;
  uint o = gid * 3u;
  bufOdd[o + 0u] = 0.0f;
  bufOdd[o + 1u] = 0.0f;
  bufOdd[o + 2u] = 0.0f;
  bufCounts[gid] = uint2(p.nextN, p.nextN);
}

// Pass A: Evaluate per-tile (8x4 = 32 pixels = 1 SIMD-group) perceptual + dark-aware noise.
// Writes tileFlags[tileId] = 1 if the tile still needs more samples.
kernel void cleverfx_adapt_eval_tiles(
    device const float* bufEven   [[buffer(0)]],
    device const float* bufOdd    [[buffer(1)]],
    device const uint2* bufCounts [[buffer(2)]],
    device uint*        tileFlags [[buffer(3)]],
    constant AdaptParams& p       [[buffer(4)]],
    uint gid [[thread_position_in_grid]]) {
  uint npix = p.w * p.h;
  float e = 0.0f;
  if (gid < npix) {
    uint o = gid * 3u;
    uint2 cnt = bufCounts[gid];
    float ce = max((float)cnt.x, 1.0f);
    float co = max((float)cnt.y, 1.0f);
    float3 me = float3(bufEven[o], bufEven[o + 1u], bufEven[o + 2u]) / ce;
    float3 mo = float3(bufOdd[o],  bufOdd[o + 1u],  bufOdd[o + 2u])  / co;
    // Perceptual display-space (ACES + sRGB) half-difference between independent even & odd passes
    float3 sE = aces_srgb(me * p.exposure);
    float3 sO = aces_srgb(mo * p.exposure);
    float3 dSrgb = abs(sE - sO) * 0.5f;
    float eSrgb = max(dSrgb.r, max(dSrgb.g, dSrgb.b));
    // Relative dark-aware term prevents ACES toe from hiding heavy-tailed variance in dark glass/shadows
    float3 diffLin = abs(me - mo) * p.exposure;
    float3 avgLin  = 0.5f * (me + mo) * p.exposure;
    float maxDiff  = max(diffLin.r, max(diffLin.g, diffLin.b));
    float maxAvg   = max(avgLin.r, max(avgLin.g, avgLin.b));
    float eRel     = (maxDiff * 0.25f) / sqrt(max(maxAvg, 0.0f) + 0.002f);
    e = max(eSrgb, eRel);
  }
  float tileRms = sqrt(simd_sum(e * e) * (1.0f / 32.0f));
  float tileMax = simd_max(e);
  // Combine tile RMS and peak error so localized bright/caustic pixels inside a dark tile don't stop early
  float score = max(tileRms, tileMax * 0.35f);
  if (simd_is_first() && gid < npix) {
    tileFlags[gid >> 5u] = (score > p.threshold) ? 1u : 0u;
  }
}

// Pass B: 3x3 Tile-Neighborhood Dilation + Stream Compaction (eliminates 8x4 early-stop survivor bias!)
// Keeps a tile active if it OR any of its 8 spatial neighbors needs more samples.
kernel void cleverfx_adapt_compact_tiles(
    device const uint*  tileFlags   [[buffer(0)]],
    device uint2*       bufCounts   [[buffer(1)]],
    device uint*        activeTiles [[buffer(2)]],
    device atomic_uint* indirectBuf [[buffer(3)]],
    constant AdaptParams& p         [[buffer(4)]],
    uint gid [[thread_position_in_grid]]) {
  uint npix = p.w * p.h;
  bool keep = false;
  if (gid < npix) {
    uint tileId = gid >> 5u;
    if ((p.w % 8u) == 0u && (p.h % 4u) == 0u) {
      uint tw = p.w / 8u;
      uint th = p.h / 4u;
      int tx = (int)(tileId % tw);
      int ty = (int)(tileId / tw);
      uint anyFlag = 0u;
      for (int dy = -1; dy <= 1; dy++) {
        int ny = clamp(ty + dy, 0, (int)th - 1);
        for (int dx = -1; dx <= 1; dx++) {
          int nx = clamp(tx + dx, 0, (int)tw - 1);
          anyFlag |= tileFlags[(uint)ny * tw + (uint)nx];
        }
      }
      keep = (anyFlag != 0u);
    } else {
      keep = (tileFlags[tileId] != 0u);
    }
  }
  if (keep) {
    if (simd_is_first()) {
      uint slot = atomic_fetch_add_explicit(&indirectBuf[3], 1u, memory_order_relaxed);
      activeTiles[slot] = gid >> 5u;
    }
    uint2 cnt = bufCounts[gid];
    if (p.nextIsEven != 0u) cnt.x += p.nextN;
    else                    cnt.y += p.nextN;
    bufCounts[gid] = cnt;
  }
}

// Reset indirect active tile count to 0 before compaction, OR finalize indirect threadgroups
kernel void cleverfx_adapt_set_indirect(
    device uint* indirectBuf [[buffer(0)]],
    constant AdaptParams& p  [[buffer(1)]],
    uint gid [[thread_position_in_grid]]) {
  if (gid > 0u) return;
  if (p.nextIsEven == 2u) {
    uint nTiles = indirectBuf[3];
    uint nThreads = nTiles * 32u;
    indirectBuf[0] = (nThreads + p.tpg - 1u) / p.tpg;
    indirectBuf[1] = 1u;
    indirectBuf[2] = 1u;
    indirectBuf[3] = nThreads;
  } else {
    indirectBuf[0] = 0u;
    indirectBuf[1] = 1u;
    indirectBuf[2] = 1u;
    indirectBuf[3] = p.nextN;
  }
}

// Resolve per-pixel adaptive average into bufAcc so OIDN / MetalFX unpack with invSpp = 1.0!
kernel void cleverfx_adapt_resolve(
    device float*       bufEven   [[buffer(0)]],
    device const float* bufOdd    [[buffer(1)]],
    device const uint2* bufCounts [[buffer(2)]],
    device atomic_uint* sumSamples [[buffer(3)]],
    constant AdaptParams& p       [[buffer(4)]],
    uint gid [[thread_position_in_grid]]) {
  uint npix = p.w * p.h;
  uint csum = 0u;
  if (gid < npix) {
    uint2 cnt = bufCounts[gid];
    csum = cnt.x + cnt.y;
    float inv = 1.0f / max((float)csum, 1.0f);
    uint o = gid * 3u;
    bufEven[o + 0u] = (bufEven[o + 0u] + bufOdd[o + 0u]) * inv;
    bufEven[o + 1u] = (bufEven[o + 1u] + bufOdd[o + 1u]) * inv;
    bufEven[o + 2u] = (bufEven[o + 2u] + bufOdd[o + 2u]) * inv;
  }
  uint gsum = simd_sum(csum);
  if (simd_is_first() && gsum > 0u) {
    atomic_fetch_add_explicit(sumSamples, gsum, memory_order_relaxed);
  }
}

// ── film grade (--grade film): the finishing pass of the gpu-rt film (cleverlang .../gpu-rt/finish.mjs) on the GPU.
// Glare from a quarter-resolution copy of the highlights (soft bloom + a faint horizontal anamorphic streak),
// vignette, +6% saturation, ACES filmic, sRGB, and a little triangular grain.
struct GradeParams {
  uint w, h;      // full resolution
  uint w4, h4;    // quarter resolution
  float exposure;
  uint radius;    // box-blur radius (quarter-res pixels)
  uint horizontal;
  uint seed;
};

kernel void cleverfx_glare_down(
    device const float* rgb [[buffer(0)]],
    device float* outQ      [[buffer(1)]],
    constant GradeParams& p [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w4 || gid.y >= p.h4) return;
  float3 s = float3(0.0f);
  for (uint dy = 0; dy < 4u; dy++)
    for (uint dx = 0; dx < 4u; dx++) {
      uint o = ((gid.y * 4u + dy) * p.w + gid.x * 4u + dx) * 3u;
      s += float3(rgb[o], rgb[o + 1u], rgb[o + 2u]);
    }
  float3 a = s * (p.exposure / 16.0f);
  float m = max(a.x, max(a.y, a.z));
  float k = m > 1.1f ? min((m - 1.1f) / m, 1.0f) : 0.0f;
  uint q = (gid.y * p.w4 + gid.x) * 3u;
  outQ[q] = a.x * k; outQ[q + 1u] = a.y * k; outQ[q + 2u] = a.z * k;
}

// one box blur of radius r along x or y, edges clamped
kernel void cleverfx_box_blur(
    device const float* src [[buffer(0)]],
    device float* dst       [[buffer(1)]],
    constant GradeParams& p [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w4 || gid.y >= p.h4) return;
  int r = (int)p.radius;
  float3 s = float3(0.0f);
  for (int t = -r; t <= r; t++) {
    int x = p.horizontal ? clamp((int)gid.x + t, 0, (int)p.w4 - 1) : (int)gid.x;
    int y = p.horizontal ? (int)gid.y : clamp((int)gid.y + t, 0, (int)p.h4 - 1);
    uint o = ((uint)y * p.w4 + (uint)x) * 3u;
    s += float3(src[o], src[o + 1u], src[o + 2u]);
  }
  s /= (float)(2 * r + 1);
  uint q = (gid.y * p.w4 + gid.x) * 3u;
  dst[q] = s.x; dst[q + 1u] = s.y; dst[q + 2u] = s.z;
}

static inline float grade_rand(uint x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return (float)(x >> 8) * (1.0f / 16777216.0f);
}

kernel void cleverfx_grade_film(
    device const float* rgb    [[buffer(0)]],
    device const float* bloom  [[buffer(1)]],
    device const float* streak [[buffer(2)]],
    constant GradeParams& p    [[buffer(3)]],
    texture2d<half, access::write> outBgra [[texture(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint o = (gid.y * p.w + gid.x) * 3u;
  uint g = (min(gid.y >> 2, p.h4 - 1u) * p.w4 + min(gid.x >> 2, p.w4 - 1u)) * 3u;
  float qx = (float)gid.x / (float)p.w - 0.5f, qy = (float)gid.y / (float)p.h - 0.5f;
  float vig = 1.0f - 0.42f * (qx * qx + qy * qy) * 1.6f;
  float3 c = float3(rgb[o], rgb[o + 1u], rgb[o + 2u]) * p.exposure;
  c += float3(bloom[g], bloom[g + 1u], bloom[g + 2u]) * 0.22f + float3(streak[g], streak[g + 1u], streak[g + 2u]) * 0.14f;
  c *= vig;
  float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
  c = l + (c - l) * 1.06f;
  uint h = (gid.y * p.w + gid.x) * 2u + p.seed * 0x9e3779b9u;
  float n = (grade_rand(h) + grade_rand(h + 1u) - 1.0f) * 0.022f;
  float3 s = clamp(aces_srgb(c) + n, 0.0f, 1.0f);
  outBgra.write(half4(half3(s), 1.0h), gid);
}

// ── AgX (--grade agx | film-agx): Blender's "AgX Base sRGB" view, bit-for-bit the same formation chain.
// linear Rec.709 -> linear FilmLight E-Gamut -> lg2 allocation [-12.47393, 12.5260688117] -> 57^3 AgX_Base_sRGB
// LUT (tetrahedral, as OCIO) -> Rec.1886 2.4 power -> sRGB piecewise. The matrix is E-Gamut(XYZ) * inverse(Rec.709(XYZ))
// from Blender's config.ocio; its rows sum to one, so neutral greys stay neutral.
struct AgxParams {
  uint w, h;
  float exposure;
  uint lutSize;
};

static inline float3 agx_lut(device const float4* lut, uint n, float3 c) {
  float3 x = clamp(c, 0.0f, 1.0f) * float(n - 1u);
  uint3 b = min(uint3(floor(x)), uint3(n - 2u));
  float3 f = x - float3(b);
  uint i000 = b.x + n * (b.y + n * b.z);
  uint dx = 1u, dy = n, dz = n * n;
  float3 c000 = lut[i000].rgb, c111 = lut[i000 + dx + dy + dz].rgb;
  float3 r;
  if (f.x > f.y) {
    if (f.y > f.z) {
      r = (1.0f - f.x) * c000 + (f.x - f.y) * lut[i000 + dx].rgb + (f.y - f.z) * lut[i000 + dx + dy].rgb + f.z * c111;
    } else if (f.x > f.z) {
      r = (1.0f - f.x) * c000 + (f.x - f.z) * lut[i000 + dx].rgb + (f.z - f.y) * lut[i000 + dx + dz].rgb + f.y * c111;
    } else {
      r = (1.0f - f.z) * c000 + (f.z - f.x) * lut[i000 + dz].rgb + (f.x - f.y) * lut[i000 + dx + dz].rgb + f.y * c111;
    }
  } else {
    if (f.z > f.y) {
      r = (1.0f - f.z) * c000 + (f.z - f.y) * lut[i000 + dz].rgb + (f.y - f.x) * lut[i000 + dy + dz].rgb + f.x * c111;
    } else if (f.z > f.x) {
      r = (1.0f - f.y) * c000 + (f.y - f.z) * lut[i000 + dy].rgb + (f.z - f.x) * lut[i000 + dy + dz].rgb + f.x * c111;
    } else {
      r = (1.0f - f.y) * c000 + (f.y - f.x) * lut[i000 + dy].rgb + (f.x - f.z) * lut[i000 + dx + dy].rgb + f.z * c111;
    }
  }
  return r;
}

static inline float3 agx_srgb(float3 rgb, device const float4* lut, uint n) {
  const float3x3 toEGamut = float3x3(float3(0.559371133f, 0.076220705f, 0.065526712f),
                                     float3(0.304783347f, 0.787971770f, 0.164546755f),
                                     float3(0.135845560f, 0.135807466f, 0.769926502f));
  float3 e = toEGamut * rgb;
  const float lo = -12.47393f, span = 12.5260688117f + 12.47393f;
  float3 l = (log2(max(e, float3(1e-10f))) - lo) / span;
  float3 v = pow(max(agx_lut(lut, n, l), float3(0.0f)), float3(2.4f)); // Rec.1886 decode to display-linear
  float3 lowS = v * 12.92f;
  float3 highS = 1.055f * pow(v, float3(1.0f / 2.4f)) - 0.055f;
  return clamp(select(highS, lowS, v <= 0.0031308f), 0.0f, 1.0f);
}

kernel void cleverfx_grade_agx(
    device const float* rgb    [[buffer(0)]],
    device const float4* lut   [[buffer(1)]],
    constant AgxParams& p      [[buffer(2)]],
    texture2d<half, access::write> outBgra [[texture(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint o = (gid.y * p.w + gid.x) * 3u;
  // No clamp before the matrix: OCIO (and so Blender) carries negative components into E-Gamut.
  float3 c = float3(rgb[o], rgb[o + 1u], rgb[o + 2u]) * p.exposure;
  outBgra.write(half4(half3(agx_srgb(c, lut, p.lutSize)), 1.0h), gid);
}

// The film finish (glare, streak, vignette, saturation, grain) formed through AgX instead of ACES.
kernel void cleverfx_grade_film_agx(
    device const float* rgb    [[buffer(0)]],
    device const float* bloom  [[buffer(1)]],
    device const float* streak [[buffer(2)]],
    constant GradeParams& p    [[buffer(3)]],
    device const float4* lut   [[buffer(4)]],
    constant uint& lutSize     [[buffer(5)]],
    texture2d<half, access::write> outBgra [[texture(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint o = (gid.y * p.w + gid.x) * 3u;
  uint g = (min(gid.y >> 2, p.h4 - 1u) * p.w4 + min(gid.x >> 2, p.w4 - 1u)) * 3u;
  float qx = (float)gid.x / (float)p.w - 0.5f, qy = (float)gid.y / (float)p.h - 0.5f;
  float vig = 1.0f - 0.42f * (qx * qx + qy * qy) * 1.6f;
  float3 c = float3(rgb[o], rgb[o + 1u], rgb[o + 2u]) * p.exposure;
  c += float3(bloom[g], bloom[g + 1u], bloom[g + 2u]) * 0.22f + float3(streak[g], streak[g + 1u], streak[g + 2u]) * 0.14f;
  c *= vig;
  float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
  c = l + (c - l) * 1.06f;
  uint h = (gid.y * p.w + gid.x) * 2u + p.seed * 0x9e3779b9u;
  float n = (grade_rand(h) + grade_rand(h + 1u) - 1.0f) * 0.022f;
  float3 s = clamp(agx_srgb(c, lut, lutSize) + n, 0.0f, 1.0f);
  outBgra.write(half4(half3(s), 1.0h), gid);
}

// ---------------------------------------------------------------------------------------------
// CleverFX v2 hybrid "final" profile: object-ID pick buffer + symmetric energy-conserving à-trous.
// ---------------------------------------------------------------------------------------------
#include <metal_raytracing>
using namespace metal::raytracing;

struct PickParams {
  float4 pos, right, up, fwd;   // camera frame (xyz)
  float tx, ty, shiftX, shiftY; // tan half-angles and lens shift, as in cameraDirection
  uint w, h, mask, pad;
};

// One pinhole ray through every pixel center against the live TLAS. The instance index is the
// packed primitive index; 0xFFFF marks the sky. Feeds pick(x, y) and the à-trous ID gate.
kernel void cleverfx_pick_ids(
    instance_acceleration_structure accel [[buffer(0)]],
    constant PickParams& p                [[buffer(1)]],
    device ushort* ids                    [[buffer(2)]],
    device float* hitT                    [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  float ndx = (((float)gid.x + 0.5f) / (float)p.w) * 2.0f - 1.0f;
  float ndy = 1.0f - (((float)gid.y + 0.5f) / (float)p.h) * 2.0f;
  float3 d = p.fwd.xyz + p.right.xyz * ((ndx + p.shiftX) * p.tx) + p.up.xyz * ((ndy + p.shiftY) * p.ty);
  ray r(p.pos.xyz, normalize(d), 0.0f, INFINITY);
  intersector<instancing, triangle_data> isect;
  isect.assume_geometry_type(geometry_type::triangle);
  isect.force_opacity(forced_opacity::opaque);
  auto hit = isect.intersect(r, accel, p.mask);
  uint pix = gid.y * p.w + gid.x;
  bool found = hit.type != intersection_type::none;
  ids[pix] = found ? (ushort)min(hit.instance_id, 0xFFFEu) : (ushort)0xFFFFu;
  hitT[pix] = found ? hit.distance : -1.0f;
}

struct AtrousParams {
  float4 pos, right, up, fwd;
  float tx, ty, shiftX, shiftY;
  uint w, h, step, pad0;
  float sigmaNormal;   // exponent on dot(n, n_tap) (32)
  float roughTol;      // hard gate on |rough_p - rough_q|
  float sigmaPlane;    // plane distance, in pixel footprints
  float sigmaAlbedo;   // L1 albedo difference
  float sigmaLum;      // relative luminance difference
  float specLo, specHi; // roughness ramp: mirror-like surfaces exchange nothing
  float outlierRatio;   // firefly bound: this ratio x the second-brightest neighbor
};

struct Guide {
  float3 n, alb, P;
  float rough, lum, z, react;
  uint id;
  bool hit;
};

static inline Guide load_guide(device const float* gbuf, device const ushort* ids, device const float* hitT,
                               device const float* col, constant AtrousParams& p, uint x, uint y) {
  uint pix = y * p.w + x;
  uint gi = pix * 16u;
  Guide g;
  float3 n = float3(gbuf[gi + 6u], gbuf[gi + 7u], gbuf[gi + 8u]);
  float nl = length(n);
  g.n = nl > 1e-6f ? n / nl : float3(0.0f);
  g.alb = float3(gbuf[gi + 0u] + gbuf[gi + 3u], gbuf[gi + 1u] + gbuf[gi + 4u], gbuf[gi + 2u] + gbuf[gi + 5u]);
  g.rough = gbuf[gi + 9u];
  g.react = gbuf[gi + 14u];
  g.id = ids[pix];
  float t = hitT[pix];
  g.hit = t > 0.0f;
  float ndx = (((float)x + 0.5f) / (float)p.w) * 2.0f - 1.0f;
  float ndy = 1.0f - (((float)y + 0.5f) / (float)p.h) * 2.0f;
  float3 d = normalize(p.fwd.xyz + p.right.xyz * ((ndx + p.shiftX) * p.tx) + p.up.xyz * ((ndy + p.shiftY) * p.ty));
  g.P = p.pos.xyz + d * max(t, 0.0f);
  g.z = max(dot(g.P - p.pos.xyz, p.fwd.xyz), 1e-4f);
  uint o = pix * 3u;
  g.lum = dot(float3(col[o], col[o + 1u], col[o + 2u]), float3(0.2126f, 0.7152f, 0.0722f));
  return g;
}

// Symmetric pair weight: every term is invariant under swapping p and q, written so both
// threads of a pair evaluate bit-identical floating-point expressions.
static inline float pair_gate(thread const Guide& a, thread const Guide& b, bool outlier, constant AtrousParams& p) {
  // Only pairs that touch a firefly exchange energy: ordinary Monte Carlo noise is left exactly
  // as traced, so the downstream OIDN sees the statistics it was trained on.
  if (!outlier) return 0.0f;
  if (a.id != b.id || a.hit != b.hit) return 0.0f;
  if (!a.hit) return 0.0f; // sky: exact environment radiance, nothing to fix
  // Refractive first hits (reactive mask) show radiance from behind the surface, which its
  // own geometry cannot gate: never exchange there.
  if (a.react > 0.0f || b.react > 0.0f) return 0.0f;
  if (fabs(a.rough - b.rough) > p.roughTol) return 0.0f;
  float spec = smoothstep(p.specLo, p.specHi, a.rough) * smoothstep(p.specLo, p.specHi, b.rough);
  if (spec <= 0.0f) return 0.0f;
  float w = spec * pow(saturate(dot(a.n, b.n)), p.sigmaNormal);
  float3 dP = b.P - a.P;
  float plane = fabs(dot(a.n, dP)) + fabs(dot(b.n, dP));
  float footprint = (a.z + b.z) * p.tx / (float)p.w * (float)p.step;
  w *= exp(-plane / (p.sigmaPlane * footprint + 1e-6f));
  float3 da = fabs(a.alb - b.alb);
  w *= exp(-(da.x + da.y + da.z) / p.sigmaAlbedo);
  if (p.sigmaLum > 0.0f) w *= exp(-fabs(a.lum - b.lum) / (p.sigmaLum * (a.lum + b.lum) + 1e-4f));
  return w;
}

// One à-trous level of a spatial exchange: out_p = c_p + sum_q k(q - p) g(p, q) (c_q - c_p),
// where g is nonzero only for pairs that include a flagged firefly.
// k is the separable B3 spline without its center (sum 55/64 < 1) and g is symmetric in [0, 1],
// so each pixel's result is a convex combination and every transfer p->q is matched by q->p:
// the image total is preserved exactly (no energy created, none lost), highlights cannot darken
// on average, and the ID/roughness/normal/plane gates keep energy on its own surface.
// Firefly excess for one level. A pixel's bound is outlierRatio x the second-brightest of its
// eight neighbors at this level's step (so two-pixel spikes still count, while real highlights,
// which cover several pixels, have bright neighbors and no excess). The excess is the part of
// the pixel's color above that bound, with its hue kept.
kernel void cleverfx_firefly_excess(
    device const float* src    [[buffer(0)]],
    device float*       excess [[buffer(1)]],
    constant AtrousParams& p   [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  const float3 Y = float3(0.2126f, 0.7152f, 0.0722f);
  uint o = (gid.y * p.w + gid.x) * 3u;
  float3 c = float3(src[o], src[o + 1u], src[o + 2u]);
  float lp = dot(c, Y);
  float first = 0.0f, second = 0.0f;
  uint seen = 0u;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      if (dx == 0 && dy == 0) continue;
      int qx = (int)gid.x + dx * (int)p.step, qy = (int)gid.y + dy * (int)p.step;
      if (qx < 0 || qy < 0 || qx >= (int)p.w || qy >= (int)p.h) continue;
      uint oq = ((uint)qy * p.w + (uint)qx) * 3u;
      float lq = dot(float3(src[oq], src[oq + 1u], src[oq + 2u]), Y);
      seen++;
      if (lq > first) { second = first; first = lq; }
      else if (lq > second) second = lq;
    }
  }
  float bound = max(p.outlierRatio * second, 0.02f);
  float3 e = (seen >= 3u && lp > bound) ? c * (1.0f - bound / lp) : float3(0.0f);
  excess[o] = e.x;
  excess[o + 1u] = e.y;
  excess[o + 2u] = e.z;
}

// One à-trous level of a symmetric spatial exchange of firefly excess:
//   out_p = c_p + sum_q k(q - p) g(p, q) (e_q - e_p)
// k is the separable B3 spline without its center (sum 55/64 < 1) and g is symmetric in
// [0, 1], so every transfer p->q is matched by q->p: the image total is preserved exactly
// (no energy created, none lost) and out_p >= c_p - e_p >= 0. Only the excess above a local
// bound moves; ordinary Monte Carlo noise is left exactly as traced, so OIDN still sees the
// statistics it was trained on, and the ID/roughness/normal/plane/albedo gates keep a
// highlight's energy on its own surface. Dilated levels (1, 2, 4, 8) thin the excess out
// until it sits far below the noise floor.
kernel void cleverfx_atrous_exchange(
    device const float* src    [[buffer(0)]],
    device float*       dst    [[buffer(1)]],
    device const float* gbuf   [[buffer(2)]],
    device const ushort* ids   [[buffer(3)]],
    device const float* hitT   [[buffer(4)]],
    constant AtrousParams& p   [[buffer(5)]],
    device const float* excess [[buffer(6)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  const float h[3] = { 0.375f, 0.25f, 0.0625f };
  uint o = (gid.y * p.w + gid.x) * 3u;
  float3 cp = float3(src[o], src[o + 1u], src[o + 2u]);
  float3 ep = float3(excess[o], excess[o + 1u], excess[o + 2u]);
  bool hasP = any(ep > 0.0f);
  Guide gp;
  bool loaded = false;
  float3 flow = float3(0.0f);
  for (int dy = -2; dy <= 2; dy++) {
    for (int dx = -2; dx <= 2; dx++) {
      if (dx == 0 && dy == 0) continue;
      int qx = (int)gid.x + dx * (int)p.step;
      int qy = (int)gid.y + dy * (int)p.step;
      if (qx < 0 || qy < 0 || qx >= (int)p.w || qy >= (int)p.h) continue; // zero weight both ways
      uint oq = ((uint)qy * p.w + (uint)qx) * 3u;
      float3 eq = float3(excess[oq], excess[oq + 1u], excess[oq + 2u]);
      if (!hasP && !any(eq > 0.0f)) continue;
      if (!loaded) { gp = load_guide(gbuf, ids, hitT, src, p, gid.x, gid.y); loaded = true; }
      Guide gq = load_guide(gbuf, ids, hitT, src, p, (uint)qx, (uint)qy);
      // Evaluate the gate in a canonical pair order so both sides compute identical bits.
      bool pFirst = (gid.y < (uint)qy) || (gid.y == (uint)qy && gid.x < (uint)qx);
      float g = pFirst ? pair_gate(gp, gq, true, p) : pair_gate(gq, gp, true, p);
      float k = h[abs(dx)] * h[abs(dy)];
      flow += (k * g) * (eq - ep);
    }
  }
  float3 r = cp + flow;
  dst[o] = r.x;
  dst[o + 1u] = r.y;
  dst[o + 2u] = r.z;
}

// Energy audit: per-threadgroup partial sums of a linear RGB buffer (sum of channels).
kernel void cleverfx_sum_rgb(
    device const float* src  [[buffer(0)]],
    device float* partial    [[buffer(1)]],
    constant uint& count     [[buffer(2)]],
    uint gid [[thread_position_in_grid]],
    uint lid [[thread_position_in_threadgroup]],
    uint tgid [[threadgroup_position_in_grid]]) {
  threadgroup float scratch[256];
  float s = 0.0f;
  if (gid < count) s = src[gid * 3u] + src[gid * 3u + 1u] + src[gid * 3u + 2u];
  scratch[lid] = s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint stride = 128u; stride > 0u; stride >>= 1u) {
    if (lid < stride) scratch[lid] += scratch[lid + stride];
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  if (lid == 0u) partial[tgid] = scratch[0];
}

// ── CIE XYZ denoising space (spectral scenes) ────────────────────────────────────────────
// Dispersion carries Rec.709 weights with negative lobes for hues outside the gamut, so the
// averaged radiance of a saturated caustic can have a negative channel. Clamping it in RGB
// before OIDN would bleach the hue. These kernels hand OIDN white-normalized CIE XYZ instead
// (a positive cone that contains every physical spectrum) and return to linear Rec.709 after
// it; the only positive clamp in RGB is the tonemapper's at output.
constant float3x3 REC709_TO_XYZN = float3x3(   // columns; rows of XYZ scaled by 1/D65 white
    float3(0.4124564f / 0.95047f, 0.2126729f, 0.0193339f / 1.08883f),
    float3(0.3575761f / 0.95047f, 0.7151522f, 0.1191920f / 1.08883f),
    float3(0.1804375f / 0.95047f, 0.0721750f, 0.9503041f / 1.08883f));
constant float3x3 XYZN_TO_REC709 = float3x3(
    float3(3.2404542f * 0.95047f, -0.9692660f * 0.95047f, 0.0556434f * 0.95047f),
    float3(-1.5371385f, 1.8760108f, -0.2040259f),
    float3(-0.4985314f * 1.08883f, 0.0415560f * 1.08883f, 1.0572252f * 1.08883f));

kernel void cleverfx_unpack_oidn_xyz(
    device const float* tiledAcc [[buffer(0)]],
    device const float* gbuf     [[buffer(1)]],
    device float*       outCol   [[buffer(2)]],
    device float*       outAlb   [[buffer(3)]],
    device float*       outNrm   [[buffer(4)]],
    constant PackParams& p       [[buffer(5)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.w || gid.y >= p.h) return;
  uint pix = gid.y * p.w + gid.x;
  uint o = pix * 3u;
  uint ti = pixelToTileIdx(gid.x, gid.y, p.w, p.h) * 3u;
  float3 col = float3(tiledAcc[ti], tiledAcc[ti + 1u], tiledAcc[ti + 2u]) * p.invSpp;
  // Guard only against NaN and the noise floor below zero luminance-space; every physical
  // spectrum is non-negative in XYZ, so this keeps out-of-gamut Rec.709 hues intact.
  float3 xyz = REC709_TO_XYZN * col;
  xyz = select(max(xyz, float3(0.0f)), float3(0.0f), isnan(xyz));
  outCol[o + 0u] = xyz.x;
  outCol[o + 1u] = xyz.y;
  outCol[o + 2u] = xyz.z;

  uint gi = pix * 16u;
  float3 alb = clamp(float3(gbuf[gi + 0u] + gbuf[gi + 3u],
                            gbuf[gi + 1u] + gbuf[gi + 4u],
                            gbuf[gi + 2u] + gbuf[gi + 5u]), 0.0f, 1.0f);
  alb = clamp(REC709_TO_XYZN * alb, 0.0f, 1.0f);
  outAlb[o + 0u] = alb.x;
  outAlb[o + 1u] = alb.y;
  outAlb[o + 2u] = alb.z;

  outNrm[o + 0u] = gbuf[gi + 6u];
  outNrm[o + 1u] = gbuf[gi + 7u];
  outNrm[o + 2u] = gbuf[gi + 8u];
}

// In place, after OIDN: white-normalized XYZ back to linear Rec.709 (unclamped).
kernel void cleverfx_xyz_to_rec709(
    device float* rgb [[buffer(0)]],
    constant uint2& size [[buffer(1)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= size.x || gid.y >= size.y) return;
  uint o = (gid.y * size.x + gid.x) * 3u;
  float3 c = XYZN_TO_REC709 * float3(rgb[o], rgb[o + 1u], rgb[o + 2u]);
  rgb[o] = c.x;
  rgb[o + 1u] = c.y;
  rgb[o + 2u] = c.z;
}

// ── 2D overlay composite ─────────────────────────────────────────────────────────────────
// One full-screen triangle, scissored to the drawn area. The layer texture is premultiplied
// BGRA8 written by CoreGraphics; fixed-function blending does "over".
struct OverlayVertex { float4 position [[position]]; };

vertex OverlayVertex cleverfx_overlay_vertex(uint vid [[vertex_id]]) {
  float2 uv = float2((vid << 1) & 2, vid & 2);
  return { float4(uv * 2.0f - 1.0f, 0.0f, 1.0f) };
}

fragment half4 cleverfx_overlay_fragment(OverlayVertex in [[stage_in]],
                                         texture2d<half, access::read> layer [[texture(0)]]) {
  return layer.read(uint2(in.position.xy));
}
