// Heterogeneous participating media for the optical path tracer (megakernel and wavefront).
//
// Every volume is a density grid (a CFXV0001 .cfxvol take, or the baked impact dust-puff field)
// sampled from two R16Float 3D textures blended in time. A grid of VOL_CELL^3-voxel majorant
// cells drives a 3D DDA, so empty space costs nothing and Woodcock tracking stays tight.
//
//   volume_tracking      ratio tracking (transmittance) and delta tracking (first collision)
//                        in one pass over the same tentative collisions
//   volume_optical_depth jittered march over occupied cells: smooth shadow transmittance
//   volume_segment       (optics_msl.h) the in-scatter estimator for one ray segment
#include "volume_shared.h"

#define OPT_VOLUMES constant VolumeUniforms& volumes [[buffer(VOL_UNIFORMS_SLOT)]], \
                    device const float* volMajorant [[buffer(VOL_MAJORANT_SLOT)]], \
                    array<texture3d<float>, 2 * VOL_MAX> volTex [[texture(VOL_TEXTURE_BASE)]]
#define OPT_VOLUME_CONTEXT {&volumes, volMajorant, volTex}

struct VolumeCtx {
    constant VolumeUniforms* u;
    device const float* maj;
    array<texture3d<float>, 2 * VOL_MAX> tex;
};

// Small PCG stream for the many uniforms Woodcock tracking consumes.
struct VolRng {
    uint s;
    float next() {
        s = s * 747796405u + 2891336453u;
        uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
        w = (w >> 22u) ^ w;
        return float(w >> 8) * 0x1p-24f;
    }
};

static VolRng vol_rng(uint x, uint y, uint seed, uint sample, uint salt) {
    uint h = (x * 0x9e3779b9u) ^ (y * 0x85ebca6bu) ^ (sample * 0xc2b2ae35u) ^ (seed * 0x27d4eb2fu) ^ (salt * 0x165667b1u);
    h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12; h *= 0x297a2d39u; h ^= h >> 15;
    return {h};
}

static float3 vol_to_grid(constant VolumeGrid& g, float3 p) {
    float4 q(p, 1.0f);
    return float3(dot(q, float4(g.toGrid[0][0], g.toGrid[0][1], g.toGrid[0][2], g.toGrid[0][3])),
                  dot(q, float4(g.toGrid[1][0], g.toGrid[1][1], g.toGrid[1][2], g.toGrid[1][3])),
                  dot(q, float4(g.toGrid[2][0], g.toGrid[2][1], g.toGrid[2][2], g.toGrid[2][3])));
}

static float3 vol_dir_to_grid(constant VolumeGrid& g, float3 d) {
    return float3(dot(d, float3(g.toGrid[0][0], g.toGrid[0][1], g.toGrid[0][2])),
                  dot(d, float3(g.toGrid[1][0], g.toGrid[1][1], g.toGrid[1][2])),
                  dot(d, float3(g.toGrid[2][0], g.toGrid[2][1], g.toGrid[2][2])));
}

// Extinction (m^-1) at a point given in voxel units of grid i.
static float vol_density(thread const VolumeCtx& v, uint i, float3 g) {
    constant VolumeGrid& grid = v.u->grid[i];
    constexpr sampler s(coord::normalized, address::clamp_to_zero, filter::linear);
    float3 uvw = g / float3(grid.dims[0], grid.dims[1], grid.dims[2]);
    float d = v.tex[2 * i].sample(s, uvw).r;
    float alpha = grid.boundsMin[3];
    if (alpha > 0.0f) d = mix(d, v.tex[2 * i + 1].sample(s, uvw).r, alpha);
    return max(d, 0.0f) * grid.boundsMax[3];
}

static float vol_hg(float mu, float g) {
    float q = max(1.0f + g * g - 2.0f * g * mu, 1e-4f);
    return (1.0f - g * g) / (12.566370614359172f * q * sqrt(q));
}

// Mineral dust and smoke scatter mostly forward but keep a real backscatter lobe (a single HG
// at g = 0.6 is ~6x too dark when the sun is behind the camera): a two-lobe HG, the forward
// lobe at g and 22% at -0.4 g. Still normalised; mean cosine 0.69 g.
static float vol_phase(float mu, float g) {
    return mix(vol_hg(mu, g), vol_hg(mu, -0.4f * g), 0.22f);
}

// The ray (world origin o, unit direction d) clipped to grid i in grid space. Ray parameters
// stay in world metres because the map to voxel units is affine.
struct VolSpan {
    float3 o, d;
    float t0, t1;
};

static VolSpan vol_span(constant VolumeGrid& g, float3 o, float3 d, float tmax) {
    VolSpan s;
    s.o = vol_to_grid(g, o);
    s.d = vol_dir_to_grid(g, d);
    s.d = select(s.d, float3(1e-12f), abs(s.d) < 1e-12f);
    float3 inv = 1.0f / s.d;
    float3 n = float3(g.dims[0], g.dims[1], g.dims[2]);
    float3 a = -s.o * inv, b = (n - s.o) * inv;
    float3 lo = min(a, b), hi = max(a, b);
    s.t0 = max(max(lo.x, lo.y), max(lo.z, 0.0f));
    s.t1 = min(min(hi.x, hi.y), min(hi.z, tmax));
    return s;
}

// Walks the occupied majorant cells of grid i along the span, front to back, calling
// f(i, span, ta, tb, majorant) for each. f returns false to stop early.
template <typename F>
static void vol_walk(thread const VolumeCtx& v, uint i, thread const VolSpan& s, thread F& f) {
    constant VolumeGrid& g = v.u->grid[i];
    int3 nc = int3(g.cells[0], g.cells[1], g.cells[2]);
    float cell = float(VOL_CELL);
    float3 inv = 1.0f / s.d;
    float t = s.t0;
    float3 p = s.o + s.d * t;
    int3 c = clamp(int3(floor(p / cell)), int3(0), nc - 1);
    int3 dir = int3(select(int3(-1), int3(1), s.d >= 0.0f));
    float3 boundary = (float3(c) + select(float3(0), float3(1), s.d >= 0.0f)) * cell;
    float3 next = (boundary - s.o) * inv;
    float3 delta = cell * abs(inv);
    for (uint k = 0; k < 256u && t < s.t1; ++k) {
        float tn = min(min(next.x, next.y), min(next.z, s.t1));
        float m = v.maj[g.cells[3] + uint(c.x + nc.x * (c.y + nc.y * c.z))];
        if (m > 0.0f && tn > t && !f(i, s, t, tn, m)) return;
        t = tn;
        if (next.x <= next.y && next.x <= next.z) { c.x += dir.x; next.x += delta.x; }
        else if (next.y <= next.z) { c.y += dir.y; next.y += delta.y; }
        else { c.z += dir.z; next.z += delta.z; }
        if (any(c < 0) || any(c >= nc)) return;
    }
}

// Ratio tracking for the transmittance estimate and delta tracking for the first real
// collision, sharing tentative collisions. Tracking stops once the transmittance has been
// rouletted away and a collision is known.
struct VolTrack {
    thread const VolumeCtx* v;
    VolRng rng;
    float transmittance;
    float collision;
    uint steps;

    bool operator()(uint i, thread const VolSpan& s, float ta, float tb, float m) {
        float t = ta;
        for (;;) {
            t -= log(1.0f - rng.next()) / m;
            if (t >= tb) return true;
            if (++steps > 1024u) return false;
            float ratio = min(vol_density(*v, i, s.o + s.d * t) / m, 1.0f);
            if (collision < 0.0f && rng.next() < ratio) collision = t;
            transmittance *= 1.0f - ratio;
            if (transmittance < 0.1f) {
                if (rng.next() < 0.5f) transmittance = 0.0f;
                else transmittance *= 2.0f;
            }
            if (transmittance == 0.0f && collision >= 0.0f) return false;
        }
    }
};

// Optical depth by a jittered march over the occupied cells (stepping on one global lattice,
// so cell boundaries do not bunch samples).
struct VolMarch {
    thread const VolumeCtx* v;
    float step, jitter, tau;
    uint budget;

    bool operator()(uint i, thread const VolSpan& s, float ta, float tb, float m) {
        float k = ceil(ta / step - jitter);
        for (float t = (k + jitter) * step; t < tb; t += step) {
            if (budget == 0u) return false;
            --budget;
            tau += vol_density(*v, i, s.o + s.d * t) * step;
        }
        return tau < 12.0f;
    }
};

static float volume_optical_depth(thread const VolumeCtx& v, float3 o, float3 d, float tmax,
                                  float coarse, float jitter, uint budget) {
    VolMarch march = {&v, 0.0f, jitter, 0.0f, budget};
    for (uint i = 0; i < v.u->count && march.tau < 12.0f; ++i) {
        constant VolumeGrid& g = v.u->grid[i];
        VolSpan s = vol_span(g, o, d, tmax);
        if (!(s.t0 < s.t1)) continue;
        march.step = max(g.voxel[0] * coarse, (s.t1 - s.t0) / float(budget));
        vol_walk(v, i, s, march);
    }
    return march.tau;
}

static float volume_transmittance(thread const VolumeCtx& v, float3 o, float3 d, float tmax, float jitter) {
    if (v.u->count == 0u) return 1.0f;
    return exp(-volume_optical_depth(v, o, d, tmax, 3.0f, jitter, 24u));
}
