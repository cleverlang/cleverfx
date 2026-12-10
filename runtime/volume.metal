// Per-frame volume preparation: the majorant grid that bounds Woodcock tracking, and the
// procedural impact dust puffs baked into a density grid (the same path as a .cfxvol take).
#include <metal_stdlib>
#include "volume_shared.h"
using namespace metal;

// The largest density any trilinear lookup inside a cell can return: the cell's voxels plus a
// one-voxel apron (the filter footprint), over both temporal frames.
kernel void cfx_volume_majorant(texture3d<float, access::read> a [[texture(0)]],
                                texture3d<float, access::read> b [[texture(1)]],
                                constant VolumeMajorantParams& p [[buffer(0)]],
                                device float* majorant [[buffer(1)]],
                                uint3 cell [[thread_position_in_grid]]) {
    if (any(cell >= uint3(p.cells[0], p.cells[1], p.cells[2]))) return;
    int3 n = int3(p.dims[0], p.dims[1], p.dims[2]);
    int3 lo = max(int3(cell) * int(VOL_CELL) - 1, 0);
    int3 hi = min(int3(cell) * int(VOL_CELL) + int(VOL_CELL), n - 1);
    float m = 0.0f;
    for (int z = lo.z; z <= hi.z; ++z)
        for (int y = lo.y; y <= hi.y; ++y)
            for (int x = lo.x; x <= hi.x; ++x) {
                uint3 v = uint3(x, y, z);
                m = max(m, a.read(v).r);
                if (p.cells[3]) m = max(m, b.read(v).r);
            }
    uint index = p.dims[3] + cell.x + p.cells[0] * (cell.y + p.cells[1] * cell.z);
    // Half-float rounding of the stored voxels and filtering can overshoot by a hair.
    majorant[index] = isfinite(m) ? max(m, 0.0f) * p.scale[0] * 1.002f : 0.0f;
}

static float puff_hash(int3 c) {
    uint h = uint(c.x) * 0x8da6b343u ^ uint(c.y) * 0xd8163841u ^ uint(c.z) * 0xcb1ab31fu;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return float(h >> 8) * 0x1p-24f;
}

static float puff_noise(float3 p) {
    float3 i = floor(p), f = p - i;
    float3 u = f * f * (3.0f - 2.0f * f);
    int3 c = int3(i);
    float n000 = puff_hash(c), n100 = puff_hash(c + int3(1, 0, 0));
    float n010 = puff_hash(c + int3(0, 1, 0)), n110 = puff_hash(c + int3(1, 1, 0));
    float n001 = puff_hash(c + int3(0, 0, 1)), n101 = puff_hash(c + int3(1, 0, 1));
    float n011 = puff_hash(c + int3(0, 1, 1)), n111 = puff_hash(c + int3(1, 1, 1));
    return mix(mix(mix(n000, n100, u.x), mix(n010, n110, u.x), u.y),
               mix(mix(n001, n101, u.x), mix(n011, n111, u.x), u.y), u.z);
}

// Billowy FBM: folded octaves give the rounded cauliflower lobes of rolling dust.
static float puff_billow(float3 p) {
    float sum = 0.0f, amp = 0.5f, norm = 0.0f;
    for (uint o = 0; o < 4; ++o) {
        sum += amp * (1.0f - abs(2.0f * puff_noise(p) - 1.0f));
        norm += amp;
        p = p * 2.03f + float3(17.1f, -9.3f, 5.7f);
        amp *= 0.5f;
    }
    return sum / norm;
}

// The impact puff model, evaluated at film time t. A puff is born at its spawn time, grows
// fast (impact blast), keeps spreading over its life, rises and drifts, and thins as it
// expands (roughly conserving the dust it holds) until it settles out.
static float puff_density(constant DustPuff& f, float3 x, float t, float frequency) {
    float age = t - f.pos[3];
    if (age <= 0.0f) return 0.0f;
    float r0 = f.shape[0], life = max(f.shape[3], 0.05f);
    float blast = 1.0f - exp(-age * 4.0f);
    float r = r0 * (0.3f + 0.7f * blast) * (1.0f + f.shape[2] * min(age / life, 3.0f));
    float3 c = float3(f.pos[0], f.pos[1], f.pos[2]) + float3(f.drift[0], f.drift[1], 0.0f) * age;
    c.z += f.drift[3] * life * (1.0f - exp(-age / life)) + 0.45f * r;
    float3 q = (x - c) / r;
    q.z *= 1.35f; // squat: dust rolls out wider than it rises
    float dist = length(q);
    if (dist > 1.6f) return 0.0f;
    float3 np = x * (frequency / max(r0, 0.05f)) + float3(f.seed[0], f.seed[1], f.seed[2]) +
                float3(0.0f, 0.0f, -0.35f * age);
    float billow = puff_billow(np);
    float edge = dist + 0.75f * (0.55f - billow);
    float body = 1.0f - smoothstep(0.35f, 1.0f, edge);
    if (body <= 0.0f) return 0.0f;
    float amp = f.shape[1] * (1.0f - exp(-age * 9.0f)) * exp(-age / life) * pow(r0 / r, 1.5f);
    return amp * body * (0.35f + 0.9f * billow);
}

kernel void cfx_volume_bake_puffs(texture3d<float, access::write> out [[texture(0)]],
                                  constant DustBake& p [[buffer(0)]],
                                  constant DustPuff* puffs [[buffer(1)]],
                                  uint3 v [[thread_position_in_grid]]) {
    if (any(v >= uint3(p.dims[0], p.dims[1], p.dims[2]))) return;
    float3 x = float3(p.origin[0], p.origin[1], p.origin[2]) + (float3(v) + 0.5f) * float3(p.step[0], p.step[1], p.step[2]);
    float d = 0.0f;
    for (uint i = 0; i < p.dims[3]; ++i) d += puff_density(puffs[i], x, p.origin[3], p.step[3]);
    // Dust stays above the ground plane it was kicked off (puffs spawn on surfaces).
    out.write(float4(min(d, 60000.0f), 0, 0, 0), v);
}
