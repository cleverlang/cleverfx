// Included by the mesh variants of the generated hardware kernels.
#include "hwrt_mesh_shared.h"

struct MeshVert {
    packed_float3 pos, nrm;
    float2 uv;
    float4 tangent;
};

struct MeshInfo {
    uint triOffset, vertOffset;
    int albedoTex, normalTex, roughTex;
    uint flags;
    uint albedo; // packed sRGB RGBA8888 as 0xRRGGBBAA; alpha 0 = no per-instance override
    float texScale;
    uint triangleCount;
};

static float3 mesh_albedo(uint packed) {
    float3 c = float3(packed >> 24, (packed >> 16) & 0xffu, (packed >> 8) & 0xffu) * (1.0f / 255.0f);
    return select(pow((c + 0.055f) * (1.0f / 1.055f), 2.4f), c * (1.0f / 12.92f), c <= 0.04045f);
}

struct MeshSurfaceInfo {
    float3 color;
    float roughness, metallic, normalScale;
    int albedoTex, normalTex, roughTex;
};

struct MeshArguments {
    device const MeshSurfaceInfo* surfaces [[id(0)]];
    array<texture2d<float>, MESH_TEXTURE_CAPACITY> textures [[id(1)]];
};

#define HWRT_MESH_KERNEL_ARGS \
    device const MeshVert* meshVerts [[buffer(MESH_VERTICES_SLOT)]], \
    device const uint4* meshTris [[buffer(MESH_TRIANGLES_SLOT)]], \
    device const MeshInfo* meshInstances [[buffer(MESH_INSTANCES_SLOT)]], \
    constant MeshArguments& meshArgs [[buffer(MESH_ARGUMENTS_SLOT)]],
#define HWRT_MESH_CONTEXT tlas, instances, meshVerts, meshTris, meshInstances, &meshArgs
struct HwRtCtx {
    instance_acceleration_structure tlas;
    device const HwRtInstance* instances;
    device const MeshVert* meshVerts;
    device const uint4* meshTris;
    device const MeshInfo* meshInstances;
    constant MeshArguments* meshArgs;
    thread uint* lastInstance; // gbuf only: TLAS instance of the most recent closest hit
};

struct MeshSurface {
    float3 geom, normal, color;
    float roughness, metallic;
    float leaf; // per-component key in [0, 1): constant over one modelled leaf
};

static float3 mesh_unit(float3 v, float3 fallback) {
    float lengthSq = dot(v, v);
    return lengthSq > 1e-30f ? v * rsqrt(lengthSq) : fallback;
}

// One map sampled with up to three projections; the UV path passes weights (1, 0, 0).
static float4 mesh_sample3(texture2d<float> t, float2 uvX, float2 uvY, float2 uvZ, float3 blend) {
    constexpr sampler linearSampler(coord::normalized, address::repeat, filter::linear);
    float4 c = t.sample(linearSampler, uvX, level(0));
    if (blend.y == 0.0f && blend.z == 0.0f) return c;
    c *= blend.x;
    if (blend.y > 0.0f) c += t.sample(linearSampler, uvY, level(0)) * blend.y;
    if (blend.z > 0.0f) c += t.sample(linearSampler, uvZ, level(0)) * blend.z;
    return c;
}

// The G-buffer kernel (cleverfx_gbuf_mesh, built with -DMESH_SURFACE_NOINLINE=1) keeps this a real
// call: inlined into that kernel, the textured paths made the GPU compiler corrupt unrelated outputs
// (depth, motion vectors) for some SIMD groups, so identical inputs gave different G-buffers.
#if MESH_SURFACE_NOINLINE
__attribute__((noinline))
#endif
static MeshSurface mesh_surface(thread const HwRtCtx& hw, uint instance, uint triangle, float2 bary,
                                float3x3 normalMatrix) {
    device const MeshInfo& info = hw.meshInstances[instance];
    if (!(info.flags & MESH_INSTANCE)) return {float3(0), float3(0), float3(1), -1.0f, -1.0f};

    uint4 ids = hw.meshTris[info.triOffset + triangle];
    device const MeshVert* verts = hw.meshVerts + info.vertOffset;
    device const MeshVert& a = verts[ids.x];
    device const MeshVert& b = verts[ids.y];
    device const MeshVert& c = verts[ids.z];
    device const MeshSurfaceInfo& surface = hw.meshArgs->surfaces[ids.w & 0xFFFFu];
    float leafKey = float(ids.w >> 16) * (1.0f / 65536.0f);
    float w = 1.0f - bary.x - bary.y;
    float3 geom = mesh_unit(cross(float3(b.pos) - float3(a.pos), float3(c.pos) - float3(a.pos)), float3(a.nrm));
    float3 n = geom;
    if (info.flags & MESH_SMOOTH) {
        n = mesh_unit(w * float3(a.nrm) + bary.x * float3(b.nrm) + bary.y * float3(c.nrm), geom);
        if (dot(n, geom) < 0.0f) n = -n;
    }

    int albedoTex = info.albedoTex < 0 ? surface.albedoTex : info.albedoTex;
    int normalTex = info.normalTex < 0 ? surface.normalTex : info.normalTex;
    int roughTex = info.roughTex < 0 ? surface.roughTex : info.roughTex;
    float texScale = info.texScale;
    if (!(texScale > 0.0f)) texScale = 1.0f;
    float3 color = surface.color;
    if (info.albedo & 0xffu) color *= mesh_albedo(info.albedo);
    float rough = surface.roughness, metal = surface.metallic;
    float3 worldGeom = mesh_unit(normalMatrix * geom, float3(0, 0, 1));
    if (albedoTex < 0 && normalTex < 0 && roughTex < 0)
        return {worldGeom, mesh_unit(normalMatrix * n, worldGeom), color, rough, metal, leafKey};

    // One sampling site per map for both projections: UV mapping is the triplanar blend with
    // weights (1, 0, 0).
    bool triplanar = (info.flags & MESH_TRIPLANAR) != 0u;
    bool worldTriplanar = false;
    float3 pn = n, pg = geom;
    float3 blend = float3(1.0f, 0.0f, 0.0f), axisSign = float3(1.0f);
    float2 uvX = (w * a.uv + bary.x * b.uv + bary.y * c.uv) * texScale, uvY = uvX, uvZ = uvX;
    if (triplanar) {
        // Triplanar: three planar projections blended by pow(|n|, 4), in world space for static
        // geometry (no UV stretching on steep faces) or in object space for take bodies.
        float3 p = w * float3(a.pos) + bary.x * float3(b.pos) + bary.y * float3(c.pos);
        if (!(info.flags & MESH_OBJECT_SPACE)) {
            device const HwRtInstance& inst = hw.instances[instance];
            float3x3 inv(inst.inverse[0], inst.inverse[1], inst.inverse[2]);
            float3 x = cross(inv[1], inv[2]), y = cross(inv[2], inv[0]), z = cross(inv[0], inv[1]);
            float det = dot(inv[0], x);
            if (abs(det) > 1e-20f) {
                float3x3 toWorld = transpose(float3x3(x, y, z)) * (1.0f / det);
                p = toWorld * (p - inst.inverse[3]); // inverse = (M^-1 | -M^-1 T): p_world = M (p - col3)
                pn = mesh_unit(normalMatrix * n, worldGeom);
                pg = worldGeom;
                worldTriplanar = true;
            }
        }
        p *= texScale;
        blend = pow(abs(pn), 4.0f);
        blend /= max(blend.x + blend.y + blend.z, 1e-8f);
        axisSign = select(float3(-1.0f), float3(1.0f), pn >= 0.0f);
        uvX = float2(p.z, p.y) * float2(axisSign.x, 1.0f);
        uvY = float2(p.x, p.z) * float2(axisSign.y, 1.0f);
        uvZ = float2(p.x, p.y) * float2(-axisSign.z, 1.0f);
    }
    if (albedoTex >= 0) color *= mesh_sample3(hw.meshArgs->textures[albedoTex], uvX, uvY, uvZ, blend).rgb;
    if (roughTex >= 0) {
        float3 mr = mesh_sample3(hw.meshArgs->textures[roughTex], uvX, uvY, uvZ, blend).rgb;
        if (info.flags & MESH_ROUGH_RED) rough *= mr.r;
        else { rough *= mr.g; metal *= mr.b; }
    }
    if (normalTex >= 0) {
        texture2d<float> t = hw.meshArgs->textures[normalTex];
        float strength = info.normalTex < 0 ? surface.normalScale : 1.0f;
        if (triplanar) {
            // Whiteout-blended triplanar normal mapping (tangent frames from the projection axes).
            constexpr sampler linearSampler(coord::normalized, address::repeat, filter::linear);
            float3 tX = t.sample(linearSampler, uvX, level(0)).xyz * 2.0f - 1.0f;
            float3 tY = t.sample(linearSampler, uvY, level(0)).xyz * 2.0f - 1.0f;
            float3 tZ = t.sample(linearSampler, uvZ, level(0)).xyz * 2.0f - 1.0f;
            tX.xy *= strength; tY.xy *= strength; tZ.xy *= strength;
            tX.x *= axisSign.x; tY.x *= axisSign.y; tZ.x *= -axisSign.z;
            float3 an = abs(pn);
            tX = float3(tX.xy + float2(pn.z, pn.y), abs(tX.z) * an.x);
            tY = float3(tY.xy + float2(pn.x, pn.z), abs(tY.z) * an.y);
            tZ = float3(tZ.xy + float2(pn.x, pn.y), abs(tZ.z) * an.z);
            tX.z *= axisSign.x; tY.z *= axisSign.y; tZ.z *= axisSign.z;
            float3 mapped = mesh_unit(float3(tX.z, tX.y, tX.x) * blend.x + float3(tY.x, tY.z, tY.y) * blend.y +
                                      tZ * blend.z, pn);
            if (dot(mapped, pg) > 0.0f) pn = mapped;
        } else {
            float4 tangent = w * a.tangent + bary.x * b.tangent + bary.y * c.tangent;
            if (abs(tangent.w) <= 1e-5f) {
                // No authored tangents (take parts, OBJ): the triangle's own UV frame.
                float3 e1 = float3(b.pos) - float3(a.pos), e2 = float3(c.pos) - float3(a.pos);
                float2 d1 = b.uv - a.uv, d2 = c.uv - a.uv;
                float r = d1.x * d2.y - d2.x * d1.y;
                if (abs(r) > 1e-12f) {
                    float3 tu = (e1 * d2.y - e2 * d1.y) / r, tv = (e2 * d1.x - e1 * d2.x) / r;
                    tangent = float4(tu, dot(cross(n, tu), tv) < 0.0f ? -1.0f : 1.0f);
                }
            }
            float3 tg = mesh_unit(tangent.xyz - n * dot(n, tangent.xyz), float3(0));
            if (abs(tangent.w) > 1e-5f && dot(tg, tg) > 0.0f) {
                float3 bitangent = (tangent.w < 0.0f ? -1.0f : 1.0f) * cross(n, tg);
                float3 map = mesh_sample3(t, uvX, uvY, uvZ, blend).xyz * 2.0f - 1.0f;
                map.xy *= strength;
                float3 mapped = mesh_unit(tg * map.x + bitangent * map.y + n * map.z, n);
                if (dot(mapped, geom) > 0.0f) pn = mapped;
            }
        }
    }
    if (worldTriplanar) return {worldGeom, pn, color, rough, metal, leafKey};
    // The complete local normal frame follows the inverse transpose, including
    // nonuniform scales and reflected instances.
    return {worldGeom, mesh_unit(normalMatrix * pn, worldGeom), color, rough, metal, leafKey};
}

static MeshSurface mesh_surface(thread const HwRtCtx& hw, uint instance, uint triangle, float2 bary) {
    return mesh_surface(hw, instance, triangle, bary, hw.instances[instance].normal);
}

static void mesh_write_hit(thread uint* hit, MeshSurface surface) {
    hwrt_write3(hit + 2, surface.geom);
    hwrt_write3(hit + 5, surface.normal);
    hwrt_write3(hit + 8, surface.color);
    hit[11] = as_type<uint>(surface.roughness);
    hit[12] = as_type<uint>(surface.metallic);
    hit[13] = as_type<uint>(surface.leaf);
}

static float3 mesh_face_normal(MeshSurface surface, float3 orientedGeom, float3 ray) {
    float3 n = dot(orientedGeom, surface.geom) < 0.0f ? -surface.normal : surface.normal;
    return dot(n, ray) < 0.0f && dot(n, orientedGeom) > 0.0f ? n : orientedGeom;
}
