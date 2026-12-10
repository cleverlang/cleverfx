// Many-light tree: the layout shared by the host builder (light_tree.h) and the kernels
// (optics_lighttree.h). Every emitter of the scene (the analytic lights of the packed scene and
// each triangle of an emissive mesh) is a leaf of one binary light BVH whose nodes carry the
// PBRT-v4 light bounds: box, power, normal cone (theta_o, theta_e) and a two-sided flag.
#pragma once

#ifdef __METAL_VERSION__
#define LT_FLOAT3 packed_float3
#else
typedef struct { float x, y, z; } LtFloat3;
#define LT_FLOAT3 LtFloat3
#endif

enum {
  LT_NODE_SLOT = 20,
  LT_EMITTER_SLOT = 21,
  LT_INSTANCE_SLOT = 22,
  LT_PARAMS_SLOT = 23,
  LT_LEAF = 0x80000000u,      // LtNode.child: a leaf holding emitter (child & ~LT_LEAF)
  LT_ROOT = 0xffffffffu,      // LtNode.parent of the root; LtInstance base of a non-emitting instance
  LT_ANALYTIC = 0u,           // LtEmitter.kind: scene light `light` (sphere, rect, one-sided rect)
  LT_TRIANGLE = 1u,           // a world-space emissive triangle p0, p0 + e1, p0 + e2
};

typedef struct {
  LT_FLOAT3 lo; float power;  // box; emitted power (luminance-weighted watts, up to a constant)
  LT_FLOAT3 hi; float cosO;   // cos theta_o: the normals' spread about axis
  LT_FLOAT3 axis; float cosE; // cos theta_e: the emission spread about each normal
  unsigned child, parent, twoSided, pad;
} LtNode;

typedef struct {
  LT_FLOAT3 p0; unsigned kind;
  LT_FLOAT3 e1; unsigned light; // LT_ANALYTIC: the scene light index (its MIS identity)
  LT_FLOAT3 e2; float area;
  LT_FLOAT3 rad; unsigned leaf; // radiance; the node of this emitter's leaf
} LtEmitter;

typedef struct {
  unsigned nodes, emitters, analytic, instances;
} LtParams;

#ifndef __METAL_VERSION__
_Static_assert(sizeof(LtNode) == 64 && sizeof(LtEmitter) == 64, "light tree layout");
#endif
