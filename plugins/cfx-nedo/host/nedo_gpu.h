// Thin Metal dispatcher for the CleverLang NeDO kernels (src/gpu/*.clvr).
//
// The kernels are compiled by the CleverLang stages compiler to MSL + a reflection manifest
// (`clever metal --msl --emit-reflection`), then to one metallib. This file loads that metallib,
// reads every manifest, and binds buffers by the *names* the kernels declare: a buffer
// registered as "grad" is bound to whatever @binding index each kernel gave its `grad`
// parameter. Records mirror src/gpu/types.clvr byte for byte (static asserts below).
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NEDO_DIE(...) do { fprintf(stderr, "nedo: " __VA_ARGS__); fputc('\n', stderr); exit(2); } while (0)

typedef struct {
    uint32_t n, nTiles, nParts, nColliders, nPairs, nVT, useDat, mode;
    float dt, velScale, gravity, mu, bulk, slope, tetMu, tetLam;
    float bodyRadius, bodyK, bodyFriction, clothRadius, clothK, clothFriction, frictionEps, edgeEps;
    float datGamma, datRadius, maxLogScale, minLogScale, time;
    uint32_t nEnergyParts;
    float pad1, pad2;
} NedoParams;
_Static_assert(sizeof(NedoParams) == 128, "SimParams layout (src/gpu/types.clvr)");

typedef struct { float x, y, z, w; } NedoF4;

typedef struct {
    uint32_t kind, flags, pad0, pad1;
    NedoF4 dims;
    NedoF4 curR[3], curT;
    NedoF4 nextR[3], nextT;
} NedoCollider;
_Static_assert(sizeof(NedoCollider) == 160, "Collider layout (src/gpu/types.clvr)");

// ------------------------------------------------------------------ weights

enum { NEDO_WEIGHT_FLOATS = 113768 };

typedef struct {
    const char *name;
    uint32_t offset, rows, cols, outPad; // packed offset; torch rows = out, cols = in; outPad = packed out stride
    uint32_t biasOffset;                 // packed offset of the matching bias (vectors: unused)
} NedoPack;

// Packed GPU layout, see src/gpu/network.clvr. Linear weights are stored transposed [in][outPad].
static const struct { const char *weight, *bias; uint32_t w, b, outPad; } nedo_linear_layout[] = {
    {"input_encoder.0.weight", "input_encoder.0.bias", 0, 864, 96},
    {"input_encoder.2.weight", "input_encoder.2.bias", 960, 10176, 96},
    {"blocks.0.projection.weight", "blocks.0.projection.bias", 10464, 19680, 96},
    {"blocks.0.mlp.0.weight", "blocks.0.mlp.0.bias", 19968, 56832, 384},
    {"blocks.0.mlp.2.weight", "blocks.0.mlp.2.bias", 57216, 94080, 96},
    {"direction_head.0.weight", "direction_head.0.bias", 94368, 103584, 96},
    {"direction_head.2.weight", "direction_head.2.bias", 103680, 104064, 4},
    {"scale_head.0.weight", "scale_head.0.bias", 104068, 113284, 96},
    {"scale_head.2.weight", "scale_head.2.bias", 113380, 113764, 4},
};
static const struct { const char *name; uint32_t at; } nedo_vector_layout[] = {
    {"blocks.0.norm1.weight", 10272}, {"blocks.0.norm1.bias", 10368},
    {"blocks.0.norm2.weight", 19776}, {"blocks.0.norm2.bias", 19872},
    {"output_norm.weight", 94176}, {"output_norm.bias", 94272},
};

typedef struct {
    float *packed;          // NEDO_WEIGHT_FLOATS, GPU layout
    float initialScale;
    uint32_t dtype, params;
    char dataSha[65];
} NedoWeights;

static float nedo_half(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu, bits;
    if (exp == 0) {
        if (man == 0) bits = sign;
        else { // subnormal
            int e = -1;
            do { e++; man <<= 1; } while (!(man & 0x400u));
            bits = sign | (uint32_t)(127 - 15 - e) << 23 | (man & 0x3ffu) << 13;
        }
    } else if (exp == 31) bits = sign | 0x7f800000u | man << 13;
    else bits = sign | (exp + 112u) << 23 | man << 13;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

#include <CommonCrypto/CommonDigest.h>

static NedoWeights nedo_load_weights(const char *path) {
    NSData *blob = [NSData dataWithContentsOfFile:@(path)];
    if (!blob || blob.length < 96 || memcmp(blob.bytes, "NEDOW001", 8)) NEDO_DIE("%s is not a nedo_weights_v1 file", path);
    const uint8_t *b = blob.bytes;
    uint32_t h[9];
    memcpy(h, b + 8, sizeof(h));
    uint32_t version = h[0], dtype = h[1], width = h[2], depth = h[3], count = h[4], params = h[5];
    uint32_t table = h[6], dataOffset = h[7], dataBytes = h[8];
    float initialScale;
    memcpy(&initialScale, b + 44, 4);
    if (version != 1 || width != 96 || depth != 1 || (dtype != 1 && dtype != 2) || params != 113574)
        NEDO_DIE("%s: unsupported weights (version %u, width %u, depth %u, dtype %u)", path, version, width, depth, dtype);
    if ((uint64_t)dataOffset + dataBytes > blob.length) NEDO_DIE("%s is truncated", path);
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(b + dataOffset, dataBytes, digest);
    if (memcmp(digest, b + 64, 32)) NEDO_DIE("%s: data SHA-256 mismatch", path);
    NedoWeights out = {.packed = calloc(NEDO_WEIGHT_FLOATS, sizeof(float)), .initialScale = initialScale,
                       .dtype = dtype, .params = params};
    for (int i = 0; i < 32; ++i) snprintf(out.dataSha + 2 * i, 3, "%02x", digest[i]);
    float *values = malloc((size_t)params * sizeof(float));
    for (uint32_t i = 0; i < params; ++i) {
        if (dtype == 1) { uint16_t v; memcpy(&v, b + dataOffset + 2 * i, 2); values[i] = nedo_half(v); }
        else memcpy(&values[i], b + dataOffset + 4 * i, 4);
    }
    NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *entries = [NSMutableDictionary dictionary];
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *e = b + table + 64 * i;
        char name[49] = {0};
        memcpy(name, e, 48);
        uint32_t f[4];
        memcpy(f, e + 48, 16);
        entries[@(name)] = @[@(f[0]), @(f[1]), @(f[2]), @(f[3])];
    }
    for (size_t k = 0; k < sizeof(nedo_linear_layout) / sizeof(nedo_linear_layout[0]); ++k) {
        NSArray<NSNumber *> *w = entries[@(nedo_linear_layout[k].weight)], *bias = entries[@(nedo_linear_layout[k].bias)];
        if (!w || !bias) NEDO_DIE("%s: missing %s", path, nedo_linear_layout[k].weight);
        uint32_t off = w[0].unsignedIntValue, rows = w[2].unsignedIntValue, cols = w[3].unsignedIntValue;
        for (uint32_t o = 0; o < rows; ++o) {
            for (uint32_t in = 0; in < cols; ++in)
                out.packed[nedo_linear_layout[k].w + in * nedo_linear_layout[k].outPad + o] = values[off + o * cols + in];
            out.packed[nedo_linear_layout[k].b + o] = values[bias[0].unsignedIntValue + o];
        }
    }
    for (size_t k = 0; k < sizeof(nedo_vector_layout) / sizeof(nedo_vector_layout[0]); ++k) {
        NSArray<NSNumber *> *v = entries[@(nedo_vector_layout[k].name)];
        if (!v) NEDO_DIE("%s: missing %s", path, nedo_vector_layout[k].name);
        memcpy(out.packed + nedo_vector_layout[k].at, values + v[0].unsignedIntValue, 96 * sizeof(float));
    }
    free(values);
    return out;
}

// ------------------------------------------------------------------ device, kernels, binding by name

typedef struct {
    NSString *name;
    id<MTLComputePipelineState> pso;
    MTLSize threads;                       // workgroup size from the manifest
    NSArray<NSString *> *bindingNames;     // index = @binding
} NedoKernel;

@interface NedoGpu : NSObject {
@public
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    NSMutableDictionary<NSString *, NSValue *> *kernels; // name -> NedoKernel* (malloc'd)
    NSMutableDictionary<NSString *, id<MTLBuffer>> *buffers;
    id<MTLCommandBuffer> cb;
    id<MTLComputeCommandEncoder> enc;
    double gpuMs;                          // accumulated GPU time of committed command buffers
}
@end
@implementation NedoGpu
@end

static NedoGpu *nedo_gpu_open(NSString *libDir, NSArray<NSString *> *modules) {
    NedoGpu *g = [NedoGpu new];
    g->dev = MTLCreateSystemDefaultDevice();
    if (!g->dev) NEDO_DIE("no Metal device");
    g->queue = [g->dev newCommandQueue];
    g->kernels = [NSMutableDictionary dictionary];
    g->buffers = [NSMutableDictionary dictionary];
    NSError *err = nil;
    id<MTLLibrary> lib = [g->dev newLibraryWithURL:[NSURL fileURLWithPath:[libDir stringByAppendingPathComponent:@"nedo_step.metallib"]]
                                             error:&err];
    if (!lib) NEDO_DIE("cannot load %s/nedo_step.metallib: %s", libDir.UTF8String, err.localizedDescription.UTF8String);
    for (NSString *m in modules) {
        NSData *json = [NSData dataWithContentsOfFile:[libDir stringByAppendingPathComponent:[m stringByAppendingString:@".msl.json"]]];
        NSDictionary *manifest = json ? [NSJSONSerialization JSONObjectWithData:json options:0 error:&err] : nil;
        if (!manifest) NEDO_DIE("missing reflection manifest for module %s", m.UTF8String);
        for (NSDictionary *e in manifest[@"entryPoints"]) {
            NedoKernel *k = calloc(1, sizeof(NedoKernel));
            k->name = e[@"sourceName"];
            id<MTLFunction> fn = [lib newFunctionWithName:e[@"name"]];
            if (!fn) NEDO_DIE("metallib lacks %s", [e[@"name"] UTF8String]);
            k->pso = [g->dev newComputePipelineStateWithFunction:fn error:&err];
            if (!k->pso) NEDO_DIE("pipeline %s: %s", k->name.UTF8String, err.localizedDescription.UTF8String);
            NSArray *ws = e[@"workgroupSize"];
            k->threads = MTLSizeMake([ws[0] unsignedIntegerValue], [ws[1] unsignedIntegerValue], [ws[2] unsignedIntegerValue]);
            NSMutableArray *names = [NSMutableArray array];
            for (int i = 0; i < 31; ++i) [names addObject:@""];
            for (NSDictionary *b in e[@"bindings"]) names[[b[@"binding"] intValue]] = b[@"name"];
            k->bindingNames = names;
            g->kernels[k->name] = [NSValue valueWithPointer:k];
        }
    }
    return g;
}

static id<MTLBuffer> nedo_buffer(NedoGpu *g, NSString *name, size_t bytes) {
    id<MTLBuffer> b = g->buffers[name];
    if (b && b.length >= bytes) return b;
    id<MTLBuffer> nb = [g->dev newBufferWithLength:MAX(bytes, 16u) options:MTLResourceStorageModeShared];
    if (!nb) NEDO_DIE("cannot allocate %zu bytes for %s", bytes, name.UTF8String);
    memset(nb.contents, 0, nb.length);
    if (b) memcpy(nb.contents, b.contents, b.length);
    g->buffers[name] = nb;
    return nb;
}
static void *nedo_ptr(NedoGpu *g, NSString *name) {
    id<MTLBuffer> b = g->buffers[name];
    if (!b) NEDO_DIE("no buffer %s", name.UTF8String);
    return b.contents;
}
static id<MTLBuffer> nedo_upload(NedoGpu *g, NSString *name, const void *data, size_t bytes) {
    id<MTLBuffer> b = nedo_buffer(g, name, bytes);
    if (bytes && data) memcpy(b.contents, data, bytes);
    return b;
}

static void nedo_begin(NedoGpu *g) {
    g->cb = [g->queue commandBuffer];
    g->enc = [g->cb computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
}
// Dispatch `groups` workgroups (or `threads` threads when groups == 0) of kernel `name`.
static void nedo_dispatch_groups(NedoGpu *g, NSString *name, NSUInteger groups) {
    NSValue *v = g->kernels[name];
    if (!v) NEDO_DIE("unknown kernel %s", name.UTF8String);
    NedoKernel *k = v.pointerValue;
    if (!groups) return;
    [g->enc setComputePipelineState:k->pso];
    for (NSUInteger i = 0; i < k->bindingNames.count; ++i) {
        NSString *bn = k->bindingNames[i];
        if (!bn.length) continue;
        id<MTLBuffer> b = g->buffers[bn];
        if (!b) NEDO_DIE("kernel %s binds %s, which is not allocated", name.UTF8String, bn.UTF8String);
        [g->enc setBuffer:b offset:0 atIndex:i];
    }
    [g->enc dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:k->threads];
}
static void nedo_dispatch_threads(NedoGpu *g, NSString *name, NSUInteger threads) {
    NedoKernel *k = [g->kernels[name] pointerValue];
    if (!k) NEDO_DIE("unknown kernel %s", name.UTF8String);
    nedo_dispatch_groups(g, name, (threads + k->threads.width - 1) / k->threads.width);
}
static void nedo_end_wait(NedoGpu *g) {
    [g->enc endEncoding];
    [g->cb commit];
    [g->cb waitUntilCompleted];
    if (g->cb.status != MTLCommandBufferStatusCompleted)
        NEDO_DIE("command buffer failed: %s", g->cb.error.localizedDescription.UTF8String);
    g->gpuMs += (g->cb.GPUEndTime - g->cb.GPUStartTime) * 1000.0;
    g->cb = nil;
    g->enc = nil;
}
