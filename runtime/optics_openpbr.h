// OpenPBR 1.1 lookdev in the optical megakernel: the sidecar's anisotropy, fuzz and subsurface
// words, brushing-aligned shading frames, and random-walk subsurface scattering.
//
// The BSDF lobes themselves (anisotropic GGX, Charlie sheen, the subsurface share of the diffuse
// base) are CleverLang (engine/src/rt/rt.clvr, reached through clv_bsdfEval / clv_bsdfSampleDir).

// Copy the primitive's OpenPBR words into the Mat ABI (words 14..20).
static void optics_openpbr(constant OpticsUniforms& u, device const OpticsSurface* table, uint prim,
                           thread uint* mat) {
    if (!(u.flags & OPT_OPENPBR)) return;
    device const OpticsSurface& s = table[prim];
    bool base = mat[0] == PLASTIC || mat[0] == 0u || mat[0] == 7u;
    mat[14] = bits(mat[0] == METAL || base ? s.aniso : 0.0f);
    mat[15] = bits(base ? s.sheen : 0.0f);
    mat[16] = bits(s.sheenRough);
    mat[17] = bits(s.sheenCol[0]);
    mat[18] = bits(s.sheenCol[1]);
    mat[19] = bits(s.sheenCol[2]);
    mat[20] = bits(base ? s.sss : 0.0f);
}

struct ShadingFrame { float3 t, b; };

// Duff et al. 2017: the same branchless basis the CleverLang kernels use (t x b = n).
static ShadingFrame shading_frame(float3 n) {
    float s = n.z < 0.0f ? -1.0f : 1.0f;
    float a = -1.0f / (s + n.z), b = n.x * n.y * a;
    return {float3(1.0f + s * n.x * n.x * a, s * b, -s * n.x), float3(b, s + n.y * n.y * a, -n.y)};
}

// For an anisotropic material the frame follows the brushing grooves: along anisoAxis (linear) or
// around it through the primitive origin (circular: turned bars, spun discs), turned by anisoRot.
// Grooves roughen the surface across the stroke, so the frame's x axis (OpenPBR's tangent, which
// carries the larger roughness alpha_t) lies across the grooves: a spun disc shows the straight
// radial streak, a bar brushed along its length a broad highlight.
static ShadingFrame optics_aniso_frame(constant OpticsUniforms& u, device const OpticsSurface* table, uint prim,
                                       thread const uint* mat, float3 p, float3 n) {
    ShadingFrame f = shading_frame(n);
    if (!(u.flags & OPT_OPENPBR) || as_type<float>(mat[14]) <= 0.0f) return f;
    device const OpticsSurface& s = table[prim];
    float3 axis = float3(s.anisoAxis[0], s.anisoAxis[1], s.anisoAxis[2]);
    float3 t = axis;
    if (s.anisoMode == OPT_ANISO_CIRCULAR)
        t = cross(axis, p - float3(s.anisoCenter[0], s.anisoCenter[1], s.anisoCenter[2]));
    t -= n * dot(n, t);
    if (dot(t, t) < 1e-12f) {
        // On the axis itself (a pole, or a plate facing the brushing axis): any tangent will do.
        t = abs(axis.x) < 0.9f ? cross(axis, float3(1, 0, 0)) : cross(axis, float3(0, 1, 0));
        t -= n * dot(n, t);
        if (dot(t, t) < 1e-12f) return f;
    }
    t = normalize(t);
    if (s.anisoRot != 0.0f) t = t * cos(s.anisoRot) + cross(n, t) * sin(s.anisoRot);
    float3 across = cross(n, t);
    return {across, -t}; // across x (-groove) = n
}

// A private random stream for the walk: it consumes an unbounded number of numbers, so it must not
// touch the low-discrepancy dimensions of the path.
struct WalkRng {
    uint state;
    float next() {
        state = clv_hash32(state + 0x9e3779b9u);
        return float(state >> 8) * 0x1p-24f;
    }
};

struct WalkExit {
    float3 point, normal;
    uint prim;
};

// Henyey-Greenstein direction about d (g = 0: uniform sphere).
static float3 walk_phase(float3 d, float g, float u1, float u2) {
    float cosT;
    if (abs(g) < 1e-3f) cosT = 1.0f - 2.0f * u1;
    else {
        float q = (1.0f - g * g) / (1.0f - g + 2.0f * g * u1);
        cosT = clamp((1.0f + g * g - q * q) / (2.0f * g), -1.0f, 1.0f);
    }
    float sinT = sqrt(max(1.0f - cosT * cosT, 0.0f)), phi = OPT_TAU * u2;
    ShadingFrame f = shading_frame(d);
    return f.t * (sinT * cos(phi)) + f.b * (sinT * sin(phi)) + d * cosT;
}

// Random-walk subsurface scattering (Chiang, Kutz & Burley 2016, as Cycles' random walk): the
// surface colour is the multiple-scattering albedo A, inverted per channel to the single-scattering
// albedo alpha = 1 - exp(-5.09406 A + 2.61188 A^2 - 4.31805 A^3) (scaled to alpha(1) = 1), with sigma_t = 1 / (d s),
// s = 1.9 - A + 3.5 (A - 0.8)^2 and d = sssradius * sssscale (the mean free path). The walk enters
// through a cosine-weighted refraction, samples free flights in a channel chosen in proportion to
// its throughput, and weighs by the one-sample spectral MIS over channels, so throughput stays
// bounded. It ends where a flight leaves the medium, which becomes a Lambertian exit vertex.
// Roulette only trims absorbed weight (a white walk is never killed). A walk that reaches the
// 256-event cap (Cycles' limit), or whose flight slips through a crack between facets, exits
// where it entered: that keeps the energy at the cost of a little blur, where dropping it lost
// up to 8% in the furnace test at small mean free paths.
static bool optics_subsurface(device const OpticsSurface* surfaces, constant uint* sc, uint prim,
                              thread const uint* mat, float3 point, float3 geomN, Sampler rng, uint depth,
                              thread const OpticalRay& rt, thread float3& throughput, thread WalkExit& exit) {
    device const OpticsSurface& s = surfaces[prim];
    float3 A = saturate(hwrt_read3(mat + 1));
    // Normalised so a white surface conserves energy: the fit alone gives alpha(1) = 0.99889, which
    // loses 2% over the ~20 events of a walk (furnace test, BENCH_RESTIR_OPENPBR.md).
    float3 alpha = (1.0f - exp(A * (-5.09406f + A * (2.61188f - A * 4.31805f)))) * (1.0f / 0.99888736f);
    float3 sf = 1.9f - A + 3.5f * (A - 0.8f) * (A - 0.8f);
    float3 mfp = max(float3(s.sssRadius[0], s.sssRadius[1], s.sssRadius[2]) * s.sssScale, float3(1e-6f));
    float3 sigmaT = 1.0f / (mfp * sf);
    WalkRng w = {clv_hash32((rng.x * 0x9e3779b1u) ^ (rng.y * 0x85ebca77u) ^
                            clv_hash32(rng.sample * 0x632be5abu + depth * 0x27d4eb2fu + rng.seed))};
    // Enter: a cosine-weighted (Lambertian) transmission into the surface.
    float r = sqrt(w.next()), phi = OPT_TAU * w.next();
    ShadingFrame f = shading_frame(-geomN);
    float3 d = f.t * (r * cos(phi)) + f.b * (r * sin(phi)) - geomN * sqrt(max(1.0f - r * r, 0.0f));
    float3 o = fma(geomN, -RAY_OFFSET, point);
    float3 weight = 1.0f;
    for (uint i = 0; i < 256; ++i) {
        float3 pc = weight / max(weight.x + weight.y + weight.z, 1e-30f);
        float xi = w.next();
        float st = xi < pc.x ? sigmaT.x : xi < pc.x + pc.y ? sigmaT.y : sigmaT.z;
        float t = -log(max(1.0f - w.next(), 1e-30f)) / st;
        OpticalHit hit = optics_hit(sc, o, d, false, rt);
        if (hit.primitive == MISS) break; // a crack between facets (or an open surface)
        if (t >= hit.distance) {
            float3 tr = exp(-sigmaT * hit.distance);
            weight *= tr / max(dot(pc, tr), 1e-30f);
            exit.point = fma(d, hit.distance, o);
            exit.prim = hit.primitive;
#if HWRT_MESH
            MeshSurface surface = optics_mesh_surface(rt, hit.instance, hit.triangle, hit.bary);
            float3 n = surface.roughness >= 0.0f ? surface.normal : optics_normal(sc, hit.primitive, exit.point, rt);
#else
            float3 n = optics_normal(sc, hit.primitive, exit.point, rt);
#endif
            exit.normal = dot(n, d) < 0.0f ? -n : n;
            throughput *= weight;
            return true;
        }
        float3 tr = exp(-sigmaT * t);
        weight *= alpha * sigmaT * tr / max(dot(pc, sigmaT * tr), 1e-30f);
        o = fma(d, t, o);
        d = walk_phase(d, s.sssAniso, w.next(), w.next());
        float q = max3(weight);
        if (q < 1.0f) {
            if (w.next() >= q) return false;
            weight /= q;
        }
    }
    exit.point = point;
    exit.normal = geomN;
    exit.prim = prim;
    throughput *= weight;
    return true;
}

// The CleverLang sheenAlbedo fit (rt.clvr), for the subsurface entry weight.
static float openpbr_sheen_albedo(float mu, float r) {
    float m = saturate(mu), m2 = m * m, m3 = m2 * m;
    float c0 = 1.18315349f - 10.87206501f * m + 11.85465516f * m2 - 12.85552384f * m3;
    float c1 = -3.47348688f + 20.29373047f * m - 24.38290457f * m2 + 26.99503668f * m3;
    float c2 = 1.82173282f - 11.77705428f * m + 14.54787999f * m2 - 15.4782042f * m3;
    return clamp(exp(c0 + r * (c1 + r * c2)) - 0.0001f, 0.0f, 1.6f);
}

// The energy bsdfEval leaves out of the diffuse base for the walk: subsurface_weight times what
// passes the specular interface, the clearcoat and the fuzz layer at incidence cos ci.
static float openpbr_sss_entry(thread const uint* mat, float ci) {
    float sss = as_type<float>(mat[20]);
    float t = sss;
    float sheen = as_type<float>(mat[15]);
    if (sheen > 0.0f) {
        float r = clamp(as_type<float>(mat[16]), 0.25f, 1.0f);
        float c = max(as_type<float>(mat[17]), max(as_type<float>(mat[18]), as_type<float>(mat[19])));
        t *= 1.0f - sheen * c * min(openpbr_sheen_albedo(ci, r), 1.0f);
    }
    if (mat[0] == PLASTIC || mat[0] == 7u) {
        float k = 1.0f - ci, k2 = k * k;
        float fi = 0.04f + 0.96f * k2 * k2 * k;
        t *= (1.0f - fi) * (1.0f - as_type<float>(mat[10]) * fi);
        if (mat[0] == 7u) t *= 1.0f - saturate(as_type<float>(mat[13]));
    }
    return max(t, 0.0f);
}

// The walk's exit vertex: a white Lambertian (the albedo is already in the walk's throughput).
static void openpbr_exit_material(thread uint* mat) {
    mat[0] = 0u;
    mat[1] = mat[2] = mat[3] = bits(1.0f);
    mat[4] = bits(1.0f);
    mat[5] = bits(1.0f);
    for (uint k = 6; k < MAT_WORDS; ++k) mat[k] = 0u;
}
