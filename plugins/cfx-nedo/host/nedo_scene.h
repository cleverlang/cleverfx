// `nedo_sim sim SPEC.json OUTDIR`: build the solver groups of a simulation spec, step them,
// and write one CFXD0001 deform cache per body and per collider, plus stats.json.
//
// The spec is written in CleverFX world space (metres, +Z up, angles in degrees); the solver
// runs in NeDO's frame (+Y up) and caches are converted back on export.
//
// CFXD0001 (little endian):
//   0  char[8]  "CFXD0001"           32 u32 fpsDen
//   8  u32 version = 1               36 u32 reserved
//   12 u32 flags (bit 0: Z-up world) 40 f32 aabbMin[3] (over all frames)
//   16 u32 vertexCount               52 f32 aabbMax[3]
//   20 u32 triangleCount
//   24 u32 frameCount
//   28 u32 fpsNum
//   64 u32 triangles[3 * triangleCount], f32 uv[2 * vertexCount],
//      then per frame f32 positions[3 * vertexCount]
#pragma once
#include "nedo_check.h"

static double jnum(NSDictionary *d, NSString *k, double def) { id v = d[k]; return [v isKindOfClass:NSNumber.class] ? [v doubleValue] : def; }
static V3 jvec(NSDictionary *d, NSString *k, V3 def) {
    NSArray *a = d[k];
    if (![a isKindOfClass:NSArray.class] || a.count != 3) return def;
    return v3([a[0] floatValue], [a[1] floatValue], [a[2] floatValue]);
}
static const char *jstr(NSDictionary *d, NSString *k, const char *def) { id v = d[k]; return [v isKindOfClass:NSString.class] ? [v UTF8String] : def; }

typedef struct {
    char name[64];
    uint32_t group, body;           // body >= 0: deforming body; group == ~0u: collider
    uint32_t collider;
    U32Vec tris, verts;             // exported triangles (local ids) and the model vertices they use
    F32Vec uv;
    FILE *f;
    float lo[3], hi[3];
    uint32_t frames;
    char path[1024];
} Cache;

static void cache_begin(Cache *c, const char *dir) {
    snprintf(c->path, sizeof(c->path), "%s/%s.cfxdeform", dir, c->name);
    c->f = fopen(c->path, "wb");
    if (!c->f) NEDO_DIE("cannot write %s", c->path);
    uint8_t header[64] = {0};
    fwrite(header, 1, 64, c->f);
    fwrite(c->tris.a, 4, c->tris.n, c->f);
    fwrite(c->uv.a, 4, c->uv.n, c->f);
    for (int a = 0; a < 3; ++a) { c->lo[a] = INFINITY; c->hi[a] = -INFINITY; }
}
static void cache_frame(Cache *c, const float *world) { // world: 3 * verts.n
    for (size_t i = 0; i < c->verts.n; ++i)
        for (int a = 0; a < 3; ++a) { c->lo[a] = fminf(c->lo[a], world[3 * i + a]); c->hi[a] = fmaxf(c->hi[a], world[3 * i + a]); }
    fwrite(world, 4, c->verts.n * 3, c->f);
    c->frames++;
}
static void cache_end(Cache *c, uint32_t fpsNum, uint32_t fpsDen) {
    uint8_t h[64] = {0};
    memcpy(h, "CFXD0001", 8);
    uint32_t u[7] = {1, 1, (uint32_t)c->verts.n, (uint32_t)(c->tris.n / 3), c->frames, fpsNum, fpsDen};
    memcpy(h + 8, u, sizeof(u));
    memcpy(h + 40, c->lo, 12);
    memcpy(h + 52, c->hi, 12);
    fseek(c->f, 0, SEEK_SET);
    fwrite(h, 1, 64, c->f);
    fclose(c->f);
}

// Render tessellation of an analytic collider (sim-local, y up), surface pulled in by `inset`.
static void collider_mesh(const ColliderSpec *c, float inset, F32Vec *pos, U32Vec *tris, F32Vec *uv) {
    const float *k = c->dims;
    if (c->kind == 2) {
        // rounded box: a subdivided cube mapped onto the rounded surface
        int N = 40;
        V3 h = v3(k[0] - k[3], k[1] - k[3], k[2] - k[3]);
        float r = k[3] - inset;
        for (int face = 0; face < 6; ++face) {
            int axis = face / 2;
            float sgn = (face & 1) ? -1.0f : 1.0f;
            uint32_t base = (uint32_t)(pos->n / 3);
            for (int j = 0; j <= N; ++j)
                for (int i = 0; i <= N; ++i) {
                    float u = -1 + 2.0f * i / N, v = -1 + 2.0f * j / N;
                    float q[3];
                    float ext[3] = {h.x + r, h.y + r, h.z + r};
                    int a1 = (axis + 1) % 3, a2 = (axis + 2) % 3;
                    q[axis] = sgn * ext[axis];
                    q[a1] = u * ext[a1];
                    q[a2] = v * ext[a2];
                    V3 Q = v3(q[0], q[1], q[2]);
                    V3 inner = v3(fminf(fmaxf(Q.x, -h.x), h.x), fminf(fmaxf(Q.y, -h.y), h.y), fminf(fmaxf(Q.z, -h.z), h.z));
                    V3 d = vsub(Q, inner);
                    V3 n = vlen(d) > 1e-9f ? vnorm(d) : v3(axis == 0 ? sgn : 0, axis == 1 ? sgn : 0, axis == 2 ? sgn : 0);
                    V3 p = vadd(inner, vmul(n, r));
                    f32_push(pos, p.x); f32_push(pos, p.y); f32_push(pos, p.z);
                    f32_push(uv, (float)i / N); f32_push(uv, (float)j / N);
                }
            for (int j = 0; j < N; ++j)
                for (int i = 0; i < N; ++i) {
                    uint32_t a = base + j * (N + 1) + i, b = a + 1, cc = a + N + 1, d = cc + 1;
                    // outward winding: (u, v, axis) right-handed for sgn > 0
                    if (sgn > 0) { u32_push(tris, a); u32_push(tris, b); u32_push(tris, d); u32_push(tris, a); u32_push(tris, d); u32_push(tris, cc); }
                    else { u32_push(tris, a); u32_push(tris, d); u32_push(tris, b); u32_push(tris, a); u32_push(tris, cc); u32_push(tris, d); }
                }
        }
        return;
    }
    // sphere / torus / capsule: (u, v) grid with poles or wrap
    int NU = 192, NV = 96;
    for (int j = 0; j <= NV; ++j)
        for (int i = 0; i <= NU; ++i) {
            float u = (float)i / NU, v = (float)j / NV;
            float phi = 2 * (float)M_PI * u;
            V3 p;
            if (c->kind == 3) {
                float th = 2 * (float)M_PI * v, R = k[0], r = k[1] - inset;
                p = v3((R + r * cosf(th)) * cosf(phi), r * sinf(th), (R + r * cosf(th)) * -sinf(phi));
            } else {
                float th = (float)M_PI * v, r = k[0] - inset;
                float y = -cosf(th) * r;
                if (c->kind == 4) y += (v < 0.5f ? -k[1] : (v > 0.5f ? k[1] : 0));
                p = v3(sinf(th) * r * cosf(phi), y, sinf(th) * r * -sinf(phi));
            }
            f32_push(pos, p.x); f32_push(pos, p.y); f32_push(pos, p.z);
            f32_push(uv, u); f32_push(uv, v);
        }
    for (int j = 0; j < NV; ++j)
        for (int i = 0; i < NU; ++i) {
            uint32_t a = j * (NU + 1) + i, b = a + 1, cc = a + NU + 1, d = cc + 1;
            u32_push(tris, a); u32_push(tris, b); u32_push(tris, d);
            u32_push(tris, a); u32_push(tris, d); u32_push(tris, cc);
        }
}

static void parse_collider(NSDictionary *d, ColliderSpec *c) {
    snprintf(c->name, sizeof(c->name), "%s", jstr(d, @"name", "collider"));
    NSString *kind = d[@"kind"];
    if ([kind isEqual:@"floor"]) c->kind = 0;
    else if ([kind isEqual:@"sphere"]) { c->kind = 1; c->dims[0] = jnum(d, @"radius", 0.2); }
    else if ([kind isEqual:@"box"]) {
        c->kind = 2;
        V3 h = jvec(d, @"halfExtents", v3(0.1f, 0.1f, 0.1f)); // world X, Y, Z -> local x, z, y
        c->dims[0] = h.x; c->dims[1] = h.z; c->dims[2] = h.y;
        c->dims[3] = fminf(jnum(d, @"round", 0.01), fminf(h.x, fminf(h.y, h.z)));
    } else if ([kind isEqual:@"torus"]) { c->kind = 3; c->dims[0] = jnum(d, @"major", 0.2); c->dims[1] = jnum(d, @"minor", 0.05); }
    else if ([kind isEqual:@"capsule"]) { c->kind = 4; c->dims[0] = jnum(d, @"radius", 0.05); c->dims[1] = jnum(d, @"halfHeight", 0.1); }
    else NEDO_DIE("collider %s: unknown kind %s", c->name, kind.UTF8String);
    NSArray *keys = d[@"keys"];
    if (![keys isKindOfClass:NSArray.class] || !keys.count) keys = @[@{@"t": @0}];
    if (keys.count > 32) NEDO_DIE("collider %s: at most 32 keys", c->name);
    for (NSDictionary *k in keys) {
        ColliderKey *ck = &c->keys[c->nKeys++];
        ck->t = jnum(k, @"t", 0);
        ck->pos = jvec(k, @"pos", v3(0, 0, 0));
        ck->rot = jvec(k, @"rot", v3(0, 0, 0));
        ck->spin = jnum(k, @"spin", 0);
    }
}

static SolverSettings parse_settings(NSDictionary *root, NSDictionary *g, int isTet) {
    NSDictionary *s = g[@"solver"] ?: @{};
    NSDictionary *ph = g[@"physics"] ?: @{};
    SolverSettings o;
    o.iterations = (int)jnum(s, @"iterations", 15);
    // iterations per command buffer; contact refreshes requested by DAT are served between
    // command buffers (1 = after every iteration, as upstream)
    o.submitIterations = (int)jnum(s, @"submitIterations", 0); // 0: all iterations of a step
    o.dat = (int)jnum(s, @"dat", 1);
    o.reuseContacts = (int)jnum(s, @"reuseContacts", 1);
    NSString *init = s[@"initialization"] ?: @"adaptive";
    o.mode = [init isEqual:@"inertial"] ? 0 : [init isEqual:@"gravity"] ? 2 : 1;
    o.queryRadius = jnum(s, @"queryRadius", isTet ? 0.005 : 0.02);
    o.datGamma = jnum(s, @"datGamma", 0.85);
    o.restExclusion = jnum(s, @"restExclusion", isTet ? 0.0025 : 0.0);
    o.edgeEps = jnum(s, @"edgeEps", 1e-5);
    double fps = jnum(root, @"fps", 30), sub = jnum(root, @"substeps", 10);
    o.dt = (float)(1.0 / (fps * sub));
    o.gravity = jnum(root, @"gravity", 9.81);
    double damping = jnum(ph, @"dampingRate", 0);
    o.damping = damping ? (float)exp(-damping * o.dt) : 1.0f;
    o.bodyRadius = jnum(ph, @"bodyContactRadius", 0.002);
    o.bodyK = jnum(ph, @"bodyContactStiffness", 1000);
    o.clothRadius = jnum(ph, @"clothContactRadius", 0.002);
    o.clothK = jnum(ph, @"clothContactStiffness", 1000);
    o.frictionEps = jnum(ph, @"frictionEps", 0.01);
    o.colliderMargin = jnum(ph, @"colliderMargin", -1);
    return o;
}

static NedoModel parse_group(NSDictionary *g) {
    NedoModel m = {0};
    snprintf(m.name, sizeof(m.name), "%s", jstr(g, @"name", "group"));
    m.isTet = [g[@"kind"] isEqual:@"tet"];
    NSDictionary *mat = g[@"material"] ?: @{};
    if (m.isTet) {
        m.density = jnum(mat, @"density", 1000);
        m.young = jnum(mat, @"young", 1e5);
        m.poisson = jnum(mat, @"poisson", 0.4);
        m.lameShift = (int)jnum(mat, @"lameShift", 1);
    } else {
        m.density = jnum(mat, @"density", 0.2);
        m.triKe = jnum(mat, @"triKe", 10);
        m.triKa = jnum(mat, @"triKa", 20);
        m.edgeKe = jnum(mat, @"edgeKe", 1e-3);
    }
    m.friction = jnum(mat, @"friction", 0.6);
    m.clothFriction = jnum(mat, @"clothFriction", m.friction);
    for (NSDictionary *b in g[@"bodies"]) {
        if (m.nBodies == 32) NEDO_DIE("group %s: at most 32 bodies", m.name);
        const char *name = jstr(b, @"name", "body");
        NSDictionary *sheet = b[@"sheet"], *ball = b[@"ball"];
        V3 vel = world_to_sim(jvec(b, @"velocity", v3(0, 0, 0)));
        if (sheet && !m.isTet) {
            NSArray *size = sheet[@"size"], *res = sheet[@"res"];
            model_add_sheet(&m, name, [size[0] floatValue], [size[1] floatValue], [res[0] unsignedIntValue], [res[1] unsignedIntValue],
                            world_to_sim(jvec(sheet, @"center", v3(0, 0, 0.5f))), (float)(jnum(sheet, @"angle", 0) * M_PI / 180), vel);
            NedoBody *bd = &m.bodies[m.nBodies - 1];
            NSString *pins = sheet[@"pins"] ?: @"none";
            uint32_t nx = [res[0] unsignedIntValue], ny = [res[1] unsignedIntValue];
            for (uint32_t j = 0; j < ny; ++j)
                for (uint32_t i = 0; i < nx; ++i) {
                    int corner = (i == 0 || i == nx - 1) && (j == 0 || j == ny - 1);
                    int pinned = ([pins isEqual:@"corners"] && corner) || ([pins isEqual:@"edge"] && j == ny - 1) ||
                                 ([pins isEqual:@"twoCorners"] && corner && j == ny - 1);
                    if (pinned) m.flags.a[bd->first + j * nx + i] |= 1;
                }
        } else if (ball && m.isTet) {
            V3 tilt = jvec(ball, @"tilt", v3(0, 0, 0));
            model_add_ball(&m, name, jnum(ball, @"radius", 0.15), (uint32_t)jnum(ball, @"res", 10),
                           world_to_sim(jvec(ball, @"center", v3(0, 0, 0.5f))),
                           v3(tilt.x * (float)M_PI / 180, tilt.y * (float)M_PI / 180, tilt.z * (float)M_PI / 180), vel);
        } else {
            NEDO_DIE("group %s body %s: cloth groups take `sheet` bodies, tet groups `ball` bodies", m.name, name);
        }
    }
    if (!m.n) NEDO_DIE("group %s has no bodies", m.name);
    model_finish(&m);
    return m;
}

static void write_world(const NedoF4 *x, const U32Vec *verts, float *out) {
    for (size_t i = 0; i < verts->n; ++i) {
        NedoF4 p = x[verts->a[i]];
        V3 w = sim_to_world(v3(p.x, p.y, p.z));
        out[3 * i] = w.x; out[3 * i + 1] = w.y; out[3 * i + 2] = w.z;
    }
}

static int nedo_run_sim(NSString *libDir, const char *specPath, const char *outDir) {
    if (getenv("NEDO_DEBUG_SELF")) nedo_debug_self = debug_self_impl;
    NSData *json = [NSData dataWithContentsOfFile:@(specPath)];
    NSDictionary *spec = json ? [NSJSONSerialization JSONObjectWithData:json options:0 error:nil] : nil;
    if (![spec isKindOfClass:NSDictionary.class]) NEDO_DIE("cannot read simulation spec %s", specPath);
    [[NSFileManager defaultManager] createDirectoryAtPath:@(outDir) withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *weightsPath = spec[@"weights"] ?: [libDir stringByAppendingPathComponent:@"../weights/nedo_weights_v1.f16bin"];
    NedoWeights w = nedo_load_weights(weightsPath.UTF8String);
    uint32_t fps = (uint32_t)jnum(spec, @"fps", 30), substeps = (uint32_t)jnum(spec, @"substeps", 10);
    uint32_t frames = (uint32_t)jnum(spec, @"frames", 120);
    float inset = jnum(spec, @"renderInset", 0.001);
    int audit = (int)jnum(spec, @"audit", 1);
    ColliderSpec cs[4];
    uint32_t nc = 0;
    for (NSDictionary *c in spec[@"colliders"]) {
        if (nc == 4) NEDO_DIE("at most 4 colliders");
        memset(&cs[nc], 0, sizeof(ColliderSpec));
        parse_collider(c, &cs[nc++]);
    }
    NSArray *groupsJ = spec[@"groups"];
    uint32_t ng = (uint32_t)groupsJ.count;
    Group **groups = calloc(ng, sizeof(Group *));
    Cache caches[64];
    uint32_t ncache = 0;
    for (uint32_t gi = 0; gi < ng; ++gi) {
        NedoModel m = parse_group(groupsJ[gi]);
        groups[gi] = group_create(libDir, m, parse_settings(spec, groupsJ[gi], m.isTet), &w);
        NedoModel *M = &groups[gi]->model;
        fprintf(stderr, "nedo: group %s: %u vertices, %zu faces, %zu edges, %zu hinges, %zu tets\n", M->name, M->n,
                M->faces.n / 3, M->edges.n / 2, M->hinges.n / 4, M->tets.n / 4);
        for (uint32_t k = 0; k < nc; ++k)
            if (cs[k].kind)
                fprintf(stderr, "nedo: group %s: collider %s inflated by %.2f mm (longest edge %.1f mm)\n", M->name,
                        cs[k].name, 1000 * collider_margin(groups[gi], &cs[k]), 1000 * groups[gi]->maxRestEdge);
        for (uint32_t b = 0; b < M->nBodies; ++b) {
            if (ncache == 64) NEDO_DIE("too many bodies");
            Cache *c = &caches[ncache++];
            memset(c, 0, sizeof(*c));
            NedoBody *bd = &M->bodies[b];
            snprintf(c->name, sizeof(c->name), "%s", bd->name);
            c->group = gi;
            c->body = b;
            // triangles of the body: cloth -> its sheet triangles; tet -> boundary faces in range
            int32_t *map = malloc((size_t)bd->count * 4);
            memset(map, 0xff, (size_t)bd->count * 4);
            U32Vec src = {0};
            if (M->isTet) {
                for (size_t f = 0; f < M->faces.n; f += 3)
                    if (M->faces.a[f] >= bd->first && M->faces.a[f] < bd->first + bd->count)
                        for (int q = 0; q < 3; ++q) u32_push(&src, M->faces.a[f + q] - bd->first);
            } else {
                for (size_t k = 0; k < bd->tris.n; ++k) u32_push(&src, bd->tris.a[k]);
            }
            for (size_t k = 0; k < src.n; ++k) {
                uint32_t v = src.a[k];
                if (map[v] < 0) {
                    map[v] = (int32_t)c->verts.n;
                    u32_push(&c->verts, bd->first + v);
                    f32_push(&c->uv, bd->uv.a[2 * v]);
                    f32_push(&c->uv, bd->uv.a[2 * v + 1]);
                }
                // sim (Y-up) -> world (Z-up) is a proper rotation: winding is unchanged
                u32_push(&c->tris, (uint32_t)map[v]);
            }
            free(map);
            free(src.a);
            cache_begin(c, outDir);
        }
    }
    // collider caches (rigid, tessellated)
    F32Vec colPos[4] = {{0}};
    for (uint32_t k = 0; k < nc; ++k) {
        if (cs[k].kind == 0) continue;
        Cache *c = &caches[ncache++];
        memset(c, 0, sizeof(*c));
        snprintf(c->name, sizeof(c->name), "%s", cs[k].name);
        c->group = ~0u;
        c->collider = k;
        collider_mesh(&cs[k], inset, &colPos[k], &c->tris, &c->uv);
        for (size_t i = 0; i < colPos[k].n / 3; ++i) u32_push(&c->verts, (uint32_t)i);
        cache_begin(c, outDir);
    }
    // trace (tests/test_solver_parity.py): group 0 model, then per step positions + energies
    FILE *trace = NULL;
    if (jnum(spec, @"trace", 0)) {
        NSString *tp = [@(outDir) stringByAppendingPathComponent:@"trace.bin"];
        trace = fopen(tp.UTF8String, "wb");
        if (!trace) NEDO_DIE("cannot write %s", tp.UTF8String);
        NedoModel *M = &groups[0]->model;
        uint32_t hdr[4] = {M->n, (uint32_t)(M->faces.n / 3), (uint32_t)MIN(groups[0]->s.iterations, 62), (uint32_t)(M->tets.n / 4)};
        fwrite(hdr, 4, 4, trace);
        fwrite(M->rest.a, 4, (size_t)M->n * 3, trace);
        fwrite(M->faces.a, 4, M->faces.n, trace);
        fwrite(M->flags.a, 4, M->n, trace);
        if (M->tets.n) fwrite(M->tets.a, 4, M->tets.n, trace);
    }
    float *scratch = NULL;
    size_t scratchCap = 0;
    NSMutableArray *frameLog = [NSMutableArray array];
    NSMutableArray *energyLog = [NSMutableArray array];
    double wall0 = CFAbsoluteTimeGetCurrent();
    double stepWallMs[16] = {0};
    FrameAudit worst = {0, INFINITY, 0, 0, 0};
    uint64_t framesWithSelf = 0, framesWithInside = 0, framesWithFolds = 0, framesWithCross = 0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        if (frame > 0)
            for (uint32_t s = 0; s < substeps; ++s) {
                double t = ((double)(frame - 1) * substeps + s) / ((double)fps * substeps);
                for (uint32_t gi = 0; gi < ng; ++gi) {
                    double t0 = CFAbsoluteTimeGetCurrent();
                    group_step(groups[gi], cs, nc, t);
                    stepWallMs[gi] += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
                    if (trace && gi == 0) {
                        const NedoF4 *x = nedo_ptr(groups[0]->g, @"cur");
                        for (uint32_t i = 0; i < groups[0]->model.n; ++i) fwrite(&x[i], 4, 3, trace);
                        fwrite(groups[0]->lastEnergy, 8, MIN(groups[0]->s.iterations, 62) + 1, trace);
                    }
                    if (s == 0 && frame % 10 == 1) {
                        NSMutableArray *e = [NSMutableArray array];
                        for (int k = 0; k <= MIN(groups[gi]->s.iterations, 63); ++k) [e addObject:@(groups[gi]->lastEnergy[k])];
                        [energyLog addObject:@{@"group": @(groups[gi]->model.name), @"frame": @(frame), @"energy": e}];
                    }
                }
            }
        double t = (double)frame / fps;
        NSMutableDictionary *fl = [NSMutableDictionary dictionary];
        fl[@"frame"] = @(frame);
        for (uint32_t k = 0; k < ncache; ++k) {
            Cache *c = &caches[k];
            if (c->verts.n * 3 > scratchCap) { scratchCap = c->verts.n * 3; scratch = realloc(scratch, scratchCap * 4); }
            if (c->group != ~0u) {
                write_world(nedo_ptr(groups[c->group]->g, @"cur"), &c->verts, scratch);
            } else {
                Xform x = collider_sim(&cs[c->collider], t);
                for (size_t i = 0; i < c->verts.n; ++i) {
                    V3 q = vget(colPos[c->collider].a, (uint32_t)i);
                    V3 p = vadd(v3(x.R[0][0] * q.x + x.R[0][1] * q.y + x.R[0][2] * q.z, x.R[1][0] * q.x + x.R[1][1] * q.y + x.R[1][2] * q.z,
                                   x.R[2][0] * q.x + x.R[2][1] * q.y + x.R[2][2] * q.z), x.T);
                    V3 wv = sim_to_world(p);
                    scratch[3 * i] = wv.x; scratch[3 * i + 1] = wv.y; scratch[3 * i + 2] = wv.z;
                }
            }
            cache_frame(c, scratch);
        }
        if (audit) {
            FrameAudit fa = {0, INFINITY, 0, 0, 0};
            float **Ps = calloc(ng, sizeof(float *));
            for (uint32_t gi = 0; gi < ng; ++gi) {
                Group *gr = groups[gi];
                const NedoF4 *x = nedo_ptr(gr->g, @"cur");
                float *P = Ps[gi] = malloc((size_t)gr->model.n * 12);
                for (uint32_t i = 0; i < gr->model.n; ++i) { P[3 * i] = x[i].x; P[3 * i + 1] = x[i].y; P[3 * i + 2] = x[i].z; }
                audit_colliders(&gr->model, P, cs, nc, t, &fa);
                uint64_t loc = 0;
                fa.selfIntersections += self_intersections(&gr->model, P, &loc);
                fa.localFolds += loc;
            }
            for (uint32_t ga = 0; ga < ng; ++ga)
                for (uint32_t gb = ga + 1; gb < ng; ++gb)
                    fa.crossGroup += cross_group_intersections(&groups[ga]->model, Ps[ga], &groups[gb]->model, Ps[gb]);
            for (uint32_t gi = 0; gi < ng; ++gi) free(Ps[gi]);
            free(Ps);
            fl[@"crossGroupIntersections"] = @(fa.crossGroup);
            if (fa.crossGroup) framesWithCross++;
            worst.crossGroup = MAX(worst.crossGroup, fa.crossGroup);
            fl[@"colliderInside"] = @(fa.colliderInside);
            fl[@"colliderMinSdf"] = @(isfinite(fa.colliderMin) ? fa.colliderMin : 0);
            fl[@"selfIntersections"] = @(fa.selfIntersections);
            fl[@"localFolds"] = @(fa.localFolds);
            if (fa.localFolds) framesWithFolds++;
            worst.localFolds = MAX(worst.localFolds, fa.localFolds);
            if (fa.selfIntersections) framesWithSelf++;
            if (fa.colliderInside) framesWithInside++;
            worst.colliderInside = MAX(worst.colliderInside, fa.colliderInside);
            worst.selfIntersections = MAX(worst.selfIntersections, fa.selfIntersections);
            worst.colliderMin = fminf(worst.colliderMin, fa.colliderMin);
        }
        [frameLog addObject:fl];
        if (frame % 10 == 0 || frame + 1 == frames)
            fprintf(stderr, "nedo: frame %u/%u  inside %s  self %s  local folds %s  (%.1f s)\n", frame, frames,
                    [[fl[@"colliderInside"] description] UTF8String], [[fl[@"selfIntersections"] description] UTF8String],
                    [[fl[@"localFolds"] description] UTF8String],
                    CFAbsoluteTimeGetCurrent() - wall0);
    }
    if (getenv("NEDO_PROFILE")) {
        for (uint32_t gi = 0; gi < ng; ++gi) {
            Group *gr = groups[gi];
            NedoGpu *g = gr->g;
            uint32_t n = gr->model.n, np = gr->p->nPairs;
            struct { NSString *k; NSUInteger count; int groups; } ks[] = {
                {@"nedoBodyPlanes", n, 0}, {@"nedoPredict", n, 0}, {@"nedoContactPairs", np, 0}, {@"nedoGradient", n, 0},
                {@"nedoEnergyReduce", gr->nEnergyParts, 1}, {@"nedoStatsPartial", gr->nParts, 1}, {@"nedoStatsFinal", 1, 1},
                {@"nedoEncode", gr->nTiles, 1}, {@"nedoBlock", gr->nTiles, 1}, {@"nedoScaleHead", 1, 1},
                {@"nedoApplyUpdate", n, 0}, {@"nedoDatPairs", np, 0}};
            fprintf(stderr, "profile %s (n %u, pairs %u):\n", gr->model.name, n, np);
            for (size_t k = 0; k < sizeof(ks) / sizeof(ks[0]); ++k) {
                double before = g->gpuMs;
                for (int r = 0; r < 20; ++r) {
                    nedo_begin(g);
                    if (ks[k].groups) nedo_dispatch_groups(g, ks[k].k, ks[k].count); else nedo_dispatch_threads(g, ks[k].k, ks[k].count);
                    nedo_end_wait(g);
                }
                fprintf(stderr, "  %-18s %8.4f ms\n", ks[k].k.UTF8String, (g->gpuMs - before) / 20);
            }
            double before = g->gpuMs, w0 = CFAbsoluteTimeGetCurrent();
            for (int r = 0; r < 20; ++r) { nedo_begin(g); nedo_end_wait(g); }
            fprintf(stderr, "  empty CB gpu %.4f ms, wall %.4f ms\n", (g->gpuMs - before) / 20, (CFAbsoluteTimeGetCurrent() - w0) * 50);
        }
    }
    if (trace) fclose(trace);
    double wallS = CFAbsoluteTimeGetCurrent() - wall0;
    for (uint32_t k = 0; k < ncache; ++k) cache_end(&caches[k], fps, 1);
    NSMutableArray *gstats = [NSMutableArray array];
    for (uint32_t gi = 0; gi < ng; ++gi) {
        Group *gr = groups[gi];
        double steps = (double)MAX(gr->steps, 1u);
        [gstats addObject:@{
            @"name": @(gr->model.name), @"kind": gr->model.isTet ? @"tet" : @"cloth", @"vertices": @(gr->model.n),
            @"faces": @(gr->model.faces.n / 3), @"tets": @(gr->model.tets.n / 4), @"iterations": @(gr->s.iterations),
            @"steps": @(gr->steps), @"msPerStepWall": @(stepWallMs[gi] / steps), @"msPerStepGpu": @(gr->g->gpuMs / steps),
            @"msPerStepDetect": @(gr->detectMs / steps), @"msPerStepIterWall": @(gr->iterWallMs / steps), @"msPerStepPairUpload": @(gr->csrMs / steps), @"detections": @(gr->detections), @"refreshes": @(gr->refreshes),
            @"proactiveRefreshes": @(gr->proactiveRefreshes), @"deferredRefreshes": @(gr->deferredRefreshes),
            @"maxPairs": @(gr->pairsMax), @"energyIterationChecks": @(gr->energyChecks),
            @"energyIncreases": @(gr->energyIncreases), @"maxRelativeIncrease": @(gr->maxRelIncrease),
            @"stepsEnergyUp": @(gr->stepsEnergyUp), @"maxStepRelativeIncrease": @(gr->maxStepRelIncrease)}];
    }
    NSDictionary *stats = @{
        @"fps": @(fps), @"substeps": @(substeps), @"frames": @(frames), @"wallSeconds": @(wallS),
        @"msPerFrameWall": @(wallS * 1000.0 / MAX(frames - 1, 1u)), @"groups": gstats,
        @"audit": @{@"maxColliderInside": @(worst.colliderInside), @"minColliderSdf": @(isfinite(worst.colliderMin) ? worst.colliderMin : 0),
                    @"maxSelfIntersections": @(worst.selfIntersections), @"framesWithSelfIntersections": @(framesWithSelf),
                    @"framesWithColliderInside": @(framesWithInside), @"maxLocalFolds": @(worst.localFolds),
                    @"framesWithLocalFolds": @(framesWithFolds), @"maxCrossGroupIntersections": @(worst.crossGroup),
                    @"framesWithCrossGroupIntersections": @(framesWithCross)},
        @"weightsSha256Data": @"380ad8bee715d3f0015b99c6d2100a1f2637a79fbf1d4208d2b679d06116352d",
        @"frames_log": frameLog, @"energy_log": energyLog};
    NSData *out = [NSJSONSerialization dataWithJSONObject:stats options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:nil];
    [out writeToFile:[@(outDir) stringByAppendingPathComponent:@"stats.json"] atomically:YES];
    fprintf(stderr, "nedo: %u frames in %.1f s (%.1f ms/frame); worst frame: %llu inside colliders (min sdf %.4f m), %llu self-intersections, "
            "%llu cross-group intersections (%llu frames)\n",
            frames, wallS, wallS * 1000.0 / MAX(frames - 1, 1u), worst.colliderInside, isfinite(worst.colliderMin) ? worst.colliderMin : 0.0,
            worst.selfIntersections, worst.crossGroup, framesWithCross);
    return 0;
}
