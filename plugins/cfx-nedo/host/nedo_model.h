// Solver groups: rest geometry, topology and material, as upstream nedo/model.py builds them.
//
// A group is one NeDO model (one learned-optimizer history): either cloth (any number of sheet
// bodies, concatenated) or volumetric (tetrahedral bodies). Coordinates are NeDO's frame:
// metres, +Y up. Edges are the sorted unique (min, max) pairs, the order upstream's
// mesh_topology produces, so pair indices in tests line up with the reference.
#pragma once
#include "nedo_gpu.h"

typedef struct { float x, y, z; } V3;
static inline V3 v3(float x, float y, float z) { return (V3){x, y, z}; }
static inline V3 vadd(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline V3 vsub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline V3 vmul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline float vdot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V3 vcross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline float vlen(V3 a) { return sqrtf(vdot(a, a)); }
static inline V3 vnorm(V3 a) { float l = vlen(a); return l > 0 ? vmul(a, 1.0f / l) : a; }
static inline V3 vmin(V3 a, V3 b) { return v3(fminf(a.x, b.x), fminf(a.y, b.y), fminf(a.z, b.z)); }
static inline V3 vmax(V3 a, V3 b) { return v3(fmaxf(a.x, b.x), fmaxf(a.y, b.y), fmaxf(a.z, b.z)); }
static inline V3 vget(const float *p, uint32_t i) { return v3(p[3 * i], p[3 * i + 1], p[3 * i + 2]); }
static inline void vset(float *p, uint32_t i, V3 v) { p[3 * i] = v.x; p[3 * i + 1] = v.y; p[3 * i + 2] = v.z; }
// CleverFX world (Z-up) <-> NeDO (Y-up): (X, Y, Z)_world = (x, -z, y)_sim.
static inline V3 world_to_sim(V3 w) { return v3(w.x, w.z, -w.y); }
static inline V3 sim_to_world(V3 s) { return v3(s.x, -s.z, s.y); }

typedef struct { uint32_t *a; size_t n, cap; } U32Vec;
static void u32_push(U32Vec *v, uint32_t x) {
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 256; v->a = realloc(v->a, v->cap * 4); }
    v->a[v->n++] = x;
}
typedef struct { float *a; size_t n, cap; } F32Vec;
static void f32_push(F32Vec *v, float x) {
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 256; v->a = realloc(v->a, v->cap * 4); }
    v->a[v->n++] = x;
}

typedef struct {
    char name[64];
    uint32_t first, count;          // vertex range in the group
    U32Vec tris;                    // render triangles, body-local vertex indices
    F32Vec uv;                      // per vertex
} NedoBody;

typedef struct {
    char name[64];
    int isTet;
    // material (upstream Material / TetMaterial)
    float density, triKe, triKa, edgeKe, friction, clothFriction;
    float young, poisson; int lameShift;
    // geometry
    uint32_t n;
    F32Vec rest, vel0, mass;        // rest positions (also the initial positions), initial velocity
    U32Vec flags;                   // bit 0: pinned
    U32Vec faces;                   // collision faces (cloth: all; tet: boundary, outward)
    U32Vec edges;                   // collision edges, sorted unique (min, max)
    U32Vec hinges;                  // (opposite0, opposite1, shared0, shared1)
    F32Vec hingeW, faceDm, faceArea;
    U32Vec tets;
    F32Vec tetDm;                   // 3 columns of dm_inverse per tet as float4, .w of column 0 = volume
    U32Vec graphEdges;              // network graph edges (cloth: edges; tet: all tet edges)
    // derived
    U32Vec graphOff, graphList, incOff, incList, ringOff, ringList;
    uint8_t *surface;               // vertex takes part in vertex-triangle queries
    NedoBody bodies[32];
    uint32_t nBodies;
} NedoModel;

// ------------------------------------------------------------------ generators

// A flat sheet: nx x ny vertices over size sx x sy, centred at c, rotated by `angle` about +Y.
static void model_add_sheet(NedoModel *m, const char *name, float sx, float sy, uint32_t nx, uint32_t ny,
                            V3 c, float angle, V3 velocity) {
    NedoBody *b = &m->bodies[m->nBodies++];
    snprintf(b->name, sizeof(b->name), "%s", name);
    b->first = m->n;
    b->count = nx * ny;
    float ca = cosf(angle), sa = sinf(angle);
    for (uint32_t j = 0; j < ny; ++j)
        for (uint32_t i = 0; i < nx; ++i) {
            float u = (float)i / (nx - 1), v = (float)j / (ny - 1);
            float lx = (u - 0.5f) * sx, lz = (v - 0.5f) * sy;
            V3 p = v3(c.x + ca * lx + sa * lz, c.y, c.z - sa * lx + ca * lz);
            f32_push(&m->rest, p.x); f32_push(&m->rest, p.y); f32_push(&m->rest, p.z);
            f32_push(&m->vel0, velocity.x); f32_push(&m->vel0, velocity.y); f32_push(&m->vel0, velocity.z);
            u32_push(&m->flags, 0);
            f32_push(&b->uv, u); f32_push(&b->uv, v);
        }
    for (uint32_t j = 0; j + 1 < ny; ++j)
        for (uint32_t i = 0; i + 1 < nx; ++i) {
            uint32_t a = j * nx + i, bb = a + 1, cc = a + nx, d = cc + 1;
            // upstream examples/scenes.py triangulation: (a, b+1, b), (a, a+1, b+1)
            uint32_t t[6] = {a, d, cc, a, bb, d};
            for (int k = 0; k < 6; ++k) { u32_push(&b->tris, t[k]); u32_push(&m->faces, m->n + t[k]); }
        }
    m->n += nx * ny;
}

// A ball of radius r: a res^3 cube lattice split into 6 tets per cell (Freudenthal), mapped to
// the sphere by the volume-friendly cube-to-sphere map, rotated by tilt (radians, XYZ order).
static V3 cube_to_sphere(V3 p) {
    float x2 = p.x * p.x, y2 = p.y * p.y, z2 = p.z * p.z;
    return v3(p.x * sqrtf(fmaxf(0, 1 - y2 / 2 - z2 / 2 + y2 * z2 / 3)),
              p.y * sqrtf(fmaxf(0, 1 - z2 / 2 - x2 / 2 + z2 * x2 / 3)),
              p.z * sqrtf(fmaxf(0, 1 - x2 / 2 - y2 / 2 + x2 * y2 / 3)));
}
static V3 rot_xyz(V3 p, V3 t) {
    float c, s, y, z, x;
    c = cosf(t.x); s = sinf(t.x); y = c * p.y - s * p.z; z = s * p.y + c * p.z; p.y = y; p.z = z;
    c = cosf(t.y); s = sinf(t.y); x = c * p.x + s * p.z; z = -s * p.x + c * p.z; p.x = x; p.z = z;
    c = cosf(t.z); s = sinf(t.z); x = c * p.x - s * p.y; y = s * p.x + c * p.y; p.x = x; p.y = y;
    return p;
}
static void model_add_ball(NedoModel *m, const char *name, float r, uint32_t res, V3 c, V3 tilt, V3 velocity) {
    NedoBody *b = &m->bodies[m->nBodies++];
    snprintf(b->name, sizeof(b->name), "%s", name);
    b->first = m->n;
    uint32_t k = res + 1;
    b->count = k * k * k;
    for (uint32_t z = 0; z < k; ++z)
        for (uint32_t y = 0; y < k; ++y)
            for (uint32_t x = 0; x < k; ++x) {
                V3 q = v3(2.0f * x / res - 1, 2.0f * y / res - 1, 2.0f * z / res - 1);
                V3 p = vadd(c, rot_xyz(vmul(cube_to_sphere(q), r), tilt));
                f32_push(&m->rest, p.x); f32_push(&m->rest, p.y); f32_push(&m->rest, p.z);
                f32_push(&m->vel0, velocity.x); f32_push(&m->vel0, velocity.y); f32_push(&m->vel0, velocity.z);
                u32_push(&m->flags, 0);
                V3 d = vnorm(q);
                f32_push(&b->uv, 0.5f + atan2f(d.z, d.x) / (2 * (float)M_PI));
                f32_push(&b->uv, 0.5f + asinf(fmaxf(-1, fminf(1, d.y))) / (float)M_PI);
            }
#define BI(x, y, z) (m->n + (x) + k * ((y) + k * (z)))
    static const int cubeTets[6][4][3] = {
        {{0,0,0},{1,0,0},{1,1,0},{1,1,1}}, {{0,0,0},{1,0,0},{1,0,1},{1,1,1}},
        {{0,0,0},{0,1,0},{1,1,0},{1,1,1}}, {{0,0,0},{0,1,0},{0,1,1},{1,1,1}},
        {{0,0,0},{0,0,1},{1,0,1},{1,1,1}}, {{0,0,0},{0,0,1},{0,1,1},{1,1,1}}};
    for (uint32_t z = 0; z < res; ++z)
        for (uint32_t y = 0; y < res; ++y)
            for (uint32_t x = 0; x < res; ++x)
                for (int t = 0; t < 6; ++t) {
                    uint32_t id[4];
                    for (int q = 0; q < 4; ++q)
                        id[q] = BI(x + cubeTets[t][q][0], y + cubeTets[t][q][1], z + cubeTets[t][q][2]);
                    V3 p0 = vget(m->rest.a, id[0]), p1 = vget(m->rest.a, id[1]), p2 = vget(m->rest.a, id[2]), p3 = vget(m->rest.a, id[3]);
                    if (vdot(vsub(p1, p0), vcross(vsub(p2, p0), vsub(p3, p0))) < 0) { uint32_t s = id[2]; id[2] = id[3]; id[3] = s; }
                    for (int q = 0; q < 4; ++q) u32_push(&m->tets, id[q]);
                }
#undef BI
    m->n += b->count;
}

// ------------------------------------------------------------------ topology

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static uint64_t edge_key(uint32_t a, uint32_t b) { return a < b ? ((uint64_t)a << 32) | b : ((uint64_t)b << 32) | a; }

// Sorted unique edges of a list of cells with `k` vertices each.
static void unique_edges(const uint32_t *cells, size_t count, int k, U32Vec *out) {
    size_t pairs = count * (size_t)(k * (k - 1) / 2), at = 0;
    uint64_t *keys = malloc(MAX(pairs, 1u) * 8);
    for (size_t c = 0; c < count; ++c)
        for (int i = 0; i < k; ++i)
            for (int j = i + 1; j < k; ++j) {
                if (k == 3 && !(j == i + 1 || (i == 0 && j == 2))) continue;
                keys[at++] = edge_key(cells[c * k + i], cells[c * k + j]);
            }
    qsort(keys, at, 8, cmp_u64);
    for (size_t i = 0; i < at; ++i)
        if (i == 0 || keys[i] != keys[i - 1]) { u32_push(out, (uint32_t)(keys[i] >> 32)); u32_push(out, (uint32_t)keys[i]); }
    free(keys);
}

typedef struct { uint64_t key; uint32_t face, slot; } EdgeUse;
static int cmp_edge_use(const void *a, const void *b) {
    const EdgeUse *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return x->face < y->face ? -1 : x->face > y->face;
}

static void build_csr(uint32_t n, const uint32_t *dst, const uint32_t *val, size_t count, U32Vec *off, U32Vec *list) {
    uint32_t *counts = calloc(n + 1, 4);
    for (size_t i = 0; i < count; ++i) counts[dst[i] + 1]++;
    if (off->cap < n + 1) { off->cap = n + 1; off->a = realloc(off->a, off->cap * 4); }
    off->n = n + 1;
    off->a[0] = 0;
    for (uint32_t i = 1; i <= n; ++i) off->a[i] = off->a[i - 1] + counts[i];
    uint32_t *fill = calloc(MAX(n, 1u), 4);
    if (list->cap < MAX(count, 1u)) { list->cap = MAX(count, 1u); list->a = realloc(list->a, list->cap * 4); }
    list->n = count;
    for (size_t i = 0; i < count; ++i) list->a[off->a[dst[i]] + fill[dst[i]]++] = val[i]; // stable
    free(counts);
    free(fill);
}

static void model_finish(NedoModel *m) {
    uint32_t n = m->n;
    const float *rest = m->rest.a;
    m->mass.n = 0;
    for (uint32_t i = 0; i < n; ++i) f32_push(&m->mass, 0);
    if (m->isTet) {
        // Boundary faces: tet faces used once, wound outward (upstream TetModelBuilder).
        static const int tf[4][3] = {{0, 2, 1}, {0, 3, 2}, {0, 1, 3}, {1, 2, 3}};
        size_t nt = m->tets.n / 4;
        typedef struct { uint32_t s[3], f[3]; } FaceKey;
        FaceKey *keys = malloc(nt * 4 * sizeof(FaceKey));
        for (size_t t = 0; t < nt; ++t)
            for (int f = 0; f < 4; ++f) {
                FaceKey *k = &keys[t * 4 + f];
                for (int q = 0; q < 3; ++q) k->f[q] = m->tets.a[t * 4 + tf[f][q]];
                uint32_t a = k->f[0], b = k->f[1], c = k->f[2], s;
                if (a > b) { s = a; a = b; b = s; }
                if (b > c) { s = b; b = c; c = s; }
                if (a > b) { s = a; a = b; b = s; }
                k->s[0] = a; k->s[1] = b; k->s[2] = c;
            }
        int (^cmp)(const void *, const void *) = ^int(const void *x, const void *y) { return memcmp(((const FaceKey *)x)->s, ((const FaceKey *)y)->s, 12); };
        FaceKey *sorted = malloc(nt * 4 * sizeof(FaceKey));
        memcpy(sorted, keys, nt * 4 * sizeof(FaceKey));
        qsort_b(sorted, nt * 4, sizeof(FaceKey), cmp);
        for (size_t i = 0; i < nt * 4; ++i) {
            FaceKey *k = &keys[i];
            FaceKey *hit = bsearch_b(k, sorted, nt * 4, sizeof(FaceKey), cmp);
            size_t lo = hit - sorted, cnt = 0;
            while (lo > 0 && !memcmp(sorted[lo - 1].s, k->s, 12)) lo--;
            while (lo + cnt < nt * 4 && !memcmp(sorted[lo + cnt].s, k->s, 12)) cnt++;
            if (cnt == 1) for (int q = 0; q < 3; ++q) u32_push(&m->faces, k->f[q]);
        }
        free(keys);
        free(sorted);
        unique_edges(m->faces.a, m->faces.n / 3, 3, &m->edges);
        unique_edges(m->tets.a, nt, 4, &m->graphEdges);
        double lame_mu = m->young / (2.0 * (1.0 + m->poisson));
        (void)lame_mu;
        for (size_t t = 0; t < nt; ++t) {
            const uint32_t *id = m->tets.a + 4 * t;
            V3 p0 = vget(rest, id[0]);
            double D[3][3];
            V3 e[3] = {vsub(vget(rest, id[1]), p0), vsub(vget(rest, id[2]), p0), vsub(vget(rest, id[3]), p0)};
            for (int c = 0; c < 3; ++c) { D[0][c] = e[c].x; D[1][c] = e[c].y; D[2][c] = e[c].z; }
            double det = D[0][0] * (D[1][1] * D[2][2] - D[1][2] * D[2][1]) - D[0][1] * (D[1][0] * D[2][2] - D[1][2] * D[2][0]) +
                         D[0][2] * (D[1][0] * D[2][1] - D[1][1] * D[2][0]);
            double vol = det / 6.0;
            if (!(vol > 0)) NEDO_DIE("group %s: tetrahedron %zu has non-positive rest volume", m->name, t);
            double inv[3][3];
            inv[0][0] = (D[1][1] * D[2][2] - D[1][2] * D[2][1]) / det;
            inv[0][1] = (D[0][2] * D[2][1] - D[0][1] * D[2][2]) / det;
            inv[0][2] = (D[0][1] * D[1][2] - D[0][2] * D[1][1]) / det;
            inv[1][0] = (D[1][2] * D[2][0] - D[1][0] * D[2][2]) / det;
            inv[1][1] = (D[0][0] * D[2][2] - D[0][2] * D[2][0]) / det;
            inv[1][2] = (D[0][2] * D[1][0] - D[0][0] * D[1][2]) / det;
            inv[2][0] = (D[1][0] * D[2][1] - D[1][1] * D[2][0]) / det;
            inv[2][1] = (D[0][1] * D[2][0] - D[0][0] * D[2][1]) / det;
            inv[2][2] = (D[0][0] * D[1][1] - D[0][1] * D[1][0]) / det;
            for (int c = 0; c < 3; ++c) {
                f32_push(&m->tetDm, (float)inv[0][c]); f32_push(&m->tetDm, (float)inv[1][c]);
                f32_push(&m->tetDm, (float)inv[2][c]); f32_push(&m->tetDm, c == 0 ? (float)vol : 0.0f);
            }
            for (int q = 0; q < 4; ++q) m->mass.a[id[q]] += (float)(vol / 4.0 * m->density);
        }
        for (uint32_t i = 0; i < n; ++i)
            if (!(m->mass.a[i] > 0)) NEDO_DIE("group %s: vertex %u belongs to no tetrahedron", m->name, i);
    } else {
        size_t nf = m->faces.n / 3;
        unique_edges(m->faces.a, nf, 3, &m->edges);
        for (size_t i = 0; i < m->edges.n; ++i) u32_push(&m->graphEdges, m->edges.a[i]);
        EdgeUse *uses = malloc(nf * 3 * sizeof(EdgeUse));
        for (size_t f = 0; f < nf; ++f) {
            const uint32_t *t = m->faces.a + 3 * f;
            V3 a = vget(rest, t[0]), e1 = vsub(vget(rest, t[1]), a), e2 = vsub(vget(rest, t[2]), a);
            V3 cr = vcross(e1, e2);
            float area = 0.5f * vlen(cr);
            if (!(area > 1e-12f)) NEDO_DIE("group %s: rest triangle %zu has zero area", m->name, f);
            V3 b0 = vnorm(e1), b1 = vnorm(vcross(vnorm(cr), b0));
            double d00 = vdot(b0, e1), d01 = vdot(b0, e2), d10 = vdot(b1, e1), d11 = vdot(b1, e2);
            double det = d00 * d11 - d01 * d10;
            // dm_inverse = inv([[d00, d01], [d10, d11]]); stored (D00, D01, D10, D11)
            f32_push(&m->faceDm, (float)(d11 / det)); f32_push(&m->faceDm, (float)(-d01 / det));
            f32_push(&m->faceDm, (float)(-d10 / det)); f32_push(&m->faceDm, (float)(d00 / det));
            f32_push(&m->faceArea, area);
            for (int q = 0; q < 3; ++q) m->mass.a[t[q]] += area / 3.0f * m->density;
            for (int q = 0; q < 3; ++q) uses[f * 3 + q] = (EdgeUse){edge_key(t[q], t[(q + 1) % 3]), (uint32_t)f, (uint32_t)q};
        }
        qsort(uses, nf * 3, sizeof(EdgeUse), cmp_edge_use);
        for (size_t i = 0; i < nf * 3;) {
            size_t j = i;
            while (j < nf * 3 && uses[j].key == uses[i].key) j++;
            if (j - i > 2) NEDO_DIE("group %s: an edge belongs to more than two triangles", m->name);
            if (j - i == 2) {
                uint32_t s0 = (uint32_t)(uses[i].key >> 32), s1 = (uint32_t)uses[i].key, opp[2];
                for (int q = 0; q < 2; ++q) {
                    const uint32_t *t = m->faces.a + 3 * uses[i + q].face;
                    for (int c = 0; c < 3; ++c) if (t[c] != s0 && t[c] != s1) opp[q] = t[c];
                }
                u32_push(&m->hinges, opp[0]); u32_push(&m->hinges, opp[1]);
                u32_push(&m->hinges, s0); u32_push(&m->hinges, s1);
                f32_push(&m->hingeW, m->edgeKe * vlen(vsub(vget(rest, s1), vget(rest, s0))));
            }
            i = j;
        }
        free(uses);
    }
    // Surface vertices (vertex-triangle queries).
    m->surface = calloc(n, 1);
    for (size_t i = 0; i < m->faces.n; ++i) m->surface[m->faces.a[i]] = 1;
    // Network graph: graph edges both ways + self loops, grouped by destination (MeshGraph.build).
    size_t ge = m->graphEdges.n / 2, count = 2 * ge + n;
    uint32_t *dst = malloc(count * 4), *src = malloc(count * 4);
    for (size_t e = 0; e < ge; ++e) {
        src[e] = m->graphEdges.a[2 * e]; dst[e] = m->graphEdges.a[2 * e + 1];
        src[ge + e] = m->graphEdges.a[2 * e + 1]; dst[ge + e] = m->graphEdges.a[2 * e];
    }
    for (uint32_t i = 0; i < n; ++i) { src[2 * ge + i] = i; dst[2 * ge + i] = i; }
    build_csr(n, dst, src, count, &m->graphOff, &m->graphList);
    free(dst); free(src);
    // Incidence: kind << 30 | corner << 28 | element (0 face, 1 hinge, 2 tet).
    U32Vec iv = {0}, ic = {0};
    if (!m->isTet) {
        for (size_t f = 0; f < m->faces.n / 3; ++f)
            for (uint32_t q = 0; q < 3; ++q) { u32_push(&iv, m->faces.a[3 * f + q]); u32_push(&ic, (0u << 30) | (q << 28) | (uint32_t)f); }
        for (size_t h = 0; h < m->hinges.n / 4; ++h)
            for (uint32_t q = 0; q < 4; ++q) { u32_push(&iv, m->hinges.a[4 * h + q]); u32_push(&ic, (1u << 30) | (q << 28) | (uint32_t)h); }
    }
    for (size_t t = 0; t < m->tets.n / 4; ++t)
        for (uint32_t q = 0; q < 4; ++q) { u32_push(&iv, m->tets.a[4 * t + q]); u32_push(&ic, (2u << 30) | (q << 28) | (uint32_t)t); }
    build_csr(n, iv.a, ic.a, iv.n, &m->incOff, &m->incList);
    free(iv.a); free(ic.a);
    // One-ring (plus self) over the collision edges: contact filter with filter_rings = 2.
    size_t ce = m->edges.n / 2;
    uint32_t *rd = malloc((2 * ce + n) * 4), *rs = malloc((2 * ce + n) * 4);
    for (size_t e = 0; e < ce; ++e) {
        rd[e] = m->edges.a[2 * e]; rs[e] = m->edges.a[2 * e + 1];
        rd[ce + e] = m->edges.a[2 * e + 1]; rs[ce + e] = m->edges.a[2 * e];
    }
    for (uint32_t i = 0; i < n; ++i) { rd[2 * ce + i] = i; rs[2 * ce + i] = i; }
    build_csr(n, rd, rs, 2 * ce + n, &m->ringOff, &m->ringList);
    free(rd); free(rs);
}

static int model_near(const NedoModel *m, uint32_t a, uint32_t b) {
    for (uint32_t k = m->ringOff.a[a]; k < m->ringOff.a[a + 1]; ++k) if (m->ringList.a[k] == b) return 1;
    return 0;
}
