// `nedo_sim net-test WEIGHTS IN OUT`: one forward pass of the learned optimizer on the GPU, for
// tests/test_network_parity.py. IN (little-endian): "NTST", u32 n, u32 nnz, f32 logScale[3],
// f32 maxLogScale, then f32x4 grad[n], lastG[n], lastU[n], u32 flags[n], u32 graphOffsets[n+1],
// u32 graphList[nnz]. OUT: f32 rms, f32 newLogScale[3], f32 historyLogScale[3], f32 controller[3],
// then f32 direction[n*3], h0[n*96], v[n*96], blockOut[n*96], hidden[n*96], update[n*3].
#pragma once
#include "nedo_gpu.h"

static void nedo_net_forward(NedoGpu *g, uint32_t n) {
    NedoParams *p = nedo_ptr(g, @"p");
    p->n = n;
    p->nTiles = (n + 7) / 8;
    p->nParts = (n + 255) / 256;
    nedo_buffer(g, @"part", (size_t)p->nParts * 16);
    nedo_buffer(g, @"pool", (size_t)p->nTiles * 96 * 4);
    nedo_buffer(g, @"stats", 64 * 4);
    nedo_buffer(g, @"h0", (size_t)n * 96 * 4);
    nedo_buffer(g, @"vn", (size_t)n * 96 * 4);
    nedo_buffer(g, @"direction", (size_t)n * 16);
    nedo_buffer(g, @"blockOut", (size_t)n * 96 * 4);
    nedo_buffer(g, @"hidden", (size_t)n * 96 * 4);
    nedo_dispatch_groups(g, @"nedoStatsPartial", p->nParts);
    nedo_dispatch_groups(g, @"nedoStatsFinal", 1);
    nedo_dispatch_groups(g, @"nedoEncode", p->nTiles);
    nedo_dispatch_groups(g, @"nedoBlock", p->nTiles);
    nedo_dispatch_groups(g, @"nedoScaleHead", 1);
}

static int nedo_net_test(NedoGpu *g, const char *weightsPath, const char *inPath, const char *outPath) {
    NedoWeights wts = nedo_load_weights(weightsPath);
    nedo_upload(g, @"w", wts.packed, NEDO_WEIGHT_FLOATS * sizeof(float));
    NSData *in = [NSData dataWithContentsOfFile:@(inPath)];
    if (!in || in.length < 28 || memcmp(in.bytes, "NTST", 4)) NEDO_DIE("bad net-test input %s", inPath);
    const uint8_t *b = in.bytes;
    uint32_t n, nnz;
    memcpy(&n, b + 4, 4);
    memcpy(&nnz, b + 8, 4);
    float ls[4];
    memcpy(ls, b + 12, 16);
    size_t at = 28;
    NedoParams params = {0};
    params.minLogScale = -20.0f;
    params.maxLogScale = ls[3];
    nedo_upload(g, @"p", &params, sizeof(params));
    nedo_upload(g, @"grad", b + at, (size_t)n * 16); at += (size_t)n * 16;
    nedo_upload(g, @"lastG", b + at, (size_t)n * 16); at += (size_t)n * 16;
    nedo_upload(g, @"lastU", b + at, (size_t)n * 16); at += (size_t)n * 16;
    nedo_upload(g, @"flags", b + at, (size_t)n * 4); at += (size_t)n * 4;
    nedo_upload(g, @"graphOffsets", b + at, (size_t)(n + 1) * 4); at += (size_t)(n + 1) * 4;
    nedo_upload(g, @"graphList", b + at, (size_t)nnz * 4); at += (size_t)nnz * 4;
    if (at != in.length) NEDO_DIE("net-test input size mismatch (%zu vs %lu)", at, (unsigned long)in.length);
    float *logScale = nedo_buffer(g, @"logScale", 64 * 4).contents;
    logScale[0] = ls[0]; logScale[1] = ls[1]; logScale[2] = ls[2];

    nedo_begin(g);
    nedo_net_forward(g, n);
    nedo_end_wait(g);

    NSMutableData *out = [NSMutableData data];
    const float *stats = nedo_ptr(g, @"stats");
    const float *lsOut = nedo_ptr(g, @"logScale");
    [out appendBytes:stats length:4];
    [out appendBytes:lsOut + 4 length:12];
    [out appendBytes:lsOut length:12];
    [out appendBytes:lsOut + 8 length:12];
    const float *dir = nedo_ptr(g, @"direction");
    for (uint32_t i = 0; i < n; ++i) [out appendBytes:dir + 4 * i length:12];
    [out appendBytes:nedo_ptr(g, @"h0") length:(size_t)n * 96 * 4];
    [out appendBytes:nedo_ptr(g, @"vn") length:(size_t)n * 96 * 4];
    [out appendBytes:nedo_ptr(g, @"blockOut") length:(size_t)n * 96 * 4];
    [out appendBytes:nedo_ptr(g, @"hidden") length:(size_t)n * 96 * 4];
    for (uint32_t i = 0; i < n; ++i)
        for (int a = 0; a < 3; ++a) {
            float u = expf(lsOut[4 + a]) * dir[4 * i + a];
            [out appendBytes:&u length:4];
        }
    [out writeToFile:@(outPath) atomically:YES];
    fprintf(stderr, "net-test: n=%u gpu %.3f ms\n", n, g->gpuMs);
    return 0;
}
