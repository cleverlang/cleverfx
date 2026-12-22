/* GPU records of engine/src/gpu/types.clvr as C, shared by the renderer and the bench. */
#pragma once
#include <stdint.h>
#include "cfx_hal.h"
typedef struct { uint32_t triOffset, vertOffset, materialId, flags, tint, userID, lightIndex, moved; } InstanceShade;
typedef struct { float p[3], n[3], uv[2], t[4]; } MeshVert;
typedef struct { uint32_t i[3], surface; } MeshTri;
typedef struct {
  uint32_t kind, flags, pattern, texMode;
  float col[3], rough, aux[3], ior, strength, coatRough, bumpAmp, bumpScale, metallic, abbe, filmNm, filmIor, filmVar, waveAmp,
      waveScale, flowSpeed, rectA[4], rectB[4], texScale, triSharpness, normalScale, slopeLo, slopeHi, heightBlend, emitScale, reserved;
} MaterialGpu;
typedef struct {
  uint32_t pattern, anisoCircular, hasCol2, texColor;
  float col2[3], scale, wetness, rib, aniso, anisoRot, axis[3], sheen, sheenCol[3], sheenRough, mfp[3], sss, sssAniso;
  uint32_t texNormal, texRough;
  float alpha;
  uint32_t texAlpha, texEmit;
  float emit[3], pad[3];
} OpticsGpu;
typedef struct { uint32_t kind, flags, primitive, reach; float rad[3], power, c[3], radius, u[3], invArea, v[3], boundR, n[3], smooth; } LightGpu;
typedef struct {
  uint32_t width, height, samples, first, seed, firstTile, tilesPerWave, tilesX, maxDepth, rrDepth, lightCount, flags, maxDiffuse,
      maxGlossy, maxTransmit, risCandidates;
  float pos[3], lensRadius, right[3], focus, up[3], tanX, fwd[3], tanY, shiftX, shiftY, aspect, shutter;
  float pPos[3], pLensRadius, pRight[3], pFocus, pUp[3], pTanX, pFwd[3], pTanY, pShiftX, pShiftY, pAspect, clampLimit;
  float animTime, rayOffset, exposure;
  uint32_t stride;
  float clampDirect, pad[3];
} FrameUniforms;
typedef struct {
  uint32_t flags, hdriWidth, hdriHeight, pad0;
  float sun[3], sunCos, solar[3], solarExposure, turbidity, clouds, hdriRot, hdriStrength, haze[3], hazeDensity, hazeFalloff, sunScatter,
      hazeTintOn, hazeLimit, zenith[3], pad1, nadir[3], pad2, env[3], pad3;
} SkyUniforms;
typedef struct { float inv[4][4], nrm[3][4], prev[4][4], origin[4]; uint32_t moved, pad[3]; } HwRtInstance;
_Static_assert(sizeof(MaterialGpu) == 160 && sizeof(OpticsGpu) == 144 && sizeof(LightGpu) == 96 && sizeof(FrameUniforms) == 256 && sizeof(SkyUniforms) == 144 &&
               sizeof(HwRtInstance) == 208 && sizeof(MeshVert) == 48 && sizeof(cfx_instance) == 112, "GPU ABI (types.clvr)");
