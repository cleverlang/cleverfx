// Caustic light tracing, host side: which lights and glass the photons use, and the per-frame passes
// (kernels in optics_caustics.h). Included by cleverfx_rt.m after hwrt_accel.h and optics.h.
#pragma once
#include "caustics_shared.h"

typedef struct {
  id<MTLComputePipelineState> photons, resolve;
  id<MTLBuffer> splat;
  CausticParams params;
  uint32_t photonsPerSample;
} CausticLT;

static float caustic_lum(simd_float3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

static simd_float3 caustic_xform(MTLPackedFloat4x3 m, simd_float3 p) {
  return (simd_float3){m.columns[0].x, m.columns[0].y, m.columns[0].z} * p.x +
         (simd_float3){m.columns[1].x, m.columns[1].y, m.columns[1].z} * p.y +
         (simd_float3){m.columns[2].x, m.columns[2].y, m.columns[2].z} * p.z +
         (simd_float3){m.columns[3].x, m.columns[3].y, m.columns[3].z};
}

static float caustic_scale(MTLPackedFloat4x3 m) {
  float s = 0.0f;
  for (int c = 0; c < 3; ++c)
    s = fmaxf(s, sqrtf(m.columns[c].x * m.columns[c].x + m.columns[c].y * m.columns[c].y + m.columns[c].z * m.columns[c].z));
  return s;
}

// Lights flagged `caustics` (by power) and bounding spheres of the glass they can reach (by the solid
// angle they subtend from those lights). Returns how many caustic lights the scene has; the photons
// cover them only when that is 1..CAUSTIC_MAX_LIGHTS (the camera paths drop paths into all of them).
static uint32_t caustic_setup(CausticParams *cp, const uint32_t *sc, const HwRtAccel *hw, int slot) {
  uint32_t mode = cp->mode, found = 0;
  memset(cp, 0, sizeof(*cp));
  cp->mode = mode;
  float power[CAUSTIC_MAX_LIGHTS] = {0}, total = 0.0f;
  simd_float3 centers[CAUSTIC_MAX_LIGHTS];
  for (uint32_t pi = 0; pi < sc[0]; ++pi) {
    uint32_t pb = 64u + pi * 20u, light = sc[pb + 3u];
    if (!(sc[pb + 2u] & 32u) || light >= sc[1]) continue;
    if (++found > CAUSTIC_MAX_LIGHTS) continue;
    uint32_t lb = sc[4] + light * 20u;
    float area = sc[lb] == 0u ? 4.0f * (float)M_PI * bits_f32(sc[lb + 8u]) * bits_f32(sc[lb + 8u])
                              : 1.0f / fmaxf(bits_f32(sc[lb + 18u]), 1e-12f);
    float p = caustic_lum(sc_v3(sc, lb + 2u)) * area * (sc[lb] == 1u ? 2.0f : 1.0f);
    if (!(p > 0.0f)) continue;
    centers[cp->nLights] = sc_v3(sc, lb + 5u);
    cp->lights[cp->nLights] = light;
    power[cp->nLights++] = p;
    total += p;
  }
  if (!cp->nLights || found > CAUSTIC_MAX_LIGHTS) return found;
  for (uint32_t k = 0; k < cp->nLights; ++k) {
    cp->lightCdf[k] = (k ? cp->lightCdf[k - 1] : 0.0f) + power[k] / total;
  }
  cp->lightCdf[cp->nLights - 1] = 1.0f;

  const MTLAccelerationStructureUserIDInstanceDescriptor *inst =
      hw && hw->desc[slot] ? hw->desc[slot].instanceDescriptorBuffer.contents : NULL;
  const MeshVert *verts = hw && hw->mesh.vertices ? hw->mesh.vertices.contents : NULL;
  const simd_uint4 *tris = hw && hw->mesh.triangles ? hw->mesh.triangles.contents : NULL;
  const MeshInfo *infos = hw && hw->mesh.instances ? hw->mesh.instances.contents : NULL;
  CausticTarget all[256];
  float weight[256];
  uint32_t n = 0;
  for (uint32_t pi = 0; pi < sc[0] && n < 256u; ++pi) {
    uint32_t pb = 64u + pi * 20u, type = sc[pb];
    if (sc[sc[5] + sc[pb + 1u] * 12u] != 2u || (hw && hw->hidden && hw->hidden[pi])) continue; // GLASS
    MTLPackedFloat4x3 m = inst ? inst[pi].transformationMatrix
                               : (MTLPackedFloat4x3){{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}}};
    simd_float3 c;
    float r;
    if (type == 0u) {
      c = caustic_xform(m, sc_v3(sc, pb + 4u));
      r = bits_f32(sc[pb + 7u]) * caustic_scale(m);
    } else if (type == 1u || type == 3u) {
      simd_float3 lo = sc_v3(sc, pb + 4u), hi = sc_v3(sc, pb + 7u);
      c = caustic_xform(m, (lo + hi) * 0.5f);
      r = 0.5f * simd_length(hi - lo) * caustic_scale(m);
    } else if (type == HWRT_MESH_TYPE && verts && infos) {
      const MeshInfo *info = &infos[pi];
      simd_float3 lo = {INFINITY, INFINITY, INFINITY}, hi = -lo;
      for (uint32_t k = 0; k < info->triangleCount; ++k) {
        simd_uint4 ids = tris[info->triOffset + k];
        for (int j = 0; j < 3; ++j) {
          MTLPackedFloat3 o = verts[info->vertOffset + ids[j]].pos;
          simd_float3 q = caustic_xform(m, (simd_float3){o.x, o.y, o.z});
          lo = simd_min(lo, q);
          hi = simd_max(hi, q);
        }
      }
      if (!(lo.x <= hi.x)) continue;
      c = (lo + hi) * 0.5f;
      r = 0.5f * simd_length(hi - lo);
    } else {
      continue; // other glass shapes rely on the cosine share
    }
    float w = 0.0f;
    for (uint32_t k = 0; k < cp->nLights; ++k) {
      float d2 = simd_length_squared(c - centers[k]);
      float cosMax = d2 > r * r ? sqrtf(1.0f - r * r / d2) : -1.0f;
      w += power[k] / total * (1.0f - cosMax);
    }
    all[n] = (CausticTarget){{c.x, c.y, c.z}, r * 1.001f + 1e-4f};
    weight[n++] = w;
  }
  // Keep the targets with the largest solid angles.
  for (uint32_t i = 0; i < n && cp->nTargets < CAUSTIC_MAX_TARGETS; ++i) {
    uint32_t best = i;
    for (uint32_t j = i + 1; j < n; ++j)
      if (weight[j] > weight[best]) best = j;
    CausticTarget t = all[i]; all[i] = all[best]; all[best] = t;
    float wt = weight[i]; weight[i] = weight[best]; weight[best] = wt;
    cp->targets[cp->nTargets++] = all[i];
  }
  float sum = 0.0f;
  for (uint32_t k = 0; k < cp->nTargets; ++k) sum += weight[k];
  for (uint32_t k = 0; k < cp->nTargets; ++k)
    cp->targetCdf[k] = (k ? cp->targetCdf[k - 1] : 0.0f) + (sum > 0.0f ? weight[k] / sum : 1.0f / cp->nTargets);
  if (cp->nTargets) cp->targetCdf[cp->nTargets - 1] = 1.0f;
  cp->fallback = 0.1f;
  return found;
}

// One frame's photons (photonsPerSample x spp, in dispatches of at most 4M) and the resolve into acc,
// which the trace passes fill with sums over spp samples: each splat is scaled by spp / photons.
static void encode_caustics(id<MTLCommandBuffer> cb, CausticLT *lt, const HwRtAccel *hw, const OpticsFrame *optics,
                            int slot, id<MTLBuffer> scene, id<MTLBuffer> acc, uint32_t w, uint32_t h,
                            uint32_t spp, uint32_t seed, uint64_t *passCounter) {
  uint64_t total = (uint64_t)lt->photonsPerSample * spp;
  uint64_t caps[6] = {0, w, h, 0, 1, seed};
  for (uint64_t done = 0; done < total;) {
    uint32_t n = (uint32_t)MIN(total - done, (uint64_t)(4u << 20));
    CausticParams cp = lt->params;
    cp.photons = n;
    cp.pass = (uint32_t)(*passCounter)++;
    cp.seed = seed;
    cp.scale = (float)spp / (float)total;
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:lt->photons];
    [enc setBuffer:scene offset:0 atIndex:1];
    [enc setBytes:caps length:sizeof(caps) atIndex:2];
    bind_hwrt(enc, hw, slot);
    bind_optics(enc, optics, hw);
    [enc setBuffer:lt->splat offset:0 atIndex:CAUSTIC_SPLAT_SLOT];
    [enc setBytes:&cp length:sizeof(cp) atIndex:CAUSTIC_PARAMS_SLOT];
    NSUInteger tg = MIN((NSUInteger)64, lt->photons.maxTotalThreadsPerThreadgroup);
    [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    [enc endEncoding];
    done += n;
  }
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:lt->resolve];
  [enc setBuffer:acc offset:0 atIndex:0];
  [enc setBytes:caps length:sizeof(caps) atIndex:2];
  [enc setBuffer:lt->splat offset:0 atIndex:CAUSTIC_SPLAT_SLOT];
  [enc dispatchThreads:MTLSizeMake((NSUInteger)w * h, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  [enc endEncoding];
}
