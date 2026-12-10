#include "optics_shared.h"
#include "optics_spectral.h"

using MotionTlas = acceleration_structure<instancing, instance_motion>;
constant constexpr float OPT_PI = 3.141592653589793f;
constant constexpr float OPT_TAU = 2.0f * OPT_PI;
constant constexpr float OPT_HAZE_LIMIT = 450.0f;

#include "volume_msl.h"

#define OPT_UNIFORMS constant OpticsUniforms& optics [[buffer(OPT_UNIFORMS_SLOT)]], OPT_VOLUMES
#define OPT_SURFACES device const OpticsSurface* surfaces [[buffer(OPT_SURFACE_SLOT)]]
#define OPT_ENVIRONMENT device const float* cdf [[buffer(OPT_CDF_SLOT)]], \
                        texture2d<float, access::read> hdri [[texture(OPT_HDRI_TEXTURE)]]
#define OPT_ACCEL MotionTlas motion [[buffer(OPT_MOTION_SLOT)]]

struct OpticalRay {
    HwRtCtx hw;
    MotionTlas motion;
    bool moving;
    float time;
    VolumeCtx vol;
};

static float3 opt_xyz(constant float* v) { return float3(v[0], v[1], v[2]); }

static float shutter_time(constant OpticsUniforms& u, Sampler rng) {
    if (u.volume[2] == 0.0f) return 1.0f;
    // Digitally shifted base-2 strata also cover the shutter during adaptive passes.
    uint scramble = rng.blue(191).x | (clv_hash2(rng.x ^ (rng.y << 16), rng.seed) & 0xffffffu);
    // The open shutter ends at the frame's pose (time 1), where the G-buffer guides are traced.
    return 1.0f - float((reverse_bits(rng.sample) ^ scramble) >> 8) * 0x1p-24f * u.volume[2];
}

static void optics_camera(constant OpticsUniforms& u, constant uint* sc, Sampler rng,
                          uint width, uint height, float time, thread float3& o, thread float3& d) {
    float2 j = sc[52] ? 0.5f + float2(sf(sc, 50), sf(sc, 51)) : rng.two(0);
    float2 nd = float2(2, -2) * ((float2(rng.x, rng.y) + j) / float2(width, height)) + float2(-1, 1);
    o = sv(sc, 8);
    float3 right = sv(sc, 11), up = sv(sc, 14), forward = sv(sc, 17);
    float4 lens = float4(sf(sc, 22), sf(sc, 23), sf(sc, 20), sf(sc, 21));
    float3 shift = sv(sc, 57);
    if (time < 1.0f) {
        o = mix(opt_xyz(u.prevPos), o, time);
        right = mix(opt_xyz(u.prevRight), right, time);
        up = mix(opt_xyz(u.prevUp), up, time);
        forward = mix(opt_xyz(u.prevForward), forward, time);
        lens = mix(float4(opt_xyz(u.prevLens), u.prevLens[3]), lens, time);
        shift = mix(opt_xyz(u.prevShift), shift, time);
    }
    float2 screen = (nd + shift.xy) * lens.xy;
    float3 dc = forward + right * screen.x + up * screen.y;
    if (dot(dc, dc) < 1e-12f) dc = time < 0.5f ? opt_xyz(u.prevForward) : sv(sc, 17);
    d = unit(dc);
    if (lens.z > 0.0f) {
        float2 disk = rng.two(1);
        float radius = lens.z * sqrt(disk.x);
        float a = OPT_TAU * disk.y;
        float3 offset = radius * (right * (cos(a) * (shift.z > 0.0f ? shift.z : 1.0f)) + up * sin(a));
        o += offset;
        d = unit(dc * lens.w - offset);
    }
}

// primitive: the shading primitive in the packed scene (the TLAS user instance ID).
// instance: the TLAS instance, which owns the transform and mesh data. They differ only
// for .cfxtake bodies, which all shade as their take's template primitive.
struct OpticalHit {
    float distance;
    uint primitive;
#if HWRT_MESH
    uint triangle;
    float2 bary;
    uint instance;
#endif
};

static OpticalHit optics_hit(constant uint* sc, float3 o, float3 d, bool cam, thread const OpticalRay& rt) {
    if (rt.moving) {
        ray r(o, d, 1e-5f, 1e30f);
        intersector<triangle_data, instancing, instance_motion> it;
        it.assume_geometry_type(geometry_type::triangle);
        it.force_opacity(forced_opacity::opaque);
        auto hit = it.intersect(r, rt.motion, cam ? 0xBu : 0xFu, rt.time);
        if (hit.type == intersection_type::triangle) {
#if HWRT_MESH
            return {hit.distance, hit.user_instance_id, hit.primitive_id, hit.triangle_barycentric_coord,
                    hit.instance_id};
#else
            return {hit.distance, hit.user_instance_id};
#endif
        }
        return {1e30f, MISS};
    }
#if HWRT_MESH
    ray r(o, d, 1e-5f, 1e30f);
    intersector<triangle_data, instancing> it;
    it.assume_geometry_type(geometry_type::triangle);
    it.force_opacity(forced_opacity::opaque);
    auto hit = it.intersect(r, rt.hw.tlas, cam ? 0xBu : 0xFu);
    if (hit.type == intersection_type::triangle)
        return {hit.distance, hit.user_instance_id, hit.primitive_id, hit.triangle_barycentric_coord,
                hit.instance_id};
    return {1e30f, MISS};
#else
    uint ob[3], db[3], hit[2];
    hwrt_write3(ob, o);
    hwrt_write3(db, d);
    clv_intersect(hit, sc, ob, db, 0, bits(1e30f), 0, cam, rt.hw);
    return {as_type<float>(hit[0]), hit[1]};
#endif
}

static float3 optics_visibility(constant uint* sc, float3 o, float3 d, float distance,
                                thread const OpticalRay& rt) {
    if (!rt.moving) {
        uint ob[3], db[3], tr[3];
        hwrt_write3(ob, o);
        hwrt_write3(db, d);
        clv_intersectShadow(tr, sc, ob, db, bits(distance), rt.hw);
        return hwrt_read3(tr);
    }
    ray r(o, d, RAY_OFFSET, distance);
    intersector<triangle_data, instancing, instance_motion> it;
    it.assume_geometry_type(geometry_type::triangle);
    it.force_opacity(forced_opacity::opaque);
    it.accept_any_intersection(true);
    if (it.intersect(r, rt.motion, 0x1u, rt.time).type == intersection_type::triangle) return float3(0);
    it.accept_any_intersection(false);
    float3 tr = 1.0f;
    for (uint hop = 0; hop < 4 && r.min_distance < distance; ++hop) {
        auto glass = it.intersect(r, rt.motion, 0x2u, rt.time);
        if (glass.type != intersection_type::triangle) break;
        uint pb = 64u + glass.user_instance_id * 20u;
        float3 color = sv(sc, sc[5] + sc[pb + 1u] * 12u + 1u);
#if HWRT_MESH
        color *= mesh_surface(rt.hw, glass.instance_id, glass.primitive_id, glass.triangle_barycentric_coord).color;
#endif
        tr *= color * 0.92f;
        r.min_distance = glass.distance + 2e-4f;
    }
    return tr;
}

struct OpticalTransform {
    float3x3 inverse;
    float3 translation;
};

static OpticalTransform optics_transform(uint prim, thread const OpticalRay& rt) {
    device const HwRtInstance& i = rt.hw.instances[prim];
    float3x3 inv(i.inverse[0], i.inverse[1], i.inverse[2]);
    if (rt.moving && (i.moved & 2u)) {
        // The hardware interpolates affine matrices component by component.
        float3x3 cur(i.normal[0] / dot(i.normal[0], i.normal[0]),
                     i.normal[1] / dot(i.normal[1], i.normal[1]),
                     i.normal[2] / dot(i.normal[2], i.normal[2]));
        float3 a = mix(i.previous[0], cur[0], rt.time);
        float3 b = mix(i.previous[1], cur[1], rt.time);
        float3 c = mix(i.previous[2], cur[2], rt.time);
        float3 x = cross(b, c), y = cross(c, a), z = cross(a, b);
        float det = dot(a, x);
        if (abs(det) > 1e-20f) {
            inv = transpose(float3x3(x / det, y / det, z / det));
            return {inv, -(inv * mix(i.previous[3], -(cur * i.inverse[3]), rt.time))};
        }
    }
    return {inv, i.inverse[3]};
}

#if HWRT_MESH
// `prim` is the TLAS instance here: the transform and mesh data are per instance.
static MeshSurface optics_mesh_surface(thread const OpticalRay& rt, uint prim, uint triangle, float2 bary) {
    if (!rt.moving || !(rt.hw.instances[prim].moved & 2u)) return mesh_surface(rt.hw, prim, triangle, bary);
    return mesh_surface(rt.hw, prim, triangle, bary, transpose(optics_transform(prim, rt).inverse));
}
#endif

static float3 optics_local(uint prim, float3 p, OpticalTransform transform, thread const OpticalRay& rt) {
    return transform.inverse * p + transform.translation + rt.hw.instances[prim].origin;
}

static float optics_hash(float3 p) {
    uint3 u = as_type<uint3>(int3(p));
    uint h = clv_hash32(u.x ^ (u.y * 0x9e3779b9u) ^ (u.z * 0x85ebca6bu));
    return float(h >> 8) * 0x1p-24f;
}

static float optics_noise(float3 p) {
    float3 i = floor(p), t = fract(p);
    t *= t * (3.0f - 2.0f * t);
    float4 a = float4(optics_hash(i), optics_hash(i + float3(1, 0, 0)),
                      optics_hash(i + float3(0, 1, 0)), optics_hash(i + float3(1, 1, 0)));
    i.z += 1.0f;
    float4 b = float4(optics_hash(i), optics_hash(i + float3(1, 0, 0)),
                      optics_hash(i + float3(0, 1, 0)), optics_hash(i + float3(1, 1, 0)));
    float4 q = mix(a, b, t.z);
    return mix(mix(q.x, q.y, t.x), mix(q.z, q.w, t.x), t.y);
}

static float optics_fbm(float3 p, float footprint = 0.0f) {
    float sum = 0.0f, amplitude = 0.53f;
    for (uint i = 0; i < 5; ++i) {
        sum += amplitude * mix(optics_noise(p), 0.5f, smoothstep(0.2f, 0.8f, footprint));
        p = p * 2.03f + float3(11.5f, 7.3f, 3.9f);
        amplitude *= 0.48f;
        footprint *= 2.03f;
    }
    return sum;
}

static float cloud_amount(float3 d, float clouds, float time) {
    if (clouds <= 0.0f || d.z <= 0.07f) return 0.0f;
    float2 p = (d.xy / d.z) * float2(1.22f, 1.65f) + float2(8.2f, -1.6f);
    p += time * float2(0.023f, -0.013f);
    float3 q = float3(p, 1.7f);
    float drift = optics_noise(q * 0.65f);
    float f = optics_fbm(q + float3(drift * 1.1f, -drift * 0.6f, 0.0f));
    float threshold = mix(0.72f, 0.27f, clouds);
    return smoothstep(threshold, threshold + 0.18f, f) * smoothstep(0.07f, 0.235f, d.z);
}

static float mie_phase(float mu, float g) {
    float q = max(1.0f + g * g - 2.0f * g * mu, 1e-4f);
    return (1.0f - g * g) / (4.0f * OPT_PI * q * sqrt(q));
}

// Optical distances in km. The local spherical shell regularizes air mass at the horizon.
static float air_distance(float mu, float scale) {
    return 2.0f * scale / (mu + sqrt(mu * mu + 2.0f * scale / 6360.0f));
}

static float3 rayleigh_coeff() { return float3(0.0058f, 0.0135f, 0.0331f); }
static float mie_coeff(constant OpticsUniforms& u) { return 0.0019f * u.air[0]; }

static float3 solar_irradiance(constant OpticsUniforms& u) {
    float z = u.sun[2];
    float3 extinction = rayleigh_coeff() * air_distance(max(z, 0.0f), 8.0f) +
                         mie_coeff(u) * 1.12f * air_distance(max(z, 0.0f), 1.2f);
    return (4.4f * u.solar[3] * smoothstep(-0.01f, 0.015f, z)) * opt_xyz(u.solar) * exp(-extinction);
}

static float3 sun_disk(constant OpticsUniforms& u, float3 d, float time) {
    if (d.z <= 0.0f || dot(d, opt_xyz(u.sun)) < u.sun[3]) return float3(0);
    float coverage = cloud_amount(opt_xyz(u.sun), u.air[1], time);
    return solar_irradiance(u) * exp(-3.0f * coverage) / (OPT_TAU * (1.0f - u.sun[3]));
}

static float3 physical_sky(constant OpticsUniforms& u, float3 d, float time) {
    float3 sun = opt_xyz(u.sun);
    float mu = clamp(dot(d, sun), -1.0f, 1.0f);
    float z = max(d.z, 0.0f);
    float r = 6360.0f;
    float end = (2.0f * r * 60.0f + 3600.0f) /
        (sqrt(r * r * z * z + 2.0f * r * 60.0f + 3600.0f) + r * z);
    float3 br = rayleigh_coeff();
    float bm = mie_coeff(u), phaseR = 3.0f * (1.0f + mu * mu) / (16.0f * OPT_PI);
    float phaseM = mie_phase(mu, 0.78f);
    float odR = 0.0f, odM = 0.0f;
    float3 light = 0.0f;
    for (uint i = 0; i < 7; ++i) {
        float a = float(i) / 7.0f, b = float(i + 1) / 7.0f;
        float ds = end * (b * b - a * a), s = end * (b * b + a * a) * 0.5f;
        float h = s * z + s * s * (1.0f - z * z) / (2.0f * r);
        float dr = exp(-h / 8.0f), dm = exp(-h / 1.2f);
        float sunZ = sun.z + s * (mu - z * sun.z) / r;
        if (sunZ > -sqrt(2.0f * h / r)) {
            float sr = dr * air_distance(max(sunZ, -0.12f), 8.0f);
            float sm = dm * air_distance(max(sunZ, -0.12f), 1.2f);
            float3 tr = exp(-(br * (odR + 0.5f * dr * ds + sr) +
                              1.12f * bm * (odM + 0.5f * dm * ds + sm)));
            light += tr * (br * (phaseR * dr) + bm * (phaseM * dm)) * ds;
        }
        odR += dr * ds;
        odM += dm * ds;
    }
    light *= 4.4f * opt_xyz(u.solar);
    light += float3(0.012f, 0.018f, 0.033f) * (0.45f + z * 0.55f);
    if (d.z < 0.0f) return mix(light, float3(0.042f, 0.057f, 0.066f), smoothstep(0.0f, 0.16f, -d.z)) * u.solar[3];

    float cloud = cloud_amount(d, u.air[1], time);
    if (cloud > 0.0f) {
        float towardSun = cloud_amount(normalize(d + sun * 0.045f), u.air[1], time);
        float edge = saturate(0.65f + 5.0f * (cloud - towardSun));
        float3 cloudLight = float3(0.19f, 0.23f, 0.32f) +
            (solar_irradiance(u) / max(u.solar[3], 1e-6f)) * (0.07f + edge * 0.19f);
        light = mix(light, cloudLight, 1.0f - exp(-4.0f * cloud));
    }
    return light * u.solar[3];
}

static float2 hdri_uv(constant OpticsUniforms& u, float3 d) {
    return float2(fract((atan2(d.y, d.x) - u.air[2]) / OPT_TAU + 0.5f),
                  atan2(length(d.xy), d.z) / OPT_PI);
}

static float3 hdri_rgb(constant OpticsUniforms& u, texture2d<float, access::read> image, float2 uv) {
    int w = int(u.width), h = int(u.height);
    float2 texel = uv * float2(w, h) - 0.5f;
    int2 lo = int2(floor(texel));
    float2 f = fract(texel);
    uint x0 = uint((lo.x + w) % w), x1 = uint((lo.x + 1) % w);
    uint y0 = uint(clamp(lo.y, 0, h - 1)), y1 = uint(clamp(lo.y + 1, 0, h - 1));
    return mix(mix(image.read(uint2(x0, y0)).rgb, image.read(uint2(x1, y0)).rgb, f.x),
               mix(image.read(uint2(x0, y1)).rgb, image.read(uint2(x1, y1)).rgb, f.x), f.y) * u.air[3];
}

static float hdri_row_area(constant OpticsUniforms& u, uint y) {
    float step = OPT_PI / float(u.height);
    return sin((float(y) + 0.5f) * step) * (2.0f * sin(0.5f * step) * OPT_TAU / float(u.width));
}

static float hdri_pdf(constant OpticsUniforms& u, device const float* cdf, float2 uv) {
    uint x = min(uint(uv.x * u.width), u.width - 1);
    uint y = min(uint(uv.y * u.height), u.height - 1);
    device const float* row = cdf + u.height + 1 + y * (u.width + 1);
    return (cdf[y + 1] - cdf[y]) * (row[x + 1] - row[x]) / hdri_row_area(u, y);
}

static uint sample_cdf(device const float* cdf, uint n, thread float& u) {
    uint lo = 0, hi = n;
    while (hi - lo > 1) {
        uint mid = (lo + hi) >> 1;
        if (u < cdf[mid]) hi = mid;
        else lo = mid;
    }
    u = clamp((u - cdf[lo]) / max(cdf[hi] - cdf[lo], 1e-30f), 1e-6f, 1.0f - 1e-6f);
    return lo;
}

struct EnvironmentSample { float3 dir, rad; float pdf; };

static EnvironmentSample hdri_sample(constant OpticsUniforms& u, device const float* cdf,
                                     texture2d<float, access::read> image, float2 xi) {
    float uxSample = xi.x, uySample = xi.y;
    uint y = sample_cdf(cdf, u.height, uySample);
    device const float* row = cdf + u.height + 1 + y * (u.width + 1);
    uint x = sample_cdf(row, u.width, uxSample);
    float ux = (float(x) + uxSample) / float(u.width);
    // Sample uniformly in cos(theta) without losing the small polar cells
    // when the two cosines round to 1 in single precision.
    bool north = y < u.height / 2;
    uint polarRow = north ? y : u.height - 1 - y;
    float halfStep = (0.5f * OPT_PI) / float(u.height);
    float p0 = sin(float(polarRow) * halfStep), p1 = sin(float(polarRow + 1) * halfStep);
    float q = mix(p0 * p0, p1 * p1, north ? uySample : 1.0f - uySample);
    float theta = 2.0f * asin(sqrt(q));
    float z = (north ? 1.0f : -1.0f) * (1.0f - 2.0f * q);
    if (!north) theta = OPT_PI - theta;
    float r = 2.0f * sqrt(q * (1.0f - q));
    float a = OPT_TAU * (ux - 0.5f) + u.air[2];
    float pdf = (cdf[y + 1] - cdf[y]) * (row[x + 1] - row[x]) / hdri_row_area(u, y);
    return {float3(r * cos(a), r * sin(a), z), hdri_rgb(u, image, float2(ux, theta / OPT_PI)), pdf};
}

static EnvironmentSample sun_sample(constant OpticsUniforms& u, float2 xi, float time) {
    float3 sun = opt_xyz(u.sun);
    float3 x = normalize(cross(abs(sun.z) < 0.99f ? float3(0, 0, 1) : float3(1, 0, 0), sun));
    float3 y = cross(sun, x);
    float eps = xi.x * (1.0f - u.sun[3]);
    float z = 1.0f - eps, r = sqrt(eps * (2.0f - eps));
    float a = OPT_TAU * xi.y;
    float3 d = z * sun + r * (cos(a) * x + sin(a) * y);
    float pdf = 1.0f / (OPT_TAU * (1.0f - u.sun[3]));
    float cloud = cloud_amount(sun, u.air[1], time);
    float3 light = d.z > 0.0f ? solar_irradiance(u) * (exp(-3.0f * cloud) * pdf) : float3(0);
    return {d, light, pdf};
}

static float optics_mis(float a, float b) {
    if (b == 0.0f) return 1.0f;
    float ratio = b / max(a, 1e-30f);
    return 1.0f / (1.0f + ratio * ratio);
}

static float3 optics_world(constant OpticsUniforms& u, constant uint* sc, device const float* cdf,
                           texture2d<float, access::read> image, float3 d, float prevPdf) {
    float3 result = 0.0f;
    float time = sf(sc, 61);
    if (u.flags & OPT_SUN) {
        float3 disk = sun_disk(u, d, time);
        float pdf = 1.0f / (OPT_TAU * (1.0f - u.sun[3]));
        result = physical_sky(u, d, time) + disk * (prevPdf > 0.0f ? optics_mis(prevPdf, pdf) : 1.0f);
    }
    if (u.flags & OPT_HDRI) {
        float2 uv = hdri_uv(u, d);
        result += hdri_rgb(u, image, uv) * (prevPdf > 0.0f ? optics_mis(prevPdf, hdri_pdf(u, cdf, uv)) : 1.0f);
    }
    if (!(u.flags & (OPT_SUN | OPT_HDRI))) {
        uint dir[3], rgb[3];
        hwrt_write3(dir, d);
        clv_world(rgb, sc, dir);
        result = hwrt_read3(rgb);
    }
    return result;
}

// Exact integral over a ray segment with density constant below reference altitude.
static float haze_depth(constant OpticsUniforms& u, float3 o, float3 d, float distance) {
    if (!(u.flags & OPT_HAZE)) return 0.0f;
    float t = min(distance, OPT_HAZE_LIMIT);
    float z0 = o.z, z1 = fma(d.z, t, z0);
    float below = 0.0f;
    if (min(z0, z1) < 0.0f) {
        below = max(z0, z1) <= 0.0f ? t : t * (-min(z0, z1) / abs(z0 - z1));
    }
    float a = u.volume[0] * max(min(z0, z1), 0.0f);
    float b = u.volume[0] * max(max(z0, z1), 0.0f);
    float delta = b - a;
    float mean = delta < 1e-3f ? 1.0f - 0.5f * delta : (1.0f - exp(-delta)) / delta;
    return u.haze[3] * (below + (t - below) * exp(-a) * mean);
}

static float3 haze_segment(constant OpticsUniforms& u, constant uint* sc,
                           float3 o, float3 d, float distance, thread float3& throughput) {
    if (!(u.flags & OPT_HAZE)) return float3(0);
    float transmittance = exp(-haze_depth(u, o, d, distance));
    float3 glow = u.volume[3] ? opt_xyz(u.haze) : (sv(sc, 24) + sv(sc, 27)) * 0.5f;
    if (u.flags & OPT_SUN) {
        if (!u.volume[3]) glow = float3(0.22f, 0.34f, 0.52f) * u.solar[3];
        glow += solar_irradiance(u) * u.volume[1] * mie_phase(dot(d, opt_xyz(u.sun)), 0.68f);
    }
    if (!u.volume[3] && (u.flags & OPT_HDRI)) glow += opt_xyz(u.hazeEnv);
    float3 scattered = throughput * ((1.0f - transmittance) * glow);
    throughput *= transmittance;
    return scattered;
}

static float film_thickness(device const OpticsSurface& s, float3 p) {
    if (s.filmVar <= 0.0f) return s.filmNm;
    // Draining films are thinner on top; swirls come from low-frequency turbulence.
    float swirl = optics_fbm(p * 3.3f + float3(0.0f, 0.0f, optics_noise(p * 1.7f) * 2.0f));
    return s.filmNm * max(1.0f + s.filmVar * (2.0f * swirl - 1.0f), 0.05f);
}

static float square_integral(float x) {
    return floor(0.5f * x) + min(fract(0.5f * x) * 2.0f, 1.0f);
}

static float filtered_square(float x, float w) {
    return saturate((square_integral(x + w) - square_integral(x - w)) / (2.0f * w));
}

static void optics_surface(constant OpticsUniforms& u, device const OpticsSurface* table,
                           constant uint* sc, uint prim, float3 p, float3 geomN, float3 d,
                           thread const OpticalRay& rt, thread uint* mat, uint instance) {
    if (!(u.flags & OPT_SURFACE)) return;
    device const OpticsSurface& s = table[prim];
    if (!(s.pattern || s.wetness > 0.0f || s.filmNm > 0.0f)) return;
    float3 base = hwrt_read3(mat + 1);
    float3 other = s.color[3] ? float3(s.color[0], s.color[1], s.color[2]) : base * 0.38f;
    float rough = as_type<float>(mat[4]);
    float pooled = 0.0f;
    if (s.pattern) {
        float3 local = p, normal = geomN;
        device const HwRtInstance& inst = rt.hw.instances[instance];
        if ((inst.moved & 1u) || (rt.moving && (inst.moved & 2u))) {
            OpticalTransform frame = optics_transform(instance, rt);
            local = optics_local(instance, p, frame, rt);
            float3x3 inv = frame.inverse;
            normal = normalize(float3(dot(cross(inv[1], inv[2]), geomN),
                                      dot(cross(inv[2], inv[0]), geomN),
                                      dot(cross(inv[0], inv[1]), geomN)));
        }
        float3 a = abs(normal);
        float3 q = local * s.scale;
        float2 plane = a.z >= max(a.x, a.y) ? q.xy : a.x >= a.y ? q.yz : q.xz;
        float footprint = clamp(length(p - sv(sc, 8)) * 2.0f * sf(sc, 22) * s.scale /
                               (float(u.renderWidth) * max(abs(dot(geomN, d)), 0.18f)), 0.001f, 16.0f);
        float2 cell = floor(plane);
        if (s.pattern == 1u) {
            float2 edges = min(fract(plane), 1.0f - fract(plane));
            float edge = min(edges.x, edges.y);
            float grout = 1.0f - smoothstep(0.027f - footprint, 0.035f + footprint, edge);
            grout = mix(grout, 0.12f, smoothstep(0.12f, 0.55f, footprint));
            float tile = 0.88f + 0.18f * optics_hash(float3(cell, 14));
            base = mix(base * tile, other, grout);
            rough = mix(rough, max(rough, 0.76f), grout);
        } else if (s.pattern == 2u) {
            float grain = optics_fbm(q * 11.0f, footprint * 11.0f);
            pooled = smoothstep(0.43f, 0.66f, optics_fbm(q * 0.51f, footprint));
            base = mix(base, other, grain * 0.65f) * (1.0f - 0.30f * pooled);
            rough = mix(rough * (0.85f + 0.3f * grain), 0.085f, 0.72f * pooled);
        } else if (s.pattern == 3u) {
            float drift = optics_fbm(float3(plane.x * 0.48f, plane.y * 3.0f, 0), footprint);
            float ring = sin(22.0f * (plane.y + 0.29f * drift + 0.045f * plane.x * plane.x));
            float grain = mix(0.5f + 0.5f * ring, 0.5f, smoothstep(0.03f, 0.28f, footprint));
            float board = 1.0f - smoothstep(0.012f - footprint, 0.027f + footprint,
                                             min(fract(plane.y), 1.0f - fract(plane.y)));
            base = mix(mix(base, other, 0.55f * grain), other * 0.56f, board);
        } else {
            float x = filtered_square(plane.x, footprint);
            float y = s.pattern == 4u ? filtered_square(plane.y, footprint) : 0.0f;
            base = mix(base, other, x + y - 2.0f * x * y);
        }
    }
    if (s.wetness > 0.0f) {
        float wet = s.wetness * (s.pattern == 2u ? (0.27f + 0.73f * pooled) : 1.0f);
        base *= 1.0f - 0.23f * wet;
        rough = mix(rough, min(rough, 0.065f), wet);
        if (mat[0] == PLASTIC) {
            mat[10] = bits(max(as_type<float>(mat[10]), wet));
            mat[11] = bits(mix(as_type<float>(mat[11]), 0.0025f, wet));
        }
    }
    if (s.filmNm > 0.0f) {
        // Belcour-Barla Airy interference of a dielectric film over the base.
        float c = max(saturate(abs(dot(geomN, d))), 1e-4f);
        float thickness = film_thickness(s, p);
        if (mat[0] == METAL) {
            base = airy_conductor(c, s.filmIor, saturate(base), thickness);
        } else {
            float3 film = airy_dielectric(c, 1.0f, s.filmIor, 1.5f, thickness);
            base *= mix(float3(0.72f), float3(1.0f), film / max(max3(film), 1e-4f));
        }
    }
    hwrt_write3(mat + 1, base);
    mat[4] = bits(rough);
    mat[5] = bits(max(rough * rough, 0.001f));
}

static void optics_surface(constant OpticsUniforms& u, device const OpticsSurface* table,
                           constant uint* sc, uint prim, float3 p, float3 geomN, float3 d,
                           thread const OpticalRay& rt, thread uint* mat) {
    optics_surface(u, table, sc, prim, p, geomN, d, rt, mat, prim);
}

// ── Heterogeneous volumes (volume_msl.h): in-scattering along one ray segment ──────────────

// Light scattered toward -d at a dust collision x, per unit single-scattering albedo.
// Sun and HDRI are next-event estimated through the scene (sunbeams: rocks and cliffs cast
// shafts into the plume) and through every volume. Multiple scattering is approximated with
// three Wrenninge octaves: each further order sees the optical depth thinned (x0.35) and the
// Henyey-Greenstein lobe broadened (g x0.5), weighted by the volume's multiScatter strength.
// Sky fill (attenuated by the dust above) and ground bounce stand in for the rest of the
// light field, so dense cores read as lit dust, not grey holes.
static float3 volume_inscatter(constant OpticsUniforms& u, constant uint* sc, device const float* cdf,
                               texture2d<float, access::read> hdri, Sampler rng, thread const OpticalRay& rt,
                               uint depth, float3 x, float3 d, constant VolumeGrid& g, float jitter) {
    float gHG = g.albedo[3], ms = g.dims[3];
    float time = sf(sc, 61);
    uint budget = depth == 0 ? 40u : 20u;
    float coarse = depth == 0 ? 2.0f : 4.0f;
    float3 light = 0.0f;
    for (uint kind = OPT_SUN; kind <= OPT_HDRI; kind <<= 1) {
        if (!(u.flags & kind)) continue;
        float2 xi = rng.two(400 + depth * 8 + kind);
        EnvironmentSample s = kind == OPT_SUN ? sun_sample(u, xi, time) : hdri_sample(u, cdf, hdri, xi);
        if (s.pdf <= 0.0f || max3(s.rad) <= 0.0f) continue;
        float3 vis = optics_visibility(sc, x, s.dir, 1e30f, rt);
        if (max3(vis) <= 0.0f) continue;
        float tau = volume_optical_depth(rt.vol, x, s.dir, 1e30f, coarse, jitter, budget) +
                    haze_depth(u, x, s.dir, OPT_HAZE_LIMIT);
        float mu = dot(d, s.dir);
        float phase = 0.0f, a = 1.0f, b = 1.0f, c = 1.0f;
        for (uint k = 0; k < 3; ++k) {
            phase += c * vol_phase(mu, gHG * b) * exp(-a * tau);
            a *= 0.35f;
            b *= 0.5f;
            c *= 0.6f * ms;
        }
        light += vis * (s.rad / s.pdf) * phase;
    }
    float3 sky = 0.0f, ground = 0.0f;
    if (u.flags & OPT_SUN) {
        float3 sun = opt_xyz(u.sun);
        float3 away = normalize(float3(-sun.x, -sun.y, 0.0f) * 0.65f + float3(0.0f, 0.0f, 0.76f));
        sky = physical_sky(u, away, time);
        ground = solar_irradiance(u) * (max(sun.z, 0.0f) * 0.18f / OPT_PI);
    } else if (!(u.flags & OPT_HDRI)) {
        sky = (sv(sc, 24) + sv(sc, 27)) * 0.5f;
        ground = sv(sc, 27) * 0.5f;
    }
    if (max3(sky + ground) > 0.0f) {
        float up = volume_optical_depth(rt.vol, x, float3(0, 0, 1), 1e30f, 4.0f, jitter, 16u);
        light += (0.5f * sky * exp(-0.6f * up) + 0.5f * ground) * (1.0f + 0.5f * ms);
    }
    return light;
}

// Woodcock-tracks the segment [0, distance) through every volume. Overlapping media are
// independent Poisson processes, so the combined medium's first collision is the nearest of the
// per-volume first collisions, and it scatters with that volume's albedo: one in-scatter
// estimate there (weighted by the albedo, so the tracking pdf cancels T sigma_t), with the
// pre-segment throughput. The background then sees the product of the ratio-tracking
// transmittances. Order-independent; once the product is zero, later volumes only look for a
// nearer collision.
static float3 volume_segment(constant OpticsUniforms& u, constant uint* sc, device const float* cdf,
                             texture2d<float, access::read> hdri, Sampler rng, thread const OpticalRay& rt,
                             uint depth, float3 o, float3 d, float distance, thread float3& throughput) {
    if (!(u.flags & OPT_VOLUME)) return float3(0);
    thread const VolumeCtx& v = rt.vol;
    VolRng r = vol_rng(rng.x, rng.y, rng.seed, rng.sample, 0x51u + depth * 7u);
    float jitter = r.next();
    float transmittance = 1.0f, nearest = INFINITY;
    uint hit = 0xffffffffu;
    for (uint i = 0; i < v.u->count; ++i) {
        VolSpan s = vol_span(v.u->grid[i], o, d, distance);
        if (transmittance <= 0.0f) s.t1 = min(s.t1, nearest);
        if (!(s.t0 < s.t1)) continue;
        VolTrack track = {&v, r, 1.0f, -1.0f, 0u};
        vol_walk(v, i, s, track);
        r = track.rng;
        if (track.collision >= 0.0f && track.collision < nearest) { nearest = track.collision; hit = i; }
        transmittance *= track.transmittance;
    }
    float3 radiance = 0.0f;
    if (hit != 0xffffffffu) {
        constant VolumeGrid& g = v.u->grid[hit];
        float3 x = fma(d, nearest, o);
        radiance = throughput * float3(g.albedo[0], g.albedo[1], g.albedo[2]) *
                   volume_inscatter(u, sc, cdf, hdri, rng, rt, depth, x, d, g, jitter);
    }
    throughput *= transmittance;
    return radiance;
}
