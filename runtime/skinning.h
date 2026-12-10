/* glTF 2.0 characters: skins, node animation, morph targets, lipsync curves, GPU skinning and
 * BLAS refit. Opt-in per mesh: a geometry path with a query (`rig.glb?clip=talk&lipsync=x.json`)
 * becomes a SkinRig; plain mesh paths keep the static loader untouched.
 *
 * Per frame (skin_encode_frame): evaluate the clip on the CPU (TRS keyframes, slerp, cubic
 * splines, morph-weight channels), apply lipsync curves (morph weights by name, additive bone
 * rotations), fold glTF->CleverFX axes into the palette, then one compute pass deforms every
 * character into the shared MeshVert buffer and one acceleration-structure pass refits its BLAS.
 */
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <simd/simd.h>
#include "mesh_loader.h"

typedef struct {
    simd_float4 pos, nrm, tan;
    simd_uint4 joints;
    simd_float4 weights;
    uint32_t morphStart, morphCount, pad0, pad1;
} SkinVertexIn;
_Static_assert(sizeof(SkinVertexIn) == 96, "skinning.metal SkinVertexIn layout");

typedef struct {
    simd_float4 dp, dn;
} SkinMorphDelta;

typedef struct {
    uint32_t count, vertOffset, weightCount, pad;
} SkinParams;

typedef struct {
    simd_float3 t, s;
    simd_quatf r;
    simd_float4x4 matrix;
    BOOL hasMatrix;
    int32_t parent;
} SkinNode;

enum { SKIN_T = 0, SKIN_R = 1, SKIN_S = 2, SKIN_W = 3 };
enum { SKIN_LINEAR = 0, SKIN_STEP = 1, SKIN_CUBIC = 2 };

typedef struct {
    uint32_t node, path, interp, keys, width; // width = floats per value (3, 4 or target count)
    float *times, *values;                    // cubic: 3 * width floats per key (in, value, out)
} SkinChannel;

typedef struct {
    uint32_t morphSlot;   // for morph curves
    int32_t node;         // for bone curves (-1 = unmatched)
    uint32_t axis;        // 0 pitch (glTF +X), 1 yaw (+Y), 2 roll (+Z)
    float *values;
} SkinCurve;

@interface SkinRig : NSObject {
@public
    NSString *path, *query;
    uint32_t prim, vertOffset, vertCount;
    // Rig.
    uint32_t nodeCount;
    SkinNode *nodes;
    NSArray<NSString *> *nodeNames;
    simd_float4x4 *restGlobal, *global, *local;
    uint8_t *done;
    // Palette: bind-space matrix per entry (inverse bind for joints, inverse rest global for rigid nodes).
    uint32_t paletteCount;
    NSMutableData *paletteNode, *paletteBind;
    NSMutableDictionary<NSNumber *, NSNumber *> *skinBase, *rigidSlot, *nodeWeightBase;
    // Morph weights.
    uint32_t weightCount;
    NSMutableData *weightDefault;
    NSMutableArray<NSString *> *weightNames;
    // Animation.
    SkinChannel *channels;
    uint32_t channelCount;
    float duration, timeOffset, speed;
    BOOL loop;
    NSString *clipName;
    // Lipsync curves.
    float curveFps;
    uint32_t curveFrames, curveCount;
    SkinCurve *curves;
    float *boneOverride; // 3 floats per node (pitch, yaw, roll), radians
    // Geometry streams.
    NSMutableData *vin, *deltas;
    // GPU.
    id<MTLBuffer> vinBuf, deltaBuf, frameBuf[2], scratch;
    id<MTLAccelerationStructure> blas;
    MTLPrimitiveAccelerationStructureDescriptor *desc;
    BOOL rebuild;
    // Deform caches (runtime/deform_cache.h): baked per-frame positions instead of a rig.
    BOOL deform;
    NSData *deformData;
    uint32_t deformFrames, deformTriCount;
    float deformFps;
    const uint32_t *deformTris;
    const float *deformUV, *deformPos;
    id<MTLBuffer> deformVin[2];
}
@end

@implementation SkinRig
- (void)dealloc {
    free(nodes); free(restGlobal); free(global); free(local); free(done); free(boneOverride);
    for (uint32_t i = 0; i < channelCount; ++i) { free(channels[i].times); free(channels[i].values); }
    free(channels);
    for (uint32_t i = 0; i < curveCount; ++i) free(curves[i].values);
    free(curves);
}
@end

typedef struct {
    NSMutableArray<SkinRig *> *rigs;
    id<MTLComputePipelineState> pso;
    id<MTLCounterSampleBuffer> samples[2];
    uint32_t totalVerts;
    // Per-frame measurements (ms).
    NSMutableData *cpuMs, *skinMs, *refitMs;
    double pendingCpu[2];
    BOOL timed[2];
} SkinSet;

static void skin_die(NSString *path, NSString *reason) {
    fprintf(stderr, "cleverfx-rt: %s: %s\n", path.fileSystemRepresentation, reason.UTF8String);
    exit(1);
}

// glTF +Y-up -> CleverFX +Z-up, the same mapping as mesh_up(): (x, y, z) -> (x, -z, y).
static const simd_float4x4 skin_axes = {{{1, 0, 0, 0}, {0, 0, 1, 0}, {0, -1, 0, 0}, {0, 0, 0, 1}}};

// ---------------------------------------------------------------- accessors

static size_t skin_component_size(size_t type) {
    switch (type) {
        case 5120: case 5121: return 1;
        case 5122: case 5123: return 2;
        case 5125: case 5126: return 4;
        default: return 0;
    }
}

static float skin_component(const uint8_t *p, size_t type, BOOL normalized) {
    switch (type) {
        case 5126: return pen_glb_float(p);
        case 5121: return normalized ? p[0] / 255.0f : p[0];
        case 5123: { float v = (float)pen_glb_uint(p, 2); return normalized ? v / 65535.0f : v; }
        case 5125: return (float)pen_glb_uint(p, 4);
        case 5120: { float v = (float)(int8_t)p[0]; return normalized ? fmaxf(v / 127.0f, -1.0f) : v; }
        case 5122: { float v = (float)(int16_t)pen_glb_uint(p, 2); return normalized ? fmaxf(v / 32767.0f, -1.0f) : v; }
        default: return 0;
    }
}

static uint32_t skin_type_width(NSString *type) {
    if ([type isEqual:@"SCALAR"]) return 1;
    if ([type isEqual:@"VEC2"]) return 2;
    if ([type isEqual:@"VEC3"]) return 3;
    if ([type isEqual:@"VEC4"]) return 4;
    if ([type isEqual:@"MAT4"]) return 16;
    return 0;
}

// Any accessor (dense and/or sparse, any component type) as floats; NULL on malformed data.
static float *skin_read(NSDictionary *root, PenGlbBuffer buffer, id accessorID, uint32_t width, size_t *countOut) {
    NSDictionary *a = pen_glb_item(root[@"accessors"], accessorID);
    if (!a || skin_type_width(a[@"type"]) != width) return NULL;
    size_t count = pen_glb_number(a[@"count"], 0), type = pen_glb_number(a[@"componentType"], SIZE_MAX);
    size_t component = skin_component_size(type);
    BOOL normalized = [a[@"normalized"] boolValue];
    if (!count || count == SIZE_MAX || !component) return NULL;
    float *out = calloc(count * width, sizeof(float));
    if (!out) return NULL;
    size_t element = component * width;
    if (width == 16 && component < 4) { free(out); return NULL; }
    if (a[@"bufferView"]) {
        size_t stride = 0, offset = pen_glb_number(a[@"byteOffset"], 0);
        const uint8_t *data = pen_glb_view(root, buffer, a[@"bufferView"], offset, count, element, &stride, 1);
        if (!data) { free(out); return NULL; }
        for (size_t i = 0; i < count; ++i)
            for (uint32_t c = 0; c < width; ++c)
                out[i * width + c] = skin_component(data + i * stride + c * component, type, normalized);
    }
    NSDictionary *sparse = pen_glb_dict(a[@"sparse"]);
    if (sparse) {
        NSDictionary *indices = pen_glb_dict(sparse[@"indices"]), *values = pen_glb_dict(sparse[@"values"]);
        size_t n = pen_glb_number(sparse[@"count"], 0), indexType = pen_glb_number(indices[@"componentType"], SIZE_MAX);
        size_t indexSize = skin_component_size(indexType), unused = 0;
        const uint8_t *idx = pen_glb_view(root, buffer, indices[@"bufferView"], pen_glb_number(indices[@"byteOffset"], 0),
                                          n, indexSize, &unused, 0);
        const uint8_t *val = pen_glb_view(root, buffer, values[@"bufferView"], pen_glb_number(values[@"byteOffset"], 0),
                                          n, element, &unused, 0);
        if (!n || !indexSize || !idx || !val) { free(out); return NULL; }
        for (size_t i = 0; i < n; ++i) {
            uint32_t at = pen_glb_uint(idx + i * indexSize, indexSize);
            if (at >= count) { free(out); return NULL; }
            for (uint32_t c = 0; c < width; ++c)
                out[(size_t)at * width + c] = skin_component(val + i * element + c * component, type, normalized);
        }
    }
    *countOut = count;
    return out;
}

// ---------------------------------------------------------------- rig setup

static simd_float4x4 skin_trs(simd_float3 t, simd_quatf r, simd_float3 s) {
    simd_float4x4 m = simd_matrix4x4(simd_normalize(r));
    m.columns[0] *= s.x; m.columns[1] *= s.y; m.columns[2] *= s.z;
    m.columns[3] = simd_make_float4(t, 1);
    return m;
}

static simd_float4x4 skin_local(const SkinNode *n, simd_float3 t, simd_quatf r, simd_float3 s) {
    return n->hasMatrix ? n->matrix : skin_trs(t, r, s);
}

static void skin_rest_global(SkinRig *rig, uint32_t i) {
    if (rig->done[i]) return;
    rig->done[i] = 2; // in progress (cycles are rejected at load)
    SkinNode *n = &rig->nodes[i];
    simd_float4x4 l = skin_local(n, n->t, n->r, n->s);
    if (n->parent >= 0) {
        skin_rest_global(rig, (uint32_t)n->parent);
        l = simd_mul(rig->restGlobal[n->parent], l);
    }
    rig->restGlobal[i] = l;
    rig->done[i] = 1;
}

static void skin_init_nodes(SkinRig *rig, NSDictionary *root) {
    NSArray *nodes = pen_glb_array(root[@"nodes"]);
    rig->nodeCount = (uint32_t)nodes.count;
    rig->nodes = calloc(MAX(rig->nodeCount, 1u), sizeof(SkinNode));
    rig->restGlobal = calloc(MAX(rig->nodeCount, 1u), sizeof(simd_float4x4));
    rig->global = calloc(MAX(rig->nodeCount, 1u), sizeof(simd_float4x4));
    rig->local = calloc(MAX(rig->nodeCount, 1u), sizeof(simd_float4x4));
    rig->done = calloc(MAX(rig->nodeCount, 1u), 1);
    rig->boneOverride = calloc(MAX(rig->nodeCount, 1u) * 3, sizeof(float));
    if (!rig->nodes || !rig->restGlobal || !rig->global || !rig->local || !rig->done || !rig->boneOverride)
        skin_die(rig->path, @"could not allocate the skeleton");
    NSMutableArray *names = [NSMutableArray arrayWithCapacity:nodes.count];
    for (uint32_t i = 0; i < rig->nodeCount; ++i) rig->nodes[i].parent = -1;
    for (uint32_t i = 0; i < rig->nodeCount; ++i) {
        NSDictionary *node = pen_glb_dict(nodes[i]);
        SkinNode *n = &rig->nodes[i];
        float t[3] = {0}, r[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1}, m[16];
        if (node[@"matrix"]) {
            if (!pen_glb_vector(node[@"matrix"], m, 16)) skin_die(rig->path, @"invalid node matrix");
            for (int c = 0; c < 4; ++c) n->matrix.columns[c] = simd_make_float4(m[4 * c], m[4 * c + 1], m[4 * c + 2], m[4 * c + 3]);
            n->hasMatrix = YES;
        }
        if ((node[@"translation"] && !pen_glb_vector(node[@"translation"], t, 3)) ||
            (node[@"rotation"] && !pen_glb_vector(node[@"rotation"], r, 4)) ||
            (node[@"scale"] && !pen_glb_vector(node[@"scale"], s, 3))) skin_die(rig->path, @"invalid node transform");
        n->t = simd_make_float3(t[0], t[1], t[2]);
        n->r = simd_quaternion(r[0], r[1], r[2], r[3]);
        n->s = simd_make_float3(s[0], s[1], s[2]);
        for (id child in pen_glb_array(node[@"children"])) {
            size_t c = pen_glb_number(child, SIZE_MAX);
            if (c >= rig->nodeCount || rig->nodes[c].parent >= 0) skin_die(rig->path, @"invalid node hierarchy");
            rig->nodes[c].parent = (int32_t)i;
        }
        NSString *name = [node[@"name"] isKindOfClass:NSString.class] ? node[@"name"] : [NSString stringWithFormat:@"node%u", i];
        [names addObject:name];
    }
    rig->nodeNames = names;
    // Reject cycles: walk each parent chain at most nodeCount steps.
    for (uint32_t i = 0; i < rig->nodeCount; ++i) {
        int32_t p = rig->nodes[i].parent;
        for (uint32_t k = 0; p >= 0; ++k, p = rig->nodes[p].parent)
            if (k > rig->nodeCount) skin_die(rig->path, @"node hierarchy has a cycle");
    }
    for (uint32_t i = 0; i < rig->nodeCount; ++i) skin_rest_global(rig, i);
}

static uint32_t skin_palette_push(SkinRig *rig, uint32_t node, simd_float4x4 bind) {
    [rig->paletteNode appendBytes:&node length:sizeof(node)];
    [rig->paletteBind appendBytes:&bind length:sizeof(bind)];
    return rig->paletteCount++;
}

static uint32_t skin_palette_for_skin(SkinRig *rig, NSDictionary *root, PenGlbBuffer buffer, size_t skinIndex) {
    NSNumber *known = rig->skinBase[@(skinIndex)];
    if (known) return known.unsignedIntValue;
    NSDictionary *skin = pen_glb_item(root[@"skins"], @(skinIndex));
    NSArray *joints = pen_glb_array(skin[@"joints"]);
    if (!skin || !joints.count) skin_die(rig->path, @"skin has no joints");
    float *ibm = NULL;
    size_t count = 0;
    if (skin[@"inverseBindMatrices"]) {
        ibm = skin_read(root, buffer, skin[@"inverseBindMatrices"], 16, &count);
        if (!ibm || count < joints.count) skin_die(rig->path, @"invalid inverseBindMatrices");
    }
    uint32_t base = rig->paletteCount;
    for (NSUInteger j = 0; j < joints.count; ++j) {
        size_t node = pen_glb_number(joints[j], SIZE_MAX);
        if (node >= rig->nodeCount) skin_die(rig->path, @"skin joint is not a node");
        simd_float4x4 bind = matrix_identity_float4x4;
        if (ibm) for (int c = 0; c < 4; ++c) bind.columns[c] = simd_make_float4(ibm[j * 16 + c * 4], ibm[j * 16 + c * 4 + 1],
                                                                              ibm[j * 16 + c * 4 + 2], ibm[j * 16 + c * 4 + 3]);
        skin_palette_push(rig, (uint32_t)node, bind);
    }
    free(ibm);
    rig->skinBase[@(skinIndex)] = @(base);
    return base;
}

static uint32_t skin_weight_base(SkinRig *rig, NSDictionary *root, size_t nodeIndex, NSDictionary *mesh, NSUInteger targets) {
    NSNumber *known = rig->nodeWeightBase[@(nodeIndex)];
    if (known) return known.unsignedIntValue;
    uint32_t base = rig->weightCount;
    NSArray *names = pen_glb_array(pen_glb_dict(mesh[@"extras"])[@"targetNames"]);
    NSArray *defaults = pen_glb_array(pen_glb_dict(pen_glb_array(root[@"nodes"])[nodeIndex])[@"weights"]) ?:
                        pen_glb_array(mesh[@"weights"]);
    for (NSUInteger k = 0; k < targets; ++k) {
        float w = k < defaults.count ? [defaults[k] floatValue] : 0.0f;
        [rig->weightDefault appendBytes:&w length:sizeof(w)];
        NSString *name = k < names.count && [names[k] isKindOfClass:NSString.class] ? names[k] : [NSString stringWithFormat:@"target%lu", (unsigned long)k];
        [rig->weightNames addObject:name];
    }
    rig->weightCount += (uint32_t)targets;
    rig->nodeWeightBase[@(nodeIndex)] = @(base);
    return base;
}

// PenGlbPrimitiveHook: record skin influences and morph deltas for the vertices just appended.
static int skin_hook(void *context, const PenMeshBuilder *builder, const void *rootPtr, const void *bufferPtr,
                     const void *primitivePtr, size_t nodeIndex, uint32_t firstVertex, uint32_t vertexCount) {
    SkinRig *rig = (__bridge SkinRig *)context;
    NSDictionary *root = (__bridge NSDictionary *)rootPtr, *primitive = (__bridge NSDictionary *)primitivePtr;
    PenGlbBuffer buffer = *(const PenGlbBuffer *)bufferPtr;
    if (!rig->nodes) skin_init_nodes(rig, root);
    NSDictionary *node = pen_glb_dict(pen_glb_array(root[@"nodes"])[nodeIndex]);
    NSDictionary *mesh = pen_glb_item(root[@"meshes"], node[@"mesh"]);
    NSDictionary *attr = pen_glb_dict(primitive[@"attributes"]);
    const PenMesh *m = &builder->mesh;
    if (firstVertex != rig->vin.length / sizeof(SkinVertexIn)) skin_die(rig->path, @"skin vertex streams out of order");

    float *joints = NULL, *weights = NULL;
    size_t nj = 0, nw = 0;
    uint32_t paletteBase = 0, rigid = UINT32_MAX;
    BOOL skinned = node[@"skin"] && attr[@"JOINTS_0"] && attr[@"WEIGHTS_0"];
    if (skinned) {
        paletteBase = skin_palette_for_skin(rig, root, buffer, pen_glb_number(node[@"skin"], SIZE_MAX));
        joints = skin_read(root, buffer, attr[@"JOINTS_0"], 4, &nj);
        weights = skin_read(root, buffer, attr[@"WEIGHTS_0"], 4, &nw);
        if (!joints || !weights || nj != vertexCount || nw != vertexCount) skin_die(rig->path, @"invalid JOINTS_0/WEIGHTS_0");
    }
    // Rigid (unskinned) nodes and any zero-weight skinned vertex follow the node itself.
    NSNumber *slot = rig->rigidSlot[@(nodeIndex)];
    if (!slot) {
        slot = @(skin_palette_push(rig, (uint32_t)nodeIndex, simd_inverse(rig->restGlobal[nodeIndex])));
        rig->rigidSlot[@(nodeIndex)] = slot;
    }
    rigid = slot.unsignedIntValue;
    uint32_t jointLimit = skinned ? (uint32_t)pen_glb_array(pen_glb_item(root[@"skins"], node[@"skin"])[@"joints"]).count : 0;

    // Morph targets: sparse per-vertex lists of (slot, dp, dn). Rigid nodes carry their rest transform.
    NSArray *targets = pen_glb_array(primitive[@"targets"]);
    uint32_t weightBase = targets.count ? skin_weight_base(rig, root, nodeIndex, mesh, targets.count) : 0;
    simd_float4x4 world = skinned ? matrix_identity_float4x4 : rig->restGlobal[nodeIndex];
    simd_float3x3 linear = {{world.columns[0].xyz, world.columns[1].xyz, world.columns[2].xyz}};
    simd_float3x3 normalMatrix = simd_transpose(simd_inverse(linear));
    float **dp = calloc(MAX(targets.count, 1u), sizeof(float *)), **dn = calloc(MAX(targets.count, 1u), sizeof(float *));
    for (NSUInteger k = 0; k < targets.count; ++k) {
        NSDictionary *target = pen_glb_dict(targets[k]);
        size_t n = 0;
        if (target[@"POSITION"]) {
            dp[k] = skin_read(root, buffer, target[@"POSITION"], 3, &n);
            if (!dp[k] || n != vertexCount) skin_die(rig->path, @"invalid morph POSITION");
        }
        if (target[@"NORMAL"]) {
            dn[k] = skin_read(root, buffer, target[@"NORMAL"], 3, &n);
            if (!dn[k] || n != vertexCount) skin_die(rig->path, @"invalid morph NORMAL");
        }
    }

    for (uint32_t i = 0; i < vertexCount; ++i) {
        uint32_t v = firstVertex + i;
        SkinVertexIn in = {0};
        in.pos = simd_make_float4(m->pos[v * 3], m->pos[v * 3 + 1], m->pos[v * 3 + 2], 1);
        in.nrm = simd_make_float4(m->nrm[v * 3], m->nrm[v * 3 + 1], m->nrm[v * 3 + 2], 0);
        float wsum = 0;
        if (skinned) {
            for (int c = 0; c < 4; ++c) {
                float w = weights[i * 4 + c];
                uint32_t j = (uint32_t)joints[i * 4 + c];
                if (!(w > 0)) continue;
                if (j >= jointLimit) skin_die(rig->path, @"JOINTS_0 index outside the skin");
                in.joints[c] = paletteBase + j;
                in.weights[c] = w;
                wsum += w;
            }
        }
        if (wsum > 0) in.weights /= wsum;
        else { in.joints = simd_make_uint4(rigid, rigid, rigid, rigid); in.weights = simd_make_float4(1, 0, 0, 0); }
        in.morphStart = (uint32_t)(rig->deltas.length / sizeof(SkinMorphDelta));
        for (NSUInteger k = 0; k < targets.count; ++k) {
            simd_float3 a = dp[k] ? simd_make_float3(dp[k][i * 3], dp[k][i * 3 + 1], dp[k][i * 3 + 2]) : 0;
            simd_float3 b = dn[k] ? simd_make_float3(dn[k][i * 3], dn[k][i * 3 + 1], dn[k][i * 3 + 2]) : 0;
            if (simd_length_squared(a) < 1e-14f && simd_length_squared(b) < 1e-10f) continue;
            a = simd_mul(linear, a);
            b = simd_mul(normalMatrix, b);
            SkinMorphDelta d = {simd_make_float4(a, (float)(weightBase + k)), simd_make_float4(b, 0)};
            [rig->deltas appendBytes:&d length:sizeof(d)];
            in.morphCount++;
        }
        [rig->vin appendBytes:&in length:sizeof(in)];
    }
    for (NSUInteger k = 0; k < targets.count; ++k) { free(dp[k]); free(dn[k]); }
    free(dp); free(dn); free(joints); free(weights);
    return 1;
}

// ---------------------------------------------------------------- animation

static void skin_load_clip(SkinRig *rig, NSDictionary *root, PenGlbBuffer buffer) {
    NSArray *animations = pen_glb_array(root[@"animations"]);
    if (!animations.count) return;
    NSUInteger pick = 0;
    if (rig->clipName.length) {
        NSUInteger found = NSNotFound;
        for (NSUInteger i = 0; i < animations.count; ++i)
            if ([pen_glb_dict(animations[i])[@"name"] isEqual:rig->clipName]) found = i;
        if (found == NSNotFound && [rig->clipName rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet.invertedSet].location == NSNotFound)
            found = (NSUInteger)rig->clipName.integerValue;
        if (found == NSNotFound || found >= animations.count) {
            NSMutableArray *names = [NSMutableArray array];
            for (id a in animations) [names addObject:pen_glb_dict(a)[@"name"] ?: @"?"];
            skin_die(rig->path, [NSString stringWithFormat:@"no animation named %@ (have: %@)", rig->clipName,
                                 [names componentsJoinedByString:@", "]]);
        }
        pick = found;
    }
    NSDictionary *anim = pen_glb_dict(animations[pick]);
    NSArray *channels = pen_glb_array(anim[@"channels"]), *samplers = pen_glb_array(anim[@"samplers"]);
    rig->channels = calloc(MAX(channels.count, 1u), sizeof(SkinChannel));
    for (id entry in channels) {
        NSDictionary *ch = pen_glb_dict(entry), *target = pen_glb_dict(ch[@"target"]);
        NSDictionary *sampler = pen_glb_item(samplers, ch[@"sampler"]);
        size_t node = pen_glb_number(target[@"node"], SIZE_MAX);
        NSString *pathName = target[@"path"];
        if (!sampler || node >= rig->nodeCount) skin_die(rig->path, @"invalid animation channel");
        SkinChannel c = {.node = (uint32_t)node};
        if ([pathName isEqual:@"translation"]) { c.path = SKIN_T; c.width = 3; }
        else if ([pathName isEqual:@"rotation"]) { c.path = SKIN_R; c.width = 4; }
        else if ([pathName isEqual:@"scale"]) { c.path = SKIN_S; c.width = 3; }
        else if ([pathName isEqual:@"weights"]) {
            NSNumber *base = rig->nodeWeightBase[@(node)];
            if (!base) continue; // weights for a mesh with no morph targets
            c.path = SKIN_W;
            NSDictionary *nd = pen_glb_dict(pen_glb_array(root[@"nodes"])[node]);
            c.width = (uint32_t)pen_glb_array(pen_glb_item(root[@"meshes"], nd[@"mesh"])[@"primitives"]).count ?
                (uint32_t)pen_glb_array(pen_glb_dict(pen_glb_array(pen_glb_item(root[@"meshes"], nd[@"mesh"])[@"primitives"])[0])[@"targets"]).count : 0;
        } else continue; // KHR_animation_pointer and others are not supported
        NSString *interp = sampler[@"interpolation"] ?: @"LINEAR";
        c.interp = [interp isEqual:@"STEP"] ? SKIN_STEP : [interp isEqual:@"CUBICSPLINE"] ? SKIN_CUBIC : SKIN_LINEAR;
        size_t keys = 0, values = 0;
        c.times = skin_read(root, buffer, sampler[@"input"], 1, &keys);
        NSString *outType = pen_glb_item(root[@"accessors"], sampler[@"output"])[@"type"];
        uint32_t outWidth = skin_type_width(outType);
        c.values = outWidth ? skin_read(root, buffer, sampler[@"output"], outWidth, &values) : NULL;
        size_t per = (c.interp == SKIN_CUBIC ? 3 : 1) * (size_t)c.width;
        if (!c.times || !c.values || !keys || !c.width || values * outWidth != keys * per)
            skin_die(rig->path, @"invalid animation sampler");
        for (size_t k = 1; k < keys; ++k) if (!(c.times[k] >= c.times[k - 1])) skin_die(rig->path, @"animation times must increase");
        c.keys = (uint32_t)keys;
        rig->duration = fmaxf(rig->duration, c.times[keys - 1]);
        rig->channels[rig->channelCount++] = c;
    }
}

static void skin_sample(const SkinChannel *c, float t, float *out) {
    uint32_t w = c->width, stride = c->interp == SKIN_CUBIC ? 3 * w : w, off = c->interp == SKIN_CUBIC ? w : 0;
    if (c->keys == 1 || t <= c->times[0]) { memcpy(out, c->values + off, w * sizeof(float)); return; }
    if (t >= c->times[c->keys - 1]) { memcpy(out, c->values + (size_t)(c->keys - 1) * stride + off, w * sizeof(float)); return; }
    uint32_t lo = 0, hi = c->keys - 1;
    while (hi - lo > 1) { uint32_t mid = (lo + hi) / 2; if (c->times[mid] <= t) lo = mid; else hi = mid; }
    float t0 = c->times[lo], t1 = c->times[hi], dt = t1 - t0, u = dt > 0 ? (t - t0) / dt : 0;
    const float *a = c->values + (size_t)lo * stride, *b = c->values + (size_t)hi * stride;
    if (c->interp == SKIN_STEP) { memcpy(out, a, w * sizeof(float)); return; }
    if (c->interp == SKIN_CUBIC) {
        float u2 = u * u, u3 = u2 * u;
        float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
        for (uint32_t i = 0; i < w; ++i)
            out[i] = h00 * a[w + i] + h10 * dt * a[2 * w + i] + h01 * b[w + i] + h11 * dt * b[i];
    } else if (c->path == SKIN_R) {
        simd_quatf qa = simd_quaternion(a[0], a[1], a[2], a[3]), qb = simd_quaternion(b[0], b[1], b[2], b[3]);
        simd_quatf q = simd_slerp(qa, qb, u); // shortest arc
        memcpy(out, &q, 4 * sizeof(float));
        return;
    } else {
        for (uint32_t i = 0; i < w; ++i) out[i] = a[i] + (b[i] - a[i]) * u;
    }
    if (c->path == SKIN_R) {
        simd_float4 q = simd_normalize(simd_make_float4(out[0], out[1], out[2], out[3]));
        memcpy(out, &q, sizeof(q));
    }
}

// ---------------------------------------------------------------- lipsync curves

static BOOL skin_bone_matches(NSString *node, NSString *bone) {
    NSString *n = node.lowercaseString, *b = bone.lowercaseString;
    if ([n isEqual:b]) return YES;
    for (NSString *sep in @[@":", @"_", @"."]) // mixamorig:Head, Armature_Head, Rig.head
        if ([n hasSuffix:[sep stringByAppendingString:b]]) return YES;
    return NO;
}

static void skin_load_curves(SkinRig *rig, NSString *file) {
    NSData *data = [NSData dataWithContentsOfFile:file];
    NSDictionary *doc = data ? pen_glb_dict([NSJSONSerialization JSONObjectWithData:data options:0 error:NULL]) : nil;
    if (!doc) skin_die(rig->path, [@"could not read lipsync curves " stringByAppendingString:file]);
    rig->curveFps = [doc[@"fps"] floatValue];
    rig->curveFrames = (uint32_t)[doc[@"frames"] unsignedIntValue];
    if (!(rig->curveFps > 0) || !rig->curveFrames) skin_die(rig->path, @"lipsync curves need fps and frames");
    NSMutableData *list = [NSMutableData data];
    NSUInteger morphMatched = 0, boneMatched = 0;
    void (^add)(SkinCurve, NSArray *) = ^(SkinCurve c, NSArray *values) {
        if (values.count != rig->curveFrames) skin_die(rig->path, @"lipsync curve length differs from frames");
        c.values = malloc(rig->curveFrames * sizeof(float));
        for (uint32_t i = 0; i < rig->curveFrames; ++i) c.values[i] = [values[i] floatValue];
        [list appendBytes:&c length:sizeof(c)];
    };
    NSDictionary *morph = pen_glb_dict(doc[@"morph"]);
    for (NSString *name in morph) {
        for (uint32_t k = 0; k < rig->weightCount; ++k) {
            if ([rig->weightNames[k] caseInsensitiveCompare:name] != NSOrderedSame) continue;
            add((SkinCurve){.morphSlot = k, .node = -1}, pen_glb_array(morph[name]));
            morphMatched++;
        }
    }
    NSDictionary *bones = pen_glb_dict(doc[@"bones"]);
    for (NSString *bone in bones) {
        int32_t node = -1;
        for (uint32_t i = 0; i < rig->nodeCount && node < 0; ++i)
            if (skin_bone_matches(rig->nodeNames[i], bone)) node = (int32_t)i;
        if (node < 0) continue;
        boneMatched++;
        NSDictionary *axes = pen_glb_dict(bones[bone]);
        NSArray *axisNames = @[@"pitch", @"yaw", @"roll"];
        for (uint32_t a = 0; a < 3; ++a)
            if (axes[axisNames[a]]) add((SkinCurve){.morphSlot = UINT32_MAX, .node = node, .axis = a}, pen_glb_array(axes[axisNames[a]]));
    }
    rig->curveCount = (uint32_t)(list.length / sizeof(SkinCurve));
    rig->curves = malloc(MAX(list.length, 1u));
    memcpy(rig->curves, list.bytes, list.length);
    fprintf(stderr, "cleverfx-rt: %s: lipsync %u curves (%lu morph targets, %lu bones matched), %.1f s at %.0f fps\n",
            rig->path.lastPathComponent.UTF8String, rig->curveCount, (unsigned long)morphMatched, (unsigned long)boneMatched,
            rig->curveFrames / rig->curveFps, rig->curveFps);
}

static float skin_curve_at(const SkinRig *rig, const SkinCurve *c, float t) {
    float x = t * rig->curveFps;
    if (x <= 0) return c->values[0];
    if (x >= rig->curveFrames - 1) return c->values[rig->curveFrames - 1];
    uint32_t i = (uint32_t)x;
    float u = x - i;
    return c->values[i] + (c->values[i + 1] - c->values[i]) * u;
}

// ---------------------------------------------------------------- per-frame pose

static void skin_global(SkinRig *rig, uint32_t i) {
    if (rig->done[i]) return;
    SkinNode *n = &rig->nodes[i];
    simd_float4x4 g = rig->local[i];
    if (n->parent >= 0) {
        skin_global(rig, (uint32_t)n->parent);
        g = simd_mul(rig->global[n->parent], g);
    }
    const float *o = rig->boneOverride + 3 * i;
    if (o[0] != 0 || o[1] != 0 || o[2] != 0) {
        // Additive rotation about the joint, in model (glTF) axes: pitch +X, yaw +Y, roll +Z.
        simd_quatf q = simd_mul(simd_quaternion(o[1], simd_make_float3(0, 1, 0)),
                                simd_mul(simd_quaternion(o[0], simd_make_float3(1, 0, 0)),
                                         simd_quaternion(o[2], simd_make_float3(0, 0, 1))));
        simd_float4x4 r = simd_matrix4x4(q);
        simd_float3 p = g.columns[3].xyz;
        g.columns[3] = simd_make_float4(0, 0, 0, 1);
        g = simd_mul(r, g);
        g.columns[3] = simd_make_float4(p, 1);
    }
    rig->global[i] = g;
    rig->done[i] = 1;
}

// Fill palette (paletteCount float4x4, already in CleverFX axes) and weights for time t (seconds).
static void skin_pose(SkinRig *rig, float t, simd_float4x4 *palette, float *weights) {
    float clipT = t * rig->speed + rig->timeOffset;
    if (rig->duration > 0) clipT = rig->loop ? fmodf(fmodf(clipT, rig->duration) + rig->duration, rig->duration)
                                             : fminf(fmaxf(clipT, 0), rig->duration);
    simd_float3 *T = malloc(rig->nodeCount * sizeof(simd_float3)), *S = malloc(rig->nodeCount * sizeof(simd_float3));
    simd_quatf *R = malloc(rig->nodeCount * sizeof(simd_quatf));
    for (uint32_t i = 0; i < rig->nodeCount; ++i) { T[i] = rig->nodes[i].t; R[i] = rig->nodes[i].r; S[i] = rig->nodes[i].s; }
    memcpy(weights, rig->weightDefault.bytes, rig->weightCount * sizeof(float));
    float value[64];
    for (uint32_t k = 0; k < rig->channelCount; ++k) {
        const SkinChannel *c = &rig->channels[k];
        float *dst = c->width <= 64 ? value : malloc(c->width * sizeof(float));
        skin_sample(c, clipT, dst);
        if (c->path == SKIN_T) T[c->node] = simd_make_float3(dst[0], dst[1], dst[2]);
        else if (c->path == SKIN_R) R[c->node] = simd_quaternion(dst[0], dst[1], dst[2], dst[3]);
        else if (c->path == SKIN_S) S[c->node] = simd_make_float3(dst[0], dst[1], dst[2]);
        else {
            uint32_t base = rig->nodeWeightBase[@(c->node)].unsignedIntValue;
            for (uint32_t j = 0; j < c->width && base + j < rig->weightCount; ++j) weights[base + j] = dst[j];
        }
        if (dst != value) free(dst);
    }
    memset(rig->boneOverride, 0, rig->nodeCount * 3 * sizeof(float));
    for (uint32_t k = 0; k < rig->curveCount; ++k) {
        const SkinCurve *c = &rig->curves[k];
        float v = skin_curve_at(rig, c, t); // curves follow scene (audio) time, not the clip offset
        if (c->node >= 0) rig->boneOverride[3 * c->node + c->axis] += v;
        else weights[c->morphSlot] = v;
    }
    for (uint32_t i = 0; i < rig->nodeCount; ++i) rig->local[i] = skin_local(&rig->nodes[i], T[i], R[i], S[i]);
    memset(rig->done, 0, rig->nodeCount);
    for (uint32_t i = 0; i < rig->nodeCount; ++i) skin_global(rig, i);
    const uint32_t *nodes = rig->paletteNode.bytes;
    const simd_float4x4 *bind = rig->paletteBind.bytes;
    for (uint32_t p = 0; p < rig->paletteCount; ++p)
        palette[p] = simd_mul(skin_axes, simd_mul(rig->global[nodes[p]], bind[p]));
    free(T); free(R); free(S);
}

// ---------------------------------------------------------------- load / GPU

static NSString *skin_query_value(NSString *query, NSString *key) {
    for (NSString *pair in [query componentsSeparatedByString:@"&"]) {
        NSRange eq = [pair rangeOfString:@"="];
        NSString *k = eq.location == NSNotFound ? pair : [pair substringToIndex:eq.location];
        if ([k isEqual:key]) return eq.location == NSNotFound ? @"1" : [pair substringFromIndex:eq.location + 1].stringByRemovingPercentEncoding;
    }
    return nil;
}

#include "deform_cache.h"

static SkinRig *skin_rig_begin(NSString *path, NSString *query) {
    SkinRig *rig = [SkinRig new];
    rig->path = path;
    rig->query = query;
    rig->paletteNode = [NSMutableData data];
    rig->paletteBind = [NSMutableData data];
    rig->skinBase = [NSMutableDictionary dictionary];
    rig->rigidSlot = [NSMutableDictionary dictionary];
    rig->nodeWeightBase = [NSMutableDictionary dictionary];
    rig->weightDefault = [NSMutableData data];
    rig->weightNames = [NSMutableArray array];
    rig->vin = [NSMutableData data];
    rig->deltas = [NSMutableData data];
    rig->clipName = skin_query_value(query, @"clip");
    rig->timeOffset = [skin_query_value(query, @"t") floatValue];
    NSString *speed = skin_query_value(query, @"speed");
    rig->speed = speed ? speed.floatValue : 1.0f;
    NSString *loop = skin_query_value(query, @"loop");
    rig->loop = loop ? loop.intValue != 0 : YES;
    rig->rebuild = [skin_query_value(query, @"rebuild") intValue] != 0 || getenv("CLEVERFX_SKIN_REBUILD") != NULL;
    return rig;
}

static void skin_rig_finish(SkinRig *rig, NSDictionary *json, NSData *bin, uint32_t vertexCount) {
    if (!rig->nodes) skin_init_nodes(rig, json);
    if (rig->vin.length / sizeof(SkinVertexIn) != vertexCount) skin_die(rig->path, @"skin streams do not cover the mesh");
    rig->vertCount = vertexCount;
    PenGlbBuffer buffer = {bin.bytes, bin.length};
    skin_load_clip(rig, json, buffer);
    NSString *curves = skin_query_value(rig->query, @"lipsync");
    if (curves.length && ([curves isEqualToString:@"1"] || [curves caseInsensitiveCompare:@"true"] == NSOrderedSame))
        skin_die(rig->path, @"lipsync=1 needs its curves computed from the audio first: render the scene with "
                             "`cleverfx render` (it runs tools/lipsync.py), or pass lipsync=/path/curves.json");
    if (curves.length) skin_load_curves(rig, curves);
}

// Replace the bind-space tangents (glTF axes) with the frame the static path derived for shading.
static void skin_set_tangents(SkinRig *rig, const simd_float4 *zUpTangents, size_t stride) {
    SkinVertexIn *in = rig->vin.mutableBytes;
    for (uint32_t i = 0; i < rig->vertCount; ++i) {
        simd_float4 t = *(const simd_float4 *)((const uint8_t *)zUpTangents + i * stride);
        in[i].tan = simd_make_float4(t.x, t.z, -t.y, t.w); // inverse of (x, y, z) -> (x, -z, y)
    }
}

static id<MTLBuffer> skin_buffer(id<MTLDevice> dev, NSData *data) {
    id<MTLBuffer> b = [dev newBufferWithBytes:data.length ? data.bytes : (const void *)"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
                                       length:MAX(data.length, 32u) options:MTLResourceStorageModeShared];
    if (!b) fprintf(stderr, "cleverfx-rt: could not allocate skinning buffers\n"), exit(1);
    return b;
}

static void skin_rig_upload(SkinRig *rig, id<MTLDevice> dev) {
    if (rig->deform) {
        for (int s = 0; s < 2; ++s) rig->deformVin[s] = skin_buffer(dev, rig->vin);
        rig->vinBuf = rig->deformVin[0];
    } else {
        rig->vinBuf = skin_buffer(dev, rig->vin);
    }
    rig->deltaBuf = skin_buffer(dev, rig->deltas);
    size_t frame = rig->paletteCount * sizeof(simd_float4x4) + MAX(rig->weightCount, 1u) * sizeof(float);
    for (int s = 0; s < 2; ++s) {
        rig->frameBuf[s] = [dev newBufferWithLength:frame options:MTLResourceStorageModeShared];
        if (!rig->frameBuf[s]) skin_die(rig->path, @"could not allocate the bone palette");
    }
    rig->vin = nil; // the GPU copy is authoritative
}

static double skin_write_frame(SkinRig *rig, int slot, float t) {
    double t0 = CFAbsoluteTimeGetCurrent();
    simd_float4x4 *palette = rig->frameBuf[slot].contents;
    if (rig->deform) {
        palette[0] = matrix_identity_float4x4;
        deform_frame(rig, t, rig->deformVin[slot].contents);
    } else {
        skin_pose(rig, t, palette, (float *)(palette + rig->paletteCount));
    }
    return (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
}

static void skin_dispatch(const SkinSet *set, id<MTLComputeCommandEncoder> enc, id<MTLBuffer> meshVerts, int slot) {
    [enc setComputePipelineState:set->pso];
    for (SkinRig *rig in set->rigs) {
        SkinParams p = {rig->vertCount, rig->vertOffset, rig->weightCount, 0};
        [enc setBuffer:rig->deform ? rig->deformVin[slot] : rig->vinBuf offset:0 atIndex:0];
        [enc setBuffer:rig->deltaBuf offset:0 atIndex:1];
        [enc setBuffer:rig->frameBuf[slot] offset:0 atIndex:2];
        [enc setBuffer:rig->frameBuf[slot] offset:rig->paletteCount * sizeof(simd_float4x4) atIndex:3];
        [enc setBuffer:meshVerts offset:0 atIndex:4];
        [enc setBytes:&p length:sizeof(p) atIndex:5];
        NSUInteger tg = MIN(set->pso.maxTotalThreadsPerThreadgroup, 256u);
        [enc dispatchThreads:MTLSizeMake(rig->vertCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    }
}

static void skin_setup_timing(SkinSet *set, id<MTLDevice> dev) {
    if (![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) return;
    id<MTLCounterSet> clock = nil;
    for (id<MTLCounterSet> c in dev.counterSets) if ([c.name isEqualToString:MTLCommonCounterSetTimestamp]) clock = c;
    if (!clock) return;
    MTLCounterSampleBufferDescriptor *desc = [MTLCounterSampleBufferDescriptor new];
    desc.counterSet = clock;
    desc.sampleCount = 4;
    desc.storageMode = MTLStorageModeShared;
    for (int s = 0; s < 2; ++s) set->samples[s] = [dev newCounterSampleBufferWithDescriptor:desc error:nil];
    if (!set->samples[0] || !set->samples[1]) set->samples[0] = set->samples[1] = nil;
}

// Encode this frame's deformation and BLAS refit as one command buffer on `queue` (committed);
// it must precede the TLAS build that references the BLASes.
static void skin_encode_frame(SkinSet *set, id<MTLCommandQueue> queue, id<MTLBuffer> meshVerts, int slot, float t) {
    if (!set->rigs.count) return;
    double cpu = 0;
    for (SkinRig *rig in set->rigs) cpu += skin_write_frame(rig, slot, t);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    cb.label = @"CleverFX skinning + BLAS refit";
    id<MTLCounterSampleBuffer> samples = set->samples[slot];
    MTLComputePassDescriptor *cpass = [MTLComputePassDescriptor computePassDescriptor];
    if (samples) {
        cpass.sampleBufferAttachments[0].sampleBuffer = samples;
        cpass.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
        cpass.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
    }
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoderWithDescriptor:cpass];
    enc.label = @"skin_deform";
    skin_dispatch(set, enc, meshVerts, slot);
    [enc endEncoding];
    MTLAccelerationStructurePassDescriptor *apass = [MTLAccelerationStructurePassDescriptor accelerationStructurePassDescriptor];
    if (samples) {
        apass.sampleBufferAttachments[0].sampleBuffer = samples;
        apass.sampleBufferAttachments[0].startOfEncoderSampleIndex = 2;
        apass.sampleBufferAttachments[0].endOfEncoderSampleIndex = 3;
    }
    id<MTLAccelerationStructureCommandEncoder> aenc = [cb accelerationStructureCommandEncoderWithDescriptor:apass];
    aenc.label = @"BLAS refit";
    for (SkinRig *rig in set->rigs) {
        if (rig->rebuild)
            [aenc buildAccelerationStructure:rig->blas descriptor:rig->desc scratchBuffer:rig->scratch scratchBufferOffset:0];
        else
            [aenc refitAccelerationStructure:rig->blas descriptor:rig->desc destination:nil
                               scratchBuffer:rig->scratch scratchBufferOffset:0];
    }
    [aenc endEncoding];
    [cb commit];
    set->pendingCpu[slot] = cpu;
    set->timed[slot] = samples != nil;
}

// After the frame that used `slot` has completed: record its GPU timings.
static void skin_collect(SkinSet *set, int slot) {
    if (!set->rigs.count) return;
    double cpu = set->pendingCpu[slot], skin = -1, refit = -1;
    if (set->timed[slot]) {
        NSData *data = [set->samples[slot] resolveCounterRange:NSMakeRange(0, 4)];
        const MTLCounterResultTimestamp *s = data.bytes;
        if (data.length == 4 * sizeof(*s) && s[1].timestamp > s[0].timestamp && s[3].timestamp > s[2].timestamp &&
            s[0].timestamp != MTLCounterErrorValue && s[2].timestamp != MTLCounterErrorValue) {
            skin = (double)(s[1].timestamp - s[0].timestamp) * 1e-6;
            refit = (double)(s[3].timestamp - s[2].timestamp) * 1e-6;
        }
    }
    [set->cpuMs appendBytes:&cpu length:sizeof(cpu)];
    if (skin >= 0) {
        [set->skinMs appendBytes:&skin length:sizeof(skin)];
        [set->refitMs appendBytes:&refit length:sizeof(refit)];
    }
}

static int skin_cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void skin_stats(NSData *ms, double *median, double *lo, double *p90) {
    size_t n = ms.length / sizeof(double);
    *median = *lo = *p90 = 0;
    if (!n) return;
    double *v = malloc(ms.length);
    memcpy(v, ms.bytes, ms.length);
    qsort(v, n, sizeof(double), skin_cmp);
    *median = v[n / 2];
    *lo = v[0];
    *p90 = v[(size_t)((n - 1) * 0.9)];
    free(v);
}

// Debug/test oracle: CLEVERFX_SKIN_DUMP=file.json writes every character's deformed vertices
// (CleverFX Z-up, mesh-local) as they stand after the last frame.
static void skin_dump(const SkinSet *set, id<MTLBuffer> meshVerts) {
    const char *file = getenv("CLEVERFX_SKIN_DUMP");
    if (!file || !set->rigs.count) return;
    NSMutableArray *rigs = [NSMutableArray array];
    for (SkinRig *rig in set->rigs) {
        const uint8_t *base = (const uint8_t *)meshVerts.contents + (size_t)rig->vertOffset * 48u;
        NSMutableArray *verts = [NSMutableArray arrayWithCapacity:rig->vertCount];
        for (uint32_t i = 0; i < rig->vertCount; ++i) {
            const float *p = (const float *)(base + (size_t)i * 48u);
            [verts addObject:@[@(p[0]), @(p[1]), @(p[2])]];
        }
        [rigs addObject:@{@"path": rig->path, @"verts": verts}];
    }
    [[NSJSONSerialization dataWithJSONObject:rigs options:0 error:NULL] writeToFile:@(file) atomically:YES];
}

static void skin_report(const SkinSet *set) {
    if (!set->rigs.count) return;
    uint32_t palette = 0, deltas = 0, weights = 0;
    BOOL rebuild = NO;
    for (SkinRig *rig in set->rigs) {
        palette += rig->paletteCount;
        deltas += (uint32_t)(rig->deltaBuf.length / sizeof(SkinMorphDelta));
        weights += rig->weightCount;
        rebuild |= rig->rebuild;
    }
    double cm, cl, cp, sm, sl, sp, rm, rl, rp;
    skin_stats(set->cpuMs, &cm, &cl, &cp);
    skin_stats(set->skinMs, &sm, &sl, &sp);
    skin_stats(set->refitMs, &rm, &rl, &rp);
    fprintf(stderr, "  skinning: %lu characters, %u verts, %u palette matrices (%u B), %u morph weights, %u morph deltas\n"
            "  skin_ms: cpu_pose %.3f | gpu_skin median %.3f min %.3f p90 %.3f | gpu_%s median %.3f min %.3f p90 %.3f (%lu frames)\n",
            (unsigned long)set->rigs.count, set->totalVerts, palette, palette * 64u, weights, deltas,
            cm, sm, sl, sp, rebuild ? "rebuild" : "refit", rm, rl, rp, (unsigned long)(set->skinMs.length / sizeof(double)));
}
