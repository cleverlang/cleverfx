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
    uint reserved;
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

    float2 uv = w * a.uv + bary.x * b.uv + bary.y * c.uv;
    constexpr sampler linearSampler(coord::normalized, address::repeat, filter::linear);
    int albedoTex = info.albedoTex < 0 ? surface.albedoTex : info.albedoTex;
    int normalTex = info.normalTex < 0 ? surface.normalTex : info.normalTex;
    int roughTex = info.roughTex < 0 ? surface.roughTex : info.roughTex;
    float3 color = surface.color;
    if (info.albedo & 0xffu) color *= mesh_albedo(info.albedo);
    float rough = surface.roughness, metal = surface.metallic;
    if (albedoTex >= 0) color *= hw.meshArgs->textures[albedoTex].sample(linearSampler, uv, level(0)).rgb;
    if (roughTex >= 0) {
        float3 mr = hw.meshArgs->textures[roughTex].sample(linearSampler, uv, level(0)).rgb;
        if (info.flags & MESH_ROUGH_RED) rough *= mr.r;
        else { rough *= mr.g; metal *= mr.b; }
    }
    if (normalTex >= 0) {
        float4 tangent = w * a.tangent + bary.x * b.tangent + bary.y * c.tangent;
        float3 t = mesh_unit(tangent.xyz - n * dot(n, tangent.xyz), float3(0));
        if (abs(tangent.w) > 1e-5f && dot(t, t) > 0.0f) {
            float3 bitangent = (tangent.w < 0.0f ? -1.0f : 1.0f) * cross(n, t);
            float3 map = hw.meshArgs->textures[normalTex].sample(linearSampler, uv, level(0)).xyz * 2.0f - 1.0f;
            map.xy *= info.normalTex < 0 ? surface.normalScale : 1.0f;
            float3 mapped = mesh_unit(t * map.x + bitangent * map.y + n * map.z, n);
            if (dot(mapped, geom) > 0.0f) n = mapped;
        }
    }
    // The complete local normal frame follows the inverse transpose, including
    // nonuniform scales and reflected instances.
    geom = mesh_unit(normalMatrix * geom, float3(0, 0, 1));
    return {geom, mesh_unit(normalMatrix * n, geom), color, rough, metal, leafKey};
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
