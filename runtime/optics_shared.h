#pragma once

enum {
  OPT_SUN = 1u, OPT_HDRI = 2u, OPT_HAZE = 4u, OPT_SURFACE = 8u, OPT_MOTION = 16u, OPT_GLASSFX = 32u,
  // OPT_VOLUME = 64u (volume_shared.h): heterogeneous volumes
  OPT_UNIFORMS_SLOT = 14, OPT_SURFACE_SLOT = 15, OPT_CDF_SLOT = 16, OPT_MOTION_SLOT = 17,
  OPT_HDRI_TEXTURE = 4
};

typedef struct {
  unsigned flags, width, height, renderWidth;
  float sun[4];                 // unit direction, cos(radius)
  float solar[4];               // unattenuated sun tint, exposure
  float air[4];                 // turbidity, cloud coverage, HDRI rotation, HDRI strength
  float haze[4];                // in-scatter tint, sea-level density
  float volume[4];              // height falloff, sun scatter, shutter fraction, haze tint enabled
  float hazeEnv[4];             // mean HDRI radiance, scaled by environment strength
  float prevPos[4], prevRight[4], prevUp[4], prevForward[4];
  float prevLens[4];            // horizontal/vertical tangent, lens radius, focal distance
  float prevShift[4];           // lens shift x/y, aperture aspect
} OpticsUniforms;

typedef struct {
  float color[4];               // secondary color, whether it was specified
  float scale, wetness, filmNm;
  unsigned pattern;
  float abbe;                   // Abbe number V_d of a dispersive dielectric, 0 = non-dispersive
  float filmIor;                // thin-film index (Airy interference), 0 = the 1.38 default
  float filmVar;                // relative film thickness variation, 0..1
  unsigned glassFx;             // glass entry uses dispersion or a thin film
} OpticsSurface;
