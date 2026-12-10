// Contact candidate detection (CPU broad + narrow phase), port of nedo/collision/hash.py.
//
// Pairs within `radius` at the given positions: vertex-triangle (surface vertex against
// collision face) and undirected edge-edge (a < b), skipping pairs whose primitives share a
// one-ring neighbourhood (filter_rings = 2) and pairs excluded at rest (rest_exclusion_radius).
// Spatial hash with cells as large as the largest expanded primitive, counting sort, and per
// worker "stamp" arrays for de-duplication; output order is deterministic (by query primitive).
#pragma once
#include "nedo_model.h"
#include <dispatch/dispatch.h>

typedef struct { uint32_t v[4]; } Quad;
typedef struct { Quad *a; size_t n, cap; } QuadVec;
static void quad_push(QuadVec *q, Quad x) {
    if (q->n == q->cap) { q->cap = q->cap ? q->cap * 2 : 1024; q->a = realloc(q->a, q->cap * sizeof(Quad)); }
    q->a[q->n++] = x;
}

typedef struct {
    uint64_t *vt, *ee;  // sorted exclusion keys v * nFaces + f, a * nEdges + b
    size_t nvt, nee;
} Exclusions;

static int key_in(const uint64_t *keys, size_t n, uint64_t k) {
    size_t lo = 0, hi = n;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (keys[mid] < k) lo = mid + 1; else hi = mid; }
    return lo < n && keys[lo] == k;
}

static float point_triangle_dist(V3 p, V3 a, V3 b, V3 c) {
    V3 ab = vsub(b, a), ac = vsub(c, a), n = vcross(ab, ac);
    float area = vdot(n, n);
    if (area > 0) {
        V3 ap = vsub(p, a);
        float v = vdot(vcross(ap, ac), n) / area, w = vdot(vcross(ab, ap), n) / area, u = 1 - v - w;
        if (u >= 0 && v >= 0 && w >= 0) return vlen(vsub(p, vadd(a, vadd(vmul(ab, v), vmul(ac, w)))));
    }
    float best = vlen(vsub(p, a));
    V3 e[3][2] = {{a, b}, {b, c}, {c, a}};
    for (int k = 0; k < 3; ++k) {
        V3 d = vsub(e[k][1], e[k][0]);
        float l = vdot(d, d);
        if (l <= 0) continue;
        float t = fminf(fmaxf(vdot(vsub(p, e[k][0]), d) / l, 0), 1);
        best = fminf(best, vlen(vsub(p, vadd(e[k][0], vmul(d, t)))));
    }
    return best;
}

// warp closest_point_edge_edge distance (same as src/gpu/energy.clvr edgeEdge).
static float segment_dist(V3 p1, V3 q1, V3 p2, V3 q2, float eps) {
    V3 d1 = vsub(q1, p1), d2 = vsub(q2, p2), r = vsub(p1, p2);
    float a = vdot(d1, d1), e = vdot(d2, d2), f = vdot(d2, r), s = 0, t = 0;
    if (a <= eps && e <= eps) {
    } else if (a <= eps) {
        t = fminf(fmaxf(f / e, 0), 1);
    } else if (e <= eps) {
        s = fminf(fmaxf(-vdot(d1, r) / a, 0), 1);
    } else {
        float c = vdot(d1, r), b = vdot(d1, d2), den = a * e - b * b;
        s = den > 0 ? fminf(fmaxf((b * f - c * e) / den, 0), 1) : 0;
        t = (b * s + f) / e;
        if (t < 0) { t = 0; s = fminf(fmaxf(-c / a, 0), 1); }
        else if (t > 1) { t = 1; s = fminf(fmaxf((b - c) / a, 0), 1); }
    }
    return vlen(vsub(vadd(p2, vmul(d2, t)), vadd(p1, vmul(d1, s))));
}

static inline uint32_t cell_hash(int x, int y, int z, uint32_t mask) {
    return ((uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ (uint32_t)z * 83492791u) & mask;
}

typedef struct {
    uint32_t mask, *start, *items;  // bucket b holds items[start[b] .. start[b+1])
    float cell;
    V3 origin;
} Grid;

static inline int grid_coord(const Grid *g, float v, float o) { return (int)floorf((v - o) / g->cell); }

// Insert primitives (k vertices each) by AABB expanded by `pad`.
static Grid grid_build(const float *P, const uint32_t *prims, size_t count, int k, float pad, float cell) {
    Grid g = {0};
    g.cell = cell;
    g.origin = v3(-1000, -1000, -1000);
    size_t entries = 0;
    int (*range)[6] = malloc(MAX(count, 1u) * sizeof(*range));
    for (size_t i = 0; i < count; ++i) {
        V3 lo = vget(P, prims[i * k]), hi = lo;
        for (int q = 1; q < k; ++q) { V3 p = vget(P, prims[i * k + q]); lo = vmin(lo, p); hi = vmax(hi, p); }
        int *r = range[i];
        r[0] = grid_coord(&g, lo.x - pad, g.origin.x); r[3] = grid_coord(&g, hi.x + pad, g.origin.x);
        r[1] = grid_coord(&g, lo.y - pad, g.origin.y); r[4] = grid_coord(&g, hi.y + pad, g.origin.y);
        r[2] = grid_coord(&g, lo.z - pad, g.origin.z); r[5] = grid_coord(&g, hi.z + pad, g.origin.z);
        size_t cells = (size_t)(r[3] - r[0] + 1) * (r[4] - r[1] + 1) * (r[5] - r[2] + 1);
        if (cells > 4096 || !isfinite(lo.x + hi.x + lo.y + hi.y + lo.z + hi.z)) NEDO_DIE("contact detection: a primitive spans too many cells (non-finite or exploded positions)");
        entries += cells;
    }
    uint32_t buckets = 1024;
    while (buckets < 2 * entries) buckets <<= 1;
    g.mask = buckets - 1;
    g.start = calloc(buckets + 1, 4);
    g.items = malloc(MAX(entries, 1u) * 4);
    for (size_t i = 0; i < count; ++i) {
        int *r = range[i];
        for (int x = r[0]; x <= r[3]; ++x) for (int y = r[1]; y <= r[4]; ++y) for (int z = r[2]; z <= r[5]; ++z) g.start[cell_hash(x, y, z, g.mask) + 1]++;
    }
    for (uint32_t b = 0; b < buckets; ++b) g.start[b + 1] += g.start[b];
    uint32_t *fill = calloc(buckets, 4);
    for (size_t i = 0; i < count; ++i) {
        int *r = range[i];
        for (int x = r[0]; x <= r[3]; ++x) for (int y = r[1]; y <= r[4]; ++y) for (int z = r[2]; z <= r[5]; ++z) {
            uint32_t b = cell_hash(x, y, z, g.mask);
            g.items[g.start[b] + fill[b]++] = (uint32_t)i;
        }
    }
    free(fill);
    free(range);
    return g;
}
static void grid_free(Grid *g) { free(g->start); free(g->items); }

static float mean_edge_length(const NedoModel *m, const float *P) {
    double s = 0;
    size_t ne = m->edges.n / 2;
    for (size_t e = 0; e < ne; ++e) s += vlen(vsub(vget(P, m->edges.a[2 * e]), vget(P, m->edges.a[2 * e + 1])));
    return ne ? (float)(s / ne) : 0.01f;
}

// Returns VT pairs first (v, f0, f1, f2), then EE pairs (a0, a1, b0, b1); *nvt = VT count.
static QuadVec detect_pairs(const NedoModel *m, const float *P, float radius, float edgeEps, const Exclusions *ex,
                            size_t *nvtOut) {
    size_t nf = m->faces.n / 3, ne = m->edges.n / 2;
    double T0 = CFAbsoluteTimeGetCurrent();
    float cell = fmaxf(radius, mean_edge_length(m, P));
    Grid gf = grid_build(P, m->faces.a, nf, 3, radius, cell);
    Grid ge = grid_build(P, m->edges.a, ne, 2, radius, cell);
    double T1 = CFAbsoluteTimeGetCurrent();
    enum { CHUNKS = 64 };
    QuadVec *vtOut = calloc(CHUNKS, sizeof(QuadVec)), *eeOut = calloc(CHUNKS, sizeof(QuadVec));
    const uint32_t *F = m->faces.a, *E = m->edges.a;
    dispatch_apply(CHUNKS, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
        uint32_t *stampF = calloc(MAX(nf, 1u), 4), *stampE = calloc(MAX(ne, 1u), 4);
        size_t v0 = m->n * c / CHUNKS, v1 = m->n * (c + 1) / CHUNKS;
        for (size_t v = v0; v < v1; ++v) {
            if (!m->surface[v]) continue;
            V3 p = vget(P, (uint32_t)v);
            uint32_t b = cell_hash(grid_coord(&gf, p.x, gf.origin.x), grid_coord(&gf, p.y, gf.origin.y), grid_coord(&gf, p.z, gf.origin.z), gf.mask);
            QuadVec local = {0};
            for (uint32_t k = gf.start[b]; k < gf.start[b + 1]; ++k) {
                uint32_t f = gf.items[k];
                if (stampF[f] == v + 1) continue;
                stampF[f] = (uint32_t)v + 1;
                const uint32_t *t = F + 3 * f;
                if (model_near(m, (uint32_t)v, t[0]) || model_near(m, (uint32_t)v, t[1]) || model_near(m, (uint32_t)v, t[2])) continue;
                if (point_triangle_dist(p, vget(P, t[0]), vget(P, t[1]), vget(P, t[2])) >= radius) continue;
                if (ex->nvt && key_in(ex->vt, ex->nvt, (uint64_t)v * nf + f)) continue;
                quad_push(&local, (Quad){{(uint32_t)v, t[0], t[1], t[2]}});
            }
            // keep face order deterministic within a vertex
            int (^byFace)(const void *, const void *) = ^int(const void *x, const void *y) {
                const Quad *a = x, *bq = y;
                for (int q = 1; q < 4; ++q) if (a->v[q] != bq->v[q]) return a->v[q] < bq->v[q] ? -1 : 1;
                return 0;
            };
            if (local.n > 1) qsort_b(local.a, local.n, sizeof(Quad), byFace);
            for (size_t q = 0; q < local.n; ++q) quad_push(&vtOut[c], local.a[q]);
            free(local.a);
        }
        size_t e0 = ne * c / CHUNKS, e1 = ne * (c + 1) / CHUNKS;
        for (size_t a = e0; a < e1; ++a) {
            V3 p = vget(P, E[2 * a]), q = vget(P, E[2 * a + 1]);
            V3 lo = vmin(p, q), hi = vmax(p, q);
            U32Vec cand = {0};
            for (int x = grid_coord(&ge, lo.x, ge.origin.x); x <= grid_coord(&ge, hi.x, ge.origin.x); ++x)
                for (int y = grid_coord(&ge, lo.y, ge.origin.y); y <= grid_coord(&ge, hi.y, ge.origin.y); ++y)
                    for (int z = grid_coord(&ge, lo.z, ge.origin.z); z <= grid_coord(&ge, hi.z, ge.origin.z); ++z) {
                        uint32_t b = cell_hash(x, y, z, ge.mask);
                        for (uint32_t k = ge.start[b]; k < ge.start[b + 1]; ++k) {
                            uint32_t e = ge.items[k];
                            if (e <= a || stampE[e] == a + 1) continue;
                            stampE[e] = (uint32_t)a + 1;
                            u32_push(&cand, e);
                        }
                    }
            int (^byU32)(const void *, const void *) = ^int(const void *x, const void *y) {
                uint32_t u = *(const uint32_t *)x, w = *(const uint32_t *)y;
                return u < w ? -1 : u > w;
            };
            if (cand.n > 1) qsort_b(cand.a, cand.n, 4, byU32);
            for (size_t k = 0; k < cand.n; ++k) {
                uint32_t e = cand.a[k];
                uint32_t a0 = E[2 * a], a1 = E[2 * a + 1], b0 = E[2 * e], b1 = E[2 * e + 1];
                if (model_near(m, a0, b0) || model_near(m, a0, b1) || model_near(m, a1, b0) || model_near(m, a1, b1)) continue;
                if (segment_dist(p, q, vget(P, b0), vget(P, b1), edgeEps) >= radius) continue;
                if (ex->nee && key_in(ex->ee, ex->nee, (uint64_t)a * ne + e)) continue;
                quad_push(&eeOut[c], (Quad){{a0, a1, b0, b1}});
            }
            free(cand.a);
        }
        free(stampF);
        free(stampE);
    });
    double T2 = CFAbsoluteTimeGetCurrent();
    QuadVec out = {0};
    for (int c = 0; c < CHUNKS; ++c) { for (size_t k = 0; k < vtOut[c].n; ++k) quad_push(&out, vtOut[c].a[k]); free(vtOut[c].a); }
    *nvtOut = out.n;
    for (int c = 0; c < CHUNKS; ++c) { for (size_t k = 0; k < eeOut[c].n; ++k) quad_push(&out, eeOut[c].a[k]); free(eeOut[c].a); }
    free(vtOut);
    free(eeOut);
    grid_free(&gf);
    grid_free(&ge);
    if (getenv("NEDO_DETECT_TIMES")) fprintf(stderr, "detect: grid %.1f ms, query %.1f ms, merge %.1f ms, %zu pairs\n", (T1 - T0) * 1e3, (T2 - T1) * 1e3, (CFAbsoluteTimeGetCurrent() - T2) * 1e3, out.n);
    return out;
}

// Rest exclusions (SurfaceDetector._add_rest_exclusions): pairs within `radius` at rest.
static Exclusions rest_exclusions(const NedoModel *m, float radius, float edgeEps) {
    Exclusions ex = {0};
    if (!(radius > 0)) return ex;
    Exclusions none = {0};
    size_t nvt;
    QuadVec q = detect_pairs(m, m->rest.a, radius, edgeEps, &none, &nvt);
    size_t nf = m->faces.n / 3, ne = m->edges.n / 2;
    // face / edge ids from vertex tuples
    typedef struct { uint64_t key; uint32_t id; } KeyId;
    KeyId *fk = malloc(MAX(nf, 1u) * sizeof(KeyId)), *ek = malloc(MAX(ne, 1u) * sizeof(KeyId));
    for (size_t f = 0; f < nf; ++f) {
        const uint32_t *t = m->faces.a + 3 * f;
        fk[f] = (KeyId){((uint64_t)t[0] << 42) | ((uint64_t)t[1] << 21) | t[2], (uint32_t)f};
    }
    for (size_t e = 0; e < ne; ++e) ek[e] = (KeyId){((uint64_t)m->edges.a[2 * e] << 32) | m->edges.a[2 * e + 1], (uint32_t)e};
    int (^byKey)(const void *, const void *) = ^int(const void *x, const void *y) {
        uint64_t a = ((const KeyId *)x)->key, b = ((const KeyId *)y)->key;
        return a < b ? -1 : a > b;
    };
    qsort_b(fk, nf, sizeof(KeyId), byKey);
    qsort_b(ek, ne, sizeof(KeyId), byKey);
    U32Vec dummy = {0};
    (void)dummy;
    ex.vt = malloc(MAX(nvt, 1u) * 8);
    ex.ee = malloc(MAX(2 * (q.n - nvt), 1u) * 8);
    for (size_t k = 0; k < q.n; ++k) {
        Quad p = q.a[k];
        if (k < nvt) {
            KeyId probe = {((uint64_t)p.v[1] << 42) | ((uint64_t)p.v[2] << 21) | p.v[3], 0};
            KeyId *hit = bsearch_b(&probe, fk, nf, sizeof(KeyId), byKey);
            if (hit) ex.vt[ex.nvt++] = (uint64_t)p.v[0] * nf + hit->id;
        } else {
            KeyId pa = {((uint64_t)p.v[0] << 32) | p.v[1], 0}, pb = {((uint64_t)p.v[2] << 32) | p.v[3], 0};
            KeyId *ha = bsearch_b(&pa, ek, ne, sizeof(KeyId), byKey), *hb = bsearch_b(&pb, ek, ne, sizeof(KeyId), byKey);
            if (ha && hb) { ex.ee[ex.nee++] = (uint64_t)ha->id * ne + hb->id; ex.ee[ex.nee++] = (uint64_t)hb->id * ne + ha->id; }
        }
    }
    qsort(ex.vt, ex.nvt, 8, cmp_u64);
    qsort(ex.ee, ex.nee, 8, cmp_u64);
    free(fk); free(ek); free(q.a);
    return ex;
}
