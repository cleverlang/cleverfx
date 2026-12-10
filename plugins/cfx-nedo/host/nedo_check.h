// Penetration audit of a frame: what the gate "zero penetrations" is measured with.
//   collider: signed distance of every vertex, edge midpoint and face centroid to each collider
//   self:     edge-triangle intersections between primitives that share no vertex (all bodies of
//             a group: layer against layer and a layer against itself)
#pragma once
#include "nedo_solver.h"

typedef struct {
    uint64_t colliderInside;    // samples with signed distance < 0
    float colliderMin;          // smallest signed distance seen (m)
    uint64_t selfIntersections; // intersecting edge-triangle pairs that DAT protects
    uint64_t localFolds;        // crossings between 1-ring-adjacent primitives
} FrameAudit;

// Möller-Trumbore segment-triangle test (strict interior, both directions).
static int segment_hits_triangle(V3 p, V3 q, V3 a, V3 b, V3 c) {
    V3 d = vsub(q, p), e1 = vsub(b, a), e2 = vsub(c, a);
    V3 h = vcross(d, e2);
    double det = vdot(e1, h);
    if (fabs(det) < 1e-18) return 0;
    double inv = 1.0 / det;
    V3 s = vsub(p, a);
    double u = vdot(s, h) * inv;
    if (u <= 0 || u >= 1) return 0;
    V3 qv = vcross(s, e1);
    double v = vdot(d, qv) * inv;
    if (v <= 0 || u + v >= 1) return 0;
    double t = vdot(e2, qv) * inv;
    return t > 0 && t < 1;
}

// Returns intersections between primitives DAT protects (not 1-ring adjacent); *local gets the
// crossings between 1-ring-adjacent primitives, which the topology filter (filter_rings = 2)
// leaves to the elastic energy, upstream as here.
static uint64_t self_intersections(const NedoModel *m, const float *P, uint64_t *local) {
    size_t nf = m->faces.n / 3, ne = m->edges.n / 2;
    if (local) *local = 0;
    if (!nf) return 0;
    float cell = fmaxf(1.5f * mean_edge_length(m, P), 1e-4f);
    Grid gf = grid_build(P, m->faces.a, nf, 3, 0.0f, cell);
    enum { CHUNKS = 64 };
    __block uint64_t total = 0;
    uint64_t *counts = calloc(2 * CHUNKS, 8);
    const uint32_t *F = m->faces.a, *E = m->edges.a;
    dispatch_apply(CHUNKS, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
        uint32_t *stamp = calloc(nf, 4);
        for (size_t e = ne * c / CHUNKS; e < ne * (c + 1) / CHUNKS; ++e) {
            uint32_t a0 = E[2 * e], a1 = E[2 * e + 1];
            V3 p = vget(P, a0), q = vget(P, a1), lo = vmin(p, q), hi = vmax(p, q);
            for (int x = grid_coord(&gf, lo.x, gf.origin.x); x <= grid_coord(&gf, hi.x, gf.origin.x); ++x)
                for (int y = grid_coord(&gf, lo.y, gf.origin.y); y <= grid_coord(&gf, hi.y, gf.origin.y); ++y)
                    for (int z = grid_coord(&gf, lo.z, gf.origin.z); z <= grid_coord(&gf, hi.z, gf.origin.z); ++z) {
                        uint32_t b = cell_hash(x, y, z, gf.mask);
                        for (uint32_t k = gf.start[b]; k < gf.start[b + 1]; ++k) {
                            uint32_t f = gf.items[k];
                            if (stamp[f] == e + 1) continue;
                            stamp[f] = (uint32_t)e + 1;
                            const uint32_t *t = F + 3 * f;
                            if (t[0] == a0 || t[1] == a0 || t[2] == a0 || t[0] == a1 || t[1] == a1 || t[2] == a1) continue;
                            if (segment_hits_triangle(p, q, vget(P, t[0]), vget(P, t[1]), vget(P, t[2]))) {
                                int near = 0;
                                for (int z2 = 0; z2 < 3; ++z2) near |= model_near(m, a0, t[z2]) || model_near(m, a1, t[z2]);
                                counts[2 * c + (near ? 1 : 0)]++;
                                if (getenv("NEDO_DEBUG_PAIRS"))
                                    fprintf(stderr, "  hit edge (%u,%u) face (%u,%u,%u) ring-near %d\n", a0, a1, t[0], t[1], t[2], near);
                            }
                        }
                    }
        }
        free(stamp);
    });
    for (int c = 0; c < CHUNKS; ++c) { total += counts[2 * c]; if (local) *local += counts[2 * c + 1]; }
    free(counts);
    grid_free(&gf);
    return total;
}

static void audit_colliders(const NedoModel *m, const float *P, const ColliderSpec *cs, uint32_t nc, double t, FrameAudit *a) {
    for (uint32_t k = 0; k < nc; ++k) {
        Xform x = collider_sim(&cs[k], t);
        for (uint32_t i = 0; i < m->n; ++i) {
            if (m->isTet && !m->surface[i]) continue;
            float d = collider_sdf(&cs[k], &x, vget(P, i));
            if (d < 0) a->colliderInside++;
            if (d < a->colliderMin) a->colliderMin = d;
        }
        for (size_t e = 0; e < m->edges.n / 2; ++e) {
            V3 mid = vmul(vadd(vget(P, m->edges.a[2 * e]), vget(P, m->edges.a[2 * e + 1])), 0.5f);
            float d = collider_sdf(&cs[k], &x, mid);
            if (d < 0) a->colliderInside++;
            if (d < a->colliderMin) a->colliderMin = d;
        }
        for (size_t f = 0; f < m->faces.n / 3; ++f) {
            const uint32_t *tr = m->faces.a + 3 * f;
            V3 c = vmul(vadd(vget(P, tr[0]), vadd(vget(P, tr[1]), vget(P, tr[2]))), 1.0f / 3);
            float d = collider_sdf(&cs[k], &x, c);
            if (d < 0) a->colliderInside++;
            if (d < a->colliderMin) a->colliderMin = d;
        }
    }
}

static uint64_t debug_self_impl(Group *gr, NSString *name, const char *stage, int it) {
    const NedoF4 *x = nedo_ptr(gr->g, name);
    float *P = malloc((size_t)gr->model.n * 12);
    for (uint32_t i = 0; i < gr->model.n; ++i) { P[3 * i] = x[i].x; P[3 * i + 1] = x[i].y; P[3 * i + 2] = x[i].z; }
    uint64_t loc = 0, c = self_intersections(&gr->model, P, &loc);
    static uint64_t last = 0;
    if (c != last) fprintf(stderr, "debug: step %llu %s %d: self-intersections %llu -> %llu, local folds %llu (pairs %u)\n", gr->steps, stage, it, last, c, loc, gr->p->nPairs);
    last = c;
    free(P);
    return c;
}
