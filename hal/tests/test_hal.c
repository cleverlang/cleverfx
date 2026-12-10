/* Hardware test for cfx_hal.h. One source, linked against either driver.
 *   test_hal_<backend> <shader dir> <out.png>
 * Every stage checks results against analytic or CPU-computed expectations:
 *  1. buffer round trip
 *  2. BLAS + TLAS + the CleverLang `shadowQuery` ray-query kernel (compiler metallib/SPIR-V and
 *     reflection): 48 nearest hits at distance 2, instance 1, primitive 1, analytic barycentrics,
 *     16 misses
 *  3. in-place BLAS refit (triangle moved to z = 3) and TLAS rebuild: distance 3
 *  4. 32^3 f16 volume upload/download, and the probe kernel: two-key motion TLAS, user ids,
 *     exact per-instance pixel counts at shutter 0 and 1, volume transmittance against a CPU
 *     trilinear reference, PNG
 *  5. CleverLang vertex/fragment render pass sampling a 2D texture
 *  6. MetalFX spatial upscale, 7. OIDN denoise, 8. video encode (where available)
 *  9. every handle released */
#include "cfx_hal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#ifndef SHADER_EXT
#define SHADER_EXT "metallib"
#endif

static int failures;
#define CHECK(c) do { if (!(c)) fail_at(__LINE__, #c); } while (0)
static void fail_at(int line, const char *what) {
  uint8_t msg[512];
  uint64_t n = cfx_hal_last_error(msg, sizeof msg - 1);
  msg[n < sizeof msg - 1 ? n : sizeof msg - 1] = 0;
  fprintf(stderr, "FAIL line %d: %s (hal: %s)\n", line, what, msg);
  exit(1);
}
static void expect(bool ok, const char *what) {
  printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
  failures += !ok;
}
static uint8_t *slurp(const char *dir, const char *name, uint64_t *len) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "missing %s\n", path); exit(1); }
  fseek(f, 0, SEEK_END);
  *len = (uint64_t)ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *p = malloc(*len + 1);
  if (fread(p, 1, *len, f) != *len) exit(1);
  fclose(f);
  return p;
}
static cfx_pipe load(cfx_dev dev, const char *dir, const char *stem, const char *entry) {
  char bin[256], json[256];
  snprintf(bin, sizeof bin, "%s.%s", stem, SHADER_EXT);
  snprintf(json, sizeof json, "%s.%s.json", stem, SHADER_EXT);
  uint64_t bl, jl;
  uint8_t *b = slurp(dir, bin, &bl), *j = slurp(dir, json, &jl);
  cfx_pipe p = cfx_hal_pipeline_load(dev, b, bl, j, jl, (const uint8_t *)entry, strlen(entry));
  free(b);
  free(j);
  CHECK(p);
  return p;
}
static bool bind(cfx_pipe p, const char *name, uint64_t res) {
  return cfx_hal_bind(p, (const uint8_t *)name, strlen(name), res, 0);
}
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}
static uint16_t to_half(float f) { /* round to nearest even, finite inputs */
  uint32_t x;
  memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000, e = (x >> 23) & 0xff, m = x & 0x7fffff;
  int he = (int)e - 127 + 15;
  if (he <= 0) return (uint16_t)sign;
  if (he >= 31) return (uint16_t)(sign | 0x7c00);
  uint32_t h = sign | (uint32_t)he << 10 | m >> 13, rest = m & 0x1fff;
  if (rest > 0x1000 || (rest == 0x1000 && (h & 1))) h++;
  return (uint16_t)h;
}
static float from_half(uint16_t h) {
  uint32_t e = (h >> 10) & 31, m = h & 1023;
  float v = e ? ldexpf(1.0f + m / 1024.0f, (int)e - 15) : ldexpf(m / 1024.0f, -14);
  return h & 0x8000 ? -v : v;
}
static void png_write(const char *path, const uint8_t *rgb, uint32_t w, uint32_t h) {
  size_t raw_len = (size_t)(w * 3 + 1) * h;
  uint8_t *raw = malloc(raw_len);
  for (uint32_t y = 0; y < h; y++) {
    raw[y * (w * 3 + 1)] = 0;
    memcpy(raw + y * (w * 3 + 1) + 1, rgb + (size_t)y * w * 3, w * 3);
  }
  uLongf zlen = compressBound(raw_len);
  uint8_t *z = malloc(zlen);
  compress2(z, &zlen, raw, raw_len, 9);
  FILE *f = fopen(path, "wb");
  CHECK(f);
  uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  fwrite(sig, 1, 8, f);
  uint8_t ihdr[13] = {w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, 2, 0, 0, 0};
  const char *types[3] = {"IHDR", "IDAT", "IEND"};
  const uint8_t *data[3] = {ihdr, z, NULL};
  uint32_t lens[3] = {13, (uint32_t)zlen, 0};
  for (int i = 0; i < 3; i++) {
    uint8_t be[4] = {lens[i] >> 24, lens[i] >> 16, lens[i] >> 8, lens[i]};
    fwrite(be, 1, 4, f);
    fwrite(types[i], 1, 4, f);
    if (lens[i]) fwrite(data[i], 1, lens[i], f);
    uLong crc = crc32(crc32(0, (const Bytef *)types[i], 4), data[i], lens[i]);
    uint8_t cb[4] = {crc >> 24, crc >> 16, crc >> 8, crc};
    fwrite(cb, 1, 4, f);
  }
  fclose(f);
  free(raw);
  free(z);
}
static void set_xform(float *m, float sx, float tx, float ty, float tz) {
  float v[12] = {sx, 0, 0, tx, 0, sx, 0, ty, 0, 0, sx, tz};
  memcpy(m, v, sizeof v);
}

typedef struct { uint32_t visible; float distance; uint32_t instance, primitive; float u, v; } ShadowHit;

/* ---- 2 and 3: the CleverLang shadow query ---- */
static void shadow_stage(cfx_dev dev, const char *dir) {
  printf("ray query (CleverLang shadowQuery, compiler reflection):\n");
  float pts[18] = {0, 0, 5, 1, 0, 5, 0, 1, 5, 0, 0, 2, 1, 0, 2, 0, 1, 2};
  cfx_buf verts = cfx_hal_buffer_create(dev, sizeof pts), inst = 0;
  CHECK(cfx_hal_buffer_write(verts, 0, (const uint8_t *)pts, sizeof pts));
  cfx_cmd cmd = cfx_hal_cmd_begin(dev);
  cfx_blas blas = cfx_hal_blas_build(cmd, verts, 6, 12, 0, 2, CFX_BLAS_REFIT);
  CHECK(blas);
  cfx_instance in[2] = {{.blas = blas, .user_id = 27}, {.blas = blas, .user_id = 42}};
  set_xform(in[0].key0, 1, 10, 0, 0);
  set_xform(in[1].key0, 1, 0, 0, 0);
  (void)inst;
  cfx_tlas tlas = cfx_hal_tlas_build(cmd, (const uint8_t *)in, sizeof in, 0);
  CHECK(tlas);
  cfx_pipe pipe = load(dev, dir, "shadow", "shadowQuery");
  cfx_buf hits = cfx_hal_buffer_create(dev, 64 * sizeof(ShadowHit));
  memset(cfx_hal_buffer_map(hits), 0xcc, 64 * sizeof(ShadowHit));
  CHECK(bind(pipe, "scene", tlas) && bind(pipe, "hits", hits));
  CHECK(cfx_hal_dispatch(cmd, pipe, 64, 1, 1));
  CHECK(cfx_hal_submit_wait(cmd));
  for (int pass = 0; pass < 2; pass++) {
    const ShadowHit *h = cfx_hal_buffer_map(hits);
    float depth = pass ? 3.0f : 2.0f;
    int good = 0;
    for (unsigned i = 0; i < 64; i++) {
      float x = (i + 0.5f) / 64;
      good += i < 48 ? h[i].visible == 0 && h[i].distance == depth && h[i].instance == 1 &&
                           h[i].primitive == 1 && fabsf(h[i].u - x) < 1e-5f && fabsf(h[i].v - 0.25f) < 1e-5f
                     : h[i].visible == 1 && h[i].distance == 0 && h[i].instance == 0 && h[i].u == 0;
    }
    char what[160];
    snprintf(what, sizeof what, "%s: %d/64 lanes match (48 hits at distance %.0f, instance 1, primitive 1, "
             "barycentrics; 16 misses)", pass ? "after in-place BLAS refit" : "initial build", good, depth);
    expect(good == 64, what);
    if (pass) break;
    /* move the near triangle from z = 2 to z = 3 and refit the same BLAS in place */
    for (int v = 3; v < 6; v++) pts[v * 3 + 2] = 3;
    CHECK(cfx_hal_buffer_write(verts, 0, (const uint8_t *)pts, sizeof pts));
    memset(cfx_hal_buffer_map(hits), 0xcc, 64 * sizeof(ShadowHit));
    cmd = cfx_hal_cmd_begin(dev);
    CHECK(cfx_hal_blas_refit(cmd, blas));
    cfx_tlas tlas2 = cfx_hal_tlas_build(cmd, (const uint8_t *)in, sizeof in, 0);
    CHECK(tlas2 && bind(pipe, "scene", tlas2));
    CHECK(cfx_hal_dispatch(cmd, pipe, 64, 1, 1));
    CHECK(cfx_hal_submit_wait(cmd));
    cfx_hal_release(tlas);
    tlas = tlas2;
  }
  cfx_hal_release(pipe);
  cfx_hal_release(tlas);
  cfx_hal_release(blas);
  cfx_hal_buffer_destroy(hits);
  cfx_hal_buffer_destroy(verts);
}

/* ---- 4: volume + motion TLAS probe ---- */
enum { W = 512, HGT = 512, VN = 32, STEPS = 48 };
static float density(int x, int y, int z) {
  float wx = (x + 0.5f) / VN * 8 - 4, wy = (y + 0.5f) / VN * 8 - 4, wz = (z + 0.5f) / VN;
  float r = sqrtf(wx * wx + wy * wy);
  return (r < 3.2f ? 0.9f * (1 - r / 3.2f) : 0) * (0.4f + 1.2f * wz) + 0.05f;
}
static float trilinear(const float *v, float u, float w, float t) { /* clamp-to-edge, texel centres */
  float c[3] = {u * VN - 0.5f, w * VN - 0.5f, t * VN - 0.5f}, f[3];
  int i0[3], i1[3];
  for (int k = 0; k < 3; k++) {
    float fl = floorf(c[k]);
    f[k] = c[k] - fl;
    i0[k] = (int)fl < 0 ? 0 : (int)fl > VN - 1 ? VN - 1 : (int)fl;
    i1[k] = (int)fl + 1 < 0 ? 0 : (int)fl + 1 > VN - 1 ? VN - 1 : (int)fl + 1;
  }
  float s = 0;
  for (int k = 0; k < 8; k++) {
    int x = k & 1 ? i1[0] : i0[0], y = k & 2 ? i1[1] : i0[1], z = k & 4 ? i1[2] : i0[2];
    s += v[x + VN * (y + VN * z)] * (k & 1 ? f[0] : 1 - f[0]) * (k & 2 ? f[1] : 1 - f[1]) * (k & 4 ? f[2] : 1 - f[2]);
  }
  return s;
}
/* 32^3 f16 density volume, round-tripped through the GPU */
static cfx_tex volume(cfx_dev dev, uint16_t *vox, float *ref) {
  uint16_t *back = malloc(VN * VN * VN * 2);
  for (int z = 0; z < VN; z++)
    for (int y = 0; y < VN; y++)
      for (int x = 0; x < VN; x++) {
        int i = x + VN * (y + VN * z);
        vox[i] = to_half(density(x, y, z));
        ref[i] = from_half(vox[i]);
      }
  cfx_tex vol = cfx_hal_tex_create(dev, VN, VN, VN, CFX_FMT_R16F, CFX_TEX_SAMPLED);
  CHECK(vol && cfx_hal_tex_upload(vol, (const uint8_t *)vox, VN * VN * VN * 2));
  CHECK(cfx_hal_tex_download(vol, (uint8_t *)back, VN * VN * VN * 2));
  expect(!memcmp(vox, back, VN * VN * VN * 2), "32x32x32 R16F volume: upload/download is bit exact");
  free(back);
  return vol;
}
static void probe_stage(cfx_dev dev, const char *dir, const char *png, cfx_buf *keep_image) {
  printf("probe (motion TLAS, user ids, 3D f16 volume):\n");
  bool motion = cfx_hal_info(dev, CFX_INFO_MOTION);
  uint16_t *vox = malloc(VN * VN * VN * 2);
  float *ref = malloc(VN * VN * VN * sizeof(float));
  cfx_tex vol = volume(dev, vox, ref);
  /* indexed unit box, 8 vertices, 12 triangles */
  float bv[24];
  for (int i = 0; i < 8; i++) bv[i * 3] = i & 1 ? .5f : -.5f, bv[i * 3 + 1] = i & 2 ? .5f : -.5f, bv[i * 3 + 2] = i & 4 ? .5f : -.5f;
  uint32_t bi[36] = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
  cfx_buf vb = cfx_hal_buffer_create(dev, sizeof bv), ib = cfx_hal_buffer_create(dev, sizeof bi);
  CHECK(cfx_hal_buffer_write(vb, 0, (const uint8_t *)bv, sizeof bv) && cfx_hal_buffer_write(ib, 0, (const uint8_t *)bi, sizeof bi));
  cfx_cmd cmd = cfx_hal_cmd_begin(dev);
  cfx_blas box = cfx_hal_blas_build(cmd, vb, 8, 12, ib, 12, 0);
  CHECK(box);
  /* four 1.5 m boxes at (+-2, +-2, 4); instance 0 moves +1.5 m along x over the shutter */
  cfx_instance in[4];
  for (int i = 0; i < 4; i++) {
    float x = i & 1 ? 2 : -2, y = i & 2 ? 2 : -2;
    in[i] = (cfx_instance){.blas = box, .user_id = 100 + (uint32_t)i};
    set_xform(in[i].key0, 1.5f, x, y, 4);
    set_xform(in[i].key1, 1.5f, x + (i == 0 ? 1.5f : 0), y, 4);
  }
  cfx_tlas tlas = cfx_hal_tlas_build(cmd, (const uint8_t *)in, sizeof in, motion ? CFX_TLAS_MOTION : 0);
  CHECK(tlas);
  cfx_pipe pipe = load(dev, dir, "hal_probe", "halProbe");
  cfx_buf params = cfx_hal_buffer_create(dev, 16), image = cfx_hal_buffer_create(dev, (uint64_t)W * HGT * 16),
          ids = cfx_hal_buffer_create(dev, (uint64_t)W * HGT * 4);
  CHECK(bind(pipe, "scene", tlas) && bind(pipe, "volume", vol) && bind(pipe, "params", params) &&
        bind(pipe, "image", image) && bind(pipe, "ids", ids));
  uint8_t *rgb = malloc((size_t)W * HGT * 3);
  for (int shutter = 0; shutter < 2; shutter++) {
    struct { uint32_t w, h; float time; uint32_t steps; } pr = {W, HGT, (float)shutter, STEPS};
    CHECK(cfx_hal_buffer_write(params, 0, (const uint8_t *)&pr, sizeof pr));
    if (shutter) cmd = cfx_hal_cmd_begin(dev);
    double t0 = now();
    CHECK(cfx_hal_dispatch(cmd, pipe, W, HGT, 1));
    CHECK(cfx_hal_submit_wait(cmd));
    double wall = now() - t0;
    const uint32_t *id = cfx_hal_buffer_map(ids);
    const float *px = cfx_hal_buffer_map(image);
    uint32_t count[5] = {0};
    for (int i = 0; i < W * HGT; i++) count[id[i] >= 100 && id[i] <= 103 ? id[i] - 100 : 4]++;
    /* box edges fall between pixel centres, so each 1.5 m box covers exactly 96 x 96 pixels */
    bool exact = count[0] == 9216 && count[1] == 9216 && count[2] == 9216 && count[3] == 9216 &&
                 count[4] == W * HGT - 4 * 9216;
    int pxl = (int)((-2.5f + 4) / 8 * W), pxr = (int)((-0.5f + 4) / 8 * W), row = (int)((-2.0f + 4) / 8 * HGT);
    bool moved = shutter && motion ? id[row * W + pxl] == 0xffffffffu && id[row * W + pxr] == 100
                                   : id[row * W + pxl] == 100 && id[row * W + pxr] == 0xffffffffu;
    char what[200];
    snprintf(what, sizeof what, "shutter %d: user ids 100..103 cover %u/%u/%u/%u px (expect 9216 each), "
             "%u misses; instance 0 %s", shutter, count[0], count[1], count[2], count[3], count[4],
             shutter && motion ? "moved +1.5 m" : "at key0");
    expect(exact && moved, what);
    if (shutter) {
      printf("  shutter 1 dispatch %dx%d: GPU %.3f ms, wall %.3f ms\n", W, HGT,
             cfx_hal_info(dev, CFX_INFO_LAST_GPU_NS) / 1e6, wall * 1e3);
      break;
    }
    /* volume transmittance against the CPU trilinear march over the same f16 voxels */
    double max_err = 0, max_rgb = 0;
    for (int y = 0; y < HGT; y++)
      for (int x = 0; x < W; x++) {
        float u = (x + 0.5f) / W, v = (y + 0.5f) / HGT, optical = 0;
        for (int s = 0; s < STEPS; s++) optical += trilinear(ref, u, v, (s + 0.5f) / STEPS) * (3.0f / STEPS);
        float T = expf(-optical);
        const float *p = px + ((size_t)y * W + x) * 4;
        max_err = fmax(max_err, fabs(p[3] - T));
        if (id[y * W + x] == 0xffffffffu) { /* misses: sky through fog, fully predictable */
          float sky[3] = {0.10f + 0.25f * v, 0.12f + 0.30f * v, 0.16f + 0.39f * v}, fog[3] = {0.85f, 0.70f, 0.50f};
          for (int c = 0; c < 3; c++) max_rgb = fmax(max_rgb, fabs(p[c] - (sky[c] * T + fog[c] * (1 - T))));
        }
        for (int c = 0; c < 3; c++) {
          float g = powf(fminf(fmaxf(p[c], 0), 1), 1 / 2.2f);
          rgb[((size_t)(HGT - 1 - y) * W + x) * 3 + c] = (uint8_t)(g * 255 + 0.5f);
        }
      }
    snprintf(what, sizeof what, "volume transmittance vs CPU trilinear reference: max |err| %.2e over %d px "
             "(limit 5e-3); miss-pixel colour max |err| %.2e", max_err, W * HGT, max_rgb);
    expect(max_err < 5e-3 && max_rgb < 5e-3, what);
    png_write(png, rgb, W, HGT);
    printf("  wrote %s\n", png);
  }
  *keep_image = image;
  free(rgb);
  free(vox);
  free(ref);
  cfx_hal_release(pipe);
  cfx_hal_release(tlas);
  cfx_hal_release(box);
  cfx_hal_tex_destroy(vol);
  cfx_hal_buffer_destroy(vb);
  cfx_hal_buffer_destroy(ib);
  cfx_hal_buffer_destroy(params);
  cfx_hal_buffer_destroy(ids);
}

/* ---- 5: render pass from CleverLang vertex/fragment entries ---- */
static void raster_stage(cfx_dev dev, const char *dir) {
  printf("render pass (CleverLang fullscreen+tinted):\n");
  enum { N = 64 };
  uint8_t *src = malloc(N * N * 4), *dst = malloc(N * N * 4);
  for (int i = 0; i < N * N; i++) src[i * 4] = (uint8_t)(i % N * 4), src[i * 4 + 1] = (uint8_t)(i / N * 4), src[i * 4 + 2] = 200, src[i * 4 + 3] = 255;
  cfx_tex tex = cfx_hal_tex_create(dev, N, N, 1, CFX_FMT_RGBA8, CFX_TEX_SAMPLED);
  cfx_tex target = cfx_hal_tex_create(dev, N, N, 1, CFX_FMT_RGBA8, CFX_TEX_SAMPLED | CFX_TEX_RENDER);
  CHECK(tex && target && cfx_hal_tex_upload(tex, src, N * N * 4));
  float tint[4] = {1.0f, 0.5f, 0.25f, 1.0f};
  cfx_buf tb = cfx_hal_buffer_create(dev, 16);
  CHECK(cfx_hal_buffer_write(tb, 0, (const uint8_t *)tint, 16));
  cfx_pipe pipe = load(dev, dir, "hal_raster", "");
  CHECK(bind(pipe, "tint", tb) && bind(pipe, "tex", tex));
  cfx_cmd cmd = cfx_hal_cmd_begin(dev);
  CHECK(cfx_hal_render_pass(cmd, pipe, target, 3, 0xff000000u));
  CHECK(cfx_hal_submit_wait(cmd));
  CHECK(cfx_hal_tex_download(target, dst, N * N * 4));
  int worst = 0;
  for (int i = 0; i < N * N * 4; i++) {
    int want = (int)lroundf(src[i] * tint[i & 3]);
    worst = abs(dst[i] - want) > worst ? abs(dst[i] - want) : worst;
  }
  char what[128];
  snprintf(what, sizeof what, "64x64 RGBA8 target = texture x tint at every pixel, max error %d code (limit 1)", worst);
  expect(worst <= 1, what);
  cfx_hal_release(pipe);
  cfx_hal_tex_destroy(tex);
  cfx_hal_tex_destroy(target);
  cfx_hal_buffer_destroy(tb);
  free(src);
  free(dst);
}

/* ---- 6..8: post and delivery ---- */
static void post_stage(cfx_dev dev, cfx_buf clean, const char *png) {
  printf("post and delivery:\n");
  if (cfx_hal_info(dev, CFX_INFO_METALFX)) {
    enum { S = 128, D = 256 };
    float *g = malloc(S * S * 16), *o = malloc(D * D * 16);
    for (int i = 0; i < S * S; i++) g[i * 4] = (i % S) / (float)S, g[i * 4 + 1] = (i / S) / (float)S, g[i * 4 + 2] = 0.5f, g[i * 4 + 3] = 1;
    cfx_tex s = cfx_hal_tex_create(dev, S, S, 1, CFX_FMT_RGBA32F, CFX_TEX_SAMPLED);
    cfx_tex d = cfx_hal_tex_create(dev, D, D, 1, CFX_FMT_RGBA32F, CFX_TEX_SAMPLED | CFX_TEX_RENDER | CFX_TEX_STORAGE);
    CHECK(s && d && cfx_hal_tex_upload(s, (const uint8_t *)g, S * S * 16));
    cfx_cmd cmd = cfx_hal_cmd_begin(dev);
    CHECK(cfx_hal_upscale(cmd, s, d));
    CHECK(cfx_hal_submit_wait(cmd));
    CHECK(cfx_hal_tex_download(d, (uint8_t *)o, D * D * 16));
    double err = 0;
    for (int y = 8; y < D - 8; y++)
      for (int x = 8; x < D - 8; x++) {
        const float *p = o + (y * D + x) * 4;
        err = fmax(err, fmax(fabs(p[0] - (x + 0.5) / D), fabs(p[1] - (y + 0.5) / D)));
      }
    char what[128];
    snprintf(what, sizeof what, "MetalFX spatial 128->256 of a linear ramp: max interior error %.4f (limit 0.03)", err);
    expect(err < 0.03, what);
    cfx_hal_tex_destroy(s);
    cfx_hal_tex_destroy(d);
    free(g);
    free(o);
  } else {
    printf("  [skip] MetalFX upscale: not available on this backend\n");
  }
  /* OIDN: denoise the probe frame with added noise; the error to the clean frame must drop */
  uint64_t n = (uint64_t)W * HGT;
  cfx_buf noisy = cfx_hal_buffer_create(dev, n * 16), out = cfx_hal_buffer_create(dev, n * 16);
  const float *c = cfx_hal_buffer_map(clean);
  float *z = cfx_hal_buffer_map(noisy);
  uint32_t seed = 12345;
  for (uint64_t i = 0; i < n * 4; i++) {
    seed = seed * 1664525u + 1013904223u;
    z[i] = fmaxf(0, c[i] + ((i & 3) == 3 ? 0 : ((seed >> 8) / 16777216.0f - 0.5f) * 0.3f));
  }
  double t0 = now();
  if (cfx_hal_oidn_denoise(dev, noisy, 0, 0, out, W, HGT, 3)) {
    double cold = (now() - t0) * 1e3, before = 0, after = 0;
    t0 = now();
    CHECK(cfx_hal_oidn_denoise(dev, noisy, 0, 0, out, W, HGT, 3));
    double ms = (now() - t0) * 1e3;
    const float *d = cfx_hal_buffer_map(out);
    for (uint64_t i = 0; i < n * 4; i++)
      if ((i & 3) != 3) before += (z[i] - c[i]) * (z[i] - c[i]), after += (d[i] - c[i]) * (d[i] - c[i]);
    char what[160];
    snprintf(what, sizeof what, "OIDN RT filter %dx%d: %.1f ms warm (%.0f ms first call incl. device setup), MSE %.2e -> %.2e",
             W, HGT, ms, cold, before / (n * 3), after / (n * 3));
    expect(after < before * 0.25, what);
  } else {
    uint8_t msg[256] = {0};
    cfx_hal_last_error(msg, sizeof msg - 1);
    printf("  [skip] OIDN: %s\n", msg);
  }
  cfx_hal_buffer_destroy(noisy);
  cfx_hal_buffer_destroy(out);
  /* video: 24 frames fading the probe frame in */
  char path[1024];
  snprintf(path, sizeof path, "%.*s.mp4", (int)(strlen(png) - 4), png);
  cfx_video v = cfx_hal_video_open(dev, (const uint8_t *)path, strlen(path), W, HGT, 24, 0);
  if (v) {
    cfx_buf frame = cfx_hal_buffer_create(dev, n * 4);
    uint8_t *f = cfx_hal_buffer_map(frame);
    bool ok = true;
    for (int k = 0; k < 24 && ok; k++) {
      for (uint64_t i = 0; i < n; i++)
        for (int ch = 0; ch < 4; ch++)
          f[i * 4 + ch] = ch == 3 ? 255 : (uint8_t)(255 * powf(fminf(fmaxf(c[i * 4 + ch] * (k + 1) / 24.0f, 0), 1), 1 / 2.2f));
      ok = cfx_hal_video_write_frame(v, frame);
    }
    ok = cfx_hal_video_close(v) && ok;
    FILE *fp = fopen(path, "rb");
    long size = 0;
    if (fp) fseek(fp, 0, SEEK_END), size = ftell(fp), fclose(fp);
    char what[1200];
    snprintf(what, sizeof what, "video: 24 frames %dx%d -> %s (%ld bytes)", W, HGT, path, size);
    expect(ok && size > 1000, what);
    cfx_hal_buffer_destroy(frame);
  } else {
    uint8_t msg[256] = {0};
    cfx_hal_last_error(msg, sizeof msg - 1);
    printf("  [skip] video: %s\n", msg);
  }
}

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : "build", *png = argc > 2 ? argv[2] : "out/hal.png";
  cfx_dev dev = cfx_hal_init(CFX_BACKEND_AUTO);
  CHECK(dev);
  uint8_t name[256] = {0};
  cfx_hal_describe(dev, name, sizeof name - 1);
  printf("device: %s\n  ray_query=%llu motion=%llu metalfx=%llu software=%llu max_buffer=%llu MB\n", name,
         (unsigned long long)cfx_hal_info(dev, CFX_INFO_RAY_QUERY), (unsigned long long)cfx_hal_info(dev, CFX_INFO_MOTION),
         (unsigned long long)cfx_hal_info(dev, CFX_INFO_METALFX), (unsigned long long)cfx_hal_info(dev, CFX_INFO_SOFTWARE),
         (unsigned long long)(cfx_hal_info(dev, CFX_INFO_MAX_BUFFER) >> 20));
  printf("buffers:\n");
  cfx_buf b = cfx_hal_buffer_create(dev, 4096);
  uint8_t pattern[4096], read[4096];
  for (int i = 0; i < 4096; i++) pattern[i] = (uint8_t)(i * 7 + 3);
  CHECK(cfx_hal_buffer_write(b, 0, pattern, 4096) && cfx_hal_buffer_read(b, 0, read, 4096));
  expect(!memcmp(pattern, read, 4096) && !cfx_hal_buffer_write(b, 4000, pattern, 100),
         "4 KiB write/read round trip; out-of-range write rejected");
  cfx_hal_buffer_destroy(b);
  cfx_buf image = 0;
  bool ray = cfx_hal_info(dev, CFX_INFO_RAY_QUERY);
  if (ray) {
    shadow_stage(dev, dir);
    probe_stage(dev, dir, png, &image);
  } else { /* no ray queries: check the volume path alone and post-process a synthetic frame */
    printf("[skip] ray stages: device lacks ray queries\nvolume:\n");
    uint16_t *vox = malloc(VN * VN * VN * 2);
    float *ref = malloc(VN * VN * VN * sizeof(float)), *px;
    cfx_hal_tex_destroy(volume(dev, vox, ref));
    free(vox), free(ref);
    image = cfx_hal_buffer_create(dev, (uint64_t)W * HGT * 16);
    px = cfx_hal_buffer_map(image);
    for (int i = 0; i < W * HGT; i++)
      px[i * 4] = (i % W) / (float)W, px[i * 4 + 1] = (i / W) / (float)HGT, px[i * 4 + 2] = 0.4f, px[i * 4 + 3] = 1;
  }
  raster_stage(dev, dir);
  post_stage(dev, image, png);
  cfx_hal_buffer_destroy(image);
  uint64_t live = cfx_hal_info(dev, CFX_INFO_LIVE_OBJECTS);
  char what[64];
  snprintf(what, sizeof what, "%llu live handle(s) before shutdown (the device)", (unsigned long long)live);
  printf("teardown:\n");
  expect(live == 1, what);
  cfx_hal_shutdown(dev);
  printf("%s: %d failure(s)%s\n", failures ? "FAILED" : "PASSED", failures, ray ? "" : " (ray stages skipped)");
  return failures ? 1 : ray ? 0 : 77;
}
