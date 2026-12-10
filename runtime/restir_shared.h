// ReSTIR DI buffers shared by the host (cleverfx_rt.m) and the kernels (optics_restir.h).
#pragma once
#include "light_tree_shared.h"

enum {
  RESTIR_CANONICAL_SLOT = 24, // candidates + temporal, per pixel
  RESTIR_FINAL_SLOT = 25,     // after spatial reuse: shaded, and the next sample's history
  RESTIR_SURFACE_SLOT = 26,   // this sample's primary vertices
  RESTIR_PREVIOUS_SLOT = 27,  // the last sample's primary vertices
  RESTIR_PARAMS_SLOT = 28,
  RESTIR_SURFACE_BYTES = 176, // sizeof(RestirSurface) in optics_restir.h
};

typedef struct {
  LT_FLOAT3 y; unsigned emitter; // a point on emitter `emitter` (LT_ROOT: empty)
  float W, M;                    // unbiased contribution weight; confidence
  unsigned active;               // built for an eligible primary vertex (else the path uses NEE)
  float pHat;                    // the target of y at the reservoir's own pixel
} RestirReservoir;

typedef struct {
  unsigned candidates, spatial, temporal, reproject; // candidates: from the light tree (plus one BSDF ray)
  float radius, maxM;
  unsigned pad0, pad1;
} RestirParams;

#ifndef __METAL_VERSION__
_Static_assert(sizeof(RestirReservoir) == 32 && sizeof(RestirParams) == 32, "ReSTIR layout");
#endif
