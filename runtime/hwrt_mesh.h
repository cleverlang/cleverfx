/* Indexed BLAS inputs, shared shading geometry and texture bindings. */
#pragma once
#include "mesh_loader.h"
#include "decal_atlas.h"
#include "hwrt_mesh_shared.h"
#include "skinning.h"

enum { HWRT_MESH_TYPE = 8 };

typedef struct {
    MTLPackedFloat3 pos, nrm;
    simd_float2 uv;
    simd_float4 tangent;
} MeshVert;

typedef struct {
    uint32_t triOffset, vertOffset;
    int32_t albedoTex, normalTex, roughTex;
    uint32_t flags;
    uint32_t albedo; // packed sRGB RGBA8888 as 0xRRGGBBAA; alpha 0 = no per-instance override
    float texScale;
    uint32_t triangleCount; // host only: the mesh's triangle count (light_tree.h)
} MeshInfo;

typedef struct {
    simd_float3 color;
    float roughness, metallic, normalScale;
    int32_t albedoTex, normalTex, roughTex;
} MeshSurfaceInfo;

_Static_assert(sizeof(MeshVert) == 48 && offsetof(MeshVert, tangent) == 32, "Metal vertex layout");
_Static_assert(sizeof(MeshInfo) == 36, "Metal instance mesh layout");
_Static_assert(sizeof(MeshSurfaceInfo) == 48 && offsetof(MeshSurfaceInfo, roughness) == 16,
               "Metal mesh surface layout");

typedef struct {
    id<MTLBuffer> vertices, triangles, instances, surfaces, arguments;
    NSArray<id<MTLTexture>> *textures;
} MeshGpu;

typedef struct {
    id<MTLDevice> device;
    NSMutableData *vertices, *triangles, *surfaces;
    NSMutableArray<id<MTLTexture>> *textures;
    NSMutableDictionary<id<NSCopying>, NSNumber *> *textureIndices;
} MeshUpload;

static void mesh_error(NSString *path, NSString *reason) {
    fprintf(stderr, "cleverfx-rt: %s: %s\n", path.fileSystemRepresentation, reason.UTF8String);
    exit(1);
}

// A geometry path may end in `#PART`: only triangles whose glTF material name contains PART are
// kept (`#!PART` keeps the others; a leading `*`, as in `#*-leaf`, matches only the end of the name). This lets one asset carry two scene materials, e.g. bark and
// thin-sheet leaves. The fragment stays part of the resolved path, so each part is its own BLAS.
static NSString *mesh_path(NSString *base, NSString *path) {
    // A character's settings ride along as a query (`rig.glb?clip=talk`), a part selector as a
    // fragment (`tree.glb#leaf`): resolve only the file and keep both suffixes. The query may name
    // other files (audio), so the fragment is looked for before it only.
    NSRange query = [path rangeOfString:@"?"];
    NSString *suffix = query.location == NSNotFound ? @"" : [path substringFromIndex:query.location];
    NSString *head = query.location == NSNotFound ? path : [path substringToIndex:query.location];
    NSRange hash = [head rangeOfString:@"#" options:NSBackwardsSearch];
    NSString *fragment = hash.location == NSNotFound ? @"" : [head substringFromIndex:hash.location];
    NSString *file = hash.location == NSNotFound ? head : [head substringToIndex:hash.location];
    NSString *absolute = file.isAbsolutePath ? file : [base stringByAppendingPathComponent:file];
    absolute = absolute.stringByStandardizingPath.stringByResolvingSymlinksInPath;
    absolute = cfx_jail_check(absolute, "mesh");
    return [[absolute stringByAppendingString:fragment] stringByAppendingString:suffix];
}

// Keep the triangles of one material part (see mesh_path). Vertices are left as they are.
static void mesh_select_part(PenMesh *mesh, NSDictionary *json, NSString *path, NSString *part) {
    BOOL invert = [part hasPrefix:@"!"];
    NSString *needle = (invert ? [part substringFromIndex:1] : part).lowercaseString;
    BOOL anchored = [needle hasPrefix:@"*"]; // `#*-leaf`: the name must end with "-leaf"
    if (anchored) needle = [needle substringFromIndex:1];
    if (!needle.length) mesh_error(path, @"empty mesh part after '#'");
    NSArray *materials = pen_glb_array(json[@"materials"]);
    size_t kept = 0;
    for (size_t i = 0; i < mesh->nTris; ++i) {
        uint32_t material = mesh->triMaterial ? mesh->triMaterial[i] : UINT32_MAX;
        NSString *name = material < materials.count ? pen_glb_dict(materials[material])[@"name"] : nil;
        BOOL match = [name isKindOfClass:[NSString class]] &&
            (anchored ? [name.lowercaseString hasSuffix:needle] : [name.lowercaseString containsString:needle]);
        if (match == invert) continue;
        memmove(mesh->idx + kept * 3, mesh->idx + i * 3, 3 * sizeof(uint32_t));
        if (mesh->triMaterial) mesh->triMaterial[kept] = material;
        kept++;
    }
    if (!kept) {
        // Some LODs carry only one of the parts (e.g. leaves without bark). Keep one zero-area
        // triangle, which ray tracing never hits, so the scene's instance list is unchanged.
        static NSMutableSet *warned;
        if (!warned) warned = [NSMutableSet set];
        if (![warned containsObject:path]) {
            [warned addObject:path];
            fprintf(stderr, "cleverfx-rt: %s: no triangles match mesh part '%s' (empty part)\n",
                    path.fileSystemRepresentation, part.UTF8String);
        }
        mesh->idx[0] = mesh->idx[1] = mesh->idx[2] = 0;
        kept = 1;
    }
    mesh->nTris = kept;
}

// A 16-bit key per connected component (triangles sharing vertices). Separately modelled leaves
// are separate components, so a leaf's key is constant across its surface and differs from its
// neighbours' keys: shading uses it for per-leaf variation without seams.
static uint16_t *mesh_component_keys(const PenMesh *mesh) {
    uint32_t *parent = malloc(mesh->nVerts * sizeof(uint32_t));
    uint16_t *keys = malloc(mesh->nTris * sizeof(uint16_t));
    if (!parent || !keys) die("could not allocate mesh component keys");
    for (size_t v = 0; v < mesh->nVerts; ++v) parent[v] = (uint32_t)v;
    #define MESH_FIND(x) ({ uint32_t r_ = (x); while (parent[r_] != r_) { parent[r_] = parent[parent[r_]]; r_ = parent[r_]; } r_; })
    for (size_t i = 0; i < mesh->nTris; ++i) {
        const uint32_t *t = mesh->idx + i * 3;
        uint32_t a = MESH_FIND(t[0]);
        for (int k = 1; k < 3; ++k) {
            uint32_t b = MESH_FIND(t[k]);
            if (a != b) { if (a < b) parent[b] = a; else { parent[a] = b; a = b; } }
        }
    }
    for (size_t i = 0; i < mesh->nTris; ++i) {
        uint32_t h = MESH_FIND(mesh->idx[i * 3]) * 0x9E3779B1u;
        h ^= h >> 15; h *= 0x85EBCA77u; h ^= h >> 13;
        keys[i] = (uint16_t)(h >> 16);
    }
    #undef MESH_FIND
    free(parent);
    return keys;
}

// Four paths per mesh in source order: geometry, albedo, normal, roughness.
static NSArray<NSArray<NSString *> *> *mesh_paths(NSData *exported, size_t offset, NSString *base) {
    const char *bytes = exported.bytes;
    NSMutableArray *assets = [NSMutableArray array];
    while (offset < exported.length) {
        NSMutableArray *paths = [NSMutableArray arrayWithCapacity:4];
        for (int i = 0; i < 4; ++i) {
            const char *start = bytes + offset;
            const char *end = memchr(start, 0, exported.length - offset);
            if (!end) die("invalid mesh path data from scene exporter");
            NSString *path = [[NSString alloc] initWithBytes:start length:end - start encoding:NSUTF8StringEncoding];
            if (!path || (!path.length && i == 0)) die("invalid mesh asset path");
            [paths addObject:path.length ? mesh_path(base, path) : @""];
            offset += (size_t)(end - start) + 1;
        }
        [assets addObject:paths];
    }
    return assets;
}

static int32_t mesh_texture(MeshUpload *upload, NSString *path, NSDictionary *json,
                            NSData *bin, id textureInfo, BOOL srgb, BOOL override) {
    if (!override && !textureInfo) return -1;
    NSDictionary *view = nil;
    size_t imageID = SIZE_MAX;
    if (!override) {
        NSDictionary *info = pen_glb_dict(textureInfo);
        NSDictionary *tex = pen_glb_item(json[@"textures"], info[@"index"]);
        imageID = pen_glb_number(tex[@"source"], SIZE_MAX);
        NSDictionary *image = pen_glb_item(json[@"images"], tex[@"source"]);
        view = pen_glb_item(json[@"bufferViews"], image[@"bufferView"]);
        if (!view || pen_glb_number(view[@"buffer"], SIZE_MAX) != 0 ||
            pen_glb_number(info[@"texCoord"], 0) != 0 || pen_glb_dict(info[@"extensions"])[@"KHR_texture_transform"])
            mesh_error(path, @"expected an embedded glTF image using TEXCOORD_0");
    }
    NSArray *key = override ? @[@(srgb), path] : @[@(srgb), path, @(imageID)];
    NSNumber *cached = upload->textureIndices[key];
    if (cached) return cached.intValue;
    NSUInteger index = upload->textures.count;
    if (index == MESH_TEXTURE_CAPACITY) die("mesh texture limit exceeded");

    CGImageSourceRef source;
    if (override) {
        NSURL *url = [NSURL fileURLWithPath:path];
        source = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
    } else {
        size_t start = pen_glb_number(view[@"byteOffset"], 0);
        size_t length = pen_glb_number(view[@"byteLength"], SIZE_MAX);
        if (start > bin.length || length > bin.length - start) mesh_error(path, @"invalid glTF image range");
        NSData *image = [bin subdataWithRange:NSMakeRange(start, length)];
        source = CGImageSourceCreateWithData((__bridge CFDataRef)image, NULL);
    }
    id<MTLTexture> texture = pen_load_texture_source(upload->device, source, srgb, override);
    if (!texture) mesh_error(path, override ? @"could not load PNG texture" : @"could not decode embedded glTF texture");
    upload->textureIndices[key] = @(index);
    [upload->textures addObject:texture];
    return (int32_t)index;
}

static float mesh_factor(NSString *path, id value, float fallback, BOOL unit) {
    if (!value) return fallback;
    if (![value isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID())
        mesh_error(path, @"expected a numeric glTF material factor");
    float n = [value floatValue];
    if (!isfinite(n) || (unit && (n < 0 || n > 1))) mesh_error(path, @"invalid glTF material factor");
    return n;
}

static uint32_t mesh_surface(MeshUpload *upload, NSString *path, NSDictionary *json,
                             NSData *bin, uint32_t material) {
    MeshSurfaceInfo out = {.color = {1, 1, 1}, .roughness = 1, .metallic = -1, .normalScale = 1,
                           .albedoTex = -1, .normalTex = -1, .roughTex = -1};
    if (json) {
        NSDictionary *entry = material == UINT32_MAX ? nil : pen_glb_item(json[@"materials"], @(material));
        if (!entry && material != UINT32_MAX) mesh_error(path, @"invalid glTF material");
        NSDictionary *pbr = pen_glb_dict(entry[@"pbrMetallicRoughness"]);
        if (pbr[@"baseColorFactor"]) {
            float c[4];
            if (!pen_glb_vector(pbr[@"baseColorFactor"], c, 4) || c[0] < 0 || c[1] < 0 || c[2] < 0 ||
                c[0] > 1 || c[1] > 1 || c[2] > 1) mesh_error(path, @"invalid glTF baseColorFactor");
            out.color = simd_make_float3(c[0], c[1], c[2]);
        }
        out.roughness = mesh_factor(path, pbr[@"roughnessFactor"], 1, YES);
        out.metallic = mesh_factor(path, pbr[@"metallicFactor"], 1, YES);
        out.normalScale = mesh_factor(path, pen_glb_dict(entry[@"normalTexture"])[@"scale"], 1, NO);
        out.albedoTex = mesh_texture(upload, path, json, bin, pbr[@"baseColorTexture"], YES, NO);
        out.normalTex = mesh_texture(upload, path, json, bin, entry[@"normalTexture"], NO, NO);
        out.roughTex = mesh_texture(upload, path, json, bin, pbr[@"metallicRoughnessTexture"], NO, NO);
    }
    uint32_t index = (uint32_t)(upload->surfaces.length / sizeof(out));
    [upload->surfaces appendBytes:&out length:sizeof(out)];
    return index;
}

static simd_float3 mesh_xyz(const float *f) {
    return simd_make_float3(f[0], f[1], f[2]);
}

static MTLPackedFloat3 mesh_pack(simd_float3 v) {
    return MTLPackedFloat3Make(v.x, v.y, v.z);
}

static simd_float3 mesh_up(simd_float3 v) {
    return simd_make_float3(v.x, -v.z, v.y); // glTF +Y up to CleverFX +Z up
}

static void mesh_tangents(const PenMesh *mesh, MeshVert *verts) {
    // Derive a tangent frame from UV gradients when the asset has no tangents.
    simd_float3 (*sums)[2] = calloc(mesh->nVerts, sizeof(*sums));
    if (!sums) die("could not allocate mesh tangent workspace");
    for (size_t i = 0; i < mesh->nTris; ++i) {
        const uint32_t *j = mesh->idx + i * 3;
        simd_float3 p = mesh_xyz(mesh->pos + (size_t)j[0] * 3);
        simd_float3 e1 = mesh_xyz(mesh->pos + (size_t)j[1] * 3) - p;
        simd_float3 e2 = mesh_xyz(mesh->pos + (size_t)j[2] * 3) - p;
        simd_float2 a = verts[j[1]].uv - verts[j[0]].uv;
        simd_float2 b = verts[j[2]].uv - verts[j[0]].uv;
        float det = a.x * b.y - a.y * b.x;
        if (fabsf(det) < 1e-20f) continue;
        float orientation = copysignf(1, det);
        simd_float3 t = (e1 * b.y - e2 * a.y) * orientation;
        simd_float3 bt = (e2 * a.x - e1 * b.x) * orientation;
        for (int k = 0; k < 3; ++k) {
            sums[j[k]][0] += t;
            sums[j[k]][1] += bt;
        }
    }
    for (size_t i = 0; i < mesh->nVerts; ++i) {
        simd_float3 n = mesh_xyz(mesh->nrm + i * 3);
        const float *given = mesh->tangent ? mesh->tangent + i * 4 : NULL;
        BOOL provided = given && given[3] != 0;
        simd_float3 t = provided ? mesh_xyz(given) : sums[i][0];
        t -= n * simd_dot(n, t);
        float len = simd_length(t);
        if (!(len > 1e-20f) || !isfinite(len)) continue;
        t /= len;
        float sign = provided ? given[3] : (simd_dot(simd_cross(n, t), sums[i][1]) < 0 ? 1 : -1); // v grows downwards, the map's green up
        verts[i].tangent = simd_make_float4(t.x, t.y, t.z, sign);
    }
    free(sums);
}

static MTLAccelerationStructureTriangleGeometryDescriptor *mesh_geometry(
    MeshUpload *upload, NSString *path, MeshInfo *info, SkinRig * __strong *rigOut) {
    NSRange queryAt = [path rangeOfString:@"?"];
    SkinRig *rig = nil;
    if (queryAt.location != NSNotFound) {
        rig = skin_rig_begin([path substringToIndex:queryAt.location], [path substringFromIndex:queryAt.location + 1]);
        path = rig->path;
    }
    NSString *ext = path.pathExtension.lowercaseString;
    NSRange hash = [path rangeOfString:@"#" options:NSBackwardsSearch];
    NSString *part = hash.location == NSNotFound ? nil : [path substringFromIndex:hash.location + 1];
    NSString *file = hash.location == NSNotFound ? path : [path substringToIndex:hash.location];
    ext = file.pathExtension.lowercaseString;
    BOOL gltf = [ext isEqualToString:@"glb"];
    BOOL deform = rig && [ext isEqualToString:@"cfxdeform"];
    if (rig && !gltf && !deform)
        mesh_error(path, @"characters (skinned or animated meshes) must be glTF .glb files (or .cfxdeform caches)");
    if (rig && part) mesh_error(path, @"a character cannot also take a '#part' selector");
    PenMesh mesh = {0};
    NSDictionary *json = nil;
    NSData *bin = nil;
    if (deform) deform_open(rig, file, &mesh);
    BOOL loaded = deform ? YES : rig ? pen_load_glb_hooked(file.fileSystemRepresentation, &mesh, &json, &bin, skin_hook, (__bridge void *)rig)
        : gltf ? pen_load_glb_assets(file.fileSystemRepresentation, &mesh, &json, &bin)
        : [ext isEqualToString:@"obj"] && pen_load_obj(file.fileSystemRepresentation, &mesh);
    if (!loaded || !mesh.nTris) mesh_error(path, @"could not load mesh geometry (.obj or .glb)");
    if (part) {
        if (!gltf) mesh_error(path, @"a '#part' selector needs a .glb with named materials");
        mesh_select_part(&mesh, json, path, part);
    }
    if (rig && !deform) skin_rig_finish(rig, json, bin, mesh.nVerts);
    uint16_t *componentKeys = mesh_component_keys(&mesh);

    size_t vertOffset = upload->vertices.length / sizeof(MeshVert);
    size_t triOffset = upload->triangles.length / sizeof(simd_uint4);
    if (vertOffset + mesh.nVerts > UINT32_MAX || triOffset + mesh.nTris > UINT32_MAX)
        mesh_error(path, @"mesh geometry buffer exceeds 32-bit addressing");
    info->vertOffset = (uint32_t)vertOffset;
    info->triOffset = (uint32_t)triOffset;
    [upload->vertices increaseLengthBy:(size_t)mesh.nVerts * sizeof(MeshVert)];
    [upload->triangles increaseLengthBy:(size_t)mesh.nTris * sizeof(simd_uint4)];
    MeshVert *vertices = (MeshVert *)upload->vertices.mutableBytes + vertOffset;
    simd_uint4 *triangles = (simd_uint4 *)upload->triangles.mutableBytes + triOffset;
    for (size_t i = 0; i < mesh.nVerts; ++i) {
        float *p = mesh.pos + i * 3;
        float *n = mesh.nrm + i * 3;
        if (gltf) {
            simd_float3 up = mesh_up(mesh_xyz(p));
            p[0] = up.x; p[1] = up.y; p[2] = up.z;
            up = mesh_up(mesh_xyz(n));
            n[0] = up.x; n[1] = up.y; n[2] = up.z;
            float *tangent = mesh.tangent + i * 4;
            up = mesh_up(mesh_xyz(tangent));
            tangent[0] = up.x; tangent[1] = up.y; tangent[2] = up.z;
        }
        vertices[i].pos = mesh_pack(mesh_xyz(p));
        vertices[i].nrm = mesh_pack(mesh_xyz(n));
        vertices[i].uv = simd_make_float2(mesh.uv[i * 2], mesh.uv[i * 2 + 1]);
    }
    mesh_tangents(&mesh, vertices);
    if (rig) {
        rig->vertOffset = (uint32_t)vertOffset;
        if (!deform) skin_set_tangents(rig, &vertices[0].tangent, sizeof(MeshVert));
        if (rigOut) *rigOut = rig;
    }

    NSUInteger materialCount = pen_glb_array(json[@"materials"]).count;
    if (materialCount >= UINT32_MAX) mesh_error(path, @"too many glTF materials");
    uint32_t *surfaces = malloc((materialCount + 1) * sizeof(*surfaces));
    if (!surfaces) die("could not allocate mesh material indices");
    memset(surfaces, 0xff, (materialCount + 1) * sizeof(*surfaces));
    uint32_t previous = 0, surface = 0;
    for (size_t i = 0; i < mesh.nTris; ++i) {
        uint32_t material = mesh.triMaterial ? mesh.triMaterial[i] : UINT32_MAX;
        if (i == 0 || material != previous) {
            NSUInteger slot = material == UINT32_MAX ? materialCount : material;
            if (surfaces[slot] == UINT32_MAX) surfaces[slot] = mesh_surface(upload, file, json, bin, material);
            surface = surfaces[slot];
            if (surface > 0xFFFFu) mesh_error(path, @"more than 65536 mesh surfaces in one scene");
            previous = material;
        }
        const uint32_t *idx = mesh.idx + i * 3;
        // w: surface index (low 16 bits) | connected-component key (high 16 bits).
        triangles[i] = simd_make_uint4(idx[0], idx[1], idx[2], surface | ((uint32_t)componentKeys[i] << 16));
    }
    free(surfaces);
    free(componentKeys);

    MTLAccelerationStructureTriangleGeometryDescriptor *geo = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    geo.vertexBuffer = [upload->device newBufferWithBytes:mesh.pos length:(size_t)mesh.nVerts * 3 * sizeof(float)
                                                   options:MTLResourceStorageModeShared];
    geo.indexBuffer = [upload->device newBufferWithBytes:mesh.idx length:(size_t)mesh.nTris * 3 * sizeof(uint32_t)
                                                  options:MTLResourceStorageModeShared];
    geo.vertexStride = 3 * sizeof(float);
    geo.indexType = MTLIndexTypeUInt32;
    geo.triangleCount = mesh.nTris;
    geo.opaque = YES;
    pen_mesh_free(&mesh);
    if (!geo.vertexBuffer || !geo.indexBuffer) mesh_error(path, @"could not allocate indexed BLAS buffers");
    return geo;
}

static id<MTLBuffer> mesh_buffer(id<MTLDevice> dev, NSData *data) {
    id<MTLBuffer> buffer = [dev newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared];
    if (!buffer) die("could not allocate HW-RT mesh data");
    return buffer;
}

static MeshGpu mesh_upload(const MeshUpload *upload, id<MTLBuffer> instances) {
    id<MTLDevice> dev = upload->device;
    MeshGpu gpu = {.vertices = mesh_buffer(dev, upload->vertices), .triangles = mesh_buffer(dev, upload->triangles),
                   .surfaces = mesh_buffer(dev, upload->surfaces), .instances = instances, .textures = upload->textures};
    MTLArgumentDescriptor *surfaces = [MTLArgumentDescriptor argumentDescriptor];
    surfaces.dataType = MTLDataTypePointer;
    surfaces.index = 0;
    surfaces.access = MTLArgumentAccessReadOnly;
    MTLArgumentDescriptor *textures = [MTLArgumentDescriptor argumentDescriptor];
    textures.dataType = MTLDataTypeTexture;
    textures.textureType = MTLTextureType2D;
    textures.arrayLength = MESH_TEXTURE_CAPACITY;
    textures.index = 1;
    textures.access = MTLArgumentAccessReadOnly;
    id<MTLArgumentEncoder> encoder = [dev newArgumentEncoderWithArguments:@[surfaces, textures]];
    gpu.arguments = [dev newBufferWithLength:encoder.encodedLength options:MTLResourceStorageModeShared];
    if (!encoder || !gpu.arguments) die("could not allocate mesh texture argument buffer");
    [encoder setArgumentBuffer:gpu.arguments offset:0];
    [encoder setBuffer:gpu.surfaces offset:0 atIndex:0];
    for (NSUInteger i = 0; i < gpu.textures.count; ++i) [encoder setTexture:gpu.textures[i] atIndex:i + 1];
    return gpu;
}

static void mesh_bind(id<MTLComputeCommandEncoder> enc, const MeshGpu *gpu) {
    [enc setBuffer:gpu->vertices offset:0 atIndex:MESH_VERTICES_SLOT];
    [enc setBuffer:gpu->triangles offset:0 atIndex:MESH_TRIANGLES_SLOT];
    [enc setBuffer:gpu->instances offset:0 atIndex:MESH_INSTANCES_SLOT];
    [enc setBuffer:gpu->arguments offset:0 atIndex:MESH_ARGUMENTS_SLOT];
    [enc useResource:gpu->surfaces usage:MTLResourceUsageRead];
    for (id<MTLTexture> texture in gpu->textures) [enc useResource:texture usage:MTLResourceUsageRead];
}

#include "material_maps.h"
