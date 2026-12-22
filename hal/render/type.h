/* Overlay text and plates without a platform text API: TrueType outlines (glyf) from the machine's own fonts,
 * the built-in capitals of canvas2d_atlas.bin when there are none, and one coverage rasteriser for every shape.
 * No kerning, shaping or right-to-left text. CLEVERFX_FONT names a .ttf to use first; `none` keeps to the
 * built-in capitals. */
#pragma once
#include "geometry.h"

/* ---- shapes: signed coverage of closed polylines ---- */
typedef struct { float *a; int x0, y0, w, h; } Mask; /* pixels, y down */
typedef struct { float *p; size_t n, cap; } Path;    /* line segments x0 y0 x1 y1, pixels, y down */
static void seg(Path *p, double ax, double ay, double bx, double by) {
  if (p->n + 4 > p->cap) { size_t c = p->cap ? p->cap * 2 : 1024; float *q = realloc(p->p, c * sizeof *q); if (!q) return; p->p = q; p->cap = c; }
  float *s = p->p + p->n; s[0] = (float)ax; s[1] = (float)ay; s[2] = (float)bx; s[3] = (float)by; p->n += 4;
}
static void curve(Path *p, double ax, double ay, double cx, double cy, double bx, double by) {
  double bend = hypot(ax - 2 * cx + bx, ay - 2 * cy + by); int n = (int)ceil(sqrt(bend * 2.5)); if (n < 1) n = 1; if (n > 64) n = 64;
  double px = ax, py = ay; for (int i = 1; i <= n; i++) { double t = (double)i / n, u = 1 - t, x = u * u * ax + 2 * u * t * cx + t * t * bx, y = u * u * ay + 2 * u * t * cy + t * t * by; seg(p, px, py, x, y); px = x; py = y; }
}
static void round_rect(Path *p, double x, double y, double w, double h, double r) {
  r = fmin(r, fmin(w, h) / 2); if (!(w > 0) || !(h > 0)) return; int n = (int)ceil(sqrt(fmax(r, 0)) * 3) + 1; double px = x + w, py = y + r;
  const double cx[4] = {x + w - r, x + w - r, x + r, x + r}, cy[4] = {y + r, y + h - r, y + h - r, y + r}; double fx = 0, fy = 0; bool first = true;
  for (int q = 0; q < 4; q++) for (int i = 0; i <= n; i++) { double a = (q - 1 + (double)i / n) * M_PI / 2, qx = cx[q] + r * cos(a), qy = cy[q] + r * sin(a); if (first) fx = qx, fy = qy, first = false; else seg(p, px, py, qx, qy); px = qx; py = qy; }
  seg(p, px, py, fx, fy);
}
/* Each segment adds its signed area to the cells it crosses; the running sum along a row is the coverage. */
static Mask fill_path(const Path *p, int W, int H, int margin) {
  Mask m = {0}; if (!p->n) return m; float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
  for (size_t i = 0; i < p->n; i += 2) { lx = fminf(lx, p->p[i]); hx = fmaxf(hx, p->p[i]); ly = fminf(ly, p->p[i + 1]); hy = fmaxf(hy, p->p[i + 1]); }
  if (!(hx > -margin && hy > -margin && lx < W + margin && ly < H + margin)) return m;
  m.x0 = (int)floorf(fmaxf(lx, -(float)margin)) - margin; m.y0 = (int)floorf(fmaxf(ly, -(float)margin)) - margin; m.w = (int)ceilf(fminf(hx, (float)(W + margin))) + margin + 2 - m.x0; m.h = (int)ceilf(fminf(hy, (float)(H + margin))) + margin + 1 - m.y0;
  m.a = calloc((size_t)m.w * m.h, 4); if (!m.a) return m;
  for (size_t i = 0; i < p->n; i += 4) {
    float x0 = p->p[i] - m.x0, y0 = p->p[i + 1] - m.y0, x1 = p->p[i + 2] - m.x0, y1 = p->p[i + 3] - m.y0, dir = 1; if (y0 == y1) continue;
    if (y0 > y1) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; dir = -1; }
    float slope = (x1 - x0) / (y1 - y0); if (y0 < 0) { x0 -= y0 * slope; y0 = 0; } if (y1 > m.h) y1 = (float)m.h;
    for (int y = (int)y0; y < m.h && (float)y < y1; y++) {
      float a = fmaxf(y0, (float)y), b = fminf(y1, (float)(y + 1)), dy = b - a; if (!(dy > 0)) continue;
      float xa = x0 + (a - y0) * slope, xb = x0 + (b - y0) * slope, l = fminf(xa, xb), r = fmaxf(xa, xb), d = dir * dy, hi = (float)(m.w - 2); l = fminf(fmaxf(l, 0), hi); r = fminf(fmaxf(r, 0), hi);
      float *row = m.a + (size_t)y * m.w; int il = (int)l, ir = (int)ceilf(r);
      if (ir <= il + 1) { float mid = (l + r) / 2 - il; row[il] += d * (1 - mid); row[il + 1] += d * mid; }
      else { /* crosses several cells: the area left of the edge, cell by cell */
        float inv = 1 / (r - l), was = 0; for (int x = il; x < ir; x++) { float e = fminf(r, (float)(x + 1)), s = fmaxf(l, (float)x), part = (e - s) * inv, area = part * ((float)(x + 1) - (s + e) / 2) + (s - l) * inv; row[x] += d * (area - was); was = area; }
        row[ir] += d * (1 - was);
      }
    }
  }
  for (int y = 0; y < m.h; y++) { float sum = 0, *row = m.a + (size_t)y * m.w; for (int x = 0; x < m.w; x++) { sum += row[x]; row[x] = fminf(fabsf(sum), 1); } }
  return m;
}
static void soften(Mask *m, double sigma) { /* three box passes each way */
  int r = (int)lround(sigma * .94 + .001); if (r < 1 || !m->a) return; int n = m->w > m->h ? m->w : m->h; float *t = malloc((size_t)n * 4), k = 1.f / (2 * r + 1); if (!t) return;
  for (int axis = 0; axis < 2; axis++) for (int line = 0; line < (axis ? m->w : m->h); line++) {
    float *a = axis ? m->a + line : m->a + (size_t)line * m->w; int step = axis ? m->w : 1, len = axis ? m->h : m->w;
    for (int pass = 0; pass < 3; pass++) { for (int i = 0; i < len; i++) t[i] = a[(size_t)i * step]; double s = 0; for (int i = 0; i < r && i < len; i++) s += t[i]; for (int i = 0; i < len; i++) { if (i + r < len) s += t[i + r]; if (i > r) s -= t[i - r - 1]; a[(size_t)i * step] = (float)s * k; } }
  }
  free(t);
}
static void lay(uint8_t *rgba, int W, int H, const Mask *m, int dx, int dy, const float c[3], double alpha) {
  if (!m->a) return; int x0 = m->x0 + dx, y0 = m->y0 + dy;
  for (int y = y0 < 0 ? -y0 : 0; y < m->h && y + y0 < H; y++) for (int x = x0 < 0 ? -x0 : 0; x < m->w && x + x0 < W; x++) {
    float a = m->a[(size_t)y * m->w + x] * (float)alpha; if (a < .001f) continue; uint8_t *q = rgba + ((size_t)(y + y0) * W + x + x0) * 4;
    for (int k = 0; k < 3; k++) q[k] = (uint8_t)(q[k] * (1 - a) + fminf(fmaxf(c[k], 0), 1) * 255 * a + .5f);
  }
}
static void ink_mask(uint8_t *rgba, int W, int H, Mask m, const float c[3], double alpha, double shadow, double S);
/* A shape and, under it, its soft shadow (3 px down, blur 10 px at 1080p). */
static void ink_path(uint8_t *rgba, int W, int H, const Path *p, const float c[3], double alpha, double shadow, double S) {
  double sigma = 5 * S; int margin = shadow > 0 ? (int)ceil(sigma * 3) + 2 : 1; ink_mask(rgba, W, H, fill_path(p, W, H, margin), c, alpha, shadow, S);
}
static void ink_mask(uint8_t *rgba, int W, int H, Mask m, const float c[3], double alpha, double shadow, double S) { /* frees the mask */
  double sigma = 5 * S; if (!m.a) return;
  if (shadow > 0) { Mask s = m; size_t n = (size_t)m.w * m.h * 4; if ((s.a = malloc(n))) { memcpy(s.a, m.a, n); soften(&s, sigma); lay(rgba, W, H, &s, 0, (int)lround(3 * S), (float[3]){0, 0, 0}, fmin(shadow, 1) * alpha); free(s.a); } }
  lay(rgba, W, H, &m, 0, 0, c, alpha); free(m.a);
}

/* ---- TrueType ---- */
typedef struct { uint8_t *b; uint64_t n; uint32_t glyf, glyfn, loca, hmtx, cmap; int upm, loca32, glyphs, metrics, up, down; } Face;
static uint32_t r8(const Face *f, uint64_t o) { return o < f->n ? f->b[o] : 0; }
static uint32_t r16(const Face *f, uint64_t o) { return r8(f, o) << 8 | r8(f, o + 1); }
static int s16(const Face *f, uint64_t o) { return (int16_t)r16(f, o); }
static uint32_t r32(const Face *f, uint64_t o) { return r16(f, o) << 16 | r16(f, o + 2); }
static bool face_open(Face *f, const char *path) {
  memset(f, 0, sizeof *f); if (!path || !*path || !(f->b = slurp(path, &f->n))) return false;
  uint32_t at = 0, head = 0, maxp = 0, hhea = 0, cmap = 0; if (r32(f, 0) == 0x74746366) at = r32(f, 12); /* ttcf: the first face */
  for (uint32_t i = 0, n = r16(f, at + 4ull); i < n; i++) { uint64_t e = at + 12ull + i * 16ull; uint32_t tag = r32(f, e), o = r32(f, e + 8);
    if (tag == 0x68656164) head = o; else if (tag == 0x6d617870) maxp = o; else if (tag == 0x68686561) hhea = o; else if (tag == 0x636d6170) cmap = o; else if (tag == 0x676c7966) f->glyf = o, f->glyfn = r32(f, e + 12); else if (tag == 0x6c6f6361) f->loca = o; else if (tag == 0x686d7478) f->hmtx = o; }
  if (cmap) for (uint32_t i = 0, n = r16(f, cmap + 2ull), best = 0; i < n; i++) { uint32_t sub = cmap + r32(f, cmap + 8ull + i * 8ull), kind = r16(f, sub), plat = r16(f, cmap + 4ull + i * 8ull), rank = plat == 1 ? 0 : kind == 12 ? 2 : kind == 4 ? 1 : 0; if (rank > best) best = rank, f->cmap = sub; }
  f->upm = (int)r16(f, head + 18ull); f->loca32 = s16(f, head + 50ull); f->glyphs = (int)r16(f, maxp + 4ull); f->metrics = (int)r16(f, hhea + 34ull); f->up = s16(f, hhea + 4ull); f->down = -s16(f, hhea + 6ull);
  if (head && maxp && hhea && f->glyf && f->loca && f->hmtx && f->cmap && f->upm && f->glyphs && f->metrics) return true;
  free(f->b); f->b = NULL; return false;
}
static int face_glyph(const Face *f, uint32_t c) {
  uint64_t t = f->cmap; int g = 0;
  if (r16(f, t) == 12) { uint32_t lo = 0, hi = r32(f, t + 12); while (lo < hi) { uint32_t m = lo + (hi - lo) / 2; uint64_t e = t + 16 + m * 12ull; if (c < r32(f, e)) hi = m; else if (c > r32(f, e + 4)) lo = m + 1; else { g = (int)(r32(f, e + 8) + c - r32(f, e)); break; } } }
  else if (c < 65536) { uint32_t n = r16(f, t + 6) / 2; for (uint32_t i = 0; i < n; i++) if (c <= r16(f, t + 14 + i * 2ull)) {
    uint64_t start = t + 16 + n * 2ull + i * 2ull, delta = start + n * 2ull, ro = delta + n * 2ull; if (c < r16(f, start)) break;
    if (!r16(f, ro)) g = (int)((c + r16(f, delta)) & 65535); else { g = (int)r16(f, ro + r16(f, ro) + (c - r16(f, start)) * 2ull); if (g) g = (int)((g + r16(f, delta)) & 65535); } break; } }
  return g > 0 && g < f->glyphs ? g : 0;
}
static double face_advance(const Face *f, int g) { return r16(f, f->hmtx + 4ull * (uint32_t)(g < f->metrics ? g : f->metrics - 1)); }
static void face_outline(const Face *f, int g, const double m[6], Path *out, int depth) { /* m: font units to pixels */
  if (g < 0 || g >= f->glyphs || depth > 5) return;
  uint64_t a = f->loca32 ? r32(f, f->loca + 4ull * g) : 2ull * r16(f, f->loca + 2ull * g), b = f->loca32 ? r32(f, f->loca + 4ull * g + 4) : 2ull * r16(f, f->loca + 2ull * g + 2); if (b <= a || b > f->glyfn) return;
  uint64_t p = f->glyf + a; int nc = s16(f, p); p += 10;
  if (nc < 0) for (int part = 0; part < 64; part++) {
    uint32_t fl = r16(f, p); int sub = (int)r16(f, p + 2); p += 4; double dx = 0, dy = 0, t[4] = {1, 0, 0, 1};
    if (fl & 1) { if (fl & 2) dx = s16(f, p), dy = s16(f, p + 2); p += 4; } else { if (fl & 2) dx = (int8_t)r8(f, p), dy = (int8_t)r8(f, p + 1); p += 2; }
    if (fl & 8) { t[0] = t[3] = s16(f, p) / 16384.; p += 2; } else if (fl & 64) { t[0] = s16(f, p) / 16384.; t[3] = s16(f, p + 2) / 16384.; p += 4; } else if (fl & 128) { for (int k = 0; k < 4; k++) t[k] = s16(f, p + 2ull * k) / 16384.; p += 8; }
    double q[6] = {m[0] * t[0] + m[2] * t[1], m[1] * t[0] + m[3] * t[1], m[0] * t[2] + m[2] * t[3], m[1] * t[2] + m[3] * t[3], m[0] * dx + m[2] * dy + m[4], m[1] * dx + m[3] * dy + m[5]}; face_outline(f, sub, q, out, depth + 1);
    if (!(fl & 32)) break;
  }
  if (nc <= 0) return; int np = (int)r16(f, p + 2ull * (nc - 1)) + 1; uint64_t ends = p; p += 2ull * nc; p += 2 + r16(f, p); if (np > 8192) return;
  uint8_t *fl = malloc((size_t)np); double *x = malloc((size_t)np * 16), *y = x ? x + np : NULL;
  if (fl && x) {
    for (int i = 0; i < np;) { uint8_t v = (uint8_t)r8(f, p++); int rep = v & 8 ? (int)r8(f, p++) : 0; while (rep-- >= 0 && i < np) fl[i++] = v; }
    for (int k = 0; k < 2; k++) { int v = 0, sh = k ? 4 : 2, same = k ? 32 : 16; for (int i = 0; i < np; i++) { if (fl[i] & sh) { int d = (int)r8(f, p++); v += fl[i] & same ? d : -d; } else if (!(fl[i] & same)) { v += s16(f, p); p += 2; } (k ? y : x)[i] = v; } }
    for (int i = 0; i < np; i++) { double u = x[i], v = y[i]; x[i] = m[0] * u + m[2] * v + m[4]; y[i] = m[1] * u + m[3] * v + m[5]; }
    for (int c = 0, s = 0; c < nc; c++) {
      int e = (int)r16(f, ends + 2ull * c), n = e - s + 1; if (e >= np || n < 2) { if (e >= s && e < np) s = e + 1; continue; }
#define ON(i) (fl[s + (i) % n] & 1)
#define X(i) x[s + (i) % n]
#define Y(i) y[s + (i) % n]
      int st = 0; while (st < n && !ON(st)) st++; double sx, sy; if (st == n) st = 0, sx = (X(0) + X(n - 1)) / 2, sy = (Y(0) + Y(n - 1)) / 2; else sx = X(st), sy = Y(st), st++;
      double px = sx, py = sy, cx = 0, cy = 0; bool ctl = false;
      for (int i = 0; i < n; i++) { double qx = X(st + i), qy = Y(st + i); if (ON(st + i)) { if (ctl) curve(out, px, py, cx, cy, qx, qy); else seg(out, px, py, qx, qy); px = qx; py = qy; ctl = false; } else { if (ctl) { double mx = (cx + qx) / 2, my = (cy + qy) / 2; curve(out, px, py, cx, cy, mx, my); px = mx; py = my; } cx = qx; cy = qy; ctl = true; } }
      if (ctl) curve(out, px, py, cx, cy, sx, sy); else seg(out, px, py, sx, sy);
#undef ON
#undef X
#undef Y
      s = e + 1;
    }
  }
  free(fl); free(x);
}
/* Faces in order of preference; a character comes from the first that has it. */
static const Face *faces(bool bold, int *count) {
  static Face set[2][8]; static int n[2] = {-1, -1};
  if (n[bold] < 0) {
    n[bold] = 0; const char *own = getenv("CLEVERFX_FONT"); if (own && !strcmp(own, "none")) { *count = 0; return set[bold]; }
    static const char *const DIR[] = {"/usr/share/fonts/truetype/", "/usr/share/fonts/", "/usr/share/fonts/TTF/", "/usr/local/share/fonts/"};
    static const char *const NAME[2][8] = {{"inter/Inter-Regular.ttf", "noto/NotoSans-Regular.ttf", "liberation/LiberationSans-Regular.ttf", "liberation-sans/LiberationSans-Regular.ttf", "liberation2/LiberationSans-Regular.ttf", "dejavu/DejaVuSans.ttf", "dejavu-sans-fonts/DejaVuSans.ttf", "DejaVuSans.ttf"},
      {"inter/Inter-Bold.ttf", "noto/NotoSans-Bold.ttf", "liberation/LiberationSans-Bold.ttf", "liberation-sans/LiberationSans-Bold.ttf", "liberation2/LiberationSans-Bold.ttf", "dejavu/DejaVuSans-Bold.ttf", "dejavu-sans-fonts/DejaVuSans-Bold.ttf", "DejaVuSans-Bold.ttf"}};
    if (face_open(&set[bold][0], own)) n[bold]++;
    for (int i = 0; i < 8 && n[bold] < 6; i++) for (int d = 0; d < 4 && n[bold] < 6; d++) { char p[PATH_MAX]; snprintf(p, sizeof p, "%s%s", DIR[d], NAME[bold][i]); if (!access(p, R_OK) && face_open(&set[bold][n[bold]], p)) { n[bold]++; break; } }
#ifdef __APPLE__
    if (n[bold] < 6 && face_open(&set[bold][n[bold]], bold ? "/System/Library/Fonts/Supplemental/Arial Bold.ttf" : "/System/Library/Fonts/SFNS.ttf")) n[bold]++;
#endif
  }
  *count = n[bold]; return set[bold];
}
/* The built-in capitals: 14 units tall, 40-texel cells of a distance field, 2 texels a unit, 6 texels of margin. */
static const uint32_t *capitals(uint32_t *w) {
  static uint8_t *b; static bool tried; if (!tried) { tried = true; char p[PATH_MAX]; uint64_t n; snprintf(p, sizeof p, "%s/canvas2d_atlas.bin", getenv("CFXR_SHADERS")); b = slurp(p, &n); uint32_t h[2]; if (b && (n < 16 || (memcpy(h, b, 8), h[0] < 400 || h[1] < 240 || n != 16 + (uint64_t)h[0] * h[1] * 4))) { free(b); b = NULL; } }
  if (b) memcpy(w, b, 4); return b ? (const uint32_t *)(const void *)(b + 16) : NULL;
}
static double capital(Mask *m, uint32_t c, double x, double base, double px) { /* its advance; m NULL: measure */
  uint32_t w = 0; const uint32_t *a = capitals(&w); double u = px * .72 / 14; if (c >= 'a' && c <= 'z') c -= 32; if (!a || c <= 32 || c > 'Z') return 5.6 * u;
  uint32_t cx = (c - 32) % 10 * 40, cy = (c - 32) / 10 * 40; int right = -1; for (int i = 0; i < 40; i++) for (int j = 0; j < 40; j++) if (a[(cy + j) * w + cx + i] >> 24 > 127) right = i;
  if (right < 0) return 5.6 * u;
  if (m) for (int y = (int)floor(base - 17 * u); y <= base + 3 * u; y++) for (int X = (int)floor(x - 3 * u); X <= x + 17 * u; X++) {
    double tx = (X + .5 - x) / u * 2 + 5.5, ty = 33.5 - (base - y - .5) / u * 2; int mx = X - m->x0, my = y - m->y0; if (mx < 0 || mx >= m->w || my < 0 || my >= m->h || tx < 0 || ty < 0 || tx >= 39 || ty >= 39) continue;
    int ix = (int)tx, iy = (int)ty; double fx = tx - ix, fy = ty - iy, v[3] = {0}; for (int k = 0; k < 4; k++) { uint32_t t = a[(cy + iy + k / 2) * w + cx + ix + k % 2]; double q = (k % 2 ? fx : 1 - fx) * (k / 2 ? fy : 1 - fy); for (int ch = 0; ch < 3; ch++) v[ch] += q * (t >> 8 * ch & 255) / 255; }
    double field = fmax(fmin(v[0], v[1]), fmin(fmax(v[0], v[1]), v[2])), k = fmin(fmax((field - .5) * 4 * u + .5, 0), 1); float *q = m->a + (size_t)my * m->w + mx; *q = fmaxf(*q, (float)k);
  }
  return (floor((right - 5) / 2.) + 2.5) * u;
}
static int utf8_next(const char **s) { const uint8_t *p = (const uint8_t *)*s; int n = *p < 128 ? 0 : *p >= 240 ? 3 : *p >= 224 ? 2 : *p >= 192 ? 1 : 0, c = n ? *p & (63 >> n) : *p; p++; while (n-- && (*p & 192) == 128) c = c << 6 | (*p++ & 63); *s = (const char *)p; return c; }
/* A line of text; its width. `out` NULL: measure only. */
static double text_line(const char *s, int most, double px, bool bold, double kern, double x, double base, Path *out, double *up, double *down) {
  int n; const Face *f = faces(bold, &n); double at = x; *up = px * .93; *down = px * .24; if (!n) return -1; *up = f->up * px / f->upm; *down = f->down * px / f->upm;
  for (int i = 0; *s && i < most; i++) { int c = utf8_next(&s), k = 0, g = 0; while (k < n && !(g = face_glyph(&f[k], (uint32_t)c))) k++; if (k == n) k = 0; double u = px / f[k].upm; if (out) face_outline(&f[k], g, (double[6]){u, 0, 0, -u, at, base}, out, 0); at += face_advance(&f[k], g) * u + kern; }
  return at - x;
}
static double ease(double x) { x = fmin(fmax(x, 0), 1); return x * x * (3 - 2 * x); }
static void type_one(uint8_t *rgba, int W, int H, J *o, double t, double length) {
  const char *k = jstr(o, "k"), *text = jstr(o, "text"), *align = jstr(o, "align"), *weight = jstr(o, "weight"); double S = H / 1080., start = jnum(o, "start", 0), end = jnum(o, "end", 0), in = jnum(o, "fadein", 0), out = jnum(o, "fadeout", 0), local = t - start, stop = end > 0 ? end : length, slide = jnum(o, "slide", 0);
  if (!k || local < 0 || (end > 0 && t > end)) return;
  double a = (in > 0 ? ease(local / in) : 1) * (out > 0 && stop > 0 ? ease((stop - t) / out) : 1) * fmin(fmax(jnum(o, "alpha", 1), 0), 1); if (a <= .002) return;
  double rest = 1 - fmin(fmax(local / fmax(in, .45), 0), 1), x = (jnum(o, "x", 0) + slide * rest * rest * rest) * W, y = H - jnum(o, "y", 0) * H; float c[3] = {1, 1, 1}; Path p = {0};
  if (!strcmp(k, "panel")) { float d[3] = {.04f, .045f, .06f}; jvec(o, "color", d, 3); double h = jnum(o, "h", .12) * H; round_rect(&p, x, y - h, jnum(o, "w", .36) * W, h, jnum(o, "radius", 14) * S); ink_path(rgba, W, H, &p, d, a, 0, S); }
  else if (!strcmp(k, "bar")) {
    double w = jnum(o, "w", .3) * W, h = fmax(jnum(o, "h", .012) * H, 1), v = jnum(o, "progress", -1); if (v < 0) v = length > 0 ? t / length : 0; v = fmin(fmax(v, 0), 1);
    round_rect(&p, x, y - h, w, h, h / 2); ink_path(rgba, W, H, &p, c, jnum(o, "track", .22) * a, 0, S); jvec(o, "color", c, 3); p.n = 0; if (v * w >= .5) { round_rect(&p, x, y - h, fmax(v * w, h), h, h / 2); ink_path(rgba, W, H, &p, c, a, .35, S); }
  } else if (text) {
    double px = jnum(o, "size", 32) * S, on = jnum(o, "typeon", 0), kern = jnum(o, "tracking", 0) * S, up, down, shadow = jnum(o, "shadow", .55); int n = 0; for (const char *s = text; *s; n++) utf8_next(&s);
    if (on > 0) n = (int)ceil(fmin(local / on, 1) * n); bool bold = weight && (!strcasecmp(weight, "bold") || !strcasecmp(weight, "semibold") || !strcasecmp(weight, "heavy") || !strcasecmp(weight, "black")); jvec(o, "color", c, 3);
    double w = text_line(text, n, px, bold, kern, 0, 0, NULL, &up, &down); bool outlines = w >= 0; if (!outlines) { w = 0; const char *s = text; for (int i = 0; i < n; i++) w += capital(NULL, (uint32_t)utf8_next(&s), 0, 0, px) + kern; }
    if (!strcmp(k, "badge")) { double pad = px * .62, h = px * 1.72; float bg[3] = {.95f, .35f, .15f}; jvec(o, "bg", bg, 3); round_rect(&p, x, y - h / 2, w + 2 * pad, h, h / 2); ink_path(rgba, W, H, &p, bg, a, .45, S); p.n = 0; x += pad; y += (up - down) / 2; shadow = 0; }
    else if (align && !strcmp(align, "center")) x -= w / 2; else if (align && !strcmp(align, "right")) x -= w;
    if (outlines) { text_line(text, n, px, bold, kern, x, y, &p, &up, &down); ink_path(rgba, W, H, &p, c, a, shadow, S); }
    else {
      int pad = 2 + (int)ceil(shadow > 0 ? 15 * S : 0), left = (int)floor(fmax(x, -1e4)) - pad, right = (int)ceil(fmin(x + w, W + 1e4)) + pad, top = (int)floor(y - px) - pad; Mask m = {NULL, left, top, right - left, (int)ceil(px * 1.3) + 2 * pad};
      if (m.w > 0 && y > -px * 2 && y < H + px * 2 && (m.a = calloc((size_t)m.w * m.h, 4))) { double at = x; const char *s = text; for (int i = 0; i < n; i++) at += capital(&m, (uint32_t)utf8_next(&s), at, y, px) + kern; ink_mask(rgba, W, H, m, c, a, shadow, S); }
    }
  }
  free(p.p);
}
static void type_draw(uint8_t *rgba, uint32_t w, uint32_t h, J *scene, J *frame, double t, double length) {
  for (int64_t i = 0; jat(scene, i); i++) type_one(rgba, (int)w, (int)h, jat(scene, i), t, length);
  for (int64_t i = 0; jat(frame, i); i++) type_one(rgba, (int)w, (int)h, jat(frame, i), t, length);
}
