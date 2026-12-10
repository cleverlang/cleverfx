// Many-light tree, kernel side (layout: light_tree_shared.h, builder: light_tree.h).
//
// lt_importance is PBRT-v4's LightBounds::Importance with a one-sided receiver: the emitted power
// over the squared distance, times the cosine of the emission cone's closest approach to the point
// and of the receiver's closest approach to the bounds, so subtrees wholly behind an opaque
// surface, or facing away from it, are never chosen. Sampling descends from the root choosing
// children in proportion to their importance; lt_pmf multiplies the same ratios from an emitter's
// leaf back to the root, so NEE and BSDF hits weigh each other by the exact same probability.

#define OPT_LIGHTTREE_ARGS \
    device const LtNode* ltNodes [[buffer(LT_NODE_SLOT)]], \
    device const LtEmitter* ltEmitters [[buffer(LT_EMITTER_SLOT)]], \
    device const uint* ltInstances [[buffer(LT_INSTANCE_SLOT)]], \
    constant LtParams& ltParams [[buffer(LT_PARAMS_SLOT)]]

struct LightTree {
    device const LtNode* nodes;
    device const LtEmitter* emitters;
    device const uint* instances;
    uint count, analytic;
};

// cos(max(0, a - b)) and sin(max(0, a - b)) for angles a, b in [0, pi].
static float lt_cos_sub(float sinA, float cosA, float sinB, float cosB) {
    return cosA > cosB ? 1.0f : cosA * cosB + sinA * sinB;
}
static float lt_sin_sub(float sinA, float cosA, float sinB, float cosB) {
    return cosA > cosB ? 0.0f : sinA * cosB - cosA * sinB;
}

static float lt_importance(device const LtNode& b, float3 p, float3 n, bool twoSidedReceiver) {
    if (b.power <= 0.0f) return 0.0f;
    float3 lo = float3(b.lo), hi = float3(b.hi), pc = 0.5f * (lo + hi);
    float3 v = p - pc;
    float dc2 = dot(v, v);
    float d2 = max(dc2, 0.5f * length(hi - lo));
    float3 wi = dc2 > 1e-20f ? v * rsqrt(dc2) : n;
    float cosW = dot(float3(b.axis), wi);
    if (b.twoSided) cosW = abs(cosW);
    float sinW = sqrt(max(1.0f - cosW * cosW, 0.0f));
    // The box's bounding sphere as seen from p.
    float r2 = dot(hi - pc, hi - pc);
    float cosB = dc2 < r2 ? -1.0f : sqrt(max(1.0f - r2 / dc2, 0.0f));
    float sinB = sqrt(max(1.0f - cosB * cosB, 0.0f));
    float sinO = sqrt(max(1.0f - b.cosO * b.cosO, 0.0f));
    float cosX = lt_cos_sub(sinW, cosW, sinO, b.cosO), sinX = lt_sin_sub(sinW, cosW, sinO, b.cosO);
    float cosP = lt_cos_sub(sinX, cosX, sinB, cosB);
    if (cosP <= b.cosE) return 0.0f;
    float cosI = dot(-wi, n);
    if (twoSidedReceiver) cosI = abs(cosI);
    float sinI = sqrt(max(1.0f - cosI * cosI, 0.0f));
    float cosIp = lt_cos_sub(sinI, cosI, sinB, cosB);
    return max(b.power * cosP * cosIp / d2, 0.0f);
}

// The first levels reuse the stratified number; deeper ones, where the rescaled number has run
// out of bits, draw fresh hashed numbers, so the realised probabilities are the computed ones.
static bool lt_sample(LightTree t, float3 p, float3 n, bool twoSided, float u, uint seed,
                      thread uint& emitter, thread float& pmf) {
    pmf = 1.0f;
    if (t.count == 0) return false;
    uint node = 0;
    for (uint level = 0; level < 64; ++level) {
        device const LtNode& nd = t.nodes[node];
        if (nd.child & LT_LEAF) {
            emitter = nd.child & ~LT_LEAF;
            return pmf > 0.0f;
        }
        float i0 = lt_importance(t.nodes[nd.child], p, n, twoSided);
        float i1 = lt_importance(t.nodes[nd.child + 1], p, n, twoSided);
        if (!(i0 + i1 > 0.0f)) return false;
        float p0 = i0 / (i0 + i1);
        if (level >= 6) u = float(clv_hash32(seed + level * 0x9e3779b9u) >> 8) * 0x1p-24f;
        if (u < p0) {
            node = nd.child;
            pmf *= p0;
            u = min(u / p0, 0x1.fffffep-1f);
        } else {
            node = nd.child + 1;
            pmf *= 1.0f - p0;
            u = min((u - p0) / (1.0f - p0), 0x1.fffffep-1f);
        }
    }
    return false;
}

static float lt_pmf(LightTree t, uint emitter, float3 p, float3 n, bool twoSided) {
    if (emitter >= t.count) return 0.0f;
    uint node = t.emitters[emitter].leaf;
    float pmf = 1.0f;
    for (uint level = 0; level < 64 && t.nodes[node].parent != LT_ROOT; ++level) {
        uint parent = t.nodes[node].parent, first = t.nodes[parent].child;
        float i0 = lt_importance(t.nodes[first], p, n, twoSided);
        float i1 = lt_importance(t.nodes[first + 1], p, n, twoSided);
        if (!(i0 + i1 > 0.0f)) return 0.0f;
        float p0 = i0 / (i0 + i1);
        pmf *= node == first ? p0 : 1.0f - p0;
        node = parent;
    }
    return pmf;
}

struct LtSample {
    float3 dir, rad;
    float dist, pdf; // solid-angle pdf of the point on the emitter
};

static LtSample lt_emitter_sample(constant uint* sc, LightTree t, uint e, thread uint* p, float2 u) {
    device const LtEmitter& em = t.emitters[e];
    if (em.kind == LT_ANALYTIC) {
        uint ls[8];
        clv_lightSample(ls, sc, em.light, p, bits(u.x), bits(u.y));
        return {hwrt_read3(ls), hwrt_read3(ls + 5), as_type<float>(ls[3]), as_type<float>(ls[4])};
    }
    float su = sqrt(u.x);
    float3 q = float3(em.p0) + float3(em.e1) * (su * (1.0f - u.y)) + float3(em.e2) * (su * u.y);
    float3 dv = q - hwrt_read3(p);
    float d2 = dot(dv, dv);
    if (d2 <= 0.0f || em.area <= 0.0f) return {float3(0), float3(0), 0.0f, 0.0f};
    float dist = sqrt(d2);
    float3 dir = dv / dist;
    float3 ln = normalize(cross(float3(em.e1), float3(em.e2)));
    float cl = abs(dot(ln, dir));
    return {dir, float3(em.rad), dist, cl > 1e-7f ? d2 / (em.area * cl) : 0.0f};
}

static float lt_emitter_pdf(constant uint* sc, LightTree t, uint e, float3 p, float3 d, float dist) {
    device const LtEmitter& em = t.emitters[e];
    if (em.kind == LT_ANALYTIC) {
        uint pBits[3], dBits[3];
        hwrt_write3(pBits, p);
        hwrt_write3(dBits, d);
        return as_type<float>(clv_lightPdf(sc, em.light, pBits, dBits, bits(dist)));
    }
    float3 ln = normalize(cross(float3(em.e1), float3(em.e2)));
    float cl = abs(dot(ln, d));
    return em.area > 0.0f && cl > 1e-7f ? dist * dist / (em.area * cl) : 0.0f;
}

// The emitter a BSDF-sampled ray found: an analytic scene light or an emissive mesh triangle.
static uint lt_hit_emitter(LightTree t, uint light, uint instance, uint triangle) {
    if (light != NO_LIGHT && light < t.analytic) return light;
    if (instance != MISS) {
        uint base = t.instances[instance];
        if (base != LT_ROOT) return base + triangle;
    }
    return LT_ROOT;
}

// sample_lights with the tree as the source of candidates: M candidates resampled by their
// unshadowed contribution (RIS), one shadow ray.
static ShadowRay sample_lights_tree(constant uint* sc, LightTree t, Sampler rng, uint dim, uint nCandidates,
                                    thread uint* mat, thread uint* wi, thread uint* p,
                                    float3 n, float3 geomN, float3 tb, float3 bb, float3 thr
#if HWRT_MESH
                                    , bool isMesh
#endif
                                    ) {
    ShadowRay shadow = {};
    float rWsum = 0.0f, rPhat = 0.0f;
    bool leaf = mat[0] == LEAF;
    float3 point = hwrt_read3(p);
    uint seed = clv_hash32(clv_hash2(rng.x ^ (rng.y << 16), rng.sample) ^ rng.seed ^ (dim * 0x85ebca6bu));
    for (uint ci = 0; ci < nCandidates; ++ci) {
        uint cd = dim + ci * 7;
        uint e;
        float pmf;
        if (!lt_sample(t, point, n, leaf, rng.one(cd), seed + ci * 0x632be5abu, e, pmf)) continue;
        LtSample ls = lt_emitter_sample(sc, t, e, p, rng.two(cd + 1));
        float cosl = dot3(ls.dir, n);
#if HWRT_MESH
        if (ls.pdf <= 0.0f || (leaf ? cosl == 0.0f :
            (cosl <= 0.0f || ((isMesh || mat[0] == CLAY) && dot3(ls.dir, geomN) <= 0.0f)))) continue;
#else
        if (ls.pdf <= 0.0f || (leaf ? cosl == 0.0f : (cosl <= 0.0f || (mat[0] == CLAY && dot3(ls.dir, geomN) <= 0.0f)))) continue;
#endif
        uint wo[3] = {bits(dot3(ls.dir, tb)), bits(dot3(ls.dir, bb)), bits(cosl)};
        float bpdf;
        float3 f = eval_bsdf(mat, wi, wo, bpdf);
        if (max3(f) <= 0.0f) continue;
        float lp = pmf * ls.pdf;
        float3 contrib = (f * ls.rad) * mis(lp, bpdf);
        float phat = dot3(contrib, float3(0.2126f, 0.7152f, 0.0722f));
        float w = fast::divide(phat, max(lp, 1.0e-10f));
        rWsum += w;
        if (rng.one(cd + 51) * rWsum < w) {
            rPhat = phat;
            shadow.dir = ls.dir;
            shadow.tMax = ls.dist * 0.999f;
            shadow.contribution = contrib;
        }
    }
    if (rPhat > 0.0f && rWsum > 0.0f) {
        shadow.origin = fma(geomN, dot3(shadow.dir, geomN) < 0.0f ? -RAY_OFFSET : RAY_OFFSET, point);
        shadow.contribution = (thr * shadow.contribution) * fast::divide(fast::divide(rWsum, float(nCandidates)), rPhat);
    } else shadow.tMax = 0.0f;
    return shadow;
}
