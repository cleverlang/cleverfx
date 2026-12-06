static float3 environment_nee(constant OpticsUniforms& u, constant uint* sc, device const float* cdf,
                              texture2d<float, access::read> image, Sampler rng,
                              thread const OpticalRay& rt, uint depth, thread uint* mat, thread uint* wi,
                              float3 origin, float3 geomN, float3 n, float3 tb, float3 bb,
                              float3 throughput) {
    float3 radiance = 0.0f;
    uint flags = u.flags;
    for (uint kind = OPT_SUN; kind <= OPT_HDRI; kind <<= 1) {
        if (!(flags & kind)) continue;
        float2 xi = rng.two(257 + depth * 2 + kind);
        EnvironmentSample light = kind == OPT_SUN ? sun_sample(u, xi, sf(sc, 61)) :
                                                    hdri_sample(u, cdf, image, xi);
        float cosl = dot3(light.dir, n);
        if (light.pdf <= 0.0f || cosl <= 0.0f || max3(light.rad) <= 0.0f ||
            (mat[0] == CLAY && dot3(light.dir, geomN) <= 0.0f)) continue;
        uint wo[3] = {bits(dot3(light.dir, tb)), bits(dot3(light.dir, bb)), bits(cosl)};
        float bpdf;
        float3 f = eval_bsdf(mat, wi, wo, bpdf);
        if (max3(f) <= 0.0f) continue;
        float3 visibility = optics_visibility(sc, origin, light.dir, 1e30f, rt);
        float fog = exp(-haze_depth(u, origin, light.dir, OPT_HAZE_LIMIT));
        float3 value = throughput * visibility * f * (light.rad / light.pdf) *
                       (optics_mis(light.pdf, bpdf) * fog);
        radiance += limit_sum(value, depth > 0 ? sf(sc, 34) : 0.0f);
    }
    return radiance;
}
