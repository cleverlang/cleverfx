#include "wavefront_shared.h"
#if HWRT_MESH
#include "wavefront_mesh_helpers.h"
#define WF_SHADOW_SLOT WF_MESH_SHADOW_SLOT
#define WF_ACCUM_SLOT WF_MESH_ACCUM_SLOT
#define WF_GLASS_COLOR color
#else
#include "wavefront_helpers.h"
#define HWRT_MESH_KERNEL_ARGS
#define HWRT_MESH_CONTEXT tlas, instances
#define WF_SHADOW_SLOT 10
#define WF_ACCUM_SLOT 11
#define WF_GLASS_COLOR sv(sc, mb + 1)
#endif

constant uint MISS = 0xffffffffu;
constant uint NO_LIGHT = 0xffffffu;
constant uint GLASS = 2, EMIT = 4, BRAND = 5, METAL = 1, PLASTIC = 3, CLAY = 6, LEAF = 8;
constant uint NOREFL = 8, CAUSTIC = 32;
constant float RAY_OFFSET = 0.0001f;
constant float SMOOTH_MAX = 0.001f;

// Packed ray state: four five-bit bounce counters, five flags, two bits for
// the probe level and four bits indicating which deterministic children exist.
constant uint DEPTH = 1, DIFFUSE = 1 << 5, GLOSSY = 1 << 10, TRANSMIT = 1 << 15;
constant uint STRAIGHT = 1 << 20, SPECULAR = 1 << 21, LAST = 1 << 22;
constant uint ROUGH = 1 << 23, GLASS_AFTER_ROUGH = 1 << 24;
constant uint PROBE_SHIFT = 25, CHILD_SHIFT = 27;

struct Paths {
    packed_float3 origin[WF_CAPACITY];
    packed_float3 dir[WF_CAPACITY];
    packed_float3 throughput[WF_CAPACITY];
    uint flags[WF_CAPACITY];
    packed_float3 radiance[WF_CAPACITY];
    float distance[WF_CAPACITY];
    uint primitive[WF_CAPACITY];
#if HWRT_MESH
    uint triangle[WF_CAPACITY];
    float2 bary[WF_CAPACITY];
#endif
};

struct Roots {
    device uint* pixel;
    device packed_float3* prevPoint;
    device packed_float3* prevNormal;
    device float* prevPdf;
    device float* prevWeight;
};

static Roots roots_at(device uint* data, uint stride) {
    return {data, (device packed_float3*)(data + stride), (device packed_float3*)(data + 4 * stride),
            (device float*)(data + 7 * stride), (device float*)(data + 8 * stride)};
}

struct Queues {
    uint active[WF_CAPACITY];
    uint emit[WF_CAPACITY];
    uint glass[WF_CAPACITY];
    uint opaque[WF_CAPACITY];
};

struct Shadows {
    packed_float3 origin[WF_CAPACITY];
    packed_float3 dir[WF_CAPACITY];
    float tMax[WF_CAPACITY];
    packed_float3 contribution[WF_CAPACITY];
    uint path[WF_CAPACITY];
};

struct Dispatch {
    uint x, y, z, count;
};

struct Control {
    Dispatch args[WF_DISPATCH_COUNT];
    atomic_uint tails[5];
    uint first;
};

#if HWRT_MESH
static_assert(sizeof(Paths) == WF_CAPACITY * (WF_PATH_WORDS + WF_MESH_HIT_WORDS) * sizeof(uint), "mesh path layout");
#else
static_assert(sizeof(Paths) == WF_CAPACITY * WF_PATH_WORDS * sizeof(uint), "path layout");
#endif
static_assert(sizeof(Queues) == WF_CAPACITY * WF_QUEUE_WORDS * sizeof(uint), "queue layout");
static_assert(sizeof(Shadows) == WF_CAPACITY * WF_SHADOW_WORDS * sizeof(uint), "shadow layout");
static_assert(sizeof(Dispatch) == WF_DISPATCH_WORDS * sizeof(uint), "indirect arg layout");
static_assert(sizeof(Control) == WF_CONTROL_WORDS * sizeof(uint), "control layout");

enum { TAIL_EMIT, TAIL_GLASS, TAIL_OPAQUE, TAIL_NEXT, TAIL_SHADOW };
constant uint SUBGROUPS = WF_GROUP / WF_SIMD;

template <uint N>
static void reserve(device atomic_uint* tails, thread uint (&counts)[N],
                    threadgroup uint (&sums)[N][SUBGROUPS], uint local) {
    uint sg = local / WF_SIMD;
    uint prefix[N];
    for (uint k = 0; k < N; ++k) {
        prefix[k] = simd_prefix_exclusive_sum(counts[k]);
        uint total = simd_sum(counts[k]);
        if (simd_is_first()) sums[k][sg] = total;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (local < N) {
        uint sum = 0;
        for (uint g = 0; g < SUBGROUPS; ++g) sum += sums[local][g];
        uint base = sum ? atomic_fetch_add_explicit(tails + local, sum, memory_order_relaxed) : 0;
        for (uint g = 0; g < SUBGROUPS; ++g) {
            uint n = sums[local][g];
            sums[local][g] = base;
            base += n;
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint k = 0; k < N; ++k) counts[k] = sums[k][sg] + prefix[k];
}

static Dispatch grid(uint count) {
    return {(count + WF_GROUP - 1) / WF_GROUP, 1, 1, count};
}

kernel void wf_begin(device Control& ctl [[buffer(6)]],
                     constant WfParams& p [[buffer(7)]],
                     device const uint* adaptive [[buffer(9)]]) {
    uint pixels = p.width * p.height;
    uint count = adaptive[3] == MISS ? pixels : adaptive[3];
    uint tiles = (count + 31) / 32;
    uint included = min(tiles - min(tiles, p.firstTile), p.tilesPerWave);
    ctl.args[WF_RESOLVE] = grid(included * 32);
    ctl.args[WF_GENERATE] = ctl.args[WF_ACTIVE] = grid(included * 32 * p.samples);
    atomic_store_explicit(&ctl.tails[TAIL_EMIT], 0, memory_order_relaxed);
    atomic_store_explicit(&ctl.tails[TAIL_GLASS], 0, memory_order_relaxed);
    atomic_store_explicit(&ctl.tails[TAIL_OPAQUE], 0, memory_order_relaxed);
    ctl.first = 1;
}

kernel void wf_prepare_shade(device Control& ctl [[buffer(6)]]) {
    ctl.args[WF_EMIT] = grid(atomic_load_explicit(&ctl.tails[TAIL_EMIT], memory_order_relaxed));
    ctl.args[WF_GLASS] = grid(atomic_load_explicit(&ctl.tails[TAIL_GLASS], memory_order_relaxed));
    ctl.args[WF_OPAQUE] = grid(atomic_load_explicit(&ctl.tails[TAIL_OPAQUE], memory_order_relaxed));
    atomic_store_explicit(&ctl.tails[TAIL_SHADOW], 0, memory_order_relaxed);
    atomic_store_explicit(&ctl.tails[TAIL_NEXT], 0, memory_order_relaxed);
}

kernel void wf_prepare_next(device Control& ctl [[buffer(6)]]) {
    ctl.args[WF_SHADOW] = grid(atomic_load_explicit(&ctl.tails[TAIL_SHADOW], memory_order_relaxed));
    ctl.args[WF_ACTIVE] = grid(atomic_load_explicit(&ctl.tails[TAIL_NEXT], memory_order_relaxed));
    atomic_store_explicit(&ctl.tails[TAIL_EMIT], 0, memory_order_relaxed);
    atomic_store_explicit(&ctl.tails[TAIL_GLASS], 0, memory_order_relaxed);
    atomic_store_explicit(&ctl.tails[TAIL_OPAQUE], 0, memory_order_relaxed);
    ctl.first = 0;
}

static uint pixel_at(constant WfParams& p, device const uint* tiles,
                     bool adaptive, uint tile, uint lane) {
    if ((p.width & 7u) || (p.height & 3u)) return tile * 32 + lane;
    if (adaptive) tile = tiles[tile];
    uint tw = p.width / 8;
    // Deinterleave Morton coordinates inside each 8x4 tile.
    uint x = (lane & 1u) | ((lane >> 1) & 2u) | ((lane >> 2) & 4u);
    uint y = ((lane >> 1) & 1u) | ((lane >> 2) & 2u);
    return (tile / tw * 4 + y) * p.width + tile % tw * 8 + x;
}

static uint tiled_index(uint pixel, constant WfParams& p) {
    if ((p.width & 7u) || (p.height & 3u)) return pixel;
    uint x = pixel % p.width, y = pixel / p.width;
    return ((y / 4) * (p.width / 8) + x / 8) * 32 + (y & 3u) * 8 + (x & 7u);
}

static float sf(constant uint* sc, uint i) { return as_type<float>(sc[i]); }
static float3 sv(constant uint* sc, uint i) { return float3(sf(sc, i), sf(sc, i + 1), sf(sc, i + 2)); }
static uint bits(float x) { return as_type<uint>(x); }

static float dot3(float3 a, float3 b) {
    return fma(a.x, b.x, fma(a.y, b.y, a.z * b.z));
}

static float3 unit(float3 v) {
    uint in[3], out[3];
    hwrt_write3(in, v);
    clv_norm(out, in);
    return hwrt_read3(out);
}
static float max3(float3 v) { return max(v.x, max(v.y, v.z)); }

static uint root_of(uint path, constant WfParams& p) {
    return path < p.stride ? path : path % p.stride;
}
static uint sample_of(uint root, constant WfParams& p) {
    return p.first + (root / 32) % p.samples;
}

struct Sampler {
    constant uint* scene;
    uint x, y, seed, sample;

    // Same dimension shifts and R2 increments as sampler.clvr. The scramble
    // primitives come from CleverLang, and the packed table is in the scene.
    uint2 blue(uint dim) const {
        uint index = (((y + dim * 17) & 31) << 5) | ((x + dim * 11) & 31);
        uint word = scene[63488 + (index >> 1)] >> ((index & 1) << 4);
        return uint2(word << 24, (word >> 8) << 24);
    }

    float2 two(uint dim) const {
        uint2 bn = blue(dim);
        uint sub = clv_hash2(x ^ (y << 16), dim) & 0xffffff;
        uint sub2 = clv_hash32(sub ^ 0x68bc21ebu) & 0xffffff;
        uint ds = clv_hash2(seed, dim);
        uint k = clv_owenIdx(sample, ds);
        return as_type<float2>(uint2(
            clv_u01((bn.x | sub) + clv_hash32(ds ^ 0x68bc21ebu) + k * 0xc13fa9a9u),
            clv_u01((bn.y | sub2) + clv_hash32(ds ^ 0x02e5be93u) + k * 0x91e10da5u)));
    }

    float one(uint dim) const {
        uint sub = clv_hash2(x ^ (y << 16), dim + 37) & 0xffffff;
        uint ds = clv_hash2(seed, dim + 97);
        return as_type<float>(clv_u01((blue(dim + 19).x | sub) + ds +
                                      clv_owenIdx(sample, ds) * 0x9e3779b9u));
    }
};

static Sampler sampler_for(constant uint* sc, constant WfParams& p, uint pixel, uint sample) {
    return {sc, pixel % p.width, pixel / p.width, clv_hash32(p.seed + 0x5bd1e995u), sample};
}

#if CFX_OPTICS
#include "optics_msl.h"
#endif

static void store_ray(device Paths& paths, uint i, float3 o, float3 d, float3 weight, uint flags) {
    paths.origin[i] = packed_float3(o);
    paths.dir[i] = packed_float3(d);
    paths.throughput[i] = packed_float3(weight);
    paths.flags[i] = flags;
}

kernel void wf_generate_primary(device Paths& paths [[buffer(0)]],
                                constant uint* sc [[buffer(1)]],
                                device uint* rootData [[buffer(2)]],
                                device const Control& ctl [[buffer(6)]],
                                constant WfParams& p [[buffer(7)]],
                                device const uint* tiles [[buffer(8)]],
                                device const uint* adaptive [[buffer(9)]],
#if CFX_OPTICS
                                OPT_UNIFORMS,
#endif
                                uint i [[thread_position_in_grid]]) {
    if (i >= ctl.args[WF_GENERATE].count) return;
    uint tile = p.firstTile + (i / 32) / p.samples;
    uint pixel = pixel_at(p, tiles, adaptive[3] != MISS, tile, i & 31);
    roots_at(rootData, p.stride).pixel[i] = pixel;
    paths.radiance[i] = packed_float3(0);
    if (pixel >= p.width * p.height) return;

    Sampler rng = sampler_for(sc, p, pixel, sample_of(i, p));
#if CFX_OPTICS
    float3 o, d;
    optics_camera(optics, sc, rng, p.width, p.height, shutter_time(optics, rng), o, d);
#else
    float2 j = sc[52] ? 0.5f + float2(sf(sc, 50), sf(sc, 51)) : rng.two(0);
    float ndx = (fast::divide(float(rng.x) + j.x, float(p.width))) * 2.0f - 1.0f;
    float ndy = 1.0f - (fast::divide(float(rng.y) + j.y, float(p.height))) * 2.0f;
    float3 o = sv(sc, 8);
    uint right[3], up[3], fwd[3], rayDir[3];
    hwrt_write3(right, sv(sc, 11));
    hwrt_write3(up, sv(sc, 14));
    hwrt_write3(fwd, sv(sc, 17));
    clv_cameraDirection(rayDir, sc, right, up, fwd, bits(ndx), bits(ndy));
    float3 dc = hwrt_read3(rayDir);
    float lens = sf(sc, 20);
    float3 d = unit(dc);
    if (lens > 0.0f) {
        float3 fp = fma(dc, sf(sc, 21), o);
        float2 u = rng.two(1);
        float radius = lens * fast::sqrt(u.x);
        auto disk = clv_cosSin2Pi(bits(u.y));
        float aspect = sf(sc, 59);
        o += hwrt_read3(right) * (radius * as_type<float>(disk.r0) * (aspect > 0 ? aspect : 1.0f))
           + hwrt_read3(up) * (radius * as_type<float>(disk.r1));
        d = unit(fp - o);
    }
#endif
    store_ray(paths, i, o, d, float3(1), STRAIGHT | SPECULAR);
}

static uint primitive_base(uint prim) { return 64 + 20 * prim; }
static uint material_base(constant uint* sc, uint pb) { return sc[5] + 12 * sc[pb + 1]; }
static uint depth_of(uint flags) { return flags & 31u; }
static uint probe_of(uint flags) { return (flags >> PROBE_SHIFT) & 3u; }

kernel void wf_intersect(device Paths& paths [[buffer(0)]],
                         constant uint* sc [[buffer(1)]],
                         device const uint* rootData [[buffer(2)]],
                         device Queues& queues [[buffer(3)]],
                         instance_acceleration_structure tlas [[buffer(4)]],
                         device const HwRtInstance* instances [[buffer(5)]],
                         device Control& ctl [[buffer(6)]],
                         constant WfParams& p [[buffer(7)]],
#if CFX_OPTICS
                         OPT_UNIFORMS, OPT_ACCEL, OPT_ENVIRONMENT,
#endif
                         HWRT_MESH_KERNEL_ARGS
                         uint local [[thread_index_in_threadgroup]],
                           uint i [[thread_position_in_grid]]) {
    uint which = 0, path = 0;
    uint pixels = p.width * p.height;
    if (i < ctl.args[WF_ACTIVE].count &&
        (!ctl.first || !(pixels & 31u) || rootData[i] < pixels)) {
        path = ctl.first ? i : queues.active[i];
        uint f = paths.flags[path];
        bool cam = probe_of(f) == 0 && (depth_of(f) == 0 || ((f & STRAIGHT) && (sc[60] & 1)));
#if CFX_OPTICS
        uint root = root_of(path, p);
        Sampler rng = sampler_for(sc, p, rootData[root], sample_of(root, p));
        OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, bool(optics.flags & OPT_MOTION), shutter_time(optics, rng), OPT_VOLUME_CONTEXT};
        OpticalHit hit = optics_hit(sc, paths.origin[path], paths.dir[path], cam, rt);
        if (optics.flags & OPT_HAZE) {
            float3 weight = paths.throughput[path];
            float3 c = haze_segment(optics, sc, paths.origin[path], paths.dir[path], hit.distance, weight);
            paths.radiance[path] = packed_float3(float3(paths.radiance[path]) + c);
            paths.throughput[path] = packed_float3(weight);
        }
        if (optics.flags & OPT_VOLUME) {
            float3 weight = paths.throughput[path];
            float3 c = volume_segment(optics, sc, cdf, hdri, rng, rt, depth_of(f), paths.origin[path],
                                      paths.dir[path], hit.distance, weight);
            paths.radiance[path] = packed_float3(float3(paths.radiance[path]) + c);
            paths.throughput[path] = packed_float3(weight);
        }
        uint prim = hit.primitive;
#elif HWRT_MESH
        ray r;
        r.origin = paths.origin[path];
        r.direction = paths.dir[path];
        r.min_distance = 1e-5f;
        r.max_distance = 1.0e30f;
        intersector<triangle_data, instancing> it;
        it.assume_geometry_type(geometry_type::triangle);
        it.force_opacity(forced_opacity::opaque);
        it.accept_any_intersection(false);
        auto res = it.intersect(r, tlas, cam ? 0xBu : 0xFu);
        uint prim = res.type == intersection_type::triangle ? res.instance_id : MISS;
#else
        uint hit[2], o[3], d[3];
        hwrt_write3(o, paths.origin[path]);
        hwrt_write3(d, paths.dir[path]);
        clv_intersect(hit, sc, o, d, bits(0.0f), bits(1.0e30f), 0, cam, {tlas, instances});
        uint prim = hit[1];
#endif
        uint type = prim == MISS ? EMIT : sc[material_base(sc, primitive_base(prim))];
        if (type == EMIT || type == BRAND) which = WF_EMIT;
        else if (!(f & LAST)) {
            if (type == GLASS) which = WF_GLASS;
            else if (probe_of(f) != 2) which = WF_OPAQUE;
        }
        if (which) {
#if CFX_OPTICS
            paths.distance[path] = hit.distance;
  #if HWRT_MESH
            if (prim != MISS) {
                paths.triangle[path] = hit.triangle;
                paths.bary[path] = hit.bary;
            }
  #endif
#elif HWRT_MESH
            paths.distance[path] = prim == MISS ? 1.0e30f : res.distance;
            if (prim != MISS && which != WF_EMIT) {
                paths.triangle[path] = res.primitive_id;
                paths.bary[path] = res.triangle_barycentric_coord;
            }
#else
            paths.distance[path] = as_type<float>(hit[0]);
#endif
            paths.primitive[path] = prim;
        }
    }
    uint positions[3] = {which == WF_EMIT, which == WF_GLASS, which == WF_OPAQUE};
    threadgroup uint sums[3][SUBGROUPS];
    reserve(ctl.tails + TAIL_EMIT, positions, sums, local);
    if (which == WF_EMIT) queues.emit[positions[0]] = path;
    if (which == WF_GLASS) queues.glass[positions[1]] = path;
    if (which == WF_OPAQUE) queues.opaque[positions[2]] = path;
}

static void load_material(thread uint* mat, constant uint* sc, uint mb) {
    // CleverLang Mat ABI, with alpha and clearcoat alpha derived from scene roughness.
    // Words 14..20 (anisotropy, fuzz, subsurface) come from the optics sidecar; zero is plain v2.
    for (uint k = 14; k < MAT_WORDS; ++k) mat[k] = 0u;
    mat[0] = sc[mb];
    for (uint k = 1; k <= 4; ++k) mat[k] = sc[mb + k];
    float rough = as_type<float>(mat[4]);
    mat[5] = bits(max(rough * rough, mat[0] == GLASS ? 0.000001f : 0.001f));
    for (uint k = 6; k <= 10; ++k) mat[k] = sc[mb + k - 1];
    float detail = sf(sc, mb + 10);
    mat[11] = bits(max(detail * detail, 0.001f));
    mat[12] = sc[mb + 10];
    mat[13] = sc[mb + 11];
}

#if HWRT_MESH
static void texture_material(thread uint* mat, MeshSurface surface) {
    if (surface.roughness < 0.0f) return;
    hwrt_write3(mat + 1, hwrt_read3(mat + 1) * surface.color);
    float r = clamp(as_type<float>(mat[4]) * surface.roughness, 0.0f, 1.0f);
    mat[4] = bits(r);
    mat[5] = bits(max(r * r, mat[0] == GLASS ? 0.000001f : 0.001f));
    float metal = surface.metallic;
    if (metal >= 0.0f && (mat[0] == 0 || mat[0] == PLASTIC || mat[0] == METAL)) {
        mat[0] = metal == 0.0f ? PLASTIC : metal >= 1.0f ? METAL : 7u; // M_MESH_PBR
        if (mat[0] == 7u) mat[13] = bits(metal);
    }
    // Per-leaf variation; mirrors leafVary in engine/src/rt/rt.clvr (same hash, same constants).
    float vary = as_type<float>(mat[12]);
    if (mat[0] == LEAF && vary > 0.0f && surface.leaf >= 0.0f) {
        uint h = clv_hash32(uint(surface.leaf * 65536.0f) + 0x51ed270bu);
        float a = float(h >> 8) * 5.9604645e-8f;
        float b = float(clv_hash32(h ^ 0x9e3779b9u) >> 8) * 5.9604645e-8f;
        float c = float(clv_hash32(h + 0x7f4a7c15u) >> 8) * 5.9604645e-8f;
        float value = 1.0f + vary * 0.24f * (a - 0.5f);
        float shift = vary * (2.0f * b - 1.0f);
        float3 col = hwrt_read3(mat + 1) * float3(1.0f + 0.30f * shift, 1.0f + 0.08f * shift, 1.0f - 0.35f * shift) * value;
        if (c < 0.02f * vary) {
            float3 dry = float3(1.55f, 1.2f, 0.55f) * dot(col, float3(0.2126f, 0.7152f, 0.0722f));
            col = col * 0.45f + dry * 0.55f;
            mat[10] = bits(as_type<float>(mat[10]) * 0.5f);
        }
        hwrt_write3(mat + 1, saturate(col));
    }
}
#endif

static float3 hit_normal(constant uint* sc, uint prim, float3 point, thread const HwRtCtx& hw) {
    uint result[3], p[3], trap = 0;
    hwrt_write3(p, point);
    clv_normalAt(result, sc, prim, p, &trap, hw);
    return hwrt_read3(result);
}

#if CFX_OPTICS
#include "optics_shading.h"
#endif

static float3 limit_sum(float3 c, float limit) {
    uint out[3], in[3];
    hwrt_write3(in, c);
    clv_clampSum(out, in, bits(limit));
    return hwrt_read3(out);
}

static float mis(float a, float b) { return as_type<float>(clv_power2(bits(a), bits(b))); }

static void add_radiance(device Paths& paths, uint i, float3 c) {
    paths.radiance[i] = packed_float3(float3(paths.radiance[i]) + c);
}

kernel void wf_shade_emit(device Paths& paths [[buffer(0)]],
                          constant uint* sc [[buffer(1)]],
                          device uint* rootData [[buffer(2)]],
                          device const Queues& queues [[buffer(3)]],
                          instance_acceleration_structure tlas [[buffer(4)]],
                          device const HwRtInstance* instances [[buffer(5)]],
                          device const Control& ctl [[buffer(6)]],
                          constant WfParams& p [[buffer(7)]],
                          HWRT_MESH_KERNEL_ARGS
#if CFX_OPTICS
                          OPT_UNIFORMS, OPT_ACCEL, OPT_ENVIRONMENT,
#endif
                          uint i [[thread_position_in_grid]]) {
    if (i >= ctl.args[WF_EMIT].count) return;
    uint path = queues.emit[i], prim = paths.primitive[path], flags = paths.flags[path];
    uint probe = probe_of(flags);
    float limit = (probe || depth_of(flags) >= 2) ? sf(sc, 34) : 0.0f;
    float3 d = paths.dir[path];
    uint dBits[3], emitted[3];
    hwrt_write3(dBits, d);
    float weight = 1.0f;
    if (prim == MISS) {
#if CFX_OPTICS
        float pdf = flags & SPECULAR ? 0.0f : roots_at(rootData, p.stride).prevPdf[path];
        hwrt_write3(emitted, optics_world(optics, sc, cdf, hdri, d, pdf));
#else
        clv_world(emitted, sc, dBits);
#endif
    } else {
        uint pb = primitive_base(prim), light = sc[pb + 3];
#if CFX_OPTICS
        uint root = root_of(path, p);
        Sampler rng = sampler_for(sc, p, rootData[root], sample_of(root, p));
        OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, bool(optics.flags & OPT_MOTION), shutter_time(optics, rng), OPT_VOLUME_CONTEXT};
#endif
        if ((!probe && (flags & GLASS_AFTER_ROUGH) && light != NO_LIGHT && !(sc[pb + 2] & CAUSTIC))
#if CFX_OPTICS
            || optics_emitter_backface(sc, prim, light, d, rt)) return;
#else
            || clv_behindOneSided(sc, light, dBits)) return;
#endif
        uint mat[MAT_WORDS], point[3];
        load_material(mat, sc, material_base(sc, pb));
        float t = paths.distance[path];
        hwrt_write3(point, fma(d, t, float3(paths.origin[path])));
#if CFX_OPTICS
        hwrt_write3(emitted, optics_emission(sc, mat, prim, hwrt_read3(point), rt));
#else
        uint trap = 0;
        clv_emission(emitted, sc, mat, prim, point, &trap, {HWRT_MESH_CONTEXT});
#endif
        if (!probe && !(flags & SPECULAR) && light != NO_LIGHT) {
            Roots roots = roots_at(rootData, p.stride);
            uint prevP[3], prevN[3];
            hwrt_write3(prevP, roots.prevPoint[path]);
            hwrt_write3(prevN, roots.prevNormal[path]);
            float selection = fast::divide(as_type<float>(clv_lightWeight(sc, light, prevP, prevN)),
                                           max(roots.prevWeight[path], 1.0e-10f));
            float pdf = as_type<float>(clv_lightPdf(sc, light, prevP, dBits, bits(t)));
            weight = mis(roots.prevPdf[path], selection * pdf);
        }
    }
    float3 c = float3(paths.throughput[path]) * hwrt_read3(emitted);
    add_radiance(paths, path, limit_sum(c * weight, limit));
}

static bool roulette(constant uint* sc, Sampler rng, uint depth, thread float3& throughput) {
    if (depth >= sc[35]) {
        float q = min(fast::sqrt(max3(throughput)), 1.0f);
        if (q < 1.0f) {
            if (rng.one(128 + depth) >= q) return false;
            throughput *= fast::divide(1.0f, q);
        }
    }
    return true;
}

static bool main_limit(constant uint* sc, uint flags) {
    uint nd = (flags >> 5) & 31, ng = (flags >> 10) & 31, nt = (flags >> 15) & 31;
    return nd > sc[30] || ng > sc[31] || nt > sc[32] || nd + ng + nt > sc[33];
}

static uint probe_slot(uint path, uint depth, uint probe, uint stride) {
    // Slots 1..12 contain four groups of (primary reflection, its two children).
    return probe ? path + (1 + depth) * stride : path + (1 + depth * 3) * stride;
}

static bool shade_glass(device Paths& paths, constant uint* sc, uint path, Sampler rng,
#if CFX_OPTICS
                        constant OpticsUniforms& optics, device const OpticsSurface* surfaces,
                        thread const OpticalRay& rt) {
#else
                        constant WfParams& p, thread const HwRtCtx& hw, thread uint& child) {
#endif
#if CFX_OPTICS
    uint flags = paths.flags[path], depth = depth_of(flags);
    uint prim = paths.primitive[path];
    float t = paths.distance[path];
    float3 o = paths.origin[path], d = paths.dir[path], thr = paths.throughput[path];
    float3 point = fma(d, t, o);
    uint mat[MAT_WORDS];
    load_material(mat, sc, material_base(sc, primitive_base(prim)));
#if HWRT_MESH
    MeshSurface surface = optics_mesh_surface(rt, prim, paths.triangle[path], paths.bary[path]);
    bool isMesh = surface.roughness >= 0.0f;
    float3 geom = isMesh ? surface.geom : optics_normal(sc, prim, point, rt);
    texture_material(mat, surface);
    bool entering = dot3(d, geom) < 0.0f;
    float3 face = entering ? geom : -geom;
    float3 normal = isMesh ? mesh_face_normal(surface, face, d) : face;
    if (!entering) normal = -normal;
#else
    float3 geom = optics_normal(sc, prim, point, rt), normal = geom;
#endif
    if (!optics_glass(optics, surfaces, sc, prim, mat, t, point, geom, normal, 2 + depth * 4, rng, o, d, thr, flags)) return false;
    if (main_limit(sc, flags)) flags |= LAST;
    if (depth == 31 || !roulette(sc, rng, depth, thr)) return false;
    store_ray(paths, path, o, d, thr, flags + DEPTH);
    return true;
#else
    uint flags = paths.flags[path], depth = depth_of(flags), probe = probe_of(flags);
    uint prim = paths.primitive[path], pb = primitive_base(prim), mb = material_base(sc, pb);
    float t = paths.distance[path];
    float3 d = paths.dir[path], thr = paths.throughput[path];
    float3 point = fma(d, t, float3(paths.origin[path]));
#if HWRT_MESH
    MeshSurface surface = mesh_surface(hw, prim, paths.triangle[path], paths.bary[path]);
    bool isMesh = surface.roughness >= 0.0f;
    float3 normal = isMesh ? surface.geom : hit_normal(sc, prim, point, hw);
    float3 color = sv(sc, mb + 1) * surface.color;
    float rough = isMesh ? clamp(sf(sc, mb + 4) * surface.roughness, 0.0f, 1.0f) : sf(sc, mb + 4);
#else
    float3 normal = hit_normal(sc, prim, point, hw);
#endif
    bool entering = dot3(d, normal) < 0.0f;
    float3 geom = entering ? normal : -normal;
#if HWRT_MESH
    if (isMesh) {
        float3 face = mesh_face_normal(surface, geom, d);
        normal = entering ? face : -face;
    } else
#endif
    if (sf(sc, mb + 9) > 0.0f) {
        uint pointBits[3], normalBits[3], dirBits[3], result[3], trap = 0;
        hwrt_write3(pointBits, point);
        hwrt_write3(normalBits, normal);
        hwrt_write3(dirBits, d);
        clv_waterNormal(result, sc, mb, pointBits, normalBits, dirBits, &trap);
        normal = hwrt_read3(result);
    }
    float ci = -dot3(d, normal);
    if (!entering) {
        uint absorb[3] = {sc[mb + 5], sc[mb + 6], sc[mb + 7]}, tr[3], trap = 0;
        clv_glassAttenuation(tr, absorb, bits(t), &trap);
        thr *= hwrt_read3(tr);
    }
    float ior = sf(sc, mb + 8);
    float eta = entering ? fast::divide(1.0f, ior) : ior;
    float3 n = entering ? normal : -normal;
#if !HWRT_MESH
    float rough = sf(sc, mb + 4);
#endif
    uint dim = probe == 2 ? 112 + depth * 4 : probe == 1 ? 96 + depth * 4 : 2 + depth * 4;
    float3 o;
    bool reflected;
    if (rough > SMOOTH_MAX) {
        uint rngDim = dim + (probe ? 0 : 2);
        float2 u = rng.two(rngDim);
        uint dBits[3], nBits[3], sample[5];
        hwrt_write3(dBits, d);
        hwrt_write3(nBits, n);
        clv_sampleFrostedGlass(sample, dBits, nBits, bits(eta), bits(max(rough * rough, 0.000001f)),
                               bits(u.x), bits(u.y), bits(rng.one(rngDim + 1)));
        float w = as_type<float>(sample[4]);
        if (w <= 0.0f) return false;
        reflected = sample[3] != 0;
        d = hwrt_read3(sample);
        o = fma(geom, reflected ? RAY_OFFSET : -RAY_OFFSET, point);
        if (probe) thr *= (reflected ? float3(1) : WF_GLASS_COLOR) * w;
        else {
            flags &= ~STRAIGHT;
            thr *= w;
            if (!reflected) thr *= WF_GLASS_COLOR;
        }
    } else {
        float c = clamp(abs(ci), 0.0f, 1.0f);
        auto fresnel = clv_glassFresnel(bits(eta), bits(c));
        float fr = as_type<float>(fresnel.r0), ct = as_type<float>(fresnel.r1);
        if (!probe && fr < 1.0f && (sc[pb + 2] & NOREFL)) fr = 0.0f;
        bool rootSplit = !probe && !(sc[60] & 2) && rng.sample < 32 && !(flags & ROUGH) &&
                         depth <= 3 && fr > 0.002f && fr < 0.998f;
        bool probeSplit = probe == 1 && depth <= 1 && fr > 0.002f && fr < 1.0f;
        if (rootSplit || probeSplit) {
            child = probe_slot(path, depth, probe, p.stride);
            store_ray(paths, child, fma(geom, RAY_OFFSET, point), fma(n, 2.0f * c, d), thr * fr,
                      (probe + 1) << PROBE_SHIFT);
            paths.radiance[child] = packed_float3(0);
            flags |= 1u << (CHILD_SHIFT + depth);
            paths.flags[path] = flags; // The child survives even if roulette terminates its parent.
        }
        reflected = probe ? fr >= 1.0f : !rootSplit && rng.one(dim + 3) < fr;
        if (reflected) {
            flags &= ~STRAIGHT;
            o = fma(geom, RAY_OFFSET, point);
            d = fma(n, 2.0f * c, d);
        } else {
            o = fma(geom, -RAY_OFFSET, point);
            d = unit(d * eta + n * (eta * c - ct));
            float3 col = WF_GLASS_COLOR;
            thr *= (probe || rootSplit) ? col * (1.0f - fr) : col;
        }
    }

    if (probe) {
        if (depth + 1 >= (probe == 1 ? 4u : 3u)) return false;
    } else {
        if (flags & ROUGH) flags |= GLASS_AFTER_ROUGH;
        flags = (flags | SPECULAR) + (reflected ? GLOSSY : TRANSMIT);
        if (main_limit(sc, flags)) flags |= LAST;
        if (depth == 31 || !roulette(sc, rng, depth, thr)) return false;
    }
    store_ray(paths, path, o, d, thr, flags + DEPTH);
    return true;
#endif
}

kernel void wf_shade_glass(device Paths& paths [[buffer(0)]],
                           constant uint* sc [[buffer(1)]],
                           device const uint* rootData [[buffer(2)]],
                           device Queues& queues [[buffer(3)]],
                           instance_acceleration_structure tlas [[buffer(4)]],
                           device const HwRtInstance* instances [[buffer(5)]],
                           device Control& ctl [[buffer(6)]],
                           constant WfParams& p [[buffer(7)]],
                           HWRT_MESH_KERNEL_ARGS
#if CFX_OPTICS
                           OPT_UNIFORMS, OPT_ACCEL, OPT_SURFACES,
#endif
                           uint local [[thread_index_in_threadgroup]],
                           uint i [[thread_position_in_grid]]) {
    bool live = false;
    uint path = 0, child = MISS;
    if (i < ctl.args[WF_GLASS].count) {
        path = queues.glass[i];
        uint root = root_of(path, p);
        Sampler rng = sampler_for(sc, p, rootData[root], sample_of(root, p));
#if CFX_OPTICS
        OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, bool(optics.flags & OPT_MOTION), shutter_time(optics, rng), OPT_VOLUME_CONTEXT};
        live = shade_glass(paths, sc, path, rng, optics, surfaces, rt);
#else
        live = shade_glass(paths, sc, path, rng, p, {HWRT_MESH_CONTEXT}, child);
#endif
    }
    uint positions[1] = {uint(live) + uint(child != MISS)};
    threadgroup uint sums[1][SUBGROUPS];
    reserve(ctl.tails + TAIL_NEXT, positions, sums, local);
    uint pos = positions[0];
    if (live) queues.active[pos++] = path;
    if (child != MISS) queues.active[pos] = child;
}

struct ShadowRay {
    float3 origin, dir, contribution;
    float tMax;
};

static float3 eval_bsdf(thread uint* mat, thread uint* wi, thread uint* wo, thread float& pdf) {
    // The fuzz lobe's exp/ln are the std library's, whose range-checked conversions never trap here.
    uint out[4], trap = 0;
    clv_bsdfEval(out, mat, wi, wo, &trap);
    pdf = as_type<float>(out[3]);
    return hwrt_read3(out);
}

static float3 sample_bsdf(thread uint* mat, thread uint* wi, Sampler rng,
                          uint choose, uint sample, thread float3& f, thread float& pdf) {
    float2 v = rng.two(sample);
    uint wo[3];
    clv_bsdfSampleDir(wo, mat, wi, bits(rng.one(choose)), bits(v.x), bits(v.y));
    float3 out = hwrt_read3(wo);
    // Thin-sheet leaves also sample the opposite hemisphere (diffuse transmission).
    if (out.z > 0.0f || (mat[0] == LEAF && out.z < 0.0f)) f = eval_bsdf(mat, wi, wo, pdf);
    return out;
}

static float light_weights(constant uint* sc, uint count, thread uint* p, thread uint* n,
                           thread float* weights, bool twoSided = false) {
    float sum = 0.0f;
    uint back[3] = {bits(-as_type<float>(n[0])), bits(-as_type<float>(n[1])), bits(-as_type<float>(n[2]))};
    for (uint k = 0; k < count; ++k) {
        float w = as_type<float>(clv_lightWeight(sc, k, p, n));
        if (twoSided) w = max(w, as_type<float>(clv_lightWeight(sc, k, p, back)));
        weights[k] = w;
        sum += w;
    }
    return sum;
}

static ShadowRay sample_lights(constant uint* sc, Sampler rng, uint nLights,
                               thread const float* weights, float wsum, uint dim, uint nCandidates,
                               thread uint* mat, thread uint* wi, thread uint* p,
                               float3 n, float3 geomN, float3 tb, float3 bb, float3 thr, bool probe
#if HWRT_MESH
                               , bool isMesh
#endif
                               ) {
    ShadowRay shadow = {};
    float rWsum = 0.0f, rPhat = 0.0f;
    if (wsum <= 0.0f) return shadow;
    for (uint ci = 0; ci < nCandidates; ++ci) {
        uint cd = dim + ci * 7;
        float pick = rng.one(cd) * wsum;
        uint l = 0;
        float wl = 0.0f;
        for (uint k = 0; k < nLights; ++k) {
            wl = weights[k];
            l = k;
            if (pick < wl) break;
            pick -= wl;
        }
        float2 u = rng.two(cd + 1);
        uint ls[8];
        clv_lightSample(ls, sc, l, p, bits(u.x), bits(u.y));
        float3 dir = hwrt_read3(ls);
        float lpdf = as_type<float>(ls[4]), cosl = dot3(dir, n);
        bool leaf = mat[0] == LEAF;
#if HWRT_MESH
        if (lpdf <= 0.0f || (leaf ? cosl == 0.0f :
            (cosl <= 0.0f || ((isMesh || mat[0] == CLAY) && dot3(dir, geomN) <= 0.0f)))) continue;
#else
        if (lpdf <= 0.0f || (leaf ? cosl == 0.0f : (cosl <= 0.0f || (mat[0] == CLAY && dot3(dir, geomN) <= 0.0f)))) continue;
#endif
        uint wo[3] = {bits(dot3(dir, tb)), bits(dot3(dir, bb)), bits(cosl)};
        float bpdf;
        float3 f = eval_bsdf(mat, wi, wo, bpdf);
        if (max3(f) <= 0.0f) continue;
        float lp = fast::divide(wl, wsum) * lpdf;
        float3 contrib = (f * hwrt_read3(ls + 5)) * mis(lp, bpdf);
        float dist = as_type<float>(ls[3]) * 0.999f;
        if (probe) {
            shadow = {fma(geomN, RAY_OFFSET, hwrt_read3(p)), dir, (thr * contrib) * (fast::divide(1.0f, max(lp, 1.0e-10f))), dist};
            return shadow;
        }
        float phat = dot3(contrib, float3(0.2126f, 0.7152f, 0.0722f));
        float w = fast::divide(phat, max(lp, 1.0e-10f));
        rWsum += w;
        if (ci == 0 || rng.one(cd + 51) * rWsum < w) {
            rPhat = phat;
            shadow.dir = dir;
            shadow.tMax = dist;
            shadow.contribution = contrib;
        }
    }
    if (rPhat > 0.0f && rWsum > 0.0f) {
        shadow.origin = fma(geomN, dot3(shadow.dir, geomN) < 0.0f ? -RAY_OFFSET : RAY_OFFSET, hwrt_read3(p));
        shadow.contribution = (thr * shadow.contribution) * fast::divide(fast::divide(rWsum, float(nCandidates)), rPhat);
    } else shadow.tMax = 0.0f;
    return shadow;
}

#if CFX_OPTICS
#include "optics_nee.h"
#endif

static bool shade_opaque(device Paths& paths, Roots roots, constant uint* sc, uint path, Sampler rng,
#if CFX_OPTICS
                         thread const OpticalRay& rt, constant OpticsUniforms& optics,
                         device const OpticsSurface* surfaces, device const float* cdf,
                         texture2d<float, access::read> hdri,
#else
                         thread const HwRtCtx& hw,
#endif
                         thread ShadowRay& shadow) {
    uint flags = paths.flags[path], depth = depth_of(flags);
    bool probe = probe_of(flags) != 0;
    uint prim = paths.primitive[path], pb = primitive_base(prim);
    float3 d = paths.dir[path], thr = paths.throughput[path];
    float3 point = fma(d, paths.distance[path], float3(paths.origin[path]));
#if CFX_OPTICS
  #if HWRT_MESH
    MeshSurface surface = optics_mesh_surface(rt, prim, paths.triangle[path], paths.bary[path]);
    bool isMesh = surface.roughness >= 0.0f;
    float3 geomN = isMesh ? surface.geom : optics_normal(sc, prim, point, rt);
  #else
    float3 geomN = optics_normal(sc, prim, point, rt);
  #endif
#elif HWRT_MESH
    MeshSurface surface = mesh_surface(hw, prim, paths.triangle[path], paths.bary[path]);
    bool isMesh = surface.roughness >= 0.0f;
    float3 geomN = isMesh ? surface.geom : hit_normal(sc, prim, point, hw);
#else
    float3 geomN = hit_normal(sc, prim, point, hw);
#endif
    if (dot3(d, geomN) > 0.0f) geomN = -geomN;

    uint mat[MAT_WORDS], nBits[3], gBits[3], pBits[3], dBits[3], trap = 0;
    load_material(mat, sc, material_base(sc, pb));
#if HWRT_MESH
    texture_material(mat, surface);
    hwrt_write3(gBits, isMesh ? mesh_face_normal(surface, geomN, d) : geomN);
#endif
#if CFX_OPTICS
    optics_surface(optics, surfaces, sc, prim, point, geomN, d, rt, mat);
#endif
#if !HWRT_MESH
    hwrt_write3(gBits, geomN);
#endif
    hwrt_write3(pBits, point);
    hwrt_write3(dBits, d);
    clv_shadingNormal(nBits, mat, gBits, pBits, dBits, &trap);
    float3 n = hwrt_read3(nBits);
    float s = n.z < 0.0f ? -1.0f : 1.0f;
    float a = fast::divide(-1.0f, s + n.z);
    float b = n.x * n.y * a;
    float3 tb = float3(1.0f + s * n.x * n.x * a, s * b, -s * n.x);
    float3 bb = float3(b, s + n.y * n.y * a, -n.y);
    uint wi[3] = {bits(-dot3(d, tb)), bits(-dot3(d, bb)), bits(-dot3(d, n))};

    uint nLights = min(sc[1], 16u);
    float weights[16];
    float sum = light_weights(sc, nLights, pBits, nBits, weights, mat[0] == LEAF);
    uint dim = 2 + depth * 4;
    uint candidates = !probe && depth <= 1 ? clamp(sc[56], 1u, 8u) : 1;
    shadow = sample_lights(sc, rng, nLights, weights, sum, probe ? 64 + depth * 4 : dim,
                           candidates, mat, wi, pBits, n, geomN, tb, bb, thr, probe
#if HWRT_MESH
                           , isMesh
#endif
                           );

#if CFX_OPTICS
    float3 shadowOrigin = optics_shadow_origin(sc, prim, point, geomN, rt);
    shadow.origin = shadowOrigin;
    add_radiance(paths, path, environment_nee(optics, sc, cdf, hdri, rng, rt, depth,
                                              mat, wi, shadowOrigin, geomN, n, tb, bb, thr));
#endif
    if (depth == (probe ? 3u : 31u)) return false;
    float pdf = 0.0f;
    float3 f;
    uint sampleDim = probe ? 80 + depth * 4 : dim + 2;
    float3 wo = sample_bsdf(mat, wi, rng, probe ? sampleDim : dim + 3,
                            probe ? sampleDim + 1 : sampleDim, f, pdf);
    if (pdf <= 0.0f) return false;
    thr *= f * (fast::divide(1.0f, pdf));
    d = (tb * wo.x + bb * wo.y) + n * wo.z;
    bool transmitted = mat[0] == LEAF && wo.z < 0.0f;
#if HWRT_MESH
    if ((isMesh || mat[0] == CLAY) && !transmitted && dot3(d, geomN) <= 0.0f) return false;
#else
    if (mat[0] == CLAY && dot3(d, geomN) <= 0.0f) return false;
#endif
    if (transmitted && dot3(d, geomN) >= 0.0f) return false;
    if (!probe) {
        bool glossy = mat[0] == METAL || (mat[0] == PLASTIC && as_type<float>(mat[5]) < 0.5f);
        flags = (flags & ~(STRAIGHT | SPECULAR)) | ROUGH;
        flags += glossy ? GLOSSY : DIFFUSE;
        if (main_limit(sc, flags)) flags |= LAST;
        if (!roulette(sc, rng, depth, thr)) return false;
        roots.prevPoint[path] = packed_float3(point);
        roots.prevNormal[path] = packed_float3(n);
        roots.prevPdf[path] = pdf;
        roots.prevWeight[path] = sum;
    }
    store_ray(paths, path, fma(geomN, transmitted ? -RAY_OFFSET : RAY_OFFSET, point), d, thr, flags + DEPTH);
    return true;
}

kernel void wf_shade_opaque(device Paths& paths [[buffer(0)]],
                            constant uint* sc [[buffer(1)]],
                            device uint* rootData [[buffer(2)]],
                            device Queues& queues [[buffer(3)]],
                            instance_acceleration_structure tlas [[buffer(4)]],
                            device const HwRtInstance* instances [[buffer(5)]],
                            device Control& ctl [[buffer(6)]],
                            constant WfParams& p [[buffer(7)]],
                            device Shadows& shadows [[buffer(WF_SHADOW_SLOT)]],
                            HWRT_MESH_KERNEL_ARGS
#if CFX_OPTICS
                            OPT_UNIFORMS, OPT_ACCEL, OPT_SURFACES, OPT_ENVIRONMENT,
#endif
                            uint local [[thread_index_in_threadgroup]],
                            uint i [[thread_position_in_grid]]) {
    bool live = false, visible = false;
    uint path = 0, depth = 0;
    ShadowRay shadow;
    if (i < ctl.args[WF_OPAQUE].count) {
        path = queues.opaque[i];
        uint flags = paths.flags[path];
        depth = probe_of(flags) ? 1 : depth_of(flags);
        Roots roots = roots_at(rootData, p.stride);
        uint root = root_of(path, p);
        Sampler rng = sampler_for(sc, p, roots.pixel[root], sample_of(root, p));
#if CFX_OPTICS
        OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, bool(optics.flags & OPT_MOTION), shutter_time(optics, rng), OPT_VOLUME_CONTEXT};
        live = shade_opaque(paths, roots, sc, path, rng, rt, optics, surfaces, cdf, hdri, shadow);
#else
        live = shade_opaque(paths, roots, sc, path, rng, {HWRT_MESH_CONTEXT}, shadow);
#endif
        visible = shadow.tMax > 0.0f;
    }
    uint positions[2] = {live, visible};
    threadgroup uint sums[2][SUBGROUPS];
    reserve(ctl.tails + TAIL_NEXT, positions, sums, local);
    if (live) queues.active[positions[0]] = path;
    if (visible) {
        uint sh = positions[1];
        shadows.origin[sh] = packed_float3(shadow.origin);
        shadows.dir[sh] = packed_float3(shadow.dir);
        shadows.tMax[sh] = shadow.tMax;
        shadows.contribution[sh] = packed_float3(shadow.contribution);
        shadows.path[sh] = path | (depth != 0 ? 0x80000000u : 0);
    }
}

kernel void wf_trace_shadow(device Paths& paths [[buffer(0)]],
                            constant uint* sc [[buffer(1)]],
                            instance_acceleration_structure tlas [[buffer(4)]],
                            device const HwRtInstance* instances [[buffer(5)]],
                            device const Control& ctl [[buffer(6)]],
                            device const Shadows& shadows [[buffer(WF_SHADOW_SLOT)]],
                            HWRT_MESH_KERNEL_ARGS
#if CFX_OPTICS
                            device const uint* rootData [[buffer(2)]],
                            constant WfParams& p [[buffer(7)]], OPT_UNIFORMS, OPT_ACCEL,
#endif
                            uint i [[thread_position_in_grid]]) {
    if (i >= ctl.args[WF_SHADOW].count) return;
#if CFX_OPTICS
    uint root = root_of(shadows.path[i] & 0x7fffffffu, p);
    Sampler rng = sampler_for(sc, p, rootData[root], sample_of(root, p));
    OpticalRay rt = {{HWRT_MESH_CONTEXT}, motion, bool(optics.flags & OPT_MOTION), shutter_time(optics, rng), OPT_VOLUME_CONTEXT};
    float3 o = shadows.origin[i], d = shadows.dir[i];
    float3 visibility = optics_visibility(sc, o, d, shadows.tMax[i], rt) *
                        exp(-haze_depth(optics, o, d, shadows.tMax[i]));
    if ((optics.flags & OPT_VOLUME) && max3(visibility) > 0.0f)
        visibility *= volume_transmittance(rt.vol, o, d, shadows.tMax[i], rng.two(450 + (i & 7u)).x);
#else
    uint tr[3], o[3], d[3];
    hwrt_write3(o, shadows.origin[i]);
    hwrt_write3(d, shadows.dir[i]);
    clv_intersectShadow(tr, sc, o, d, bits(shadows.tMax[i]), {HWRT_MESH_CONTEXT});
    float3 visibility = hwrt_read3(tr);
#endif
    if (max3(visibility) > 0.0f) {
        uint path = shadows.path[i];
        float limit = (path & 0x80000000u) ? sf(sc, 34) : 0.0f;
        add_radiance(paths, path & 0x7fffffffu, limit_sum(float3(shadows.contribution[i]) * visibility, limit));
    }
}

static float3 resolve_sample(device const Paths& paths, uint root, uint stride) {
    float3 color = paths.radiance[root];
    uint children = (paths.flags[root] >> CHILD_SHIFT) & 15u;
    while (children) {
        uint b = ctz(children);
        children &= children - 1;
        uint path = probe_slot(root, b, 0, stride);
        float3 probe = paths.radiance[path];
        uint inner = (paths.flags[path] >> CHILD_SHIFT) & 3u;
        if (inner & 1) probe += float3(paths.radiance[path + stride]);
        if (inner & 2) probe += float3(paths.radiance[path + 2 * stride]);
        color += probe;
    }
    return color;
}

kernel void wf_resolve(device const Paths& paths [[buffer(0)]],
                       device const uint* rootData [[buffer(2)]],
                       device const Control& ctl [[buffer(6)]],
                       constant WfParams& p [[buffer(7)]],
                       device packed_float3* accumulation [[buffer(WF_ACCUM_SLOT)]],
                       uint i [[thread_position_in_grid]]) {
    if (i >= ctl.args[WF_RESOLVE].count) return;
    uint firstRoot = (i / 32) * (32 * p.samples) + (i & 31);
    uint pixel = rootData[firstRoot];
    if (pixel >= p.width * p.height) return;
    float3 sum = 0;
    for (uint k = 0; k < p.samples; ++k) {
        float3 c = resolve_sample(paths, firstRoot + k * 32, p.stride);
        if (c.x + c.y + c.z < 1.0e20f) sum += c;
    }
    uint index = tiled_index(pixel, p);
    if (!p.reset) sum += float3(accumulation[index]);
    accumulation[index] = packed_float3(sum);
}


#if CFX_OPTICS
#include "optics_openpbr.h"
#include "light_tree_shared.h"
#include "restir_shared.h"
#include "optics_lighttree.h"
#include "optics_restir.h"
#include "caustics_shared.h"
#include "optics_caustics.h"
#include "optics_mega.h"
#endif
