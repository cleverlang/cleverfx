// One NeDO solver group on the GPU: buffers, contact snapshot, and the time step of
// nedo/solver/solver.py (prepare -> iterations -> finish), with DAT and reused contacts.
//
// Per iteration one command buffer runs:
//   nedoContactPairs, nedoGradient, nedoEnergyReduce        gradient (and energy) at the iterate
//   nedoStatsPartial/Final, nedoEncode, nedoBlock, nedoScaleHead   the learned optimizer
//   nedoApplyUpdate, nedoDatPairs, nedoDatApply             proposal, DAT truncation, history
// The host then reads the DAT refresh flag and re-detects contacts at the new iterate when set.
#pragma once
#include "nedo_detect.h"
#include "nedo_nettest.h"

// ------------------------------------------------------------------ colliders

typedef struct { double t; V3 pos, rot; double spin; } ColliderKey; // world (Z-up), degrees
typedef struct {
    char name[64];
    uint32_t kind;          // 0 floor, 1 sphere, 2 rounded box, 3 torus, 4 capsule
    float dims[4];          // sim-local (y up): sphere r | box hx hy hz r | torus R r | capsule r halfHeight
    ColliderKey keys[32];
    uint32_t nKeys;
} ColliderSpec;

typedef struct { float R[3][3]; V3 T; } Xform; // sim frame: p = R q + T

static void euler_world(V3 degrees, float R[3][3]) {
    // R = Rz * Ry * Rx (world, Z-up), angles in degrees
    double x = degrees.x * M_PI / 180, y = degrees.y * M_PI / 180, z = degrees.z * M_PI / 180;
    double cx = cos(x), sx = sin(x), cy = cos(y), sy = sin(y), cz = cos(z), sz = sin(z);
    double M[3][3] = {{cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx},
                      {sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx},
                      {-sy, cy * sx, cy * cx}};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) R[i][j] = (float)M[i][j];
}

static double smoother(double f) { f = fmin(fmax(f, 0), 1); return f * f * f * (f * (f * 6 - 15) + 10); }

// World-frame pose at time t (keys eased with the quintic smootherstep, as upstream's sphere).
static void collider_world(const ColliderSpec *c, double t, float R[3][3], V3 *T) {
    const ColliderKey *a = &c->keys[0], *b = a;
    for (uint32_t k = 0; k + 1 < c->nKeys; ++k)
        if (t >= c->keys[k].t) { a = &c->keys[k]; b = &c->keys[k + 1]; }
    double f = b->t > a->t ? smoother((t - a->t) / (b->t - a->t)) : 1.0;
    if (t <= c->keys[0].t) { a = b = &c->keys[0]; f = 0; }
    V3 pos = vadd(a->pos, vmul(vsub(b->pos, a->pos), (float)f));
    V3 rot = vadd(a->rot, vmul(vsub(b->rot, a->rot), (float)f));
    double spin = a->spin + (b->spin - a->spin) * f;
    float E[3][3], S[3][3];
    euler_world(rot, E);
    euler_world(v3(0, 0, (float)spin), S);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) R[i][j] = S[i][0] * E[0][j] + S[i][1] * E[1][j] + S[i][2] * E[2][j];
    *T = pos;
}

// sim = C world with C = [[1,0,0],[0,0,1],[0,-1,0]]; a collider's local frame has +y = world +Z,
// i.e. local -> world is W * L with L = C^T (sim-local y up -> world z up).
static Xform collider_sim(const ColliderSpec *c, double t) {
    float W[3][3];
    V3 T;
    collider_world(c, t, W, &T);
    // R_sim = C * W * C^T maps sim-local -> sim
    static const float C[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
    float CW[3][3];
    Xform x;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) CW[i][j] = C[i][0] * W[0][j] + C[i][1] * W[1][j] + C[i][2] * W[2][j];
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) x.R[i][j] = CW[i][0] * C[j][0] + CW[i][1] * C[j][1] + CW[i][2] * C[j][2];
    x.T = world_to_sim(T);
    return x;
}

static void xform_rows(const Xform *x, NedoF4 rows[3], NedoF4 *t) {
    for (int i = 0; i < 3; ++i) rows[i] = (NedoF4){x->R[i][0], x->R[i][1], x->R[i][2], 0};
    *t = (NedoF4){x->T.x, x->T.y, x->T.z, 0};
}

// Signed distance of sim-space point p to collider at pose x.
static float collider_sdf(const ColliderSpec *c, const Xform *x, V3 p) {
    V3 d = vsub(p, x->T);
    V3 q = v3(x->R[0][0] * d.x + x->R[1][0] * d.y + x->R[2][0] * d.z, x->R[0][1] * d.x + x->R[1][1] * d.y + x->R[2][1] * d.z,
              x->R[0][2] * d.x + x->R[1][2] * d.y + x->R[2][2] * d.z);
    const float *k = c->dims;
    switch (c->kind) {
    case 0: return q.y;
    case 1: return vlen(q) - k[0];
    case 2: {
        V3 h = v3(k[0] - k[3], k[1] - k[3], k[2] - k[3]);
        V3 o = v3(fabsf(q.x) - h.x, fabsf(q.y) - h.y, fabsf(q.z) - h.z);
        return vlen(vmax(o, v3(0, 0, 0))) + fminf(fmaxf(o.x, fmaxf(o.y, o.z)), 0) - k[3];
    }
    case 3: { float r = sqrtf(q.x * q.x + q.z * q.z) - k[0]; return sqrtf(r * r + q.y * q.y) - k[1]; }
    case 4: { float y = fminf(fmaxf(q.y, -k[1]), k[1]); return vlen(v3(q.x, q.y - y, q.z)) - k[0]; }
    }
    return 1e9f;
}

// ------------------------------------------------------------------ group

typedef struct {
    int iterations, dat, reuseContacts, mode, submitIterations;
    float queryRadius, datGamma, restExclusion, edgeEps;
    float dt, gravity, damping, bodyRadius, bodyK, clothRadius, clothK, frictionEps;
    float colliderMargin;   // < 0: derived from the mesh (collider_margin); otherwise metres
} SolverSettings;

typedef struct {
    NedoModel model;
    SolverSettings s;
    NedoGpu *g;
    NedoParams *p;
    Exclusions ex;
    int haveSnapshot, pendingRefresh;
    uint32_t nTiles, nParts, nEnergyParts;
    // statistics
    uint64_t detections, refreshes, proactiveRefreshes, deferredRefreshes, steps, energyChecks, energyIncreases, pairsMax;
    double maxRelIncrease, detectMs, gpuMsStart, iterWallMs, csrMs;
    uint64_t stepsEnergyUp;  // steps whose accepted iterate has more energy than the initial candidate
    double maxStepRelIncrease;
    double lastEnergy[64];  // energy per iteration of the last step (entries 0..iterations)
    float maxRestEdge;      // longest rest edge (m), for the collider margin
} Group;

static void group_upload_pairs(Group *gr, const QuadVec *q, size_t nvt) {
    NedoGpu *g = gr->g;
    uint32_t n = gr->model.n;
    nedo_upload(g, @"pairs", q->a, q->n * 16);
    nedo_buffer(g, @"pairForce", MAX(q->n, 1u) * 64);
    nedo_buffer(g, @"pairT", MAX(q->n, 1u) * 16);
    nedo_buffer(g, @"pairEnergy", MAX(q->n, 1u) * 4);
    uint32_t *dst = malloc(MAX(q->n, 1u) * 16), *val = malloc(MAX(q->n, 1u) * 16);
    for (size_t k = 0; k < q->n; ++k)
        for (uint32_t c = 0; c < 4; ++c) { dst[4 * k + c] = q->a[k].v[c]; val[4 * k + c] = (uint32_t)(4 * k + c); }
    U32Vec off = {0}, list = {0};
    build_csr(n, dst, val, q->n * 4, &off, &list);
    nedo_upload(g, @"slotOffsets", off.a, off.n * 4);
    nedo_upload(g, @"slotList", list.a, MAX(list.n, 1u) * 4);
    free(off.a); free(list.a); free(dst); free(val);
    gr->p->nPairs = (uint32_t)q->n;
    gr->p->nVT = (uint32_t)nvt;
    if (q->n > gr->pairsMax) gr->pairsMax = q->n;
    size_t work = MAX((size_t)n, q->n);
    gr->nEnergyParts = gr->p->nEnergyParts = (uint32_t)((work + 255) / 256);
    nedo_buffer(g, @"energyPart", (size_t)gr->nEnergyParts * 4);
    nedo_buffer(g, @"energyHist", (size_t)gr->nEnergyParts * 64 * 4);
}

// Detect contacts at the positions in buffer `x` (or `cur`) and make them the snapshot.
static void group_detect(Group *gr, NSString *from) {
    NSDate *t0 = [NSDate date];
    const NedoF4 *src = nedo_ptr(gr->g, from);
    uint32_t n = gr->model.n;
    float *P = malloc((size_t)n * 12);
    for (uint32_t i = 0; i < n; ++i) { P[3 * i] = src[i].x; P[3 * i + 1] = src[i].y; P[3 * i + 2] = src[i].z; }
    size_t nvt = 0;
    QuadVec q = {0};
    if (gr->s.dat || gr->s.clothK != 0) q = detect_pairs(&gr->model, P, gr->s.queryRadius, gr->s.edgeEps, &gr->ex, &nvt);
    double c0 = CFAbsoluteTimeGetCurrent();
    group_upload_pairs(gr, &q, nvt);
    gr->csrMs += (CFAbsoluteTimeGetCurrent() - c0) * 1000.0;
    memcpy(nedo_buffer(gr->g, @"ref", (size_t)n * 16).contents, src, (size_t)n * 16);
    free(P);
    free(q.a);
    gr->haveSnapshot = 1;
    gr->detections++;
    gr->detectMs += -[t0 timeIntervalSinceNow] * 1000.0;
}

static Group *group_create(NSString *libDir, NedoModel model, SolverSettings s, const NedoWeights *w) {
    Group *gr = calloc(1, sizeof(Group));
    gr->model = model;
    gr->s = s;
    gr->g = nedo_gpu_open(libDir, @[@"network", @"energy", @"collision"]);
    NedoGpu *g = gr->g;
    NedoModel *m = &gr->model;
    uint32_t n = m->n;
    gr->p = nedo_buffer(g, @"p", sizeof(NedoParams)).contents;
    for (size_t e = 0; e < m->edges.n; e += 2) {
        V3 a = vget(m->rest.a, m->edges.a[e]), b = vget(m->rest.a, m->edges.a[e + 1]);
        gr->maxRestEdge = fmaxf(gr->maxRestEdge, vlen(vsub(a, b)));
    }
    NedoParams *p = gr->p;
    p->n = n;
    gr->nTiles = p->nTiles = (n + 7) / 8;
    gr->nParts = p->nParts = (n + 255) / 256;
    p->dt = s.dt;
    p->velScale = s.dt * s.damping;
    p->gravity = s.gravity;
    p->mode = (uint32_t)s.mode;
    p->useDat = (uint32_t)s.dat;
    if (m->isTet) {
        double mu = m->young / (2.0 * (1.0 + m->poisson));
        double lam = m->young * m->poisson / ((1.0 + m->poisson) * (1.0 - 2.0 * m->poisson));
        p->tetMu = (float)mu;
        p->tetLam = (float)(m->lameShift ? lam + mu : lam);
    } else {
        p->mu = m->triKe;
        p->bulk = m->triKa + m->triKe;
        // upstream energy/physical.py _stretching_coefficients: d(density)/d(det) at det = 1e-20
        double bulk = (double)m->triKa + m->triKe;
        p->slope = (float)((bulk * (1e-10 - 1.0) - m->triKe) / 2e-10);
    }
    p->bodyRadius = s.bodyRadius;
    p->bodyK = s.bodyK;
    p->bodyFriction = m->friction;
    p->clothRadius = s.clothRadius;
    p->clothK = s.clothK;
    p->clothFriction = m->clothFriction;
    p->frictionEps = s.frictionEps * s.dt;
    p->edgeEps = s.edgeEps;
    p->datGamma = s.datGamma;
    p->datRadius = s.datGamma * s.queryRadius * 0.5f;
    p->maxLogScale = s.dat ? logf(0.5f * s.datGamma * s.queryRadius) : 1e30f;
    p->minLogScale = -20.0f;
    nedo_upload(g, @"w", w->packed, NEDO_WEIGHT_FLOATS * sizeof(float));
    // state
    NedoF4 *cur = nedo_buffer(g, @"cur", (size_t)n * 16).contents;
    NedoF4 *vel = nedo_buffer(g, @"vel", (size_t)n * 16).contents;
    NedoF4 *pin = nedo_buffer(g, @"pinTarget", (size_t)n * 16).contents;
    for (uint32_t i = 0; i < n; ++i) {
        cur[i] = (NedoF4){m->rest.a[3 * i], m->rest.a[3 * i + 1], m->rest.a[3 * i + 2], 0};
        vel[i] = (NedoF4){m->vel0.a[3 * i], m->vel0.a[3 * i + 1], m->vel0.a[3 * i + 2], 0};
        pin[i] = cur[i];
    }
    memcpy(nedo_buffer(g, @"prevVel", (size_t)n * 16).contents, vel, (size_t)n * 16);
    nedo_upload(g, @"flags", m->flags.a, (size_t)n * 4);
    nedo_upload(g, @"mass", m->mass.a, (size_t)n * 4);
    const char *names[] = {"inertial", "prop", "x", "grad", "lastG", "lastU", "ref"};
    for (int k = 0; k < 7; ++k) nedo_buffer(g, @(names[k]), (size_t)n * 16);
    nedo_buffer(g, @"vertexEnergy", (size_t)n * 4);
    nedo_buffer(g, @"planes", (size_t)n * 4 * 3 * 16);
    nedo_buffer(g, @"colliders", 8 * sizeof(NedoCollider));
    // topology
    size_t nf = m->faces.n / 3;
    uint32_t *faces4 = calloc(MAX(nf, 1u), 16);
    for (size_t f = 0; f < nf; ++f) memcpy(faces4 + 4 * f, m->faces.a + 3 * f, 12);
    nedo_upload(g, @"faces", faces4, MAX(nf, 1u) * 16);
    free(faces4);
    nedo_upload(g, @"faceDm", m->faceDm.a, MAX(m->faceDm.n, 4u) * 4);
    nedo_upload(g, @"faceArea", m->faceArea.a, MAX(m->faceArea.n, 1u) * 4);
    nedo_upload(g, @"hinges", m->hinges.a, MAX(m->hinges.n, 4u) * 4);
    nedo_upload(g, @"hingeWeight", m->hingeW.a, MAX(m->hingeW.n, 1u) * 4);
    nedo_upload(g, @"tets", m->tets.a, MAX(m->tets.n, 4u) * 4);
    nedo_upload(g, @"tetDm", m->tetDm.a, MAX(m->tetDm.n, 4u) * 4);
    nedo_upload(g, @"incOffsets", m->incOff.a, m->incOff.n * 4);
    nedo_upload(g, @"incList", m->incList.a, MAX(m->incList.n, 1u) * 4);
    nedo_upload(g, @"graphOffsets", m->graphOff.a, m->graphOff.n * 4);
    nedo_upload(g, @"graphList", m->graphList.a, m->graphList.n * 4);
    // network scratch
    nedo_buffer(g, @"part", (size_t)gr->nParts * 16);
    nedo_buffer(g, @"pool", (size_t)gr->nTiles * 96 * 4);
    nedo_buffer(g, @"stats", 64 * 4);
    nedo_buffer(g, @"h0", (size_t)n * 96 * 4);
    nedo_buffer(g, @"vn", (size_t)n * 96 * 4);
    nedo_buffer(g, @"direction", (size_t)n * 16);
    nedo_buffer(g, @"blockOut", (size_t)n * 96 * 4);
    nedo_buffer(g, @"hidden", (size_t)n * 96 * 4);
    float *ls = nedo_buffer(g, @"logScale", 64 * 4).contents;
    for (int a = 0; a < 3; ++a) ls[a] = logf(w->initialScale);
    uint32_t *ctl = nedo_buffer(g, @"ctl", 64 * 4).contents;
    ctl[0] = 1;
    QuadVec none = {0};
    group_upload_pairs(gr, &none, 0);
    gr->ex = m->isTet ? rest_exclusions(m, s.restExclusion, s.edgeEps) : (Exclusions){0};
    return gr;
}

// Contact acts on vertices only (as upstream): a flat triangle whose corners sit on a surface of
// curvature radius R dips up to about L^2 / (6 R) below them (L: edge length, the centroid of an
// equilateral triangle). The solver therefore sees each curved collider inflated by that
// amount for the group's longest edge (+10% stretch allowance), so that triangle interiors and
// edges also stay outside the true (rendered) surface. Flat floors need no margin.
static float collider_margin(const Group *gr, const ColliderSpec *c) {
    if (gr->s.colliderMargin >= 0) return c->kind == 0 ? 0 : gr->s.colliderMargin;
    float R;
    switch (c->kind) {
    case 1: R = c->dims[0]; break;
    case 2: R = c->dims[3]; break;
    case 3: R = c->dims[1]; break;
    case 4: R = c->dims[0]; break;
    default: return 0;
    }
    float L = 1.1f * gr->maxRestEdge;
    return L * L / (6.0f * fmaxf(R, 1e-3f));
}

static void group_set_colliders(Group *gr, const ColliderSpec *cs, uint32_t count, double t0, double t1) {
    NedoCollider *c = nedo_ptr(gr->g, @"colliders");
    for (uint32_t k = 0; k < count; ++k) {
        Xform a = collider_sim(&cs[k], t0), b = collider_sim(&cs[k], t1);
        c[k] = (NedoCollider){0};
        c[k].kind = cs[k].kind;
        // inflate by the margin: sphere/capsule radius, box half extents + rounding, torus tube
        float mg = collider_margin(gr, &cs[k]), d[4] = {cs[k].dims[0], cs[k].dims[1], cs[k].dims[2], cs[k].dims[3]};
        if (cs[k].kind == 1 || cs[k].kind == 4) d[0] += mg;
        if (cs[k].kind == 2) for (int q = 0; q < 4; ++q) d[q] += mg;
        if (cs[k].kind == 3) d[1] += mg;
        c[k].dims = (NedoF4){d[0], d[1], d[2], d[3]};
        xform_rows(&a, c[k].curR, &c[k].curT);
        xform_rows(&b, c[k].nextR, &c[k].nextT);
    }
    gr->p->nColliders = count;
}

static double group_read_energy_row(Group *gr, int row) {
    const float *e = nedo_ptr(gr->g, @"energyHist");
    double s = 0;
    for (uint32_t k = 0; k < gr->nEnergyParts; ++k) s += e[(size_t)row * gr->nEnergyParts + k];
    return s;
}

static void encode_gradient(Group *gr) {
    NedoGpu *g = gr->g;
    uint32_t n = gr->model.n;
    nedo_dispatch_threads(g, @"nedoContactPairs", gr->p->nPairs);
    nedo_dispatch_threads(g, @"nedoGradient", n);
    nedo_dispatch_groups(g, @"nedoEnergyReduce", gr->nEnergyParts);
    nedo_dispatch_threads(g, @"nedoEnergyCopy", gr->nEnergyParts);
    nedo_dispatch_threads(g, @"nedoIterAdvance", 1);
}

// DAT projection of `prop` from `x` (history off): used for the initial candidate.
static int group_project(Group *gr) {
    uint32_t *ctl = nedo_ptr(gr->g, @"ctl");
    ctl[1] = 0;
    ctl[2] = 0;
    nedo_begin(gr->g);
    nedo_dispatch_threads(gr->g, @"nedoDatPairs", gr->p->nPairs);
    nedo_dispatch_threads(gr->g, @"nedoDatApply", gr->model.n);
    nedo_end_wait(gr->g);
    return ctl[1] != 0;
}

// Debug hook (NEDO_DEBUG_SELF=1): self-intersection count of buffer `name`, set by nedo_check.h.
static uint64_t (*nedo_debug_self)(Group *gr, NSString *name, const char *stage, int it);

// One time step [t, t + dt]. Energies per iteration are recorded in lastEnergy.
static void group_step(Group *gr, const ColliderSpec *cs, uint32_t nColliders, double t) {
    NedoGpu *g = gr->g;
    uint32_t n = gr->model.n;
    gr->p->time = (float)t;
    group_set_colliders(gr, cs, nColliders, t, t + gr->s.dt);
    // Contacts are re-detected at the start of the step when there is no snapshot, when DAT
    // asked for a refresh in the last command buffer of the previous step, or proactively when
    // some vertex has used half of its DAT ball since the snapshot (so that refreshes are rarely
    // needed in the middle of a command buffer).
    int proactive = 0;
    if (gr->s.dat && gr->haveSnapshot && !gr->pendingRefresh && gr->s.submitIterations != 1) {
        const NedoF4 *c = nedo_ptr(g, @"cur"), *r = nedo_ptr(g, @"ref");
        float limit = 0.25f * gr->p->datRadius * gr->p->datRadius;
        for (uint32_t i = 0; i < n && !proactive; ++i) {
            float dx = c[i].x - r[i].x, dy = c[i].y - r[i].y, dz = c[i].z - r[i].z;
            proactive = dx * dx + dy * dy + dz * dz > limit;
        }
    }
    if (!gr->s.reuseContacts || !gr->haveSnapshot || gr->pendingRefresh || proactive) {
        if (gr->s.dat) {
            group_detect(gr, @"cur");
            if (gr->pendingRefresh) gr->refreshes++;
            if (proactive) gr->proactiveRefreshes++;
        }
        gr->pendingRefresh = 0;
    }
    // prepare: body planes, inertial target, initial candidate
    nedo_begin(g);
    nedo_dispatch_threads(g, @"nedoBodyPlanes", n);
    nedo_dispatch_threads(g, @"nedoPredict", n);
    nedo_end_wait(g);
    if (gr->s.dat) {
        int rounds = gr->s.mode == 0 ? 1 : 8;
        for (int r = 0; r < rounds; ++r) {
            int refresh = group_project(gr);
            if (nedo_debug_self) nedo_debug_self(gr, @"x", "project", r);
            if (refresh) { group_detect(gr, @"x"); gr->refreshes++; }
            if (!refresh) break;
        }
    } else {
        memcpy(nedo_ptr(g, @"x"), nedo_ptr(g, @"prop"), (size_t)n * 16);
        if (gr->s.clothK != 0) group_detect(gr, @"x");
    }
    uint32_t *ctl = nedo_ptr(g, @"ctl");
    int K = MIN(gr->s.iterations, 62);
    int chunk = gr->s.submitIterations > 0 ? gr->s.submitIterations : K;
    if (nedo_debug_self) chunk = 1;
    ctl[3] = 0;
    for (int it0 = 0; it0 < K; it0 += chunk) {
        int it1 = MIN(K, it0 + chunk);
        ctl[1] = 0;
        ctl[2] = 1;
        double iw = CFAbsoluteTimeGetCurrent();
        nedo_begin(g);
        for (int it = it0; it < it1; ++it) {
            encode_gradient(gr);
            nedo_net_forward(g, n);
            nedo_dispatch_threads(g, @"nedoApplyUpdate", n);
            nedo_dispatch_threads(g, @"nedoDatPairs", gr->s.dat ? gr->p->nPairs : 0);
            nedo_dispatch_threads(g, @"nedoDatApply", n);
        }
        if (it1 == K) encode_gradient(gr); // energy of the accepted iterate (same snapshot / planes)
        nedo_end_wait(g);
        gr->iterWallMs += (CFAbsoluteTimeGetCurrent() - iw) * 1000.0;
        for (int it = it0; it <= it1 && it <= K; ++it) gr->lastEnergy[it] = group_read_energy_row(gr, it);
        if (nedo_debug_self) nedo_debug_self(gr, @"x", "iterate", it0);
        if (gr->s.dat && ctl[1] && it1 < K) { group_detect(gr, @"x"); gr->refreshes++; }
        else if (gr->s.dat && ctl[1]) { gr->pendingRefresh = 1; gr->deferredRefreshes++; }
    }
    for (int k = 0; k < K; ++k) {
        double a = gr->lastEnergy[k], b = gr->lastEnergy[k + 1];
        double rel = (b - a) / fmax(fabs(a), 1e-12);
        gr->energyChecks++;
        if (rel > 1e-6) { gr->energyIncreases++; if (rel > gr->maxRelIncrease) gr->maxRelIncrease = rel; }
    }
    double stepRel = (gr->lastEnergy[K] - gr->lastEnergy[0]) / fmax(fabs(gr->lastEnergy[0]), 1e-12);
    if (stepRel > 1e-6) {
        gr->stepsEnergyUp++;
        if (stepRel > gr->maxStepRelIncrease) gr->maxStepRelIncrease = stepRel;
    }
    nedo_begin(g);
    nedo_dispatch_threads(g, @"nedoFinish", n);
    nedo_end_wait(g);
    if (!gr->s.reuseContacts) gr->haveSnapshot = 0;
    gr->steps++;
}
