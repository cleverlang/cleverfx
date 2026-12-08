#ifndef PEN_MESH_LOADER_H
#define PEN_MESH_LOADER_H

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <simd/simd.h>
#endif

/*
 * Positions/normals are packed xyz floats, UVs are packed uv floats with (0,0)
 * at the top left, and each triangle is three counterclockwise uint32_t indices.
 * Pass an empty output. Functions return 1 on success and leave it empty on
 * failure. Release a successful result with pen_mesh_free before reusing it.
 * OBJ and the generators are C. GLB is available when compiling as Objective-C.
 */
typedef struct {
    float *pos, *nrm, *uv;
    uint32_t *idx;
    uint32_t nVerts, nTris;
    float *tangent;           // Optional glTF xyz tangent and handedness, w=0 when absent.
    uint32_t *triMaterial;    // Optional glTF material ordinal, UINT32_MAX for the default.
} PenMesh;

static inline void pen_mesh_free(PenMesh *mesh) {
    free(mesh->pos);
    free(mesh->nrm);
    free(mesh->uv);
    free(mesh->idx);
    free(mesh->tangent);
    free(mesh->triMaterial);
    memset(mesh, 0, sizeof(*mesh));
}

struct PenMeshBuilder;
// Optional per-primitive observer for skinned loads: called after a primitive's vertices are appended.
typedef int (*PenGlbPrimitiveHook)(void *context, const struct PenMeshBuilder *builder, const void *root,
                                   const void *buffer, const void *primitive, size_t node,
                                   uint32_t firstVertex, uint32_t vertexCount);

typedef struct PenMeshBuilder {
    PenMesh mesh;
    size_t vertexCapacity, triangleCapacity, tangentCapacity, materialCapacity;
    // Skin-aware loads only (all zero for static meshes): skinned nodes keep bind-space vertices.
    PenGlbPrimitiveHook hook;
    void *hookContext;
    size_t node;
} PenMeshBuilder;

static inline void *pen_mesh_grow(void *ptr, size_t *capacity, size_t count, size_t stride) {
    if (count <= *capacity) return ptr;
    if (count > SIZE_MAX / stride) return NULL;
    size_t next = *capacity ? *capacity : 32;
    while (next < count && next <= SIZE_MAX / stride / 2) next *= 2;
    if (next < count || next > SIZE_MAX / stride) next = count;
    void *grown = realloc(ptr, next * stride);
    if (grown) *capacity = next;
    return grown;
}

static inline int pen_mesh_reserve_vertices(PenMeshBuilder *b, size_t count) {
    if (count <= b->vertexCapacity) return 1;
    if (count > UINT32_MAX) return 0;
    size_t capacity = b->vertexCapacity;
    float *positions = pen_mesh_grow(b->mesh.pos, &capacity, count, 3 * sizeof(float));
    if (!positions) return 0;
    b->mesh.pos = positions;
    size_t oldCapacity = b->vertexCapacity;
    float *normals = pen_mesh_grow(b->mesh.nrm, &oldCapacity, count, 3 * sizeof(float));
    if (!normals) return 0;
    b->mesh.nrm = normals;
    oldCapacity = b->vertexCapacity;
    float *uvs = pen_mesh_grow(b->mesh.uv, &oldCapacity, count, 2 * sizeof(float));
    if (!uvs) return 0;
    b->mesh.uv = uvs;
    b->vertexCapacity = capacity;
    return 1;
}

static inline int pen_mesh_reserve_triangles(PenMeshBuilder *b, size_t count) {
    if (count > UINT32_MAX) return 0;
    if (count <= b->triangleCapacity) return 1;
    uint32_t *indices = pen_mesh_grow(b->mesh.idx, &b->triangleCapacity, count, 3 * sizeof(uint32_t));
    if (!indices) return 0;
    b->mesh.idx = indices;
    return 1;
}

static inline void pen_mesh_write_tri(PenMesh *mesh, uint32_t a, uint32_t b, uint32_t c) {
    uint32_t *i = mesh->idx + (size_t)mesh->nTris++ * 3;
    i[0] = a;
    i[1] = b;
    i[2] = c;
}

static inline uint32_t pen_mesh_write_vertex(PenMesh *mesh, const float *p, const float *n,
                                             float u, float v) {
    uint32_t i = mesh->nVerts++;
    memcpy(mesh->pos + (size_t)i * 3, p, 3 * sizeof(float));
    memcpy(mesh->nrm + (size_t)i * 3, n, 3 * sizeof(float));
    mesh->uv[(size_t)i * 2] = u;
    mesh->uv[(size_t)i * 2 + 1] = v;
    return i;
}

static inline void pen_mesh_face_normal(const PenMesh *mesh, const uint32_t *idx, double n[3]) {
    const float *a = mesh->pos + (size_t)idx[0] * 3;
    const float *b = mesh->pos + (size_t)idx[1] * 3;
    const float *c = mesh->pos + (size_t)idx[2] * 3;
    double s[3], t[3];
    for (int k = 0; k < 3; ++k) {
        s[k] = (double)b[k] - a[k];
        t[k] = (double)c[k] - a[k];
    }
    n[0] = s[1] * t[2] - s[2] * t[1];
    n[1] = s[2] * t[0] - s[0] * t[2];
    n[2] = s[0] * t[1] - s[1] * t[0];
}

static inline void pen_mesh_normalize(float out[3], double x, double y, double z) {
    double length = hypot(hypot(x, y), z);
    out[0] = length ? (float)(x / length) : 0;
    out[1] = length ? (float)(y / length) : 0;
    out[2] = length ? (float)(z / length) : 1;
}

typedef struct {
    float p[3];
    double normal[3];
    uint32_t first;
} PenObjPosition;

typedef struct {
    uint32_t p, t, n, next;
} PenObjVertex;

static inline char *pen_obj_space(char *p) {
    while (isspace((unsigned char)*p)) ++p;
    return p;
}

static inline int pen_obj_float(char **p, float *value) {
    char *start = pen_obj_space(*p), *end;
    *value = strtof(start, &end);
    if (end == start || !isfinite(*value) || (*end && !isspace((unsigned char)*end))) return 0;
    *p = end;
    return 1;
}

static inline int pen_obj_index(char **p, size_t count, uint32_t *index) {
    char *end;
    errno = 0;
    long long value = strtoll(*p, &end, 10);
    if (end == *p || errno == ERANGE || !value ||
        value < -(long long)count || value > (long long)count) return 0;
    *index = (uint32_t)(value < 0 ? (long long)count + value : value - 1);
    *p = end;
    return 1;
}

static inline int pen_obj_corner(char *token, size_t np, size_t nt, size_t nn, PenObjVertex *key) {
    key->t = key->n = UINT32_MAX;
    if (!pen_obj_index(&token, np, &key->p)) return 0;
    if (*token == '/') {
        ++token;
        if (*token != '/' && !pen_obj_index(&token, nt, &key->t)) return 0;
        if (*token == '/') {
            ++token;
            if (!pen_obj_index(&token, nn, &key->n)) return 0;
        }
    }
    return !*token;
}

static inline int pen_load_obj(const char *path, PenMesh *out) {
    if (!path || !out) return 0;
    FILE *file = fopen(path, "r");
    if (!file) return 0;

    PenMeshBuilder b = {0};
    PenObjPosition *positions = NULL;
    PenObjVertex *vertices = NULL;
    float (*uvs)[2] = NULL, (*normals)[3] = NULL;
    size_t np = 0, nt = 0, nn = 0, pc = 0, tc = 0, nc = 0, vc = 0;
    char *line = NULL;
    size_t lineCapacity = 0;
    int ok = 0;

    while (getline(&line, &lineCapacity, file) >= 0) {
        char *comment = strchr(line, '#');
        if (comment) *comment = 0;
        char *kind = pen_obj_space(line), *p = kind;
        while (*p && !isspace((unsigned char)*p)) ++p;
        if (!*p) continue;
        *p++ = 0;
        if (strcmp(kind, "v") == 0) {
            if (np == UINT32_MAX) goto done;
            PenObjPosition *grown = pen_mesh_grow(positions, &pc, np + 1, sizeof(*positions));
            if (!grown) goto done;
            positions = grown;
            PenObjPosition *v = &positions[np++];
            memset(v, 0, sizeof(*v));
            for (int k = 0; k < 3; ++k)
                if (!pen_obj_float(&p, &v->p[k])) goto done;
        } else if (strcmp(kind, "vt") == 0) {
            if (nt == UINT32_MAX) goto done;
            void *grown = pen_mesh_grow(uvs, &tc, nt + 1, sizeof(*uvs));
            if (!grown) goto done;
            uvs = grown;
            float v = 0;
            if (!pen_obj_float(&p, &uvs[nt][0])) goto done;
            if (*pen_obj_space(p) && !pen_obj_float(&p, &v)) goto done;
            uvs[nt++][1] = 1.0f - v;
        } else if (strcmp(kind, "vn") == 0) {
            if (nn == UINT32_MAX) goto done;
            void *grown = pen_mesh_grow(normals, &nc, nn + 1, sizeof(*normals));
            if (!grown) goto done;
            normals = grown;
            float xyz[3];
            for (int k = 0; k < 3; ++k)
                if (!pen_obj_float(&p, &xyz[k])) goto done;
            pen_mesh_normalize(normals[nn++], xyz[0], xyz[1], xyz[2]);
        } else if (strcmp(kind, "f") == 0) {
            size_t corners = 0;
            uint32_t first = 0, prev = 0;
            for (p = pen_obj_space(p); *p; p = pen_obj_space(p)) {
                char *token = p;
                while (*p && !isspace((unsigned char)*p)) ++p;
                if (*p) *p++ = 0;
                PenObjVertex key = {0};
                if (!pen_obj_corner(token, np, nt, nn, &key)) goto done;
                PenObjPosition *pos = &positions[key.p];

                // A position usually has only a few UV/normal variants.
                uint32_t link = pos->first;
                while (link && (vertices[link - 1].t != key.t || vertices[link - 1].n != key.n)) {
                    link = vertices[link - 1].next;
                }
                uint32_t i;
                if (link) {
                    i = link - 1;
                } else {
                    size_t count = (size_t)b.mesh.nVerts + 1;
                    if (!pen_mesh_reserve_vertices(&b, count)) goto done;
                    PenObjVertex *grown = pen_mesh_grow(vertices, &vc, count, sizeof(*vertices));
                    if (!grown) goto done;
                    vertices = grown;
                    const float zero[3] = {0};
                    i = pen_mesh_write_vertex(&b.mesh, pos->p, key.n == UINT32_MAX ? zero : normals[key.n],
                                              key.t == UINT32_MAX ? 0 : uvs[key.t][0],
                                              key.t == UINT32_MAX ? 0 : uvs[key.t][1]);
                    key.next = pos->first;
                    vertices[i] = key;
                    pos->first = i + 1;
                }
                if (corners == 0) first = i;
                if (corners >= 2) {
                    if (!pen_mesh_reserve_triangles(&b, (size_t)b.mesh.nTris + 1)) goto done;
                    pen_mesh_write_tri(&b.mesh, first, prev, i);
                }
                prev = i;
                ++corners;
            }
            if (corners < 3) goto done;
        }
    }
    if (!feof(file) || ferror(file) || !b.mesh.nTris) goto done;

    // Accumulate by position so missing normals stay continuous across UV seams.
    for (size_t t = 0; t < b.mesh.nTris; ++t) {
        const uint32_t *i = b.mesh.idx + t * 3;
        double n[3];
        pen_mesh_face_normal(&b.mesh, i, n);
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k)
                positions[vertices[i[j]].p].normal[k] += n[k];
    }
    for (size_t i = 0; i < b.mesh.nVerts; ++i) {
        if (vertices[i].n == UINT32_MAX) {
            const double *n = positions[vertices[i].p].normal;
            pen_mesh_normalize(b.mesh.nrm + i * 3, n[0], n[1], n[2]);
        }
    }
    *out = b.mesh;
    ok = 1;

done:
    if (!ok) pen_mesh_free(&b.mesh);
    free(line);
    free(positions);
    free(vertices);
    free(uvs);
    free(normals);
    fclose(file);
    return ok;
}

#ifdef __OBJC__
typedef struct {
    const uint8_t *data, *sparseIndices, *sparseValues;
    size_t count, stride, componentSize, elementSize;
    size_t sparseCount, sparseComponentSize, sparseCursor;
    unsigned componentType;
} PenGlbAccessor;

typedef struct {
    const uint8_t *bin;
    size_t binSize;
} PenGlbBuffer;

static inline uint32_t pen_glb_uint(const uint8_t *p, size_t width) {
    uint32_t value = 0;
    for (size_t i = 0; i < width; ++i) value |= (uint32_t)p[i] << (8 * i);
    return value;
}

static inline float pen_glb_float(const uint8_t *p) {
    uint32_t bits = pen_glb_uint(p, 4);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline NSDictionary *pen_glb_dict(id value) {
    return [value isKindOfClass:[NSDictionary class]] ? value : nil;
}

static inline NSArray *pen_glb_array(id value) {
    return [value isKindOfClass:[NSArray class]] ? value : nil;
}

static inline size_t pen_glb_number(id value, size_t missing) {
    if (!value) return missing;
    if (![value isKindOfClass:[NSNumber class]] ||
        CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) return SIZE_MAX;
    double n = [value doubleValue];
    return n >= 0 && n <= UINT32_MAX && n == floor(n) ? (size_t)n : SIZE_MAX;
}

static inline NSDictionary *pen_glb_item(id list, id key) {
    NSArray *items = pen_glb_array(list);
    size_t i = pen_glb_number(key, SIZE_MAX);
    return i < items.count ? pen_glb_dict(items[i]) : nil;
}

static inline size_t pen_glb_component_size(unsigned type) {
    switch (type) {
        case 5121: return 1; // UNSIGNED_BYTE
        case 5123: return 2; // UNSIGNED_SHORT
        case 5125: // UNSIGNED_INT
        case 5126: return 4; // FLOAT
        default: return 0;
    }
}

static inline const uint8_t *pen_glb_view(NSDictionary *root, PenGlbBuffer buffer, id viewID,
                                          size_t offset, size_t count, size_t elementSize,
                                          size_t *stride, int interleaved) {
    NSDictionary *view = pen_glb_item(root[@"bufferViews"], viewID);
    if (!view || pen_glb_number(view[@"buffer"], SIZE_MAX) != 0 ||
        pen_glb_dict(view[@"extensions"])[@"EXT_meshopt_compression"]) return NULL;
    size_t start = pen_glb_number(view[@"byteOffset"], 0);
    size_t length = pen_glb_number(view[@"byteLength"], SIZE_MAX);
    if (start > buffer.binSize || length > buffer.binSize - start || offset > length) return NULL;
    *stride = pen_glb_number(view[@"byteStride"], elementSize);
    if (view[@"byteStride"] && (!interleaved || *stride < 4 || *stride > 252 || *stride % 4))
        return NULL;
    if (*stride < elementSize || elementSize > length - offset ||
        count - 1 > (length - offset - elementSize) / *stride) return NULL;
    return buffer.bin + start + offset;
}

static inline int pen_glb_accessor(NSDictionary *root, PenGlbBuffer buffer, id accessorID,
                                   unsigned components, int uv, PenGlbAccessor *out) {
    NSDictionary *a = pen_glb_item(root[@"accessors"], accessorID);
    NSString *type = components == 4 ? @"VEC4" : components == 3 ? @"VEC3" :
                     components == 2 ? @"VEC2" : @"SCALAR";
    if (!a || ![a[@"type"] isEqual:type]) return 0;
    size_t count = pen_glb_number(a[@"count"], 0);
    size_t component = pen_glb_number(a[@"componentType"], SIZE_MAX);
    id normalized = a[@"normalized"];
    if (normalized && CFGetTypeID((__bridge CFTypeRef)normalized) != CFBooleanGetTypeID()) return 0;
    int isNormalized = [normalized boolValue];
    if (components == 1) {
        if (isNormalized || (component != 5121 && component != 5123 && component != 5125)) return 0;
    } else if (component == 5126) {
        if (isNormalized) return 0;
    } else if (!uv || !isNormalized || (component != 5121 && component != 5123)) {
        return 0;
    }
    if (!count || count == SIZE_MAX) return 0;
    out->count = count;
    out->componentType = (unsigned)component;
    out->componentSize = pen_glb_component_size((unsigned)component);
    out->elementSize = components * out->componentSize;
    size_t offset = pen_glb_number(a[@"byteOffset"], 0);
    if (a[@"bufferView"]) {
        out->data = pen_glb_view(root, buffer, a[@"bufferView"], offset, count, out->elementSize,
                                 &out->stride, components != 1);
        if (!out->data || offset % out->componentSize) return 0;
    } else if (offset != 0) {
        return 0;
    }

    id sparseValue = a[@"sparse"];
    if (sparseValue) {
        NSDictionary *sparse = pen_glb_dict(sparseValue);
        NSDictionary *indices = pen_glb_dict(sparse[@"indices"]);
        NSDictionary *values = pen_glb_dict(sparse[@"values"]);
        size_t n = pen_glb_number(sparse[@"count"], 0);
        size_t indexType = pen_glb_number(indices[@"componentType"], SIZE_MAX);
        if (!n || n > count || (indexType != 5121 && indexType != 5123 && indexType != 5125))
            return 0;
        size_t unusedStride;
        out->sparseCount = n;
        out->sparseComponentSize = pen_glb_component_size((unsigned)indexType);
        out->sparseIndices = pen_glb_view(root, buffer, indices[@"bufferView"],
                                          pen_glb_number(indices[@"byteOffset"], 0), n,
                                          out->sparseComponentSize, &unusedStride, 0);
        out->sparseValues = pen_glb_view(root, buffer, values[@"bufferView"],
                                         pen_glb_number(values[@"byteOffset"], 0), n,
                                         out->elementSize, &unusedStride, 0);
        if (!out->sparseIndices || !out->sparseValues) return 0;
        uint32_t previous = 0;
        for (size_t i = 0; i < n; ++i) {
            size_t width = out->sparseComponentSize;
            uint32_t index = pen_glb_uint(out->sparseIndices + i * width, width);
            if (index >= count || (i && index <= previous)) return 0;
            previous = index;
        }
    }
    return 1;
}

// Accessors are consumed in ascending element order, including sparse overrides.
static inline const uint8_t *pen_glb_element(PenGlbAccessor *a, size_t i) {
    static const uint8_t zero[12] = {0};
    if (a->sparseCursor < a->sparseCount) {
        size_t width = a->sparseComponentSize;
        uint32_t index = pen_glb_uint(a->sparseIndices + a->sparseCursor * width, width);
        if (i == index) return a->sparseValues + a->elementSize * a->sparseCursor++;
    }
    return a->data ? a->data + i * a->stride : zero;
}

static inline simd_float3 pen_glb_vec3(PenGlbAccessor *a, size_t i) {
    const uint8_t *p = pen_glb_element(a, i);
    return (simd_float3){pen_glb_float(p), pen_glb_float(p + 4), pen_glb_float(p + 8)};
}

static inline float pen_glb_uv_component(PenGlbAccessor a, const uint8_t *p) {
    if (a.componentType == 5126) return pen_glb_float(p);
    return (float)pen_glb_uint(p, a.componentSize) / (a.componentType == 5121 ? 255.0f : 65535.0f);
}

static inline int pen_glb_generate_normals(PenMesh *mesh, uint32_t firstVertex, uint32_t firstTri) {
    size_t count = mesh->nVerts - firstVertex;
    if (count > SIZE_MAX / sizeof(double[3])) return 0;
    double (*sums)[3] = calloc(count, sizeof(*sums));
    if (!sums) return 0;
    for (size_t t = firstTri; t < mesh->nTris; ++t) {
        const uint32_t *i = mesh->idx + t * 3;
        double n[3];
        pen_mesh_face_normal(mesh, i, n);
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k)
                sums[i[j] - firstVertex][k] += n[k];
    }
    for (size_t i = 0; i < count; ++i)
        pen_mesh_normalize(mesh->nrm + (firstVertex + i) * 3, sums[i][0], sums[i][1], sums[i][2]);
    free(sums);
    return 1;
}

static inline int pen_glb_primitive(NSDictionary *root, PenGlbBuffer buffer, NSDictionary *primitive,
                                    simd_float4x4 world, PenMeshBuilder *b) {
    size_t mode = pen_glb_number(primitive[@"mode"], 4);
    if (mode <= 3) return 1; // Points and lines have no triangle representation.
    if (mode > 6 || pen_glb_dict(primitive[@"extensions"])[@"KHR_draco_mesh_compression"]) return 0;
    NSDictionary *attr = pen_glb_dict(primitive[@"attributes"]);
    PenGlbAccessor pos = {0}, nrm = {0}, uv = {0}, idx = {0}, tangent = {0};
    if (!pen_glb_accessor(root, buffer, attr[@"POSITION"], 3, 0, &pos)) return 0;
    if (attr[@"NORMAL"] && (!pen_glb_accessor(root, buffer, attr[@"NORMAL"], 3, 0, &nrm) ||
                            nrm.count != pos.count)) return 0;
    if (attr[@"TEXCOORD_0"] && (!pen_glb_accessor(root, buffer, attr[@"TEXCOORD_0"], 2, 1, &uv) ||
                                uv.count != pos.count)) return 0;
    if (attr[@"TANGENT"] && (!pen_glb_accessor(root, buffer, attr[@"TANGENT"], 4, 0, &tangent) ||
                             tangent.count != pos.count)) return 0;
    if (primitive[@"indices"] && !pen_glb_accessor(root, buffer, primitive[@"indices"], 1, 0, &idx))
        return 0;
    size_t count = idx.count ? idx.count : pos.count;
    if (count < 3 || (mode == 4 && count % 3)) return 0;

    PenMesh *mesh = &b->mesh;
    uint32_t firstVertex = mesh->nVerts, firstTri = mesh->nTris;
    size_t addedTriangles = mode == 4 ? count / 3 : count - 2;
    if (!pen_mesh_reserve_vertices(b, (size_t)firstVertex + pos.count) ||
        !pen_mesh_reserve_triangles(b, (size_t)firstTri + addedTriangles)) return 0;
    float *tangents = pen_mesh_grow(mesh->tangent, &b->tangentCapacity, (size_t)firstVertex + pos.count,
                                   4 * sizeof(float));
    if (!tangents) return 0;
    mesh->tangent = tangents;
    uint32_t *materials = pen_mesh_grow(mesh->triMaterial, &b->materialCapacity,
                                       (size_t)firstTri + addedTriangles, sizeof(uint32_t));
    if (!materials) return 0;
    mesh->triMaterial = materials;
    size_t material = pen_glb_number(primitive[@"material"], SIZE_MAX);
    if (primitive[@"material"] && material >= pen_glb_array(root[@"materials"]).count) return 0;

    simd_double3x3 linear = {
        (simd_double3){world.columns[0].x, world.columns[0].y, world.columns[0].z},
        (simd_double3){world.columns[1].x, world.columns[1].y, world.columns[1].z},
        (simd_double3){world.columns[2].x, world.columns[2].y, world.columns[2].z}
    };
    double determinant = simd_determinant(linear);
    int hasNormals = nrm.count && determinant != 0.0;
    simd_double3x3 normalMatrix;
    if (hasNormals) normalMatrix = simd_transpose(simd_inverse(linear));
    for (size_t i = 0; i < pos.count; ++i) {
        simd_float3 xyz = pen_glb_vec3(&pos, i);
        simd_float4 p = simd_mul(world, (simd_float4){xyz.x, xyz.y, xyz.z, 1});
        if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z)) return 0;
        float n[3] = {0};
        if (hasNormals) {
            simd_float3 input = pen_glb_vec3(&nrm, i);
            simd_double3 v = simd_mul(normalMatrix, (simd_double3){input.x, input.y, input.z});
            if (!isfinite(v.x) || !isfinite(v.y) || !isfinite(v.z)) return 0;
            pen_mesh_normalize(n, v.x, v.y, v.z);
        }
        float u = 0, v = 0;
        if (uv.count) {
            const uint8_t *data = pen_glb_element(&uv, i);
            u = pen_glb_uv_component(uv, data);
            v = pen_glb_uv_component(uv, data + uv.componentSize);
            if (!isfinite(u) || !isfinite(v)) return 0;
        }
        pen_mesh_write_vertex(mesh, (float[]){p.x, p.y, p.z}, n, u, v);
        float *t = tangents + 4 * ((size_t)firstVertex + i);
        memset(t, 0, 4 * sizeof(float));
        if (tangent.count && determinant != 0.0) {
            simd_float3 input = pen_glb_vec3(&tangent, i);
            simd_double3 xyz = simd_mul(linear, (simd_double3){input.x, input.y, input.z});
            float sign = pen_glb_float(pen_glb_element(&tangent, i) + 3 * sizeof(float));
            if (!isfinite(xyz.x) || !isfinite(xyz.y) || !isfinite(xyz.z) || fabsf(sign) != 1.0f)
                return 0;
            pen_mesh_normalize(t, xyz.x, xyz.y, xyz.z);
            t[3] = determinant < 0 ? -sign : sign;
        }
    }
    uint32_t a = 0, prev = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t index = idx.count ? pen_glb_uint(pen_glb_element(&idx, i), idx.componentSize) : (uint32_t)i;
        if (index >= pos.count) return 0;
        index += firstVertex;
        if (mode == 4 ? i % 3 == 0 : i == 0) a = index;
        if (mode == 4 ? i % 3 == 2 : i >= 2) {
            int flip = (determinant < 0) ^ (mode == 5 && i % 2 != 0);
            materials[mesh->nTris] = material == SIZE_MAX ? UINT32_MAX : (uint32_t)material;
            pen_mesh_write_tri(mesh, a, flip ? index : prev, flip ? prev : index);
            if (mode == 5) a = prev;
        }
        prev = index;
    }
    if (!hasNormals && !pen_glb_generate_normals(mesh, firstVertex, firstTri)) return 0;
    return !b->hook || b->hook(b->hookContext, b, (__bridge const void *)root, &buffer,
                               (__bridge const void *)primitive, b->node, firstVertex, (uint32_t)pos.count);
}

static inline int pen_glb_append_mesh(NSDictionary *root, PenGlbBuffer buffer, NSDictionary *mesh,
                                      simd_float4x4 world, PenMeshBuilder *b) {
    NSArray *primitives = pen_glb_array(mesh[@"primitives"]);
    if (!primitives.count) return 0;
    for (id entry in primitives) {
        NSDictionary *primitive = pen_glb_dict(entry);
        if (!primitive || !pen_glb_primitive(root, buffer, primitive, world, b)) return 0;
    }
    return 1;
}

static inline int pen_glb_vector(id value, float *out, size_t count) {
    NSArray *array = pen_glb_array(value);
    if (array.count != count) return 0;
    for (size_t i = 0; i < count; ++i) {
        id entry = array[i];
        if (![entry isKindOfClass:[NSNumber class]] ||
            CFGetTypeID((__bridge CFTypeRef)entry) == CFBooleanGetTypeID()) return 0;
        out[i] = [entry floatValue];
        if (!isfinite(out[i])) return 0;
    }
    return 1;
}

static inline int pen_glb_transform(NSDictionary *node, simd_float4x4 *out) {
    if (node[@"matrix"]) {
        float a[16];
        if (!pen_glb_vector(node[@"matrix"], a, 16)) return 0;
        for (int i = 0; i < 4; ++i) {
            memcpy(&out->columns[i], a + 4 * i, 4 * sizeof(float));
        }
        return 1;
    }
    float t[3] = {0}, r[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
    if ((node[@"translation"] && !pen_glb_vector(node[@"translation"], t, 3)) ||
        (node[@"rotation"] && !pen_glb_vector(node[@"rotation"], r, 4)) ||
        (node[@"scale"] && !pen_glb_vector(node[@"scale"], s, 3))) return 0;
    simd_float4 q = {r[0], r[1], r[2], r[3]};
    float length = simd_length(q);
    if (!(length > 0) || !isfinite(length)) return 0;
    *out = simd_matrix4x4(simd_quaternion(q / length));
    for (int i = 0; i < 3; ++i) out->columns[i] *= s[i];
    out->columns[3] = (simd_float4){t[0], t[1], t[2], 1};
    return 1;
}

typedef struct {
    size_t node;
    simd_float4x4 parent;
} PenGlbVisit;

static inline int pen_glb_enqueue(PenGlbVisit *visits, uint8_t *seen, size_t *end,
                                  size_t count, size_t node, simd_float4x4 parent) {
    if (node >= count || seen[node]) return 0;
    seen[node] = 1;
    visits[(*end)++] = (PenGlbVisit){node, parent};
    return 1;
}

static inline int pen_glb_scene(NSDictionary *root, PenGlbBuffer buffer, PenMeshBuilder *b) {
    NSArray *nodes = pen_glb_array(root[@"nodes"]);
    if (!nodes.count && !root[@"scenes"]) {
        for (id entry in pen_glb_array(root[@"meshes"]))
            if (!pen_glb_append_mesh(root, buffer, pen_glb_dict(entry), matrix_identity_float4x4, b)) return 0;
        return 1;
    }
    if (!nodes.count || nodes.count > SIZE_MAX / sizeof(PenGlbVisit)) return 0;
    PenGlbVisit *visits = calloc(nodes.count, sizeof(*visits));
    uint8_t *seen = calloc(nodes.count, 1);
    size_t end = 0;
    int ok = 0;
    if (!visits || !seen) goto done;
    if (root[@"scenes"]) {
        NSArray *scenes = pen_glb_array(root[@"scenes"]);
        size_t i = pen_glb_number(root[@"scene"], 0);
        if (i >= scenes.count) goto done;
        for (id entry in pen_glb_array(pen_glb_dict(scenes[i])[@"nodes"]))
            if (!pen_glb_enqueue(visits, seen, &end, nodes.count, pen_glb_number(entry, SIZE_MAX),
                                 matrix_identity_float4x4)) goto done;
    } else {
        // Without a scene selection, start at every node that has no parent.
        for (id entry in nodes) {
            NSDictionary *node = pen_glb_dict(entry);
            if (!node) goto done;
            for (id child in pen_glb_array(node[@"children"])) {
                size_t i = pen_glb_number(child, SIZE_MAX);
                if (i >= nodes.count || seen[i]) goto done;
                seen[i] = 1;
            }
        }
        for (size_t i = 0; i < nodes.count; ++i)
            if (!seen[i]) visits[end++] = (PenGlbVisit){i, matrix_identity_float4x4};
        for (size_t i = 0; i < nodes.count; ++i) seen[i] = !seen[i];
    }
    for (size_t i = 0; i < end; ++i) {
        NSDictionary *node = pen_glb_dict(nodes[visits[i].node]);
        simd_float4x4 local;
        if (!node || !pen_glb_transform(node, &local)) goto done;
        simd_float4x4 world = simd_mul(visits[i].parent, local);
        // glTF: a skinned mesh's own node transform is ignored; its vertices are already in bind space.
        simd_float4x4 meshWorld = b->hook && node[@"skin"] ? matrix_identity_float4x4 : world;
        b->node = visits[i].node;
        if (node[@"mesh"] && !pen_glb_append_mesh(root, buffer, pen_glb_item(root[@"meshes"], node[@"mesh"]),
                                                  meshWorld, b)) goto done;
        id children = node[@"children"];
        if (children && !pen_glb_array(children)) goto done;
        for (id entry in pen_glb_array(children))
            if (!pen_glb_enqueue(visits, seen, &end, nodes.count, pen_glb_number(entry, SIZE_MAX), world))
                goto done;
    }
    ok = end > 0 && (root[@"scenes"] || end == nodes.count);
done:
    free(visits);
    free(seen);
    return ok;
}

/*
 * Load static glTF 2.0 triangle geometry from a GLB's embedded buffer. Primitives
 * and scene instances are flattened into one mesh. Skinning, morph targets,
 * compressed geometry and external buffers are outside this geometry API.
 */
static inline int pen_load_glb_hooked(const char *path, PenMesh *out, NSDictionary * __strong *json,
                                      NSData * __strong *embeddedBin, PenGlbPrimitiveHook hook, void *context) {
    if (!path || !out) return 0;
    @autoreleasepool {
        NSString *filename = [NSString stringWithUTF8String:path];
        NSData *file = filename ? [NSData dataWithContentsOfFile:filename
                                                         options:NSDataReadingMappedIfSafe error:NULL] : nil;
        const uint8_t *bytes = file.bytes;
        size_t length = file.length;
        if (length < 20 || pen_glb_uint(bytes, 4) != 0x46546c67 || pen_glb_uint(bytes + 4, 4) != 2 ||
            pen_glb_uint(bytes + 8, 4) != length) return 0;
        NSDictionary *root = nil;
        PenGlbBuffer buffer = {0};
        for (size_t offset = 12; offset < length;) {
            if (length - offset < 8) return 0;
            size_t size = pen_glb_uint(bytes + offset, 4);
            uint32_t type = pen_glb_uint(bytes + offset + 4, 4);
            if (size % 4 || size > length - offset - 8) return 0;
            const uint8_t *chunk = bytes + offset + 8;
            if (offset == 12) {
                if (type != 0x4e4f534a) return 0; // JSON
                NSData *json = [NSData dataWithBytes:chunk length:size];
                root = pen_glb_dict([NSJSONSerialization JSONObjectWithData:json options:0 error:NULL]);
                if (!root || ![pen_glb_dict(root[@"asset"])[@"version"] isEqual:@"2.0"]) return 0;
            } else if (type == 0x004e4942) { // BIN
                if (buffer.bin || offset != (size_t)20 + pen_glb_uint(bytes + 12, 4)) return 0;
                buffer = (PenGlbBuffer){chunk, size};
            } else if (type == 0x4e4f534a) {
                return 0;
            }
            offset += 8 + size;
        }

        if (buffer.bin) {
            NSArray *buffers = pen_glb_array(root[@"buffers"]);
            NSDictionary *embedded = buffers.count ? pen_glb_dict(buffers[0]) : nil;
            size_t size = pen_glb_number(embedded[@"byteLength"], SIZE_MAX);
            if (embedded[@"uri"] || size > buffer.binSize || buffer.binSize - size > 3) return 0;
            buffer.binSize = size;
        }
        PenMeshBuilder b = {0};
        b.hook = hook;
        b.hookContext = context;
        if (!pen_glb_scene(root, buffer, &b) || !b.mesh.nTris) {
            pen_mesh_free(&b.mesh);
            return 0;
        }
        *out = b.mesh;
        if (json) *json = root;
        if (embeddedBin) {
            *embeddedBin = buffer.bin
                ? [file subdataWithRange:NSMakeRange((NSUInteger)(buffer.bin - bytes), buffer.binSize)] : nil;
        }
        return 1;
    }
}

static inline int pen_load_glb_assets(const char *path, PenMesh *out, NSDictionary * __strong *json,
                                     NSData * __strong *embeddedBin) {
    return pen_load_glb_hooked(path, out, json, embeddedBin, NULL, NULL);
}

static inline int pen_load_glb(const char *path, PenMesh *out) {
    return pen_load_glb_assets(path, out, NULL, NULL);
}
#endif // __OBJC__

#define PEN_MESH_PI 3.14159265358979323846

/*
 * Revolve consecutive (radius, z) pairs around +Z. Trace the outer profile
 * bottom to top for outward normals, and trace back down an inner profile to
 * make hollow parts. A zero radius closes that end in a pole. UVs wrap once
 * around the axis and follow profile arclength from bottom to top.
 */
static inline int pen_make_lathe(PenMesh *out, const float *rz_pairs, int nPts, int segs) {
    if (!out || !rz_pairs || nPts < 2 || segs < 3) return 0;
    size_t rings = (size_t)nPts, row = (size_t)segs + 1;
    if (rings > UINT32_MAX / row || rings - 1 > UINT32_MAX / ((size_t)segs * 2)) return 0;
    double total = 0;
    for (size_t i = 0; i < rings; ++i) {
        const float *p = rz_pairs + i * 2;
        if (p[0] < 0 || !isfinite(p[0]) || !isfinite(p[1])) return 0;
        if (i) {
            double length = hypot((double)p[0] - p[-2], (double)p[1] - p[-1]);
            if (length == 0) return 0;
            total += length;
        }
    }

    PenMeshBuilder builder = {0};
    if (!pen_mesh_reserve_vertices(&builder, rings * row) ||
        !pen_mesh_reserve_triangles(&builder, (rings - 1) * (size_t)segs * 2)) {
        pen_mesh_free(&builder.mesh);
        return 0;
    }
    PenMesh *mesh = &builder.mesh;
    double arc = 0;
    for (size_t i = 0; i < rings; ++i) {
        const float *p = rz_pairs + i * 2;
        double dr = 0, dz = 0;
        if (i) {
            double length = hypot((double)p[0] - p[-2], (double)p[1] - p[-1]);
            arc += length;
            dr = ((double)p[0] - p[-2]) / length;
            dz = ((double)p[1] - p[-1]) / length;
        }
        if (i + 1 < rings) {
            double r = (double)p[2] - p[0], z = (double)p[3] - p[1];
            double length = hypot(r, z);
            dr += r / length;
            dz += z / length;
        }
        for (size_t j = 0; j < row; ++j) {
            double angle = j == (size_t)segs ? 0 : 2 * PEN_MESH_PI * (double)j / segs;
            double c = cos(angle), s = sin(angle);
            float n[3];
            if (p[0] == 0) pen_mesh_normalize(n, 0, 0, dr > 0 ? -1 : 1);
            else pen_mesh_normalize(n, dz * c, dz * s, -dr);
            pen_mesh_write_vertex(mesh, (float[]){(float)(p[0] * c), (float)(p[0] * s), p[1]},
                                  n, (float)j / segs, (float)(1 - arc / total));
        }
        if (!i) continue;
        for (uint32_t j = 0; j < (uint32_t)segs; ++j) {
            uint32_t a = (uint32_t)((i - 1) * row) + j, c = a + (uint32_t)row;
            if (p[-2] > 0) pen_mesh_write_tri(mesh, a, a + 1, c + 1);
            if (p[0] > 0) pen_mesh_write_tri(mesh, a, c + 1, c);
        }
    }
    if (!mesh->nTris) {
        pen_mesh_free(mesh);
        return 0;
    }
    *out = *mesh;
    return 1;
}

// Centered on Z. len is the distance between hemisphere centers.
static inline int pen_make_capsule(PenMesh *out, float len, float r) {
    if (!out || !isfinite(len) || !isfinite(r) || len < 0 || r <= 0) return 0;
    enum { HEMISPHERE_STEPS = 12, SEGMENTS = 40 };
    float profile[(2 * HEMISPHERE_STEPS + 2) * 2];
    int count = 0;
    for (int side = -1; side <= 1; side += 2) {
        for (int i = 0; i <= HEMISPHERE_STEPS; ++i) {
            int step = side < 0 ? HEMISPHERE_STEPS - i : i;
            if (side > 0 && !step && len == 0) continue;
            double angle = 0.5 * PEN_MESH_PI * step / HEMISPHERE_STEPS;
            profile[count * 2] = step == HEMISPHERE_STEPS ? 0 : (float)(r * cos(angle));
            profile[count * 2 + 1] = (float)(side * (len * 0.5 + r * sin(angle)));
            ++count;
        }
    }
    if (!pen_make_lathe(out, profile, count, SEGMENTS)) return 0;
    for (size_t i = 0; i < out->nVerts; ++i) {
        const float *p = out->pos + i * 3;
        double center = fmax(-len * 0.5, fmin(len * 0.5, p[2]));
        pen_mesh_normalize(out->nrm + i * 3, p[0], p[1], p[2] - center);
    }
    return 1;
}

enum {
    PEN_SHELL_CORNER_STEPS = 6,
    PEN_SHELL_BEVEL_STEPS = 5,
    PEN_SHELL_RING_EDGES = 4 * (PEN_SHELL_CORNER_STEPS + 1)
};

static inline uint32_t pen_shell_ring(PenMesh *mesh, float coreX, float coreY, float z, float radius,
                                      float radialNormal, float nz, float v, float hx, float hy,
                                      int planar) {
    uint32_t start = mesh->nVerts;
    for (int i = 0; i <= PEN_SHELL_RING_EDGES; ++i) {
        int j = i % PEN_SHELL_RING_EDGES;
        int corner = j / (PEN_SHELL_CORNER_STEPS + 1), step = j % (PEN_SHELL_CORNER_STEPS + 1);
        double angle = 0.5 * PEN_MESH_PI * (corner + (double)step / PEN_SHELL_CORNER_STEPS);
        float c = (float)cos(angle), s = (float)sin(angle);
        float x = (corner == 0 || corner == 3 ? coreX : -coreX) + radius * c;
        float y = (corner < 2 ? coreY : -coreY) + radius * s;
        pen_mesh_write_vertex(mesh, (float[]){x, y, z},
                              (float[]){radialNormal * c, radialNormal * s, nz},
                              planar ? (x / hx + 1) * 0.5f : (float)i / PEN_SHELL_RING_EDGES,
                              planar ? (1 - y / hy) * 0.5f : v);
    }
    return start;
}

static inline int pen_shell_same_position(PenMesh *mesh, uint32_t a, uint32_t b) {
    const float *p = mesh->pos + (size_t)a * 3, *q = mesh->pos + (size_t)b * 3;
    return p[0] == q[0] && p[1] == q[1] && p[2] == q[2];
}

static inline void pen_shell_connect(PenMesh *mesh, uint32_t a, uint32_t b, int reverse) {
    for (uint32_t i = 0; i < PEN_SHELL_RING_EDGES; ++i, ++a, ++b) {
        if (!pen_shell_same_position(mesh, a, a + 1))
            pen_mesh_write_tri(mesh, a, reverse ? b + 1 : a + 1, reverse ? a + 1 : b + 1);
        if (!pen_shell_same_position(mesh, b, b + 1))
            pen_mesh_write_tri(mesh, a, reverse ? b : b + 1, reverse ? b + 1 : b);
    }
}

static inline void pen_shell_surface(PenMesh *mesh, float hx, float hy, float bottom, float top,
                                     float bevel, int inside) {
    float sign = inside ? -1 : 1;
    float x = hx - bevel, y = hy - bevel;
    uint32_t lower = pen_shell_ring(mesh, x, y, bottom, bevel, sign, 0, 1, hx, hy, 0);
    uint32_t upper = pen_shell_ring(mesh, x, y, top - bevel, bevel, sign, 0,
                                    bevel / (top - bottom), hx, hy, 0);
    pen_shell_connect(mesh, lower, upper, inside);
    if (bevel > 0) {
        for (int i = 1; i <= PEN_SHELL_BEVEL_STEPS; ++i) {
            int last = i == PEN_SHELL_BEVEL_STEPS;
            double angle = 0.5 * PEN_MESH_PI * i / PEN_SHELL_BEVEL_STEPS;
            float c = last ? 0 : (float)cos(angle), s = last ? 1 : (float)sin(angle);
            uint32_t ring = pen_shell_ring(mesh, x, y, last ? top : top - bevel + bevel * s, bevel * c,
                                           sign * c, sign * s, bevel * (1 - s) / (top - bottom),
                                           hx, hy, 0);
            pen_shell_connect(mesh, upper, ring, inside);
            upper = ring;
        }
    }
    // Duplicate the perimeter for planar cap UVs and the sharp zero-bevel case.
    uint32_t rim = pen_shell_ring(mesh, x, y, top, 0, 0, sign, 0, hx, hy, 1);
    uint32_t center = pen_mesh_write_vertex(mesh, (float[]){0, 0, top}, (float[]){0, 0, sign}, 0.5f, 0.5f);
    for (uint32_t i = 0; i < PEN_SHELL_RING_EDGES; ++i, ++rim)
        if (!pen_shell_same_position(mesh, rim, rim + 1))
            pen_mesh_write_tri(mesh, center, inside ? rim + 1 : rim, inside ? rim : rim + 1);
}

/*
 * Z-up case with outer half-extents (hx, hy, hz). The bottom is open at -hz,
 * with an annular rim joining the inner and outer walls. The ceiling and
 * rounded upper edges enclose the glass volume. bevel is the outer radius.
 */
static inline int pen_make_shell(PenMesh *out, float hx, float hy, float hz, float wall, float bevel) {
    if (!out || !isfinite(hx) || !isfinite(hy) || !isfinite(hz) || !isfinite(wall) || !isfinite(bevel) ||
        hx <= 0 || hy <= 0 || hz <= 0 || wall <= 0 || wall >= fminf(hz, fminf(hx, hy)) || bevel < 0)
        return 0;

    float outer = fminf(bevel, 0.99f * fminf(hz, fminf(hx, hy)));
    float inner = fmaxf(0, outer - wall);
    PenMeshBuilder builder = {0};
    enum { RINGS = 2 * (3 + PEN_SHELL_BEVEL_STEPS) + 2 };
    if (!pen_mesh_reserve_vertices(&builder, RINGS * (PEN_SHELL_RING_EDGES + 1) + 2) ||
        !pen_mesh_reserve_triangles(&builder, RINGS * PEN_SHELL_RING_EDGES * 2)) {
        pen_mesh_free(&builder.mesh);
        return 0;
    }
    PenMesh *mesh = &builder.mesh;
    pen_shell_surface(mesh, hx, hy, -hz, hz, outer, 0);
    pen_shell_surface(mesh, hx - wall, hy - wall, -hz, hz - wall, inner, 1);
    uint32_t outerRim = pen_shell_ring(mesh, hx - outer, hy - outer, -hz, outer, 0, -1, 1, hx, hy, 1);
    uint32_t innerRim = pen_shell_ring(mesh, hx - wall - inner, hy - wall - inner, -hz,
                                      inner, 0, -1, 1, hx, hy, 1);
    pen_shell_connect(mesh, outerRim, innerRim, 1);
    *out = *mesh;
    return 1;
}

#undef PEN_MESH_PI
#endif // PEN_MESH_LOADER_H
