// Caustic light tracing: buffers shared by the host (caustics.h) and the kernels (optics_caustics.h).
#pragma once
#include "light_tree_shared.h"

enum {
  CAUSTIC_SPLAT_SLOT = 29,  // float rgb per pixel (row-major), atomically accumulated
  CAUSTIC_PARAMS_SLOT = 30,
  CAUSTIC_MAX_LIGHTS = 8,
  CAUSTIC_MAX_TARGETS = 16,
};

typedef struct {
  LT_FLOAT3 center; float radius; // a bounding sphere of glass (world space)
} CausticTarget;

typedef struct {
  unsigned lights[CAUSTIC_MAX_LIGHTS]; // light indices flagged `caustics`
  float lightCdf[CAUSTIC_MAX_LIGHTS];  // selection by power
  CausticTarget targets[CAUSTIC_MAX_TARGETS];
  float targetCdf[CAUSTIC_MAX_TARGETS];
  unsigned nLights, nTargets, photons, pass; // photons in this dispatch; pass: decorrelates dispatches
  unsigned seed, mode, pad0, pad1;           // mode 1: splat direct light too (normalisation test)
  float fallback, scale, pad2, pad3;         // fallback: cosine-emission share; scale: splat to pixel
} CausticParams;
