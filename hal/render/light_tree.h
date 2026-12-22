/* Many-light tree: one binary light BVH over the analytic lights and every triangle of small emissive
 * objects, with PBRT-v4 light bounds and SAOH splits (Conty Estevez & Kulla 2018; PBRT 4th ed. 12.6.3).
 * wfBounce samples it by stochastic descent and walks leaf to root for MIS. C port of runtime/light_tree.h. */
#pragma once
#include "geometry.h"
#define LT_LEAF 0x80000000u
#define LT_ROOT 0xffffffffu
typedef struct { float lo[3], power, hi[3], cosO, axis[3], cosE; uint32_t child, parent, twoSided, pad; } LtNode;
typedef struct { float p0[3]; uint32_t kind; float e1[3]; uint32_t light; float e2[3], area, rad[3]; uint32_t leaf; } LtEmitter; /* kind 0: analytic light, 1: triangle, 2: one-sided triangle */
typedef struct { float lo[3], hi[3], w[3], phi, cosO, cosE; bool two; } LtBounds;
typedef struct { LtEmitter *e; LtBounds *b, *nb; LtNode *nodes; uint32_t *order, n, cap, count, built; float quality; } LightTree; /* nb: each node's bounds; built: how many emitters the nodes hold, 0 to start over */

static float lt_c1(float x) { return x < -1 ? -1 : x > 1 ? 1 : x; }
static float lt_lum(const float *c) { return fmaxf(.2126f * c[0] + .7152f * c[1] + .0722f * c[2], 0); }
static void lt_cone(const LtBounds *a, const LtBounds *b, LtBounds *o) { /* PBRT-v4 DirectionCone union */
  float ta = acosf(lt_c1(a->cosO)), tb = acosf(lt_c1(b->cosO)), td = acosf(lt_c1(dot3(a->w, b->w))), PI = 3.14159265f;
  if (fminf(td + tb, PI) <= ta) { memcpy(o->w, a->w, 12); o->cosO = a->cosO; return; }
  if (fminf(td + ta, PI) <= tb) { memcpy(o->w, b->w, 12); o->cosO = b->cosO; return; }
  float to = (ta + td + tb) * .5f, r[3], x[3]; cross(r, a->w, b->w);
  if (to >= PI || norm3(r) == 0) { memcpy(o->w, a->w, 12); o->cosO = -1; return; }
  float c = cosf(to - ta), s = sinf(to - ta); cross(x, r, a->w); for (int i = 0; i < 3; i++) o->w[i] = a->w[i] * c + x[i] * s;
  o->cosO = cosf(to);
}
static LtBounds lt_union(const LtBounds *a, const LtBounds *b) {
  LtBounds u = a->phi > 0 ? *a : *b; for (int i = 0; i < 3; i++) u.lo[i] = fminf(a->lo[i], b->lo[i]), u.hi[i] = fmaxf(a->hi[i], b->hi[i]);
  if (a->phi > 0 && b->phi > 0) { u.phi = a->phi + b->phi; u.cosE = fminf(a->cosE, b->cosE); u.two = a->two || b->two; lt_cone(a, b, &u); }
  return u;
}
static float lt_cost(const LtBounds *b, const float *ext, int axis) {
  if (b->phi <= 0) return 0;
  float PI = 3.14159265f, to = acosf(lt_c1(b->cosO)), te = acosf(lt_c1(b->cosE)), tw = fminf(to + te, PI), so = sqrtf(fmaxf(1 - b->cosO * b->cosO, 0)), d[3];
  float m = 2 * PI * (1 - b->cosO) + PI * .5f * (2 * tw * so - cosf(to - 2 * tw) - 2 * to * so + b->cosO); for (int i = 0; i < 3; i++) d[i] = b->hi[i] - b->lo[i];
  return b->phi * m * fmaxf(fmaxf(ext[0], ext[1]), ext[2]) / fmaxf(ext[axis], 1e-12f) * 2 * (d[0] * d[1] + d[1] * d[2] + d[2] * d[0]);
}
static float lt_mid(const LightTree *t, uint32_t e, int k) { return (t->b[e].lo[k] + t->b[e].hi[k]) * .5f; }
static void lt_store(LightTree *t, uint32_t node, const LtBounds *u, uint32_t child, uint32_t parent) {
  LtNode *o = &t->nodes[node]; *o = (LtNode){.power = u->phi, .cosO = u->cosO, .cosE = u->cosE, .child = child, .parent = parent, .twoSided = u->two}; memcpy(o->lo, u->lo, 12); memcpy(o->hi, u->hi, 12); memcpy(o->axis, u->w, 12); t->nb[node] = *u;
}
static LtBounds lt_node(LightTree *t, uint32_t node, uint32_t parent, uint32_t first, uint32_t n) {
  enum { B = 12 }; LtBounds u; uint32_t child;
  if (n == 1) { child = LT_LEAF | t->order[first]; u = t->b[t->order[first]]; t->e[t->order[first]].leaf = node; }
  else {
    float lo[3], hi[3], ext[3], best = INFINITY; int axis = -1, split = 0;
    for (int k = 0; k < 3; k++) { lo[k] = INFINITY; hi[k] = -INFINITY; for (uint32_t i = first; i < first + n; i++) { float c = lt_mid(t, t->order[i], k); lo[k] = fminf(lo[k], c); hi[k] = fmaxf(hi[k], c); } ext[k] = hi[k] - lo[k]; }
#define LT_BIN(e, k) ((int)fminf(B * (lt_mid(t, e, k) - lo[k]) / ext[k], B - 1))
    for (int k = 0; k < 3; k++) if (ext[k] > 0) {
      LtBounds bin[B], right[B], left; bool used[B] = {0}, any = false;
      for (uint32_t i = first; i < first + n; i++) { uint32_t e = t->order[i]; int b = LT_BIN(e, k); bin[b] = used[b] ? lt_union(&bin[b], &t->b[e]) : t->b[e]; used[b] = true; }
      for (int b = B - 1; b > 0; b--) { if (used[b]) right[b] = any ? lt_union(&right[b + 1], &bin[b]) : bin[b]; else if (any) right[b] = right[b + 1]; else memset(&right[b], 0, sizeof *right); any |= used[b]; }
      left = bin[0]; /* the lowest centroid always falls in bin 0 */
      for (int s = 0; s < B - 1; s++) { if (s && used[s]) left = lt_union(&left, &bin[s]); float c = lt_cost(&left, ext, k) + lt_cost(&right[s + 1], ext, k); if (c < best) best = c, axis = k, split = s; }
    }
    uint32_t mid = first + n / 2;
    if (axis >= 0) { uint32_t a = first, b = first + n; while (a < b) { uint32_t e = t->order[a]; if (LT_BIN(e, axis) <= split) a++; else t->order[a] = t->order[--b], t->order[b] = e; } if (a > first && a < first + n) mid = a; }
    child = t->count; t->count += 2; LtBounds l = lt_node(t, child, node, first, mid - first), r = lt_node(t, child + 1, node, mid, first + n - mid); u = lt_union(&l, &r);
  }
  lt_store(t, node, &u, child, parent); return u;
}
static void lt_add(LightTree *t, LtEmitter e, LtBounds b) {
  if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 1024; t->e = realloc(t->e, t->cap * sizeof *t->e); t->b = realloc(t->b, t->cap * sizeof *t->b); t->order = realloc(t->order, t->cap * 4ul); t->nodes = realloc(t->nodes, t->cap * 2ul * sizeof *t->nodes); t->nb = realloc(t->nb, t->cap * 2ul * sizeof *t->nb); }
  t->order[t->n] = t->n; t->e[t->n] = e; t->b[t->n++] = b;
}
static void lt_light(LightTree *t, const LightGpu *l, uint32_t id) {
  LtEmitter e = {.light = id}; LtBounds b = {.w = {0, 0, 1}, .cosO = -1}; memcpy(e.rad, l->rad, 12); memcpy(e.p0, l->c, 12); float L = l->power > 0 ? lt_lum(l->rad) : 0, PI = 3.14159265f;
  if (l->kind == 0) { e.area = 4 * PI * l->radius * l->radius; b.phi = PI * e.area * L; for (int i = 0; i < 3; i++) b.lo[i] = l->c[i] - l->radius, b.hi[i] = l->c[i] + l->radius; }
  else { e.area = l->invArea > 0 ? 1 / l->invArea : 0; b.two = l->kind == 1; b.phi = (b.two ? 2 : 1) * PI * e.area * L; b.cosO = 1; memcpy(b.w, l->n, 12); for (int i = 0; i < 3; i++) { float x = fabsf(l->u[i]) + fabsf(l->v[i]); b.lo[i] = l->c[i] - x; b.hi[i] = l->c[i] + x; } }
  lt_add(t, e, b);
}
static void lt_triangle(LightTree *t, float p[3][3], const float *rad, bool front) { /* front: shines along e1 x e2 only */
  LtEmitter e = {.kind = front ? 2 : 1, .light = LT_ROOT}; LtBounds b = {.cosO = 1, .two = !front}; memcpy(e.p0, p[0], 12); memcpy(e.rad, rad, 12);
  for (int i = 0; i < 3; i++) { e.e1[i] = p[1][i] - p[0][i]; e.e2[i] = p[2][i] - p[0][i]; b.lo[i] = fminf(p[0][i], fminf(p[1][i], p[2][i])); b.hi[i] = fmaxf(p[0][i], fmaxf(p[1][i], p[2][i])); }
  cross(b.w, e.e1, e.e2); e.area = .5f * norm3(b.w); if (e.area <= 0) b.w[0] = b.w[1] = 0, b.w[2] = 1;
  b.phi = (front ? 1 : 2) * 3.14159265f * e.area * lt_lum(rad); lt_add(t, e, b);
}
static float lt_quality(const LightTree *t) { /* what loose nodes cost: power times surface */
  double q = 0; for (uint32_t i = 0; i < t->count; i++) { const LtBounds *b = &t->nb[i]; if (b->phi <= 0) continue; float x = b->hi[0] - b->lo[0], y = b->hi[1] - b->lo[1], z = b->hi[2] - b->lo[2]; q += b->phi * (x * y + y * z + z * x); }
  return (float)q;
}
/* The same emitters a moment later keep their tree: children follow their parent, so one backward pass renews
 * the bounds. It only steers the sampling, so an older tree costs noise, never accuracy; a loose one is rebuilt. */
static void lt_build(LightTree *t) {
  if (t->built == t->n && t->n) {
    for (uint32_t i = t->count; i--;) { uint32_t c = t->nodes[i].child, e = c & ~LT_LEAF; LtBounds u; if (c & LT_LEAF) u = t->b[e], t->e[e].leaf = i; else u = lt_union(&t->nb[c], &t->nb[c + 1]); lt_store(t, i, &u, c, t->nodes[i].parent); }
    if (lt_quality(t) <= 1.2f * t->quality) return;
  }
  for (uint32_t i = 0; i < t->n; i++) t->order[i] = i;
  t->count = 1; t->built = t->n; if (t->n) lt_node(t, 0, LT_ROOT, 0, t->n);
  t->quality = lt_quality(t);
}
