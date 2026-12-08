// GPU morph targets + 4-influence linear-blend skinning for glTF characters.
// One thread per vertex: rest (bind-space) vertex -> morph deltas -> blended palette matrix ->
// position, cofactor-transformed normal and tangent, written in place into the shared MeshVert
// buffer that both shading and the character's BLAS (refit afterwards) read.
#include <metal_stdlib>
using namespace metal;

struct SkinVertexIn {
    float4 pos, nrm, tan;   // bind space (glTF axes); tan.w = handedness, 0 when absent
    uint4 joints;           // palette indices
    float4 weights;         // normalized influence weights
    uint morphStart, morphCount, pad0, pad1;
};

struct SkinMorphDelta {
    float4 dp;  // position delta; w = weight slot
    float4 dn;  // normal delta
};

struct MeshVertOut {
    packed_float3 pos, nrm;
    float2 uv;
    float4 tangent;
};

struct SkinParams {
    uint count, vertOffset, weightCount, pad;
};

static float3 skin_unit(float3 v, float3 fallback) {
    float l = dot(v, v);
    return l > 1e-30f ? v * rsqrt(l) : fallback;
}

kernel void skin_deform(device const SkinVertexIn* vin [[buffer(0)]],
                        device const SkinMorphDelta* deltas [[buffer(1)]],
                        device const float4x4* palette [[buffer(2)]],
                        device const float* weights [[buffer(3)]],
                        device MeshVertOut* out [[buffer(4)]],
                        constant SkinParams& P [[buffer(5)]],
                        uint i [[thread_position_in_grid]]) {
    if (i >= P.count) return;
    SkinVertexIn v = vin[i];
    float3 p = v.pos.xyz, n = v.nrm.xyz, t = v.tan.xyz;
    for (uint k = 0; k < v.morphCount; k++) {
        SkinMorphDelta d = deltas[v.morphStart + k];
        uint slot = uint(d.dp.w);
        float w = slot < P.weightCount ? weights[slot] : 0.0f;
        if (w != 0.0f) {
            p += w * d.dp.xyz;
            n += w * d.dn.xyz;
        }
    }
    float4x4 M = v.weights.x * palette[v.joints.x];
    if (v.weights.y != 0.0f) M += v.weights.y * palette[v.joints.y];
    if (v.weights.z != 0.0f) M += v.weights.z * palette[v.joints.z];
    if (v.weights.w != 0.0f) M += v.weights.w * palette[v.joints.w];
    float3 pos = (M * float4(p, 1.0f)).xyz;
    float3x3 L = float3x3(M[0].xyz, M[1].xyz, M[2].xyz);
    // Cofactor = det * inverse-transpose: correct for non-uniform bone scale, no inverse needed.
    float3x3 cof = float3x3(cross(L[1], L[2]), cross(L[2], L[0]), cross(L[0], L[1]));
    float3 nn = skin_unit(cof * n, float3(0, 0, 1));
    device MeshVertOut& o = out[P.vertOffset + i];
    o.pos = packed_float3(pos);
    o.nrm = packed_float3(nn);
    if (v.tan.w != 0.0f) {
        float3 tt = skin_unit(L * t, float3(1, 0, 0));
        tt = skin_unit(tt - nn * dot(nn, tt), tt);
        o.tangent = float4(tt, v.tan.w);
    }
}
