static float3 trace_optics(constant OpticsUniforms& optics, constant uint* sc,
                           device const OpticsSurface* surfaces, device const float* cdf,
                           texture2d<float, access::read> hdri, Sampler rng,
                           uint w, uint h, thread const OpticalRay& rt, LightTree tree,
                           device const RestirReservoir* restirRes, uint restirPixel) {
    float3 o, d;
    optics_camera(optics, sc, rng, w, h, rt.time, o, d);
    float3 throughput = 1.0f, radiance = 0.0f;
    float3 prevPoint = 0.0f, prevNormal = 0.0f;
    float prevPdf = 0.0f, prevWeight = 0.0f;
    bool prevLeaf = false;
    uint flags = STRAIGHT | SPECULAR;
    uint nLights = min(sc[1], 16u);
    bool useTree = optics.flags & OPT_LIGHTTREE;
    bool noNee = optics.flags & OPT_NO_NEE;
    bool restirDirect = false; // the primary vertex's direct light came from its reservoir
    // The path so far is one rough vertex seen directly by the camera, then glass only: caustic
    // light tracing (optics_caustics.h) covers its end at a `caustics` light.
    bool ltCover = false;

    for (uint depth = 0; depth < 32; ++depth) {
        bool cam = depth == 0 || ((flags & STRAIGHT) && (sc[60] & 1));
        OpticalHit hit = optics_hit(sc, o, d, cam, rt);
        float t = hit.distance;
        uint prim = hit.primitive;
        radiance += haze_segment(optics, sc, o, d, t, throughput);
        radiance += volume_segment(optics, sc, cdf, hdri, rng, rt, depth, o, d, t, throughput);
        if (prim == MISS) {
            float3 le = optics_world(optics, sc, cdf, hdri, d, (flags & SPECULAR) || noNee ? 0.0f : prevPdf);
            radiance += limit_sum(throughput * le, depth >= 2 ? sf(sc, 34) : 0.0f);
            break;
        }
        uint pb = primitive_base(prim), mb = material_base(sc, pb), type = sc[mb];
        float3 point = fma(d, t, o);
        uint mat[MAT_WORDS];
        load_material(mat, sc, mb);
        if (type == EMIT || type == BRAND) {
            uint light = sc[pb + 3];
            if (((flags & GLASS_AFTER_ROUGH) && light != NO_LIGHT && !(sc[pb + 2] & CAUSTIC)) ||
                (ltCover && (flags & GLASS_AFTER_ROUGH) && light != NO_LIGHT) ||
                optics_emitter_backface(sc, prim, light, d, rt)) break;
            float weight = 1.0f;
            if (noNee) {
            } else if (useTree) {
#if HWRT_MESH
                uint e = lt_hit_emitter(tree, light, hit.instance, hit.triangle);
#else
                uint e = lt_hit_emitter(tree, light, MISS, 0u);
#endif
                if (restirDirect && depth == 1 && !(flags & SPECULAR) && e != LT_ROOT) {
                    weight = 0.0f; // the reservoir already accounts for every tree emitter
                } else if (!(flags & SPECULAR) && e != LT_ROOT) {
                    float pmf = lt_pmf(tree, e, prevPoint, prevNormal, prevLeaf);
                    weight = mis(prevPdf, pmf * lt_emitter_pdf(sc, tree, e, prevPoint, d, t));
                }
            } else if (!(flags & SPECULAR) && light != NO_LIGHT && light < nLights) {
                uint pBits[3], nBits[3], dBits[3];
                hwrt_write3(dBits, d);
                hwrt_write3(pBits, prevPoint);
                hwrt_write3(nBits, prevNormal);
                float lw = as_type<float>(clv_lightWeight(sc, light, pBits, nBits));
                if (prevLeaf) {
                    uint back[3] = {bits(-prevNormal.x), bits(-prevNormal.y), bits(-prevNormal.z)};
                    lw = max(lw, as_type<float>(clv_lightWeight(sc, light, pBits, back)));
                }
                float selection = lw / max(prevWeight, 1e-10f);
                float pdf = as_type<float>(clv_lightPdf(sc, light, pBits, dBits, bits(t)));
                weight = mis(prevPdf, selection * pdf);
            }
            float3 le = optics_emission(sc, mat, prim, point, rt);
            radiance += limit_sum(throughput * le * weight, depth >= 2 ? sf(sc, 34) : 0.0f);
            break;
        }
        if (flags & LAST) break;
#if HWRT_MESH
        MeshSurface surface = optics_mesh_surface(rt, hit.instance, hit.triangle, hit.bary);
        bool isMesh = surface.roughness >= 0.0f;
        float3 normal = isMesh ? surface.geom : optics_normal(sc, prim, point, rt);
        texture_material(mat, surface);
#else
        float3 normal = optics_normal(sc, prim, point, rt);
#endif
        bool entering = dot3(d, normal) < 0.0f;
        float3 geom = entering ? normal : -normal;
        float3 shading = geom;
#if HWRT_MESH
        if (isMesh) shading = mesh_face_normal(surface, geom, d);
#endif
        uint dim = 2 + 4 * depth;
        if (type == GLASS) {
            if (!optics_glass(optics, surfaces, sc, prim, mat, t, point, normal, entering ? shading : -shading,
                              dim, rng, o, d, throughput, flags)) break;
        } else {
            uint nBits[3], gBits[3], pBits[3], dBits[3], trap = 0;
            hwrt_write3(dBits, d);
#if HWRT_MESH
            optics_surface(optics, surfaces, sc, prim, point, geom, d, rt, mat, hit.instance);
#else
            optics_surface(optics, surfaces, sc, prim, point, geom, d, rt, mat);
#endif
            optics_openpbr(optics, surfaces, prim, mat);
            hwrt_write3(pBits, point);
            hwrt_write3(gBits, shading);
            clv_shadingNormal(nBits, mat, gBits, pBits, dBits, &trap);
            float3 n = hwrt_read3(nBits);
            ShadingFrame frame = optics_aniso_frame(optics, surfaces, prim, mat, point, n);
            float3 tb = frame.t, bb = frame.b;
            uint wi[3] = {bits(-dot3(d, tb)), bits(-dot3(d, bb)), bits(-dot3(d, n))};
            bool subsurfaceVertex = (optics.flags & OPT_OPENPBR) && as_type<float>(mat[20]) > 0.0f;
            if (subsurfaceVertex) {
                // Subsurface: one-sample choice between the walk (its share of the diffuse base)
                // and the surface lobes, each divided by its probability.
                float entry = openpbr_sss_entry(mat, saturate(-dot3(d, n)));
                float q = min(entry, 0.75f);
                float pick = float(clv_hash32(clv_hash2(rng.x ^ (rng.y << 16), rng.sample * 64u + depth) ^ rng.seed) >> 8) * 0x1p-24f;
                if (pick < q) {
                    WalkExit exit;
                    float3 walked = throughput * (entry / q);
                    if (!optics_subsurface(surfaces, sc, prim, mat, point, geom, rng, depth, rt, walked, exit)) break;
                    throughput = walked;
                    prim = exit.prim;
                    point = exit.point;
                    geom = shading = n = exit.normal;
                    openpbr_exit_material(mat);
                    hwrt_write3(pBits, point);
                    hwrt_write3(nBits, n);
                    frame = shading_frame(n);
                    tb = frame.t;
                    bb = frame.b;
                    wi[0] = wi[1] = 0u;
                    wi[2] = bits(1.0f);
                } else {
                    throughput /= 1.0f - q;
                }
            }

            float weights[16];
            bool leaf = mat[0] == LEAF;
            uint candidates = depth <= 1 ? clamp(sc[56], 1u, 8u) : 1u;
            float sum = 0.0f;
            ShadowRay shadow = {};
            if (noNee) {
            } else if (depth == 0 && restirPixel != MISS && restirRes[restirPixel].active && !leaf &&
                       as_type<float>(mat[20]) <= 0.0f) {
                // ReSTIR DI: the reservoir's emitter point, one shadow ray. It stands for all direct
                // light from tree emitters, so the next vertex gives those emitters no weight.
                RestirReservoir rr = restirRes[restirPixel];
                restirDirect = true;
                RestirSurface s = {};
                s.point = packed_float3(point);
                s.n = packed_float3(n);
                s.geom = packed_float3(geom);
                s.view = packed_float3(-d);
                s.tb = packed_float3(tb);
#if HWRT_MESH
                s.isMesh = isMesh ? 1u : 0u;
#endif
                for (uint k = 0; k < MAT_WORDS; ++k) s.mat[k] = mat[k];
                s.valid = 1u;
                float3 y = float3(rr.y);
                RestirEval ev = restir_eval(sc, tree, s, rr.emitter, y);
                if (rr.W > 0.0f && ev.target > 0.0f) {
                    float dist = length(y - point);
                    shadow.dir = (y - point) / dist;
                    shadow.tMax = dist * 0.999f;
                    shadow.contribution = throughput * ev.integrand * rr.W;
                }
            } else if (useTree) {
                shadow = sample_lights_tree(sc, tree, rng, dim, candidates, mat, wi, pBits, n, geom, tb, bb, throughput
#if HWRT_MESH
                                            , isMesh
#endif
                                            );
            } else {
                sum = light_weights(sc, nLights, pBits, nBits, weights, leaf);
                shadow = sample_lights(sc, rng, nLights, weights, sum, dim, candidates,
                                       mat, wi, pBits, n, geom, tb, bb, throughput, false
#if HWRT_MESH
                                       , isMesh
#endif
                                       );
            }
            float3 shadowOrigin = optics_shadow_origin(sc, prim, point, geom, rt);
            if (shadow.tMax > 0.0f) {
                shadow.origin = leaf && dot3(shadow.dir, geom) < 0.0f ? fma(geom, -RAY_OFFSET, point) : shadowOrigin;
                // Aim from the shadow origin at the light point (tMax / 0.999 from the shading point).
                // A tessellated sphere pushes the origin millimetres out to its analytic surface; a
                // ray kept parallel to the shading-point direction would cross the emitter's plane
                // early and count the emitter itself as an occluder (dark facets in glossy
                // reflections of small emitters).
                float3 target = fma(shadow.dir, shadow.tMax / 0.999f, point) - shadow.origin;
                float toLight = length(target);
                if (toLight > 0.0f) {
                    shadow.dir = target / toLight;
                    shadow.tMax = toLight * 0.999f;
                }
                float3 tr = optics_visibility(sc, shadow.origin, shadow.dir, shadow.tMax, rt);
                tr *= exp(-haze_depth(optics, shadow.origin, shadow.dir, shadow.tMax));
                if ((optics.flags & OPT_VOLUME) && max3(tr) > 0.0f)
                    tr *= volume_transmittance(rt.vol, shadow.origin, shadow.dir, shadow.tMax, rng.two(450 + depth).x);
                radiance += limit_sum(shadow.contribution * tr, depth > 0 ? sf(sc, 34) : 0.0f);
            }
            if (!noNee) radiance += environment_nee(optics, sc, cdf, hdri, rng, rt, depth, mat, wi,
                                        shadowOrigin, geom, n, tb, bb, throughput);

            float pdf = 0.0f;
            float3 f;
            float3 wo = sample_bsdf(mat, wi, rng, dim + 3, dim + 2, f, pdf);
            if (pdf <= 0.0f) break;
            throughput *= f / pdf;
            d = (tb * wo.x + bb * wo.y) + n * wo.z;
            bool transmitted = leaf && wo.z < 0.0f;
#if HWRT_MESH
            if ((isMesh || mat[0] == CLAY) && !transmitted && dot3(d, geom) <= 0.0f) break;
#else
            if (mat[0] == CLAY && dot3(d, geom) <= 0.0f) break;
#endif
            if (transmitted && dot3(d, geom) >= 0.0f) break; // shading-normal leak through the sheet
            o = fma(geom, transmitted ? -RAY_OFFSET : RAY_OFFSET, point);
            flags = (flags & ~(STRAIGHT | SPECULAR)) | ROUGH;
            flags += mat[0] == METAL || (mat[0] == PLASTIC && as_type<float>(mat[5]) < 0.5f) ? GLOSSY : DIFFUSE;
            ltCover = depth == 0 && (optics.flags & OPT_CAUSTIC_LT) && !leaf && !subsurfaceVertex;
            prevPoint = point;
            prevNormal = n;
            prevPdf = pdf;
            prevWeight = sum;
            prevLeaf = leaf;
        }
        if (main_limit(sc, flags)) flags |= LAST;
        if (!roulette(sc, rng, depth, throughput)) break;
    }
    return radiance;
}

kernel void cfx_optics_trace(device packed_float3* out [[buffer(0)]],
                             constant uint* sc [[buffer(1)]],
                             constant ulong* caps [[buffer(2)]],
                             instance_acceleration_structure tlas [[buffer(4)]],
                             device const HwRtInstance* instances [[buffer(5)]],
                             device const uint* tiles [[buffer(7)]],
                             device const uint* indirect [[buffer(8)]],
                             OPT_UNIFORMS, OPT_SURFACES, OPT_ENVIRONMENT, OPT_ACCEL, OPT_LIGHTTREE_ARGS, OPT_RESTIR_ARGS,
                             HWRT_MESH_KERNEL_ARGS
                             uint index [[thread_position_in_grid]]) {
    uint w = uint(caps[1]), h = uint(caps[2]);
    if (indirect[3] != MISS) {
        if (index >= indirect[3]) return;
        index = tiles[index >> 5] * 32u + (index & 31u);
    }
    uint x = index % w, y = index / w;
    if (!(w & 7u) && !(h & 3u)) {
        uint tile = index / 32u, tw = w / 8u;
        x = (tile % tw) * 8u + (index & 7u);
        y = (tile / tw) * 4u + ((index & 31u) >> 3);
    }
    Sampler rng = {sc, x, y, clv_hash32(uint(caps[5]) + 0x5bd1e995u), uint(caps[3])};
    LightTree tree = {ltNodes, ltEmitters, ltInstances,
                      (optics.flags & OPT_LIGHTTREE) ? ltParams.emitters : 0u, ltParams.analytic};
    float3 sum = 0.0f;
    for (uint i = 0; i < uint(caps[4]); ++i, ++rng.sample) {
        OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, bool(optics.flags & OPT_MOTION), shutter_time(optics, rng), OPT_VOLUME_CONTEXT};
        float3 color = trace_optics(optics, sc, surfaces, cdf, hdri, rng, w, h, rt, tree,
                                    restirFinal, (optics.flags & OPT_RESTIR) ? y * w + x : MISS);
        if (color.x + color.y + color.z < 1e20f) sum += color;
    }
    if (caps[3] > 0) sum += float3(out[index]);
    out[index] = packed_float3(sum);
}
