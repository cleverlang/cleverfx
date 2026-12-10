// ReSTIR DI (Bitterli et al. 2020) over the many-light tree, at the primary vertex of the optical
// megakernel. Each sample runs three dispatches:
//   cfx_restir_candidates  trace the primary vertex exactly as trace_optics does, draw M candidates
//                          from the light tree by RIS, and merge the previous reservoir (the last
//                          sample at this pixel, or the reprojected pixel of the last frame);
//   cfx_restir_spatial     merge k neighbours within a disk;
//   cfx_optics_trace       the path itself, which takes its first direct light from the reservoir
//                          (one shadow ray) and everything else as before.
// Reservoirs hold a point on an emitter (world space, area measure) and the emitter's index, so a
// sample means the same thing at every pixel. The target is the unshadowed direct-light integrand
// with its MIS weight against BSDF sampling (the light pdf re-evaluated at the pixel that evaluates
// it), so emitters found by BSDF rays keep their weights and direct light is counted once. Reuse
// combines reservoirs with pairwise MIS and confidence weights (Bitterli 2022; Wyman et al. 2023),
// which stays unbiased; visibility is traced only for the final sample.

#define OPT_RESTIR_ARGS \
    device const RestirReservoir* restirFinal [[buffer(RESTIR_FINAL_SLOT)]], \
    constant RestirParams& restir [[buffer(RESTIR_PARAMS_SLOT)]]

struct RestirSurface {
    packed_float3 point; uint valid; // valid: an eligible primary vertex
    packed_float3 n; uint isMesh;    // shading normal
    packed_float3 geom; float depth; // geometric normal (facing the camera); camera distance
    packed_float3 view; uint pad0;   // -d
    packed_float3 tb; uint pad1;     // shading frame x (y = n x tb)
    uint mat[MAT_WORDS];
    uint pad2[3];
};
static_assert(sizeof(RestirSurface) == RESTIR_SURFACE_BYTES, "RestirSurface layout");

// A light-sample record: the hashed stream for reservoir decisions (not the path's dimensions).
struct RestirRng {
    uint state;
    float next() {
        state = clv_hash32(state + 0x9e3779b9u);
        return float(state >> 8) * 0x1p-24f;
    }
};

static RestirRng restir_rng(Sampler rng, uint pass) {
    return {clv_hash32((rng.x * 0x9e3779b1u) ^ (rng.y * 0x85ebca77u) ^
                       clv_hash32(rng.sample * 0x27d4eb2fu + pass * 0x165667b1u + rng.seed))};
}

// The emitter's normal at y, and whether it emits toward direction w (from y).
static float restir_emitter_cos(constant uint* sc, LightTree t, uint e, float3 y, float3 w) {
    device const LtEmitter& em = t.emitters[e];
    if (em.kind == LT_ANALYTIC) {
        uint lb = sc[4] + em.light * 20u;
        if (sc[lb] == 0u) return dot(normalize(y - sv(sc, lb + 5u)), w);
        float c = dot(sv(sc, lb + 15u), w);
        return sc[lb] == 2u ? c : abs(c);
    }
    return abs(dot(normalize(cross(float3(em.e1), float3(em.e2))), w));
}

// The unshadowed direct-light integrand at surface s for emitter e at y: f Le cos_y / d^2 (area
// measure). Its luminance is the target; the pdfs (solid angle) and the Jacobian come along for the
// candidates' MIS weights.
struct RestirEval {
    float3 integrand;
    float target, lightPdf, bsdfPdf, jacobian; // jacobian: solid angle to area, cos_y / d^2
};

static RestirEval restir_eval(constant uint* sc, LightTree t, thread const RestirSurface& s,
                              uint e, float3 y, bool lightPdf = false) {
    RestirEval ev = {float3(0.0f), 0.0f, 0.0f, 0.0f, 0.0f};
    if (!s.valid || e >= t.count) return ev;
    float3 p = float3(s.point), n = float3(s.n), geom = float3(s.geom);
    float3 dv = y - p;
    float d2 = dot(dv, dv);
    if (!(d2 > 1e-12f)) return ev;
    float dist = sqrt(d2);
    float3 dir = dv / dist;
    float cosl = dot(dir, n);
    if (cosl <= 0.0f || ((s.isMesh || s.mat[0] == CLAY) && dot(dir, geom) <= 0.0f)) return ev;
    float cosY = restir_emitter_cos(sc, t, e, y, -dir);
    if (cosY <= 0.0f) return ev;
    float3 tb = float3(s.tb), bb = cross(n, tb), view = float3(s.view);
    uint mat[MAT_WORDS];
    for (uint k = 0; k < MAT_WORDS; ++k) mat[k] = s.mat[k];
    uint wi[3] = {bits(dot(view, tb)), bits(dot(view, bb)), bits(dot(view, n))};
    uint wo[3] = {bits(dot(dir, tb)), bits(dot(dir, bb)), bits(cosl)};
    float bpdf;
    float3 f = eval_bsdf(mat, wi, wo, bpdf);
    if (max3(f) <= 0.0f) return ev;
    ev.jacobian = cosY / d2;
    ev.integrand = f * float3(t.emitters[e].rad) * ev.jacobian;
    ev.target = max(dot(ev.integrand, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f);
    ev.bsdfPdf = bpdf;
    if (lightPdf) ev.lightPdf = lt_pmf(t, e, p, n, false) * lt_emitter_pdf(sc, t, e, p, dir, dist);
    return ev;
}

static float restir_target(constant uint* sc, LightTree t, thread const RestirSurface& s, uint e, float3 y) {
    return restir_eval(sc, t, s, e, y).target;
}

// The primary vertex, as trace_optics shades it at depth 0. Eligible: an opaque, non-emitting,
// non-leaf surface without subsurface scattering; anything else keeps ordinary NEE.
// From a camera ray (o, d); the caustic light tracer rebuilds the same vertex from its lens sample.
static RestirSurface optics_primary_surface(constant OpticsUniforms& optics, constant uint* sc,
                                            device const OpticsSurface* surfaces, float3 o, float3 d,
                                            thread const OpticalRay& rt, thread OpticalHit& hit) {
    RestirSurface s = {};
    hit = optics_hit(sc, o, d, true, rt);
    uint prim = hit.primitive;
    if (prim == MISS) return s;
    uint pb = primitive_base(prim), mb = material_base(sc, pb), type = sc[mb];
    if (type == EMIT || type == BRAND || type == GLASS) return s;
    float3 point = fma(d, hit.distance, o);
    uint mat[MAT_WORDS];
    load_material(mat, sc, mb);
#if HWRT_MESH
    MeshSurface surface = optics_mesh_surface(rt, hit.instance, hit.triangle, hit.bary);
    bool isMesh = surface.roughness >= 0.0f;
    float3 normal = isMesh ? surface.geom : optics_normal(sc, prim, point, rt);
    texture_material(mat, surface);
#else
    bool isMesh = false;
    float3 normal = optics_normal(sc, prim, point, rt);
#endif
    float3 geom = dot3(d, normal) < 0.0f ? normal : -normal;
    float3 shading = geom;
#if HWRT_MESH
    if (isMesh) shading = mesh_face_normal(surface, geom, d);
#endif
    uint nBits[3], gBits[3], pBits[3], dBits[3], trap = 0;
    hwrt_write3(dBits, d);
#if HWRT_MESH
    optics_surface(optics, surfaces, sc, prim, point, geom, d, rt, mat, hit.instance);
#else
    optics_surface(optics, surfaces, sc, prim, point, geom, d, rt, mat);
#endif
    optics_openpbr(optics, surfaces, prim, mat);
    if (mat[0] == LEAF || as_type<float>(mat[20]) > 0.0f) return s;
    hwrt_write3(pBits, point);
    hwrt_write3(gBits, shading);
    clv_shadingNormal(nBits, mat, gBits, pBits, dBits, &trap);
    float3 n = hwrt_read3(nBits);
    ShadingFrame frame = optics_aniso_frame(optics, surfaces, prim, mat, point, n);
    s.point = packed_float3(point);
    s.n = packed_float3(n);
    s.geom = packed_float3(geom);
    s.view = packed_float3(-d);
    s.tb = packed_float3(frame.t);
    s.depth = hit.distance;
    s.isMesh = isMesh ? 1u : 0u;
    for (uint k = 0; k < MAT_WORDS; ++k) s.mat[k] = mat[k];
    s.valid = 1u;
    return s;
}

static RestirSurface restir_primary(constant OpticsUniforms& optics, constant uint* sc,
                                    device const OpticsSurface* surfaces, Sampler rng,
                                    uint w, uint h, thread const OpticalRay& rt) {
    float3 o, d;
    optics_camera(optics, sc, rng, w, h, rt.time, o, d);
    OpticalHit hit;
    return optics_primary_surface(optics, sc, surfaces, o, d, rt, hit);
}

static bool restir_similar(thread const RestirSurface& a, thread const RestirSurface& b) {
    if (!a.valid || !b.valid || a.mat[0] != b.mat[0]) return false;
    if (dot(float3(a.n), float3(b.n)) < 0.9f) return false;
    float plane = abs(dot(float3(a.geom), float3(b.point) - float3(a.point)));
    return plane < 0.05f * a.depth;
}

// Streams candidates into a reservoir with weights w = m p_hat W.
struct RestirStream {
    RestirReservoir r;
    float wsum;
    void add(float3 y, uint e, float w, float m, float u, float pHat) {
        r.M += m;
        if (!(w > 0.0f)) return;
        wsum += w;
        if (u * wsum < w) {
            r.y = packed_float3(y);
            r.emitter = e;
            r.pHat = pHat;
        }
    }
    void finish() { r.W = r.emitter != LT_ROOT && r.pHat > 0.0f ? wsum / r.pHat : 0.0f; }
};

// Pixel x of the last frame where world point p was seen (scene header words 36..49).
static bool restir_reproject(constant uint* sc, float3 p, uint w, uint h, thread uint2& px) {
    float3 cp = sv(sc, 36), right = sv(sc, 39), up = sv(sc, 42), fwd = sv(sc, 45);
    float tx = sf(sc, 48), ty = sf(sc, 49);
    float3 v = p - cp;
    // v = s (fwd + a right + b up): solve the 3x3 system by Cramer's rule.
    float det = dot(fwd, cross(right, up));
    if (abs(det) < 1e-12f) return false;
    float s = dot(v, cross(right, up)) / det;
    if (s <= 0.0f) return false;
    float a = dot(fwd, cross(v, up)) / det / s, b = dot(fwd, cross(right, v)) / det / s;
    float2 nd = float2(a / tx, b / ty);
    float2 pix = float2((nd.x + 1.0f) * 0.5f * float(w), (1.0f - nd.y) * 0.5f * float(h));
    if (any(pix < 0.0f) || pix.x >= float(w) || pix.y >= float(h)) return false;
    px = uint2(pix);
    return true;
}

static uint2 restir_pixel(uint index, uint w, uint h) {
    uint x = index % w, y = index / w;
    if (!(w & 7u) && !(h & 3u)) {
        uint tile = index / 32u, tw = w / 8u;
        x = (tile % tw) * 8u + (index & 7u);
        y = (tile / tw) * 4u + ((index & 31u) >> 3);
    }
    return uint2(x, y);
}

kernel void cfx_restir_candidates(constant uint* sc [[buffer(1)]],
                                  constant ulong* caps [[buffer(2)]],
                                  instance_acceleration_structure tlas [[buffer(4)]],
                                  device const HwRtInstance* instances [[buffer(5)]],
                                  OPT_UNIFORMS, OPT_SURFACES, OPT_ACCEL, OPT_LIGHTTREE_ARGS,
                                  device RestirReservoir* canonical [[buffer(RESTIR_CANONICAL_SLOT)]],
                                  device RestirSurface* current [[buffer(RESTIR_SURFACE_SLOT)]],
                                  device const RestirSurface* previous [[buffer(RESTIR_PREVIOUS_SLOT)]],
                                  device const RestirReservoir* history [[buffer(RESTIR_FINAL_SLOT)]],
                                  constant RestirParams& restir [[buffer(RESTIR_PARAMS_SLOT)]],
                                  HWRT_MESH_KERNEL_ARGS
                                  uint index [[thread_position_in_grid]]) {
    uint w = uint(caps[1]), h = uint(caps[2]);
    if (index >= w * h) return;
    uint2 px = restir_pixel(index, w, h);
    uint pixel = px.y * w + px.x;
    Sampler rng = {sc, px.x, px.y, clv_hash32(uint(caps[5]) + 0x5bd1e995u), uint(caps[3])};
    OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, false, 1.0f, OPT_VOLUME_CONTEXT};
    LightTree tree = {ltNodes, ltEmitters, ltInstances, ltParams.emitters, ltParams.analytic};
    RestirSurface s = restir_primary(optics, sc, surfaces, rng, w, h, rt);
    current[pixel] = s;
    RestirStream out = {{packed_float3(0), LT_ROOT, 0.0f, 0.0f, 0u, 0.0f}, 0.0f};
    if (!s.valid || tree.count == 0) {
        canonical[pixel] = out.r;
        return;
    }
    RestirRng r = restir_rng(rng, 1u);
    // Initial candidates: Ml light-tree samples and one BSDF ray that finds an emitter, combined by
    // MIS-weighted RIS (each weighted p_hat / sum_k M_k p_k, so W = wsum / p_hat(y)).
    float3 p = float3(s.point), n = float3(s.n);
    float Ml = restir.pad0 == 2u ? 0.0f : float(restir.candidates), Mb = restir.pad0 == 1u ? 0.0f : 1.0f;
    RestirStream init = {{packed_float3(0), LT_ROOT, 0.0f, Ml + Mb, 1u, 0.0f}, 0.0f};
    uint pBits[3];
    hwrt_write3(pBits, p);
    for (uint c = 0; c < uint(Ml); ++c) {
        uint e;
        float pmf;
        float u = r.next();
        if (!lt_sample(tree, p, n, false, u, r.state ^ 0xa511e9b3u, e, pmf)) continue;
        LtSample ls = lt_emitter_sample(sc, tree, e, pBits, float2(r.next(), r.next()));
        if (!(ls.pdf > 0.0f) || !(ls.dist > 0.0f)) continue;
        float3 y = fma(ls.dir, ls.dist, p);
        RestirEval ev = restir_eval(sc, tree, s, e, y);
        float source = (Ml * pmf * ls.pdf + Mb * ev.bsdfPdf) * ev.jacobian;
        init.add(y, e, source > 0.0f ? ev.target / source : 0.0f, 0.0f, r.next(), ev.target);
    }
    {
        float3 tb = float3(s.tb), bb = cross(n, tb), view = float3(s.view), geom = float3(s.geom);
        uint mat[MAT_WORDS], wo[3];
        for (uint k = 0; k < MAT_WORDS; ++k) mat[k] = s.mat[k];
        uint wi[3] = {bits(dot(view, tb)), bits(dot(view, bb)), bits(dot(view, n))};
        clv_bsdfSampleDir(wo, mat, wi, bits(r.next()), bits(r.next()), bits(r.next()));
        float3 l = hwrt_read3(wo);
        float3 dir = normalize(tb * l.x + bb * l.y + n * l.z);
        if (Mb > 0.0f && l.z > 0.0f && !((s.isMesh || s.mat[0] == CLAY) && dot(dir, geom) <= 0.0f)) {
            float3 o = fma(geom, RAY_OFFSET, p);
            OpticalHit hit = optics_hit(sc, o, dir, false, rt);
            if (hit.primitive != MISS) {
                uint pb = primitive_base(hit.primitive), type = sc[material_base(sc, pb)];
#if HWRT_MESH
                uint e = type == EMIT ? lt_hit_emitter(tree, sc[pb + 3], hit.instance, hit.triangle) : LT_ROOT;
#else
                uint e = type == EMIT ? lt_hit_emitter(tree, sc[pb + 3], MISS, 0u) : LT_ROOT;
#endif
                if (e != LT_ROOT) {
                    float3 y = fma(dir, hit.distance, o);
                    RestirEval ev = restir_eval(sc, tree, s, e, y, Ml > 0.0f);
                    float source = (Ml * ev.lightPdf + Mb * ev.bsdfPdf) * ev.jacobian;
                    init.add(y, e, source > 0.0f ? ev.target / source : 0.0f, 0.0f, r.next(), ev.target);
                }
            }
        }
    }
    init.finish();
    float3 yc = float3(init.r.y);
    float pc = init.r.pHat, Mc = init.r.M, Wc = init.r.W;
    // Temporal: the previous reservoir at this pixel (or where this point was last frame).
    uint2 q = px;
    bool haveHistory = restir.temporal != 0u &&
                       (!restir.reproject || restir_reproject(sc, p, w, h, q));
    RestirSurface sp;
    RestirReservoir rp;
    if (haveHistory) {
        uint qi = q.y * w + q.x;
        sp = previous[qi];
        rp = history[qi];
        haveHistory = rp.active && restir_similar(s, sp) && rp.emitter < tree.count && rp.W > 0.0f;
    }
    out.r.active = 1u;
    if (!haveHistory) {
        canonical[pixel] = init.r;
        return;
    }
    float Mp = restir.maxM > 0.0f ? min(rp.M, restir.maxM * Mc) : rp.M;
    float3 yp = float3(rp.y);
    // Generalized balance heuristic over the two reservoirs, weighted by confidence.
    float pcAtP = restir_target(sc, tree, sp, init.r.emitter, yc);
    float ppAtP = rp.pHat;
    float ppAtC = restir_target(sc, tree, s, rp.emitter, yp);
    float mc = pc > 0.0f ? Mc * pc / (Mc * pc + Mp * pcAtP) : 0.0f;
    float mp = ppAtP > 0.0f ? Mp * ppAtP / (Mp * ppAtP + Mc * ppAtC) : 0.0f;
    out.add(yc, init.r.emitter, mc * pc * Wc, Mc, r.next(), pc);
    out.add(yp, rp.emitter, mp * ppAtC * rp.W, Mp, r.next(), ppAtC);
    out.finish();
    canonical[pixel] = out.r;
}

kernel void cfx_restir_spatial(constant uint* sc [[buffer(1)]],
                               constant ulong* caps [[buffer(2)]],
                               OPT_LIGHTTREE_ARGS,
                               device const RestirReservoir* canonical [[buffer(RESTIR_CANONICAL_SLOT)]],
                               device const RestirSurface* current [[buffer(RESTIR_SURFACE_SLOT)]],
                               device RestirReservoir* final [[buffer(RESTIR_FINAL_SLOT)]],
                               constant RestirParams& restir [[buffer(RESTIR_PARAMS_SLOT)]],
                               uint index [[thread_position_in_grid]]) {
    uint w = uint(caps[1]), h = uint(caps[2]);
    if (index >= w * h) return;
    uint2 px = restir_pixel(index, w, h);
    uint pixel = px.y * w + px.x;
    RestirReservoir rc = canonical[pixel];
    RestirSurface s = current[pixel];
    LightTree tree = {ltNodes, ltEmitters, ltInstances, ltParams.emitters, ltParams.analytic};
    if (!rc.active || !s.valid || restir.spatial == 0u || tree.count == 0) {
        final[pixel] = rc;
        return;
    }
    Sampler rng = {sc, px.x, px.y, clv_hash32(uint(caps[5]) + 0x5bd1e995u), uint(caps[3])};
    RestirRng r = restir_rng(rng, 2u);
    uint chosen[8];
    uint k = 0;
    for (uint a = 0; a < restir.spatial * 2u && k < min(restir.spatial, 8u); ++a) {
        float rad = restir.radius * sqrt(r.next()), phi = OPT_TAU * r.next();
        int2 q = int2(px) + int2(round(rad * float2(cos(phi), sin(phi))));
        if (any(q < 0) || q.x >= int(w) || q.y >= int(h) || all(q == int2(px))) continue;
        uint qi = uint(q.y) * w + uint(q.x);
        RestirSurface sq = current[qi];
        if (!restir_similar(s, sq) || !canonical[qi].active || canonical[qi].emitter >= tree.count) continue;
        chosen[k++] = qi;
    }
    if (k == 0) {
        final[pixel] = rc;
        return;
    }
    float3 yc = float3(rc.y);
    bool cValid = rc.emitter < tree.count && rc.W > 0.0f;
    float pcc = cValid ? rc.pHat : 0.0f;
    float kf = float(k), Mc = rc.M;
    RestirStream out = {{packed_float3(0), LT_ROOT, 0.0f, 0.0f, 1u, 0.0f}, 0.0f};
    // Pairwise MIS (Bitterli 2022): neighbour i keeps m_i = (1/k) M_i p_i / (M_i p_i + M_c p_c / k);
    // the canonical sample takes the rest of every pair.
    float mc = 0.0f;
    for (uint i = 0; i < k; ++i) {
        RestirReservoir ri = canonical[chosen[i]];
        RestirSurface si = current[chosen[i]];
        float Mi = ri.M;
        if (cValid) {
            float pic = restir_target(sc, tree, si, rc.emitter, yc);
            float denom = Mi * pic + Mc * pcc / kf;
            mc += denom > 0.0f ? (Mc * pcc / kf) / denom / kf : 1.0f / kf;
        }
        float3 yi = float3(ri.y);
        float pii = ri.pHat;
        float pci = restir_target(sc, tree, s, ri.emitter, yi);
        float denom = Mi * pii + Mc * pci / kf;
        float mi = denom > 0.0f ? Mi * pii / denom / kf : 0.0f;
        out.add(yi, ri.emitter, mi * pci * ri.W, Mi, r.next(), pci);
    }
    out.add(yc, rc.emitter, cValid ? mc * pcc * rc.W : 0.0f, Mc, r.next(), pcc);
    out.finish();
    final[pixel] = out.r;
}
