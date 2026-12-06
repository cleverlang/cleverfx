static float3 optics_normal(constant uint* sc, uint prim, float3 point, thread const OpticalRay& rt) {
    if (!rt.moving || !(rt.hw.instances[prim].moved & 2u)) return hit_normal(sc, prim, point, rt.hw);
    OpticalTransform transform = optics_transform(prim, rt);
    uint result[3], p[3], trap = 0;
    hwrt_write3(p, optics_local(prim, point, transform, rt));
    clv_normalAt_rest(result, sc, prim, p, &trap);
    return unit(transpose(transform.inverse) * hwrt_read3(result));
}

static float3 optics_shadow_origin(constant uint* sc, uint prim, float3 p, float3 n,
                                  thread const OpticalRay& rt) {
    uint pb = primitive_base(prim);
    float offset = RAY_OFFSET;
    if (sc[pb] == 0u) {
        // The tessellated sphere sits inside its analytical surface. Project
        // outward to avoid triangle-edge self-shadowing near the terminator.
        OpticalTransform transform = optics_transform(prim, rt);
        float3 radial = optics_local(prim, p, transform, rt) - sv(sc, pb + 4u);
        float r = length(radial);
        if (r > 1e-8f) {
            float3 gradient = transpose(transform.inverse) * (radial / r);
            if (dot(n, gradient) > 0.0f)
                offset += max(sf(sc, pb + 7u) - r, 0.0f) / max(length(gradient), 1e-8f);
        }
    }
    return fma(n, offset, p);
}

static float3 optics_emission(constant uint* sc, thread uint* mat, uint prim, float3 point,
                              thread const OpticalRay& rt) {
    uint result[3], p[3], trap = 0;
    if (rt.moving && (rt.hw.instances[prim].moved & 2u)) {
        OpticalTransform transform = optics_transform(prim, rt);
        hwrt_write3(p, optics_local(prim, point, transform, rt));
        clv_emission_rest(result, sc, mat, prim, p, &trap);
    } else {
        hwrt_write3(p, point);
        clv_emission(result, sc, mat, prim, p, &trap, rt.hw);
    }
    return hwrt_read3(result);
}

static bool optics_glass(constant uint* sc, uint prim, thread const uint* mat, float t,
                         float3 point, float3 geomNormal, float3 normal,
                         uint dim, Sampler rng, thread float3& o, thread float3& d,
                         thread float3& throughput, thread uint& flags) {
    uint pb = primitive_base(prim), mb = material_base(sc, pb), dBits[3];
    hwrt_write3(dBits, d);
    bool entering = dot3(d, geomNormal) < 0.0f;
    float3 geom = entering ? geomNormal : -geomNormal;
    uint trap = 0;
    if (sf(sc, mb + 9) > 0.0f) {
        uint pBits[3], nBits[3], out[3];
        hwrt_write3(pBits, point);
        hwrt_write3(nBits, normal);
        clv_waterNormal(out, sc, mb, pBits, nBits, dBits, &trap);
        normal = hwrt_read3(out);
    }
    if (!entering) {
        uint absorb[3] = {mat[6], mat[7], mat[8]}, tr[3];
        clv_glassAttenuation(tr, absorb, bits(t), &trap);
        throughput *= hwrt_read3(tr);
    }
    float ci = -dot3(d, normal);
    float eta = entering ? 1.0f / sf(sc, mb + 8) : sf(sc, mb + 8);
    float3 n = entering ? normal : -normal;
    bool reflected;
    float rough = as_type<float>(mat[4]);
    if (rough > SMOOTH_MAX) {
        uint nBits[3], sample[5];
        hwrt_write3(nBits, n);
        float2 u = rng.two(dim + 2);
        clv_sampleFrostedGlass(sample, dBits, nBits, bits(eta), bits(max(rough * rough, 0.000001f)),
                               bits(u.x), bits(u.y), bits(rng.one(dim + 3)));
        float weight = as_type<float>(sample[4]);
        if (weight <= 0.0f) return false;
        reflected = sample[3] != 0;
        d = hwrt_read3(sample);
        throughput *= weight;
        flags &= ~STRAIGHT;
    } else {
        float c = saturate(abs(ci));
        auto fresnel = clv_glassFresnel(bits(eta), bits(c));
        float fr = as_type<float>(fresnel.r0), ct = as_type<float>(fresnel.r1);
        if (fr < 1.0f && (sc[pb + 2] & NOREFL)) fr = 0.0f;
        reflected = rng.one(dim + 3) < fr;
        d = reflected ? fma(n, 2.0f * c, d) : unit(d * eta + n * (eta * c - ct));
        if (reflected) flags &= ~STRAIGHT;
    }
    if (!reflected) throughput *= hwrt_read3(mat + 1);
    o = fma(geom, reflected ? RAY_OFFSET : -RAY_OFFSET, point);
    if (flags & ROUGH) flags |= GLASS_AFTER_ROUGH;
    flags = (flags | SPECULAR) + (reflected ? GLOSSY : TRANSMIT);
    return true;
}

static bool optics_emitter_backface(constant uint* sc, uint prim, uint light, float3 d,
                                    thread const OpticalRay& rt) {
    if (!rt.moving || light >= sc[1] || !(rt.hw.instances[prim].moved & 2u)) {
        uint dBits[3];
        hwrt_write3(dBits, d);
        return clv_behindOneSided(sc, light, dBits);
    }
    uint lb = sc[4] + light * 20u;
    if (sc[lb] != 2u) return false;
    device const HwRtInstance& i = rt.hw.instances[prim];
    float3 n = sv(sc, lb + 15u);
    float3 rest(dot(n, i.normal[0]) / dot(i.normal[0], i.normal[0]),
                dot(n, i.normal[1]) / dot(i.normal[1], i.normal[1]),
                dot(n, i.normal[2]) / dot(i.normal[2], i.normal[2]));
    return dot(d, transpose(optics_transform(prim, rt).inverse) * rest) >= 0.0f;
}
