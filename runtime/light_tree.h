// Many-light tree, host side: gathers every emitter (the packed scene's analytic lights, then each
// triangle of every emissive mesh instance in world space) and builds a binary light BVH over them
// with PBRT-v4's light bounds and its SAOH split cost (Conty Estevez & Kulla 2018; Pharr et al.,
// PBRT 4th ed. 12.6.3). Kernels sample it by a stochastic descent and evaluate the probability of a
// given emitter from its leaf to the root, for MIS (optics_lighttree.h).
#pragma once
#include "light_tree_shared.h"

typedef struct LightTree {
  id<MTLBuffer> nodes, emitters, instances;
  LtParams params;
  uint32_t meshEmitters;  // emissive mesh triangles
  uint32_t *lightWords;   // the light table it was built from (a rebuild check)
  uint32_t lightWordCount;
  NSData *meshLightState;
  double buildMs;
} LightTree;

typedef struct {
  simd_float3 lo, hi, w;
  float phi, cosO, cosE;
  BOOL twoSided;
} LtBounds;

static LtFloat3 lt_f3(simd_float3 v) { return (LtFloat3){v.x, v.y, v.z}; }
static float lt_lum(simd_float3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }
static float lt_clampf(float x, float a, float b) { return x < a ? a : x > b ? b : x; }

static float lt_angle(simd_float3 a, simd_float3 b) {
  // Robust angle between unit vectors.
  if (simd_dot(a, b) < 0.0f) return (float)M_PI - 2.0f * asinf(lt_clampf(simd_length(a + b) * 0.5f, 0, 1));
  return 2.0f * asinf(lt_clampf(simd_length(b - a) * 0.5f, 0, 1));
}

static simd_float3 lt_rotate(simd_float3 v, simd_float3 axis, float angle) {
  float c = cosf(angle), s = sinf(angle);
  return v * c + simd_cross(axis, v) * s + axis * simd_dot(axis, v) * (1.0f - c);
}

// The bounding cone of two direction cones (PBRT-v4 DirectionCone Union).
static void lt_cone_union(simd_float3 wa, float cosA, simd_float3 wb, float cosB, simd_float3 *w, float *cosOut) {
  float ta = acosf(lt_clampf(cosA, -1, 1)), tb = acosf(lt_clampf(cosB, -1, 1)), td = lt_angle(wa, wb);
  if (fminf(td + tb, (float)M_PI) <= ta) { *w = wa; *cosOut = cosA; return; }
  if (fminf(td + ta, (float)M_PI) <= tb) { *w = wb; *cosOut = cosB; return; }
  float to = (ta + td + tb) * 0.5f;
  simd_float3 wr = simd_cross(wa, wb);
  if (to >= (float)M_PI || simd_length_squared(wr) == 0.0f) { *w = wa; *cosOut = -1.0f; return; }
  *w = lt_rotate(wa, simd_normalize(wr), to - ta);
  *cosOut = cosf(to);
}

static LtBounds lt_union(LtBounds a, LtBounds b) {
  if (a.phi <= 0.0f) return b.phi > 0.0f ? b : (LtBounds){simd_min(a.lo, b.lo), simd_max(a.hi, b.hi), a.w, 0, a.cosO, a.cosE, NO};
  if (b.phi <= 0.0f) return a;
  LtBounds u = {simd_min(a.lo, b.lo), simd_max(a.hi, b.hi), 0, a.phi + b.phi, 0, fminf(a.cosE, b.cosE), a.twoSided || b.twoSided};
  lt_cone_union(a.w, a.cosO, b.w, b.cosO, &u.w, &u.cosO);
  return u;
}

// PBRT-v4 BVHLightSampler::EvaluateCost: power x the solid-angle measure of the cone x the box area,
// with Kr penalising thin boxes split along their short side.
static float lt_cost(LtBounds b, simd_float3 extent, int axis) {
  if (b.phi <= 0.0f) return 0.0f;
  float to = acosf(lt_clampf(b.cosO, -1, 1)), te = acosf(lt_clampf(b.cosE, -1, 1));
  float tw = fminf(to + te, (float)M_PI), so = sqrtf(fmaxf(1.0f - b.cosO * b.cosO, 0.0f));
  float mOmega = 2.0f * (float)M_PI * (1.0f - b.cosO) +
                 (float)M_PI * 0.5f * (2.0f * tw * so - cosf(to - 2.0f * tw) - 2.0f * to * so + b.cosO);
  simd_float3 d = simd_max(b.hi - b.lo, 0.0f);
  float area = 2.0f * (d.x * d.y + d.y * d.z + d.z * d.x);
  float kr = fmaxf(fmaxf(extent.x, extent.y), extent.z) / fmaxf(extent[axis], 1e-12f);
  return b.phi * mOmega * kr * area;
}

typedef struct {
  LtBounds *bounds;  // per emitter
  simd_float3 *centroid;
  uint32_t *order;   // emitter indices, partitioned in place
  LtNode *nodes;
  LtEmitter *emitters;
  uint32_t count;
} LtBuild;

static void lt_write_node(LtNode *n, LtBounds b, uint32_t child, uint32_t parent) {
  *n = (LtNode){lt_f3(b.lo), b.phi, lt_f3(b.hi), b.cosO, lt_f3(b.w), b.cosE, child, parent, b.twoSided ? 1u : 0u, 0};
}

static LtBounds lt_build_node(LtBuild *t, uint32_t node, uint32_t parent, uint32_t first, uint32_t n) {
  if (n == 1) {
    uint32_t e = t->order[first];
    lt_write_node(&t->nodes[node], t->bounds[e], LT_LEAF | e, parent);
    t->emitters[e].leaf = node;
    return t->bounds[e];
  }
  simd_float3 clo = t->centroid[t->order[first]], chi = clo;
  for (uint32_t i = first + 1; i < first + n; ++i) {
    clo = simd_min(clo, t->centroid[t->order[i]]);
    chi = simd_max(chi, t->centroid[t->order[i]]);
  }
  simd_float3 extent = chi - clo;
  enum { BUCKETS = 12 };
  int bestAxis = -1, bestSplit = 0;
  float bestCost = INFINITY;
  for (int axis = 0; axis < 3; ++axis) {
    if (extent[axis] <= 0.0f) continue;
    LtBounds bucket[BUCKETS];
    BOOL used[BUCKETS] = {0};
    for (uint32_t i = first; i < first + n; ++i) {
      uint32_t e = t->order[i];
      int b = (int)(BUCKETS * (t->centroid[e][axis] - clo[axis]) / extent[axis]);
      b = b < 0 ? 0 : b >= BUCKETS ? BUCKETS - 1 : b;
      bucket[b] = used[b] ? lt_union(bucket[b], t->bounds[e]) : t->bounds[e];
      used[b] = YES;
    }
    for (int s = 0; s < BUCKETS - 1; ++s) {
      LtBounds below = {0}, above = {0};
      BOOL hasBelow = NO, hasAbove = NO;
      for (int b = 0; b <= s; ++b)
        if (used[b]) { below = hasBelow ? lt_union(below, bucket[b]) : bucket[b]; hasBelow = YES; }
      for (int b = s + 1; b < BUCKETS; ++b)
        if (used[b]) { above = hasAbove ? lt_union(above, bucket[b]) : bucket[b]; hasAbove = YES; }
      if (!hasBelow || !hasAbove) continue;
      float cost = lt_cost(below, extent, axis) + lt_cost(above, extent, axis);
      if (cost < bestCost) { bestCost = cost; bestAxis = axis; bestSplit = s; }
    }
  }
  uint32_t mid = first + n / 2;
  if (bestAxis >= 0) {
    uint32_t lo = first, hi = first + n;
    while (lo < hi) {
      uint32_t e = t->order[lo];
      int b = (int)(BUCKETS * (t->centroid[e][bestAxis] - clo[bestAxis]) / extent[bestAxis]);
      b = b < 0 ? 0 : b >= BUCKETS ? BUCKETS - 1 : b;
      if (b <= bestSplit) lo++;
      else { t->order[lo] = t->order[--hi]; t->order[hi] = e; }
    }
    if (lo > first && lo < first + n) mid = lo;
  }
  // Children are allocated as a pair: the sibling of node c is c ^ 1 relative to the pair.
  uint32_t child = t->count;
  t->count += 2;
  LtBounds a = lt_build_node(t, child, node, first, mid - first);
  LtBounds b = lt_build_node(t, child + 1, node, mid, first + n - mid);
  LtBounds u = lt_union(a, b);
  lt_write_node(&t->nodes[node], u, child, parent);
  return u;
}

static LtBounds lt_point_bounds(simd_float3 lo, simd_float3 hi, simd_float3 w, float phi, float cosO, BOOL twoSided) {
  return (LtBounds){lo, hi, w, phi, cosO, 0.0f, twoSided};
}

static void light_tree_free(LightTree *t) {
  free(t->lightWords);
  *t = (LightTree){0};
}

// Mesh lights can move or change radiance without changing the analytic light table.
static NSData *mesh_light_state(const uint32_t *sc, const HwRtAccel *hw, int slot) {
  if (!hw || !hw->mesh.vertices) return nil;
  NSMutableData *state = [NSMutableData data];
  const MTLAccelerationStructureUserIDInstanceDescriptor *inst = hw->desc[slot].instanceDescriptorBuffer.contents;
  for (uint32_t pi = 0; pi < MIN(sc[0], hw->primInstances); ++pi) {
    uint32_t pb = 64u + pi * PEN_PRIM_WORDS;
    uint32_t mb = sc[5] + sc[pb + 1] * PEN_MAT_WORDS;
    if (sc[pb] != HWRT_MESH_TYPE || sc[mb] != 4u) continue;
    [state appendBytes:&pi length:sizeof(pi)];
    [state appendBytes:sc + mb + 5 length:3 * sizeof(uint32_t)];
    [state appendBytes:&inst[pi].mask length:sizeof(inst[pi].mask)];
    [state appendBytes:&inst[pi].transformationMatrix length:sizeof(inst[pi].transformationMatrix)];
  }
  return state;
}

// sc: the packed scene; hw: the accel (mesh instances and their transforms), or NULL.
static LightTree build_light_tree(id<MTLDevice> dev, const uint32_t *sc, const HwRtAccel *hw, int slot) {
  double t0 = now_s();
  LightTree tree = {0};
  tree.meshLightState = mesh_light_state(sc, hw, slot);
  uint32_t nLights = sc[1], lightBase = sc[4];
  uint32_t instances = hw ? hw->primInstances : 0;
  NSMutableData *emitterData = [NSMutableData dataWithLength:nLights * sizeof(LtEmitter)];
  NSMutableData *boundData = [NSMutableData dataWithLength:nLights * sizeof(LtBounds)];
  uint32_t *instanceBase = malloc(MAX(instances, 1u) * sizeof(uint32_t));
  for (uint32_t i = 0; i < MAX(instances, 1u); ++i) instanceBase[i] = LT_ROOT;

  for (uint32_t l = 0; l < nLights; ++l) {
    const uint32_t *w = sc + lightBase + l * 20u;
    simd_float3 rad = sc_v3(sc, lightBase + l * 20u + 2u), c = sc_v3(sc, lightBase + l * 20u + 5u);
    float L = fmaxf(lt_lum(rad), 0.0f);
    LtEmitter *e = (LtEmitter *)emitterData.mutableBytes + l;
    LtBounds *b = (LtBounds *)boundData.mutableBytes + l;
    *e = (LtEmitter){.kind = LT_ANALYTIC, .light = l, .rad = lt_f3(rad), .p0 = lt_f3(c)};
    if (w[0] == 0u) {
      float r = bits_f32(w[8]);
      e->area = 4.0f * (float)M_PI * r * r;
      *b = lt_point_bounds(c - r, c + r, (simd_float3){0, 0, 1}, (float)M_PI * e->area * L, -1.0f, NO);
    } else {
      simd_float3 u = sc_v3(sc, lightBase + l * 20u + 8u), v = sc_v3(sc, lightBase + l * 20u + 11u);
      simd_float3 n = sc_v3(sc, lightBase + l * 20u + 15u);
      float invArea = bits_f32(w[18]);
      e->area = invArea > 0.0f ? 1.0f / invArea : 0.0f;
      simd_float3 ext = simd_abs(u) + simd_abs(v);
      BOOL two = w[0] == 1u;
      *b = lt_point_bounds(c - ext, c + ext, simd_normalize(n), (two ? 2.0f : 1.0f) * (float)M_PI * e->area * L, 1.0f, two);
    }
  }

  // Emissive meshes: every triangle of every instance, in world space.
  if (hw && hw->mesh.vertices && hw->desc[slot]) {
    const MeshVert *verts = hw->mesh.vertices.contents;
    const simd_uint4 *tris = hw->mesh.triangles.contents;
    const MeshInfo *infos = hw->mesh.instances.contents;
    const MTLAccelerationStructureUserIDInstanceDescriptor *inst = hw->desc[slot].instanceDescriptorBuffer.contents;
    for (uint32_t pi = 0; pi < sc[0] && pi < instances; ++pi) {
      uint32_t pb = 64u + pi * 20u;
      if (!inst[pi].mask || sc[pb] != HWRT_MESH_TYPE || (hw->hidden && hw->hidden[pi])) continue;
      uint32_t mb = sc[5] + sc[pb + 1u] * 12u;
      if (sc[mb] != 4u) continue; // EMIT
      simd_float3 rad = sc_v3(sc, mb + 5u);
      float L = fmaxf(lt_lum(rad), 0.0f);
      if (L <= 0.0f) continue;
      const MeshInfo *info = &infos[pi];
      MTLPackedFloat4x3 m = inst[pi].transformationMatrix;
      simd_float3 col[4];
      for (int c = 0; c < 4; ++c) col[c] = (simd_float3){m.columns[c].x, m.columns[c].y, m.columns[c].z};
      uint32_t first = (uint32_t)(emitterData.length / sizeof(LtEmitter));
      instanceBase[pi] = first;
      [emitterData increaseLengthBy:info->triangleCount * sizeof(LtEmitter)];
      [boundData increaseLengthBy:info->triangleCount * sizeof(LtBounds)];
      LtEmitter *e = (LtEmitter *)emitterData.mutableBytes + first;
      LtBounds *b = (LtBounds *)boundData.mutableBytes + first;
      for (uint32_t k = 0; k < info->triangleCount; ++k) {
        simd_uint4 ids = tris[info->triOffset + k];
        simd_float3 q[3];
        for (int j = 0; j < 3; ++j) {
          MTLPackedFloat3 o = verts[info->vertOffset + ids[j]].pos;
          q[j] = col[0] * o.x + col[1] * o.y + col[2] * o.z + col[3];
        }
        simd_float3 e1 = q[1] - q[0], e2 = q[2] - q[0], cr = simd_cross(e1, e2);
        float area = 0.5f * simd_length(cr);
        e[k] = (LtEmitter){lt_f3(q[0]), LT_TRIANGLE, lt_f3(e1), LT_ROOT, lt_f3(e2), area, lt_f3(rad), 0};
        simd_float3 n = area > 0.0f ? cr / (2.0f * area) : (simd_float3){0, 0, 1};
        b[k] = lt_point_bounds(simd_min(q[0], simd_min(q[1], q[2])), simd_max(q[0], simd_max(q[1], q[2])), n,
                               2.0f * (float)M_PI * area * L, 1.0f, YES);
      }
      tree.meshEmitters += info->triangleCount;
    }
  }

  uint32_t count = (uint32_t)(emitterData.length / sizeof(LtEmitter));
  tree.params = (LtParams){0, count, nLights, MAX(instances, 1u)};
  if (count) {
    LtBuild b = {boundData.mutableBytes, malloc(count * sizeof(simd_float3)), malloc(count * sizeof(uint32_t)),
                 calloc(2u * count, sizeof(LtNode)), emitterData.mutableBytes, 1};
    for (uint32_t i = 0; i < count; ++i) {
      b.order[i] = i;
      b.centroid[i] = (b.bounds[i].lo + b.bounds[i].hi) * 0.5f;
    }
    lt_build_node(&b, 0, LT_ROOT, 0, count);
    tree.params.nodes = b.count;
    tree.nodes = [dev newBufferWithBytes:b.nodes length:b.count * sizeof(LtNode) options:MTLResourceStorageModeShared];
    free(b.centroid);
    free(b.order);
    free(b.nodes);
  } else {
    LtNode none = {.child = LT_LEAF, .parent = LT_ROOT};
    tree.nodes = [dev newBufferWithBytes:&none length:sizeof(none) options:MTLResourceStorageModeShared];
  }
  if (!count) [emitterData increaseLengthBy:sizeof(LtEmitter)];
  tree.emitters = [dev newBufferWithBytes:emitterData.bytes length:MAX(emitterData.length, sizeof(LtEmitter))
                                  options:MTLResourceStorageModeShared];
  tree.instances = [dev newBufferWithBytes:instanceBase length:MAX(instances, 1u) * sizeof(uint32_t)
                                   options:MTLResourceStorageModeShared];
  free(instanceBase);
  if (!tree.nodes || !tree.emitters || !tree.instances) die("could not allocate the light tree");
  tree.lightWordCount = nLights * 20u;
  tree.lightWords = malloc(MAX(tree.lightWordCount, 1u) * sizeof(uint32_t));
  memcpy(tree.lightWords, sc + lightBase, tree.lightWordCount * sizeof(uint32_t));
  tree.buildMs = (now_s() - t0) * 1000.0;
  return tree;
}

// Analytic lights and emissive mesh instances can both move between frames.
static BOOL light_tree_stale(const LightTree *t, const uint32_t *sc, const HwRtAccel *hw, int slot) {
  return (t->meshLightState && ![t->meshLightState isEqualToData:mesh_light_state(sc, hw, slot)]) ||
         sc[1] * 20u != t->lightWordCount ||
         memcmp(t->lightWords, sc + sc[4], t->lightWordCount * sizeof(uint32_t)) != 0;
}

static void bind_light_tree(id<MTLComputeCommandEncoder> enc, const LightTree *t) {
  [enc setBuffer:t->nodes offset:0 atIndex:LT_NODE_SLOT];
  [enc setBuffer:t->emitters offset:0 atIndex:LT_EMITTER_SLOT];
  [enc setBuffer:t->instances offset:0 atIndex:LT_INSTANCE_SLOT];
  [enc setBytes:&t->params length:sizeof(t->params) atIndex:LT_PARAMS_SLOT];
}
