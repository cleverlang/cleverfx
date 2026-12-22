/* One heap of u32 texels for every image, so the number and size of textures is bounded only by
 * memory. A texture is a 16-word header (w | h << 16, mip count, offset of each mip from the
 * header) and its mips, row by row. A texel is 10:10:10: colour as sqrt(linear), data as is.
 * Reference 0 is "no texture". Read by texLevel/texIndex/texData in shading.clvr. */
#pragma once
#include <math.h>
#include <png.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

enum { TEX_COLOR, TEX_DATA, TEX_ROUGH_RED, TEX_ALPHA, TEX_HEAD = 16, TEX_SIDE = 8192 };
static uint32_t *texels; static uint64_t ntexel, ctexel; static bool texels_dirty = true;
static struct TexKey { uint64_t sum, len; uint32_t kind, ref; } *tex_known; static uint32_t ntex, ctex;

static uint8_t *image_decode(const uint8_t *b, uint64_t n, uint32_t *w, uint32_t *h) { /* RGBA8 */
  uint8_t *px = NULL;
  if (n > 8 && !memcmp(b, "\x89PNG", 4)) {
    png_image im = {.version = PNG_IMAGE_VERSION}; if (!png_image_begin_read_from_memory(&im, b, n)) return NULL;
    im.format = PNG_FORMAT_RGBA; im.flags |= PNG_IMAGE_FLAG_16BIT_sRGB; *w = im.width; *h = im.height;
    if (*w <= TEX_SIDE && *h <= TEX_SIDE) px = malloc(PNG_IMAGE_SIZE(im));
    if (px && !png_image_finish_read(&im, NULL, px, 0, NULL)) free(px), px = NULL;
    png_image_free(&im);
  } else if (n > 3 && b[0] == 0xff && b[1] == 0xd8) {
    tjhandle t = tjInitDecompress(); int iw = 0, ih = 0, sub, cs;
    if (t && (!tjDecompressHeader3(t, b, n, &iw, &ih, &sub, &cs) || tjGetErrorCode(t) != TJERR_FATAL) && iw > 0 && ih > 0 && iw <= TEX_SIDE && ih <= TEX_SIDE) {
      *w = (uint32_t)iw; *h = (uint32_t)ih; px = malloc((size_t)iw * ih * 4);
      if (px && tjDecompress2(t, b, n, px, iw, 0, ih, TJPF_RGBA, 0) && tjGetErrorCode(t) == TJERR_FATAL) free(px), px = NULL;
    }
    if (t) tjDestroy(t);
  }
  return px;
}
static uint32_t texel_pack(const float *c, uint32_t kind) {
  uint32_t o = 0; for (int k = 0; k < 3; k++) o |= (uint32_t)((kind == TEX_COLOR ? sqrtf(c[k]) : c[k]) * 1023 + .5f) << (k * 10);
  return o;
}
/* The heap reference of an encoded PNG or JPEG; equal images are stored once. 0: cannot decode. */
/* TEX_ALPHA | cutoff << 8: a cutoff (1 to 255) makes the image a mask before it is filtered, so a
 * mip holds the covered share of its area and distant leaves do not thin out. */
static uint32_t texture_load(const uint8_t *b, uint64_t n, uint32_t kind) {
  uint64_t x = n; for (uint64_t i = 0; i < n; i += 8) { uint64_t v = 0; memcpy(&v, b + i, n - i < 8 ? n - i : 8); x = (x ^ v) * 0xff51afd7ed558ccdull; x ^= x >> 32; }
  for (uint32_t i = 0; i < ntex; i++) if (tex_known[i].sum == x && tex_known[i].len == n && tex_known[i].kind == kind) return tex_known[i].ref;
  uint32_t w, h; uint8_t *px = image_decode(b, n, &w, &h); if (!px) return 0;
  if (!ntexel) ntexel = TEX_HEAD; /* so that no texture has reference 0 */
  uint64_t need = ntexel + TEX_HEAD + (uint64_t)w * h * 2 + 64; if (need > UINT32_MAX) { free(px); return 0; }
  if (need > ctexel) { ctexel = need + need / 2; texels = realloc(texels, ctexel * 4); if (!texels) abort(); }
  uint32_t ref = (uint32_t)ntexel, at = TEX_HEAD, *head = texels + ref, mips = 0, mw = w, mh = h; memset(head, 0, TEX_HEAD * 4); head[0] = w | h << 16;
  float lin[256], *f = malloc((size_t)w * h * 12);
  for (int i = 0; i < 256; i++) { float c = i / 255.f; lin[i] = kind != TEX_COLOR ? c : c <= .04045f ? c / 12.92f : powf((c + .055f) / 1.055f, 2.4f); }
  for (size_t i = 0; i < (size_t)w * h; i++) for (int k = 0; k < 3; k++) f[i * 3 + k] = (kind & 255) == TEX_ALPHA ? (kind >> 8 ? px[i * 4 + 3] >= kind >> 8 : lin[px[i * 4 + 3]]) : kind == TEX_ROUGH_RED ? lin[px[i * 4]] : lin[px[i * 4 + k]];
  for (;; mips++) {
    head[2 + mips] = at; for (size_t i = 0; i < (size_t)mw * mh; i++) head[at + i] = texel_pack(f + i * 3, kind);
    at += mw * mh; if ((mw == 1 && mh == 1) || mips == 13) break;
    uint32_t nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1; /* box filter; odd sizes average the texels each new one covers */
    for (uint32_t y = 0; y < nh; y++) for (uint32_t c = 0; c < nw; c++) {
      uint32_t x0 = c * mw / nw, x1 = (c + 1) * mw / nw, y0 = y * mh / nh, y1 = (y + 1) * mh / nh; float s[3] = {0};
      for (uint32_t j = y0; j < y1; j++) for (uint32_t i = x0; i < x1; i++) for (int k = 0; k < 3; k++) s[k] += f[((size_t)j * mw + i) * 3 + k];
      for (int k = 0; k < 3; k++) f[((size_t)y * nw + c) * 3 + k] = s[k] / ((x1 - x0) * (y1 - y0));
    }
    mw = nw; mh = nh;
  }
  head[1] = mips + 1; free(f); free(px); ntexel += at; texels_dirty = true;
  if (ntex == ctex) tex_known = realloc(tex_known, (ctex = ctex ? ctex * 2 : 64) * sizeof *tex_known);
  tex_known[ntex++] = (struct TexKey){x, n, kind, ref}; return ref;
}
