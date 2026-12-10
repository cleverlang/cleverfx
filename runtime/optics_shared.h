#pragma once

enum {
  OPT_SUN = 1u, OPT_HDRI = 2u, OPT_HAZE = 4u, OPT_SURFACE = 8u, OPT_MOTION = 16u, OPT_GLASSFX = 32u,
  OPT_OPENPBR = 64u,            // anisotropy, fuzz (sheen) or random-walk subsurface on some material
  OPT_LIGHTTREE = 128u,         // direct light comes from the many-light tree (light_tree.h)
  OPT_RESTIR = 256u,            // the primary vertex takes its direct light from ReSTIR DI reservoirs
  OPT_NO_NEE = 512u,            // brute force: emitters only by BSDF sampling (the reference baseline)
  OPT_CAUSTIC_LT = 1024u,       // caustics from `caustics` lights come from light tracing (optics_caustics.h)
  OPT_ANISO_LINEAR = 0u, OPT_ANISO_CIRCULAR = 1u,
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
  // OpenPBR 1.1 lookdev extensions (OPT_OPENPBR), written into Mat words 14..20 per hit.
  float aniso, anisoRot;        // specular_roughness_anisotropy; tangent rotation about the normal (radians)
  unsigned anisoMode;           // OPT_ANISO_LINEAR: grooves along anisoAxis; OPT_ANISO_CIRCULAR: around it
  float sheen;                  // fuzz_weight
  float anisoAxis[3], sheenRough;
  float anisoCenter[3], sss;    // primitive origin (circular brushing); subsurface_weight
  float sheenCol[3], sssScale;  // fuzz_color; subsurface_scale (metres)
  float sssRadius[3], sssAniso; // subsurface_radius (mean free path per channel, x scale); phase anisotropy g
} OpticsSurface;
