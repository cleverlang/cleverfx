/* Shapes, OBJ and GLB as indexed triangles with smooth normals. A shape is built once at unit size
 * and placed by its instance matrix, so a thousand spheres are one acceleration structure. */
#pragma once
#include <ctype.h>
#include <json-c/json.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_abi.h"
#include "textures.h"

typedef struct { MeshVert *v; MeshTri *t; uint32_t nv, nt, cv, ct; } Geo;
static void *grow(void *p, uint32_t *cap, uint64_t need, size_t size) {
  if (need <= *cap) return p;
  uint64_t c = *cap ? *cap : 256; while (c < need) c *= 2;
  if (c > UINT32_MAX || !(p = realloc(p, c * size))) { fprintf(stderr, "cfxr: out of memory\n"); exit(1); }
  *cap = (uint32_t)c; return p;
}
static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void cross(float *o, const float *a, const float *b) {
  float r[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; memcpy(o, r, 12);
}
static float norm3(float *a) { float l = sqrtf(dot3(a, a)); if (l > 0) for (int i = 0; i < 3; i++) a[i] /= l; return l; }

static uint32_t vert(Geo *g, float x, float y, float z, float nx, float ny, float nz, float u, float v) {
  g->v = grow(g->v, &g->cv, (uint64_t)g->nv + 1, sizeof *g->v);
  g->v[g->nv] = (MeshVert){{x, y, z}, {nx, ny, nz}, {u, v}, {1, 0, 0, 1}}; return g->nv++;
}
/* Wound so that the geometric normal agrees with the vertex normals; zero-area triangles are dropped. */
static void tri(Geo *g, uint32_t a, uint32_t b, uint32_t c) {
  float x[3], y[3], n[3];
  for (int k = 0; k < 3; k++) x[k] = g->v[b].p[k] - g->v[a].p[k], y[k] = g->v[c].p[k] - g->v[a].p[k];
  cross(n, x, y); if (!(dot3(n, n) > 0)) return;
  bool flip = dot3(n, g->v[a].n) + dot3(n, g->v[b].n) + dot3(n, g->v[c].n) < 0;
  g->t = grow(g->t, &g->ct, (uint64_t)g->nt + 1, sizeof *g->t);
  g->t[g->nt++] = (MeshTri){{a, flip ? c : b, flip ? b : c}, 0};
}
static void grid(Geo *g, uint32_t base, uint32_t nu, uint32_t nv) { /* (nu+1) x (nv+1) vertices from base */
  for (uint32_t j = 0; j < nv; j++) for (uint32_t i = 0; i < nu; i++) {
    uint32_t a = base + j * (nu + 1) + i, b = a + 1, c = a + nu + 1, d = c + 1; tri(g, a, b, d); tri(g, a, d, c);
  }
}
static const float TAU_F = 6.28318531f;
static void geo_sphere(Geo *g) {
  enum { U = 192, W = 96 };
  for (int j = 0; j <= W; j++) for (int i = 0; i <= U; i++) {
    float a = TAU_F * (i % U) / U, b = 0.5f * TAU_F * j / W, s = j == W ? 0 : sinf(b), x = s * cosf(a), y = s * sinf(a), z = cosf(b);
    vert(g, x, y, z, x, y, z, (float)i / U, (float)j / W);
  }
  grid(g, 0, U, W);
}
static void geo_quad(Geo *g) {
  static const float c[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
  for (int i = 0; i < 4; i++) vert(g, c[i][0], c[i][1], 0, 0, 0, 1, c[i][0] * .5f + .5f, c[i][1] * .5f + .5f);
  tri(g, 0, 1, 2); tri(g, 0, 2, 3);
}
/* Rounded box of half size h and edge radius r (0: a plain box), centred. */
static void geo_rbox(Geo *g, const float *h, float r) {
  enum { B = 8, N = 2 * B + 1 }; float us[3][N + 1], in[3];
  for (int a = 0; a < 3; a++) {
    float rr = fminf(r, h[a] * 0.99f); in[a] = fmaxf(h[a] - r, 0);
    for (int k = 0; k <= B; k++) { float c = cosf(0.25f * TAU_F * k / B); us[a][k] = -(h[a] - rr) - rr * c; us[a][N - k] = -us[a][k]; }
  }
  for (int f = 0; f < 6; f++) {
    int a = f / 2, b = (a + 1) % 3, c = (a + 2) % 3, n = r > 0 ? N : 1; float s = f & 1 ? 1 : -1; uint32_t base = g->nv;
    for (int j = 0; j <= n; j++) for (int i = 0; i <= n; i++) {
      float q[3], d[3], p[3], m[3] = {0}; q[a] = s * h[a]; q[b] = us[b][n == 1 ? i * N : i]; q[c] = us[c][n == 1 ? j * N : j];
      for (int k = 0; k < 3; k++) p[k] = fmaxf(-in[k], fminf(in[k], q[k])), d[k] = q[k] - p[k];
      float l = sqrtf(dot3(d, d)); m[a] = s;
      if (r > 0 && l > 1e-7f) for (int k = 0; k < 3; k++) m[k] = d[k] / l, q[k] = p[k] + m[k] * r;
      vert(g, q[0], q[1], q[2], m[0], m[1], m[2], (float)i / n, (float)j / n);
    }
    grid(g, base, n, n);
  }
}
static void geo_cyl(Geo *g) { /* radius 1, z in [-.5, .5] */
  enum { U = 128 };
  for (int j = 0; j < 2; j++) for (int i = 0; i <= U; i++) { float a = TAU_F * (i % U) / U; vert(g, cosf(a), sinf(a), j - .5f, cosf(a), sinf(a), 0, (float)i / U, j); }
  grid(g, 0, U, 1);
  for (int j = 0; j < 2; j++) {
    float s = j ? 1 : -1; uint32_t c = vert(g, 0, 0, j - .5f, 0, 0, s, .5f, .5f), first = g->nv;
    for (int i = 0; i <= U; i++) { float a = TAU_F * (i % U) / U; vert(g, cosf(a), sinf(a), j - .5f, 0, 0, s, cosf(a) * .5f + .5f, sinf(a) * .5f + .5f); }
    for (int i = 0; i < U; i++) tri(g, c, first + i, first + i + 1);
  }
}
static void geo_torus(Geo *g, float R, float r) { /* axis z */
  enum { U = 192, W = 64 };
  for (int j = 0; j <= W; j++) for (int i = 0; i <= U; i++) {
    float a = TAU_F * (i % U) / U, b = TAU_F * (j % W) / W, d = R + r * cosf(b);
    vert(g, d * cosf(a), d * sinf(a), r * sinf(b), cosf(b) * cosf(a), cosf(b) * sinf(a), sinf(b), (float)i / U, (float)j / W);
  }
  grid(g, 0, U, W);
}
/* Area-weighted normals for vertices from `v0` that have none. */
static void geo_normals(Geo *g, uint32_t v0, uint32_t t0) {
  for (uint32_t i = v0; i < g->nv; i++) memset(g->v[i].n, 0, 12);
  for (uint32_t i = t0; i < g->nt; i++) {
    MeshVert *a = &g->v[g->t[i].i[0]], *b = &g->v[g->t[i].i[1]], *c = &g->v[g->t[i].i[2]]; float x[3], y[3], n[3];
    for (int k = 0; k < 3; k++) x[k] = b->p[k] - a->p[k], y[k] = c->p[k] - a->p[k];
    cross(n, x, y); for (int k = 0; k < 3; k++) a->n[k] += n[k], b->n[k] += n[k], c->n[k] += n[k];
  }
  for (uint32_t i = v0; i < g->nv; i++) if (norm3(g->v[i].n) == 0) g->v[i].n[2] = 1;
}
static void raw_tri(Geo *g, uint32_t a, uint32_t b, uint32_t c) {
  g->t = grow(g->t, &g->ct, (uint64_t)g->nt + 1, sizeof *g->t); g->t[g->nt++] = (MeshTri){{a, b, c}, 0};
}

/* Vertex tangents from the UV gradients (runtime/hwrt_mesh.h mesh_tangents). */
static void geo_tangents(Geo *g, uint32_t v0, uint32_t t0) {
  float (*sum)[6] = calloc(g->nv - v0 + 1, sizeof *sum);
  for (uint32_t i = t0; i < g->nt; i++) {
    const uint32_t *j = g->t[i].i; const MeshVert *a = &g->v[j[0]], *b = &g->v[j[1]], *c = &g->v[j[2]]; float x1 = b->uv[0] - a->uv[0], y1 = b->uv[1] - a->uv[1], x2 = c->uv[0] - a->uv[0], y2 = c->uv[1] - a->uv[1], det = x1 * y2 - y1 * x2;
    if (!(fabsf(det) > 1e-20f)) continue;
    float s = det < 0 ? -1 : 1;
    for (int k = 0; k < 3; k++) { float e1 = b->p[k] - a->p[k], e2 = c->p[k] - a->p[k], t = (e1 * y2 - e2 * y1) * s, u = (e2 * x1 - e1 * x2) * s; for (int q = 0; q < 3; q++) sum[j[q] - v0][k] += t, sum[j[q] - v0][3 + k] += u; }
  }
  for (uint32_t i = v0; i < g->nv; i++) {
    MeshVert *v = &g->v[i]; float *t = sum[i - v0], d = dot3(v->n, t), b[3]; for (int k = 0; k < 3; k++) t[k] -= v->n[k] * d;
    if (norm3(t) > 1e-20f) { cross(b, v->n, t); memcpy(v->t, t, 12); v->t[3] = dot3(b, sum[i - v0] + 3) < 0 ? 1 : -1; /* v grows downwards, the map's green up */ } else v->t[3] = 0;
  }
  free(sum);
}
/* A strand as a three-sided tube with the mean outline of a round fibre. p: x y z radius for each
 * point. uv holds the radius and the place from root 0 to tip 1; the tangent runs to the tip. */
static void strand(Geo *g, const float (*p)[4], uint32_t n, uint32_t key) {
  float side[3] = {0}, last[3] = {0}; uint32_t before = 0; bool any = false; uint32_t h = (key + 1) * 2654435769u; h = (h ^ h >> 15) * 2246822519u; h ^= h >> 13;
  for (uint32_t i = 0; i < n; i++) {
    const float *a = p[i ? i - 1 : 0], *b = p[i + 1 < n ? i + 1 : i]; float t[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, up[3];
    if (!(norm3(t) > 0)) { if (!any) continue; memcpy(t, last, 12); }
    if (!any) { float e[3] = {fabsf(t[0]) < .6f, 0, fabsf(t[0]) >= .6f}, r = TAU_F * (h & 65535) / 65536, x[3], y[3]; cross(x, t, e); norm3(x); cross(y, t, x); for (int k = 0; k < 3; k++) side[k] = x[k] * cosf(r) + y[k] * sinf(r); }
    float d = dot3(side, t); for (int k = 0; k < 3; k++) side[k] -= t[k] * d;
    if (!(norm3(side) > 1e-4f)) { float e[3] = {fabsf(t[0]) < .6f, 0, fabsf(t[0]) >= .6f}; cross(side, t, e); norm3(side); }
    cross(up, t, side); memcpy(last, t, 12);
    float r = fmaxf(p[i][3], 1e-6f); uint32_t at = g->nv;
    for (int s = 0; s < 3; s++) {
      static const float c[3] = {1, -.5f, -.5f}, q[3] = {0, .8660254f, -.8660254f}; float m[3]; for (int k = 0; k < 3; k++) m[k] = side[k] * c[s] + up[k] * q[s];
      uint32_t v = vert(g, p[i][0] + m[0] * r * 1.2092f, p[i][1] + m[1] * r * 1.2092f, p[i][2] + m[2] * r * 1.2092f, m[0], m[1], m[2], r, n > 1 ? (float)i / (n - 1) : 0); memcpy(g->v[v].t, t, 12);
    }
    if (any) for (uint32_t s = 0; s < 3; s++) {
      uint32_t z = (s + 1) % 3, f = g->nt; raw_tri(g, before + s, before + z, at + z); raw_tri(g, before + s, at + z, at + s); if (g->nt != f + 2) return;
      g->t[f].surface = g->t[f + 1].surface = h & 0xffff0000u;
    }
    before = at; any = true;
  }
}

/* ---- files ---- */
typedef struct { uint32_t color, normal, rough; float normalScale; uint32_t alpha, emit; float opacity, glow[3]; } Maps; /* texture heap references */
typedef struct { Geo g; char name[64]; float col[3], rough, metal; Maps maps; } Part; /* one glTF material of an asset; metal < 0: none */
typedef struct { Part *part; uint32_t n, cap; const char *lacks; } Asset; /* lacks: a material feature that is not drawn */
static Part *asset_part(Asset *a, const char *name) {
  a->part = grow(a->part, &a->cap, (uint64_t)a->n + 1, sizeof *a->part); Part *p = &a->part[a->n++];
  *p = (Part){.col = {1, 1, 1}, .rough = 1, .metal = -1}; snprintf(p->name, sizeof p->name, "%s", name ? name : ""); return p;
}
static uint8_t *slurp(const char *path, uint64_t *n) {
  FILE *f = fopen(path, "rb"); if (!f) return NULL;
  uint8_t *b = NULL; long size;
  if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) >= 0 && (b = malloc((size_t)size + 1))) { rewind(f); *n = fread(b, 1, (size_t)size, f); b[*n] = 0; }
  fclose(f); return b;
}
static bool load_obj(const char *path, Asset *out) {
  uint64_t len; char *text = (char *)slurp(path, &len); if (!text) return false;
  float *p = NULL, *n = NULL, *t = NULL, *w = NULL; uint32_t cw = 0, lines = 0, np = 0, nn = 0, nt = 0, cp = 0, cn = 0, ct = 0; Geo *g = &asset_part(out, "")->g; bool ok = true, bare = false;
  typedef struct { int p, t, n; uint32_t at; } Key; uint32_t cap = 1024, used = 0; Key *map = calloc(cap, sizeof *map);
  for (char *s = text, *end; ok && *s; s = end) {
    end = strchr(s, '\n'); if (end) *end++ = 0; else end = s + strlen(s);
    while (isspace((unsigned char)*s)) s++;
    if (s[0] == 'v' && (s[1] == ' ' || s[1] == '\t')) { p = grow(p, &cp, np * 3ull + 3, 4); w = grow(w, &cw, np + 1ull, 4); for (int k = 0; k < 3; k++) p[np * 3 + k] = strtof(k ? s : s + 1, &s); w[np++] = strtof(s, NULL); }
    else if (s[0] == 'v' && s[1] == 'n') { n = grow(n, &cn, nn * 3ull + 3, 4); s += 2; for (int k = 0; k < 3; k++) n[nn * 3 + k] = strtof(s, &s); nn++; }
    else if (s[0] == 'v' && s[1] == 't') { t = grow(t, &ct, nt * 2ull + 2, 4); s += 2; for (int k = 0; k < 2; k++) t[nt * 2 + k] = strtof(s, &s); nt++; }
    else if (s[0] == 'l' && isspace((unsigned char)s[1])) { /* a strand; the fourth number of its points is the radius */
      float (*q)[4] = NULL; uint32_t cq = 0, count = 0;
      for (s++;;) {
        while (isspace((unsigned char)*s)) s++;
        if (!*s || *s == '#') break;
        char *from = s; long i = strtol(s, &s, 10); i = i < 0 ? (long)np + i : i - 1; if (s == from || i < 0 || i >= (long)np) { ok = false; break; }
        while (*s && !isspace((unsigned char)*s)) s++; /* a texture coordinate */
        q = grow(q, &cq, count + 1ull, sizeof *q); memcpy(q[count], p + i * 3, 12); q[count++][3] = w[i] > 0 ? w[i] : .0005f;
      }
      if (ok) strand(g, q, count, lines++);
      free(q);
    }
    else if (s[0] == 'f' && isspace((unsigned char)s[1])) {
      uint32_t first = 0, prev = 0, count = 0;
      for (s++;;) {
        while (isspace((unsigned char)*s)) s++;
        if (!*s || *s == '#') break;
        long i[3] = {strtol(s, &s, 10), 0, 0};
        if (*s == '/') { s++; if (*s != '/') i[1] = strtol(s, &s, 10); if (*s == '/') s++, i[2] = strtol(s, &s, 10); }
        Key k = {(int)(i[0] < 0 ? np + i[0] : i[0] - 1), (int)(i[1] < 0 ? nt + i[1] : i[1] - 1), (int)(i[2] < 0 ? nn + i[2] : i[2] - 1), 0};
        if (k.p < 0 || (uint32_t)k.p >= np || (k.t >= 0 && (uint32_t)k.t >= nt) || (k.n >= 0 && (uint32_t)k.n >= nn)) { ok = false; break; }
        if (used * 2 >= cap) {
          Key *m2 = calloc(cap * 2, sizeof *m2);
          for (uint32_t q = 0; q < cap; q++) if (map[q].at) { uint32_t h = (uint32_t)map[q].p * 73856093u ^ (uint32_t)map[q].t * 19349663u ^ (uint32_t)map[q].n * 83492791u; while (m2[h &= cap * 2 - 1].at) h++; m2[h] = map[q]; }
          free(map); map = m2; cap *= 2;
        }
        uint32_t h = (uint32_t)k.p * 73856093u ^ (uint32_t)k.t * 19349663u ^ (uint32_t)k.n * 83492791u;
        while (map[h &= cap - 1].at && (map[h].p != k.p || map[h].t != k.t || map[h].n != k.n)) h++;
        if (!map[h].at) {
          const float *P = p + k.p * 3, *N = k.n < 0 ? NULL : n + k.n * 3, *T = k.t < 0 ? NULL : t + k.t * 2; if (!N) bare = true;
          k.at = vert(g, P[0], P[1], P[2], N ? N[0] : 0, N ? N[1] : 0, N ? N[2] : 0, T ? T[0] : 0, T ? 1 - T[1] : 0) + 1; map[h] = k; used++;
        }
        uint32_t v = map[h].at - 1; if (!count) first = v; else if (count > 1) raw_tri(g, first, prev, v);
        prev = v; count++;
      }
    }
  }
  if (ok && bare) geo_normals(g, 0, 0);
  if (ok && nt && !lines) geo_tangents(g, 0, 0);
  free(map); free(p); free(w); free(n); free(t); free(text); return ok && g->nt;
}

typedef struct json_object J;
static J *jget(J *o, const char *k) { J *v = NULL; return o && json_object_is_type(o, json_type_object) && json_object_object_get_ex(o, k, &v) ? v : NULL; }
static J *jat(J *a, int64_t i) { return a && json_object_is_type(a, json_type_array) && i >= 0 && (uint64_t)i < json_object_array_length(a) ? json_object_array_get_idx(a, (size_t)i) : NULL; }
static double jnum(J *o, const char *k, double d) { J *v = jget(o, k); return v && (json_object_is_type(v, json_type_int) || json_object_is_type(v, json_type_double)) ? json_object_get_double(v) : d; }
static const char *jstr(J *o, const char *k) { J *v = jget(o, k); return v && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL; }
static bool jvec(J *o, const char *k, float *out, int n) {
  J *v = jget(o, k); if (!v || !json_object_is_type(v, json_type_array) || json_object_array_length(v) < (size_t)n) return false;
  for (int i = 0; i < n; i++) out[i] = (float)json_object_get_double(jat(v, i));
  return true;
}
typedef struct { const uint8_t *p; uint32_t count, stride, type, comps; bool norm; } Acc;
static void **loose; static uint32_t nloose, cloose; /* unpacked sparse accessors, until the file is loaded */
static uint32_t type_size(uint32_t t) { return t == 5126 || t == 5125 ? 4 : t == 5123 || t == 5122 ? 2 : t == 5121 || t == 5120 ? 1 : 0; }
static bool span(J *root, uint64_t nbin, J *from, uint32_t item, double count, double *off, double *stride) { /* count items inside a buffer view */
  J *v = jat(jget(root, "bufferViews"), (int64_t)jnum(from, "bufferView", -1)); *off = jnum(v, "byteOffset", 0) + jnum(from, "byteOffset", 0); *stride = jnum(v, "byteStride", 0); if (!*stride) *stride = item;
  return v && item && jnum(v, "buffer", 0) == 0 && *off >= 0 && *stride >= item && count >= 1 && *off + (count - 1) * *stride + item <= (double)nbin;
}
static bool accessor(J *root, const uint8_t *bin, uint64_t nbin, J *id, Acc *a) {
  J *o = id ? jat(jget(root, "accessors"), json_object_get_int64(id)) : NULL, *sp = jget(o, "sparse"), *q = jget(o, "normalized"); const char *t = jstr(o, "type"); if (!o || !t) return false;
  a->type = (uint32_t)jnum(o, "componentType", 0); a->comps = !strcmp(t, "SCALAR") ? 1 : !strcmp(t, "MAT4") ? 16 : t[0] == 'V' ? (uint32_t)(t[3] - '0') : 0; a->norm = q && json_object_get_boolean(q);
  uint32_t size = type_size(a->type), item = size * a->comps; double off, stride, count = jnum(o, "count", 0); if (!item || count < 1 || count > 1u << 28) return false;
  bool dense = jget(o, "bufferView") != NULL; if (dense && !span(root, nbin, o, item, count, &off, &stride)) return false;
  static const uint8_t zeros[64]; a->count = (uint32_t)count; if (!sp && !dense) { a->p = zeros; a->stride = 0; return true; }
  if (!sp) { a->p = bin + (uint64_t)off; a->stride = (uint32_t)stride; return true; }
  J *si = jget(sp, "indices"), *sv = jget(sp, "values"); double n = jnum(sp, "count", 0), io, is, vo, vs; Acc x = {.type = (uint32_t)jnum(si, "componentType", 0)};
  if (n < 1 || n > count || !span(root, nbin, si, type_size(x.type), n, &io, &is) || !span(root, nbin, sv, item, n, &vo, &vs)) return false;
  uint8_t *m = calloc(a->count, item); if (!m) return false;
  loose = grow(loose, &cloose, (uint64_t)nloose + 1, sizeof *loose); loose[nloose++] = m; a->p = m; a->stride = item;
  if (dense) for (uint32_t i = 0; i < a->count; i++) memcpy(m + (uint64_t)i * item, bin + (uint64_t)off + (uint64_t)((double)i * stride), item);
  for (uint32_t k = 0; k < (uint32_t)n; k++) {
    const uint8_t *w = bin + (uint64_t)io + (uint64_t)(k * is); uint32_t i = w[0]; if (x.type == 5123) { uint16_t h; memcpy(&h, w, 2); i = h; } else if (x.type == 5125) memcpy(&i, w, 4);
    if (i >= a->count) return false;
    memcpy(m + (uint64_t)i * item, bin + (uint64_t)vo + (uint64_t)(k * vs), item);
  }
  return true;
}
static float comp(const Acc *a, uint32_t i, uint32_t c) {
  const uint8_t *p = a->p + (uint64_t)i * a->stride; float f; uint16_t s;
  if (a->type == 5126) { memcpy(&f, p + c * 4, 4); return f; }
  if (a->type == 5123) { memcpy(&s, p + c * 2, 2); return a->norm ? s / 65535.f : s; }
  if (a->type == 5122) { int16_t q; memcpy(&q, p + c * 2, 2); return a->norm ? fmaxf(q / 32767.f, -1) : q; }
  if (a->type == 5121) return a->norm ? p[c] / 255.f : p[c];
  if (a->type == 5120) return a->norm ? fmaxf((int8_t)p[c] / 127.f, -1) : (int8_t)p[c];
  return 0;
}
static uint32_t index_of(const Acc *a, uint32_t i) {
  const uint8_t *p = a->p + (uint64_t)i * a->stride; uint32_t v; uint16_t s;
  if (a->type == 5125) { memcpy(&v, p, 4); return v; }
  if (a->type == 5123) { memcpy(&s, p, 2); return s; }
  return p[0];
}
static void mul44(float *o, const float *a, const float *b) { /* column-major */
  float r[16]; for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) { r[c * 4 + i] = 0; for (int k = 0; k < 4; k++) r[c * 4 + i] += a[k * 4 + i] * b[c * 4 + k]; } memcpy(o, r, 64);
}
static uint32_t glb_map(J *root, const uint8_t *bin, uint64_t nbin, J *info, uint32_t kind, Asset *out) {
  if (!info) return 0;
  J *im = jat(jget(root, "images"), (int64_t)jnum(jat(jget(root, "textures"), (int64_t)jnum(info, "index", -1)), "source", -1)), *v = jat(jget(root, "bufferViews"), (int64_t)jnum(im, "bufferView", -1));
  double off = jnum(v, "byteOffset", 0), len = jnum(v, "byteLength", 0); uint32_t ref = 0;
  if (jnum(info, "texCoord", 0) != 0 || jget(jget(info, "extensions"), "KHR_texture_transform")) { out->lacks = "glTF texture transforms"; return 0; }
  if (v && len > 0 && off >= 0 && off + len <= (double)nbin) ref = texture_load(bin + (uint64_t)off, (uint64_t)len, kind);
  if (!ref) out->lacks = "glTF images that are not embedded PNG or JPEG";
  return ref;
}
#include "skin.h"
/* With a rig, vertices stay in their own space and rig_pose places them. */
static bool glb_node(J *root, const uint8_t *bin, uint64_t nbin, int64_t id, const float *up, int depth, Asset *out, Rig *rig) {
  J *node = jat(jget(root, "nodes"), id); if (!node || depth > 64) return false;
  float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  if (!jvec(node, "matrix", m, 16)) {
    float t[3] = {0}, q[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1}; jvec(node, "translation", t, 3); jvec(node, "rotation", q, 4); jvec(node, "scale", s, 3);
    float x = q[0], y = q[1], z = q[2], w = q[3], r[9] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w), 2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w), 2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)};
    for (int c = 0; c < 3; c++) for (int i = 0; i < 3; i++) m[c * 4 + i] = r[c * 3 + i] * s[c];
    memcpy(m + 12, t, 12);
  }
  mul44(m, up, m); static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; float world[16]; memcpy(world, m, 64); bool skinned = rig && jget(node, "skin"); if (rig) memcpy(m, I, 64);
  J *prims = jget(jat(jget(root, "meshes"), (int64_t)jnum(node, "mesh", -1)), "primitives");
  for (int64_t pi = 0; jat(prims, pi); pi++) {
    J *pr = jat(prims, pi), *at = jget(pr, "attributes"); Acc p, n, t, ix; if (jnum(pr, "mode", 4) != 4) continue;
    if (!accessor(root, bin, nbin, jget(at, "POSITION"), &p) || p.comps != 3) return false;
    bool hn = accessor(root, bin, nbin, jget(at, "NORMAL"), &n) && n.count == p.count, ht = accessor(root, bin, nbin, jget(at, "TEXCOORD_0"), &t) && t.count == p.count, hi = jget(pr, "indices") != NULL;
    if (hi && !accessor(root, bin, nbin, jget(pr, "indices"), &ix)) return false;
    J *mat = jat(jget(root, "materials"), (int64_t)jnum(pr, "material", -1)), *pbr = jget(mat, "pbrMetallicRoughness"); char anon[32]; snprintf(anon, sizeof anon, "material%d", (int)jnum(pr, "material", -1));
    const char *name = jstr(mat, "name") ? jstr(mat, "name") : anon; Part *q = NULL; for (uint32_t i = 0; i < out->n; i++) if (!strcmp(out->part[i].name, name)) q = &out->part[i];
    if (!q) {
      q = asset_part(out, name); float c[4]; if (jvec(pbr, "baseColorFactor", c, 4)) memcpy(q->col, c, 12);
      if (mat) q->rough = (float)jnum(pbr, "roughnessFactor", 1), q->metal = (float)jnum(pbr, "metallicFactor", 1);
      J *nt = jget(mat, "normalTexture"); const char *am = jstr(mat, "alphaMode");
      q->maps = (Maps){glb_map(root, bin, nbin, jget(pbr, "baseColorTexture"), TEX_COLOR, out), glb_map(root, bin, nbin, nt, TEX_DATA, out), glb_map(root, bin, nbin, jget(pbr, "metallicRoughnessTexture"), TEX_DATA, out), (float)jnum(nt, "scale", 1)};
      q->maps.opacity = 1;
      if (am && strcmp(am, "OPAQUE")) {
        float whole = jvec(pbr, "baseColorFactor", c, 4) ? fminf(fmaxf(c[3], 0), 1) : 1, cut = (float)jnum(mat, "alphaCutoff", .5); bool mask = !strcmp(am, "MASK"); J *ct = jget(pbr, "baseColorTexture");
        int at8 = mask ? (int)ceilf(cut / fmaxf(whole, 1e-6f) * 255) : 0; if (mask && ct && at8 > 255) q->maps.opacity = 0; /* the factor alone fails the test */
        else if (ct) q->maps.alpha = !mask || at8 > 0 ? glb_map(root, bin, nbin, ct, TEX_ALPHA | (uint32_t)at8 << 8, out) : 0, q->maps.opacity = mask ? 1 : whole;
        else q->maps.opacity = mask ? whole >= cut : whole;
      }
      jvec(mat, "emissiveFactor", q->maps.glow, 3); float glow = (float)jnum(jget(jget(mat, "extensions"), "KHR_materials_emissive_strength"), "emissiveStrength", 1);
      for (int e = 0; e < 3; e++) q->maps.glow[e] = fmaxf(q->maps.glow[e] * glow, 0);
      if (jget(mat, "emissiveTexture") && q->maps.glow[0] + q->maps.glow[1] + q->maps.glow[2] > 0) q->maps.emit = glb_map(root, bin, nbin, jget(mat, "emissiveTexture"), TEX_COLOR, out);
    }
    Geo *g = &q->g; uint32_t v0 = g->nv, t0 = g->nt; float a[3] = {m[0], m[1], m[2]}, b[3] = {m[4], m[5], m[6]}, c[3] = {m[8], m[9], m[10]}, k[3][3]; cross(k[0], b, c); cross(k[1], c, a); cross(k[2], a, b); bool flip = dot3(a, k[0]) < 0, mirror = false;
    if (rig && !skinned) { float d[3]; cross(d, world + 4, world + 8); mirror = dot3(world, d) < 0; }
    for (uint32_t i = 0; i < p.count; i++) {
      float P[3], N[3] = {0}; for (int r = 0; r < 3; r++) P[r] = m[r] * comp(&p, i, 0) + m[4 + r] * comp(&p, i, 1) + m[8 + r] * comp(&p, i, 2) + m[12 + r];
      if (hn) { for (int r = 0; r < 3; r++) N[r] = k[0][r] * comp(&n, i, 0) + k[1][r] * comp(&n, i, 1) + k[2][r] * comp(&n, i, 2); if (flip) for (int r = 0; r < 3; r++) N[r] = -N[r]; norm3(N); }
      vert(g, P[0], -P[2], P[1], N[0], -N[2], N[1], ht ? comp(&t, i, 0) : 0, ht ? comp(&t, i, 1) : 0); /* glTF +Y up to +Z up */
    }
    uint32_t count = hi ? ix.count : p.count;
    for (uint32_t i = 0; i + 2 < count; i += 3) {
      uint32_t x = hi ? index_of(&ix, i) : i, y = hi ? index_of(&ix, i + 1) : i + 1, z = hi ? index_of(&ix, i + 2) : i + 2; if (x >= p.count || y >= p.count || z >= p.count) return false;
      raw_tri(g, v0 + x, v0 + (flip ? z : y), v0 + (flip ? y : z));
    }
    if (!hn) geo_normals(g, v0, t0);
    geo_tangents(g, v0, t0); Acc tg;
    if (rig && !rig_primitive(rig, root, bin, nbin, (uint32_t)id, node, pr, (uint32_t)(q - out->part), v0, p.count)) return false;
    for (uint32_t i = t0; mirror && i < g->nt; i++) { uint32_t x = g->t[i].i[1]; g->t[i].i[1] = g->t[i].i[2]; g->t[i].i[2] = x; }
    if (accessor(root, bin, nbin, jget(at, "TANGENT"), &tg) && tg.comps == 4 && tg.count == p.count)
      for (uint32_t i = 0; i < p.count; i++) { float T[3], w = comp(&tg, i, 3); for (int r = 0; r < 3; r++) T[r] = m[r] * comp(&tg, i, 0) + m[4 + r] * comp(&tg, i, 1) + m[8 + r] * comp(&tg, i, 2); if (norm3(T) > 0 && w != 0) { float *o = g->v[v0 + i].t; o[0] = T[0]; o[1] = -T[2]; o[2] = T[1]; o[3] = flip ? -w : w; } }
  }
  J *kids = jget(node, "children"); for (int64_t i = 0; jat(kids, i); i++) if (!glb_node(root, bin, nbin, json_object_get_int64(jat(kids, i)), world, depth + 1, out, rig)) return false;
  return true;
}
static bool load_glb(const char *path, Asset *out, Rig *rig, const char *clip) { /* rig: NULL for a still mesh */
  uint64_t n; uint8_t *b = slurp(path, &n); if (!b) return false;
  uint32_t h[5]; bool ok = false; J *root = NULL; if (n >= 20) memcpy(h, b, 20);
  if (n >= 20 && h[0] == 0x46546C67 && h[1] == 2 && h[4] == 0x4E4F534A && 20ull + h[3] <= n) {
    json_tokener *tok = json_tokener_new(); root = json_tokener_parse_ex(tok, (char *)b + 20, (int)h[3]); json_tokener_free(tok);
    uint64_t at = 20ull + h[3]; uint32_t c[2] = {0}; if (at + 8 <= n) memcpy(c, b + at, 8);
    if (root && c[1] == 0x004E4942 && at + 8 + c[0] <= n) {
      static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; J *list = jget(jat(jget(root, "scenes"), (int64_t)jnum(root, "scene", 0)), "nodes"); ok = list != NULL && (!rig || rig_nodes(rig, root));
      for (int64_t i = 0; ok && jat(list, i); i++) ok = glb_node(root, b + at + 8, c[0], json_object_get_int64(jat(list, i)), I, 0, out, rig);
      if (ok && rig && !(ok = rig_clip(rig, root, b + at + 8, c[0], clip))) rig->bad = "no such clip";
    }
  }
  if (root) json_object_put(root);
  while (nloose) free(loose[--nloose]);
  free(b); return ok && out->n;
}
