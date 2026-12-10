// Caustic light tracing (the t = 1 strategy of bidirectional path tracing). Photons leave the lights
// flagged `caustics`, aimed at bounding spheres of glass (with a cosine-emission share so nothing is
// missed), follow specular glass chains through optics_glass, exactly as camera paths do, hero
// wavelength included, and at their first rough vertex connect to the thin-lens camera and splat into
// the pixel they land in. The camera path tracer leaves those paths out: a path whose only rough vertex
// is its directly seen one, followed by glass alone into a caustic light (OPT_CAUSTIC_LT in
// trace_optics). The two partition path space, so the sum is unbiased. Light tracing finds the
// collimated beam through a prism with every photon that clears the beam's channel, where a camera path
// has to hit a 3 cm emitter through the prism by chance.
//
// The splat weight follows from the camera's own estimator. A pixel averages, over its footprint A_p on
// the z = 1 image plane, the radiance f(toCam, toL) L dw_L its ray sees; the camera ray's solid angle is
// dpix cos^3(theta) = cos_g(toCam) dA / d^2, and a photon of weight beta arrives with area-and-direction
// density cos_g(toL) dA dw_L (etendue through the specular chain). So each photon adds
//   beta f(toCam, toL) cos_g(toCam) / (cos_g(toL) A_p d^2 cos^3(theta))
// to its pixel, where f is eval_bsdf's (with the shading cosine of toL) and theta is the camera ray's
// angle to the optical axis; the lens area cancels for a thin lens.

constant constexpr uint CAUSTIC_SPLAT_DIM = 211u; // lens sample at the splat

static float caustic_cone_pdf(float3 p, float3 w, CausticTarget t) {
    float3 c = float3(t.center) - p;
    float d2 = dot(c, c), r2 = t.radius * t.radius;
    if (d2 <= r2) return 1.0f / (2.0f * OPT_TAU);
    float cosMax = sqrt(max(1.0f - r2 / d2, 0.0f));
    if (dot(w, c) < cosMax * sqrt(d2)) return 0.0f;
    return 1.0f / (OPT_TAU * max(1.0f - cosMax, 1e-12f));
}

static float3 caustic_cone_sample(float3 p, CausticTarget t, float2 u) {
    float3 c = float3(t.center) - p;
    float d2 = dot(c, c), r2 = t.radius * t.radius;
    float cosT, phi = OPT_TAU * u.y;
    float3 axis;
    if (d2 <= r2) {
        cosT = 1.0f - 2.0f * u.x;
        axis = float3(0, 0, 1);
    } else {
        float cosMax = sqrt(max(1.0f - r2 / d2, 0.0f));
        cosT = 1.0f - u.x * (1.0f - cosMax);
        axis = c / sqrt(d2);
    }
    float sinT = sqrt(max(1.0f - cosT * cosT, 0.0f));
    ShadingFrame f = shading_frame(axis);
    return f.t * (sinT * cos(phi)) + f.b * (sinT * sin(phi)) + axis * cosT;
}

// The photon's direction pdf: the cosine share and every target cone that contains w.
static float caustic_dir_pdf(constant CausticParams& cp, float3 p, float3 n, bool twoSided, float3 w) {
    float c = dot(w, n);
    float cosPdf = twoSided ? abs(c) / (2.0f * OPT_PI) : max(c, 0.0f) / OPT_PI;
    float share = cp.nTargets ? cp.fallback : 1.0f;
    float pdf = share * cosPdf;
    for (uint k = 0; k < cp.nTargets; ++k) {
        float pk = cp.targetCdf[k] - (k ? cp.targetCdf[k - 1] : 0.0f);
        pdf += (1.0f - share) * pk * caustic_cone_pdf(p, w, cp.targets[k]);
    }
    return pdf;
}

static void caustic_splat(constant OpticsUniforms& optics, constant uint* sc, device const OpticsSurface* surfaces,
                          thread const OpticalRay& rt, Sampler rng, uint prim, float3 point, float3 toL,
                          float3 beta, uint w, uint h, float scale, device atomic_float* splat) {
    float3 pos = sv(sc, 8), right = sv(sc, 11), up = sv(sc, 14), fwd = sv(sc, 17);
    float4 lens = float4(sf(sc, 22), sf(sc, 23), sf(sc, 20), sf(sc, 21));
    float3 shift = sv(sc, 57);
    float3 u = pos;
    if (lens.z > 0.0f) {
        float2 disk = rng.two(CAUSTIC_SPLAT_DIM);
        float radius = lens.z * sqrt(disk.x), a = OPT_TAU * disk.y;
        u += radius * (right * (cos(a) * (shift.z > 0.0f ? shift.z : 1.0f)) + up * sin(a));
    }
    float3 v = point - u;
    float dist = length(v), along = dot(v, fwd);
    if (!(dist > 0.0f) || along <= 0.0f) return;
    float3 dir = v / dist;
    float3 dc = lens.z > 0.0f ? (u + v * (lens.w / along) - pos) / lens.w : v / along;
    float2 screen = float2(dot(dc, right) / dot(right, right), dot(dc, up) / dot(up, up));
    float2 nd = screen / lens.xy - shift.xy;
    float2 pix = float2((nd.x + 1.0f) * 0.5f * float(w), (1.0f - nd.y) * 0.5f * float(h));
    if (any(pix < 0.0f) || pix.x >= float(w) || pix.y >= float(h)) return;
    // The camera ray through the lens sample must see this vertex first, as a depth-0 vertex.
    OpticalHit ch;
    RestirSurface s = optics_primary_surface(optics, sc, surfaces, u, dir, rt, ch);
    if (!s.valid || ch.primitive != prim || abs(ch.distance - dist) > 1e-3f * dist + 1e-4f) return;
    float3 n = float3(s.n), geom = float3(s.geom), tb = float3(s.tb), bb = cross(n, tb), view = -dir;
    float cosL = dot(toL, n), cosGL = dot(toL, geom), cosGV = dot(view, geom);
    if (cosL <= 0.0f || cosGV <= 0.0f || ((s.isMesh || s.mat[0] == CLAY) && cosGL <= 0.0f)) return;
    uint mat[MAT_WORDS];
    for (uint k = 0; k < MAT_WORDS; ++k) mat[k] = s.mat[k];
    uint wi[3] = {bits(dot(view, tb)), bits(dot(view, bb)), bits(dot(view, n))};
    uint wo[3] = {bits(dot(toL, tb)), bits(dot(toL, bb)), bits(cosL)};
    float bpdf;
    float3 f = eval_bsdf(mat, wi, wo, bpdf);
    float cosT = along / dist;
    float ap = (2.0f * lens.x / float(w)) * (2.0f * lens.y / float(h)) * length(cross(right, up));
    if (optics.flags & OPT_VOLUME)
        beta *= volume_transmittance(rt.vol, u, dir, dist, rng.two(481).x);
    float3 c = beta * f * (cosGV / (max(abs(cosGL), 1e-4f) * ap * dist * dist * cosT * cosT * cosT)) * scale;
    if (!all(isfinite(c)) || max3(c) <= 0.0f) return;
    uint px = uint(pix.y) * w + uint(pix.x);
    atomic_fetch_add_explicit(&splat[3 * px + 0], c.x, memory_order_relaxed);
    atomic_fetch_add_explicit(&splat[3 * px + 1], c.y, memory_order_relaxed);
    atomic_fetch_add_explicit(&splat[3 * px + 2], c.z, memory_order_relaxed);
}

kernel void cfx_caustic_photons(constant uint* sc [[buffer(1)]],
                                constant ulong* caps [[buffer(2)]],
                                instance_acceleration_structure tlas [[buffer(4)]],
                                device const HwRtInstance* instances [[buffer(5)]],
                                OPT_UNIFORMS, OPT_SURFACES, OPT_ACCEL,
                                device atomic_float* splat [[buffer(CAUSTIC_SPLAT_SLOT)]],
                                constant CausticParams& cp [[buffer(CAUSTIC_PARAMS_SLOT)]],
                                HWRT_MESH_KERNEL_ARGS
                                uint index [[thread_position_in_grid]]) {
    if (index >= cp.photons || cp.nLights == 0) return;
    uint w = uint(caps[1]), h = uint(caps[2]);
    // Every photon its own sample index (the scrambled sequence decorrelates them) and hashed tile
    // coordinates: photons sharing a sample index and a blue-noise tile position would share the top
    // bits of every dimension and land as clusters (radial streaks once dispersion spreads them).
    uint hx = clv_hash32(index * 0x9e3779b1u + cp.pass * 0x85ebca77u);
    Sampler rng = {sc, hx & 0xffffu, hx >> 16, clv_hash32(cp.seed * 0x9e3779b1u + 0x7f4a7c15u),
                   cp.pass * cp.photons + index};
    OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, false, 1.0f, OPT_VOLUME_CONTEXT};

    // Light, point and direction.
    float ul = rng.one(0);
    uint li = 0;
    while (li + 1 < cp.nLights && ul >= cp.lightCdf[li]) ++li;
    float pLight = cp.lightCdf[li] - (li ? cp.lightCdf[li - 1] : 0.0f);
    uint lb = sc[4] + cp.lights[li] * 20u, ty = sc[lb];
    float3 le = sv(sc, lb + 2u);
    float2 ua = rng.two(1);
    float3 p, n;
    float pdfA;
    bool twoSided = ty == 1u;
    if (ty == 0u) {
        float r = sf(sc, lb + 8u), z = 1.0f - 2.0f * ua.x, s = sqrt(max(1.0f - z * z, 0.0f)), a = OPT_TAU * ua.y;
        n = float3(s * cos(a), s * sin(a), z);
        p = sv(sc, lb + 5u) + r * n;
        pdfA = 1.0f / (2.0f * OPT_TAU * r * r);
    } else {
        p = sv(sc, lb + 5u) + (2.0f * ua.x - 1.0f) * sv(sc, lb + 8u) + (2.0f * ua.y - 1.0f) * sv(sc, lb + 11u);
        n = sv(sc, lb + 15u);
        pdfA = sf(sc, lb + 18u);
    }
    float choose = rng.one(2);
    float2 ud = rng.two(3);
    float share = cp.nTargets ? cp.fallback : 1.0f;
    float3 d;
    if (choose < share) {
        float c = sqrt(ud.x), s = sqrt(max(1.0f - ud.x, 0.0f)), a = OPT_TAU * ud.y;
        ShadingFrame f = shading_frame(n);
        d = f.t * (s * cos(a)) + f.b * (s * sin(a)) + n * c;
        if (twoSided && choose < 0.5f * share) d -= 2.0f * n * dot(d, n); // the other face
    } else {
        float uk = (choose - share) / (1.0f - share);
        uint k = 0;
        while (k + 1 < cp.nTargets && uk >= cp.targetCdf[k]) ++k;
        d = caustic_cone_sample(p, cp.targets[k], ud);
    }
    float cosE = dot(d, n);
    if (!twoSided && cosE <= 0.0f) return;
    float pdfW = caustic_dir_pdf(cp, p, n, twoSided, d);
    if (!(pdfW > 0.0f) || !(pdfA > 0.0f) || !(pLight > 0.0f)) return;
    float3 beta = le * (abs(cosE) / (pLight * pdfA * pdfW));
    float3 o = fma(n, cosE > 0.0f ? RAY_OFFSET : -RAY_OFFSET, p);

    // Glass chain, then one splat at the first rough vertex.
    uint flags = 0, specular = 0, firstGlossy = 0;
    for (uint k = 0; k < 32; ++k) {
        OpticalHit hit = optics_hit(sc, o, d, false, rt);
        uint prim = hit.primitive;
        if (prim == MISS) return;
        uint pb = primitive_base(prim), mb = material_base(sc, pb), type = sc[mb];
        if (type == EMIT || type == BRAND) return;
        float t = hit.distance;
        if (optics.flags & OPT_VOLUME)
            beta *= volume_transmittance(rt.vol, o, d, t, rng.two(482 + k).x);
        float3 point = fma(d, t, o);
        if (type != GLASS) {
            if (specular == 0u && cp.mode != 1u) return;
            if (cp.mode != 1u) {
                // The camera path's bounce budget: its rough bounce plus every glass event but the last
                // (in camera order) must leave LAST unset. Counts commute, so order does not matter.
                uint mat[MAT_WORDS];
                load_material(mat, sc, mb);
                uint lobe = mat[0] == METAL || (mat[0] == PLASTIC && as_type<float>(mat[5]) < 0.5f) ? 1u : 0u;
                uint nd = (flags >> 5) & 31u, ng = (flags >> 10) & 31u, nt = (flags >> 15) & 31u;
                if (firstGlossy) --ng; else --nt;
                if (lobe) ++ng; else ++nd;
                if (main_limit(sc, (nd << 5) | (ng << 10) | (nt << 15))) return;
            }
            caustic_splat(optics, sc, surfaces, rt, rng, prim, point, -d, beta, w, h, cp.scale, splat);
            return;
        }
        uint mat[MAT_WORDS];
        load_material(mat, sc, mb);
#if HWRT_MESH
        MeshSurface surface = optics_mesh_surface(rt, hit.instance, hit.triangle, hit.bary);
        bool isMesh = surface.roughness >= 0.0f;
        float3 normal = isMesh ? surface.geom : optics_normal(sc, prim, point, rt);
        texture_material(mat, surface);
#else
        float3 normal = optics_normal(sc, prim, point, rt);
#endif
        bool entering = dot3(d, normal) < 0.0f;
        float3 shading = entering ? normal : -normal;
#if HWRT_MESH
        if (isMesh) shading = mesh_face_normal(surface, shading, d);
#endif
        uint before = (flags >> 10) & 31u;
        if (!optics_glass(optics, surfaces, sc, prim, mat, t, point, normal, entering ? shading : -shading,
                          8u + 4u * k, rng, o, d, beta, flags)) return;
        if (specular++ == 0u) firstGlossy = ((flags >> 10) & 31u) != before ? 1u : 0u;
    }
}

// Adds the splats to the accumulation buffer (in the trace kernels' tiled order) and clears them.
kernel void cfx_caustic_resolve(device packed_float3* out [[buffer(0)]],
                                constant ulong* caps [[buffer(2)]],
                                device float* splat [[buffer(CAUSTIC_SPLAT_SLOT)]],
                                uint index [[thread_position_in_grid]]) {
    uint w = uint(caps[1]), h = uint(caps[2]);
    if (index >= w * h) return;
    uint x = index % w, y = index / w;
    if (!(w & 7u) && !(h & 3u)) {
        uint tile = index / 32u, tw = w / 8u;
        x = (tile % tw) * 8u + (index & 7u);
        y = (tile / tw) * 4u + ((index & 31u) >> 3);
    }
    uint px = 3u * (y * w + x);
    float3 c = float3(splat[px], splat[px + 1], splat[px + 2]);
    out[index] = packed_float3(float3(out[index]) + c);
    splat[px] = splat[px + 1] = splat[px + 2] = 0.0f;
}
