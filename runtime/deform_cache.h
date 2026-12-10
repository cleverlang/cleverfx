/* Deform caches: baked per-frame vertex positions (CFXD0001, written by simulation plugins such
 * as plugins/cfx-nedo) played back through the character path. A mesh path
 * `cloth.cfxdeform?deform=1` becomes a SkinRig with one identity palette entry; every frame the
 * CPU interpolates the cached positions at the film time, recomputes area-weighted normals and
 * UV tangents into that rig's per-slot input stream, and skin_deform + the BLAS rebuild/refit
 * of skin_encode_frame do the rest (shading and ray tracing see the same vertices).
 *
 * CFXD0001 (little endian): "CFXD0001", u32 version (1), u32 flags (bit 0: +Z up world),
 * u32 vertexCount, u32 triangleCount, u32 frameCount, u32 fpsNum, u32 fpsDen, u32 reserved,
 * f32 aabbMin[3], f32 aabbMax[3]; at byte 64: u32 triangles[3 * triangleCount],
 * f32 uv[2 * vertexCount], then f32 positions[3 * vertexCount] per frame (world, metres).
 */
#pragma once

static const uint8_t *deform_bytes(SkinRig *rig) { return rig->deformData.bytes; }

// Load the cache behind `file` into `mesh` (frame 0) and set up `rig` for playback.
static void deform_open(SkinRig *rig, NSString *file, PenMesh *mesh) {
    NSError *error = nil;
    NSData *data = [NSData dataWithContentsOfFile:file options:NSDataReadingMappedIfSafe error:&error];
    if (!data || data.length < 64 || memcmp(data.bytes, "CFXD0001", 8))
        skin_die(file, @"not a CFXD0001 deform cache");
    uint32_t h[7];
    memcpy(h, (const uint8_t *)data.bytes + 8, sizeof(h));
    uint32_t version = h[0], flags = h[1], nv = h[2], nt = h[3], frames = h[4], fpsNum = h[5], fpsDen = h[6];
    if (version != 1 || !(flags & 1u)) skin_die(file, @"unsupported deform cache (version or axes)");
    if (!nv || !nt || !frames || !fpsNum || !fpsDen) skin_die(file, @"empty deform cache");
    size_t need = 64 + (size_t)nt * 12 + (size_t)nv * 8 + (size_t)frames * nv * 12;
    if (data.length != need) skin_die(file, @"deform cache size does not match its header");
    rig->deform = YES;
    rig->deformData = data;
    rig->deformFrames = frames;
    rig->deformFps = (float)fpsNum / (float)fpsDen;
    rig->deformTriCount = nt;
    rig->deformTris = (const uint32_t *)(deform_bytes(rig) + 64);
    rig->deformUV = (const float *)(deform_bytes(rig) + 64 + (size_t)nt * 12);
    rig->deformPos = (const float *)(deform_bytes(rig) + 64 + (size_t)nt * 12 + (size_t)nv * 8);
    for (size_t i = 0; i < (size_t)nt * 3; ++i)
        if (rig->deformTris[i] >= nv) skin_die(file, @"deform cache triangle index out of range");
    mesh->nVerts = nv;
    mesh->nTris = nt;
    mesh->pos = malloc((size_t)nv * 12);
    mesh->nrm = calloc((size_t)nv * 3, 4);
    mesh->uv = malloc((size_t)nv * 8);
    mesh->idx = malloc((size_t)nt * 12);
    if (!mesh->pos || !mesh->nrm || !mesh->uv || !mesh->idx) skin_die(file, @"could not allocate the deform mesh");
    memcpy(mesh->pos, rig->deformPos, (size_t)nv * 12);
    memcpy(mesh->uv, rig->deformUV, (size_t)nv * 8);
    memcpy(mesh->idx, rig->deformTris, (size_t)nt * 12);
    rig->vertCount = nv;
    // Cloth turns over a lot: rebuild the BLAS each frame unless the query asks to refit.
    NSString *rebuild = skin_query_value(rig->query, @"rebuild");
    rig->rebuild = rebuild ? rebuild.intValue != 0 : YES;
    // One identity palette entry, no morph weights.
    rig->paletteCount = 1;
    rig->weightCount = 0;
    rig->vin = [NSMutableData dataWithLength:(size_t)nv * sizeof(SkinVertexIn)];
}

// Positions at film time t (linear between cached frames, clamped), then normals and tangents.
static void deform_frame(SkinRig *rig, float t, SkinVertexIn *out) {
    uint32_t nv = rig->vertCount, nt = rig->deformTriCount;
    float f = fmaxf(0.0f, (t + rig->timeOffset) * rig->deformFps);
    uint32_t i0 = (uint32_t)fminf(floorf(f), (float)(rig->deformFrames - 1));
    uint32_t i1 = MIN(i0 + 1, rig->deformFrames - 1);
    float a = i1 == i0 ? 0.0f : fminf(f - (float)i0, 1.0f);
    const float *p0 = rig->deformPos + (size_t)i0 * nv * 3, *p1 = rig->deformPos + (size_t)i1 * nv * 3;
    for (uint32_t i = 0; i < nv; ++i) {
        simd_float3 p = simd_make_float3(p0[3 * i], p0[3 * i + 1], p0[3 * i + 2]);
        if (a > 0) p += a * (simd_make_float3(p1[3 * i], p1[3 * i + 1], p1[3 * i + 2]) - p);
        out[i] = (SkinVertexIn){.pos = simd_make_float4(p, 1), .weights = {1, 0, 0, 0}};
    }
    const float *uv = rig->deformUV;
    for (uint32_t k = 0; k < nt; ++k) {
        const uint32_t *tri = rig->deformTris + 3 * k;
        simd_float3 x0 = out[tri[0]].pos.xyz, e1 = out[tri[1]].pos.xyz - x0, e2 = out[tri[2]].pos.xyz - x0;
        simd_float3 n = simd_cross(e1, e2); // area weighted
        float du1 = uv[2 * tri[1]] - uv[2 * tri[0]], dv1 = uv[2 * tri[1] + 1] - uv[2 * tri[0] + 1];
        float du2 = uv[2 * tri[2]] - uv[2 * tri[0]], dv2 = uv[2 * tri[2] + 1] - uv[2 * tri[0] + 1];
        float det = du1 * dv2 - du2 * dv1;
        simd_float3 tan = fabsf(det) > 1e-20f ? (e1 * dv2 - e2 * dv1) * (simd_length(n) / det) : simd_make_float3(0, 0, 0);
        for (int c = 0; c < 3; ++c) {
            out[tri[c]].nrm.xyz += n;
            out[tri[c]].tan.xyz += tan;
        }
    }
    for (uint32_t i = 0; i < nv; ++i) {
        simd_float3 n = out[i].nrm.xyz;
        float ln = simd_length(n);
        n = ln > 1e-30f ? n / ln : simd_make_float3(0, 0, 1);
        simd_float3 tan = out[i].tan.xyz - n * simd_dot(n, out[i].tan.xyz);
        float lt = simd_length(tan);
        if (!(lt > 1e-30f)) {
            tan = fabsf(n.x) < 0.9f ? simd_cross(n, simd_make_float3(1, 0, 0)) : simd_cross(n, simd_make_float3(0, 1, 0));
            lt = simd_length(tan);
        }
        out[i].nrm = simd_make_float4(n, 0);
        out[i].tan = simd_make_float4(tan / lt, 1);
    }
}
