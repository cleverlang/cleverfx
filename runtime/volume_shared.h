/* Layouts shared by the volume host (volume.h), its prep kernels (volume.metal) and the
 * optical path tracer (volume_msl.h).
 *
 * A volume is a heterogeneous density grid sampled through a 3D R16Float texture pair (the
 * take frames on either side of the film time, blended by `alpha`). Densities are extinction
 * coefficients in m^-1. Each grid is split into cells of VOL_CELL^3 voxels whose majorant (the
 * largest density any trilinear lookup inside the cell can return, over both frames) bounds
 * Woodcock tracking and lets every estimator skip empty space.
 */
#ifndef CLEVERFX_VOLUME_SHARED_H
#define CLEVERFX_VOLUME_SHARED_H

#ifdef __METAL_VERSION__
typedef uint vol_u32;
#else
#include <stdint.h>
typedef uint32_t vol_u32;
#endif

enum {
  OPT_VOLUME = 2048u,           // OpticsUniforms.flags: the scene has volumes
  VOL_MAX = 4,                // volumes per scene (a .cfxvol take and a dust-puff field, ...)
  VOL_CELL = 8,               // voxels per majorant cell along each axis
  VOL_UNIFORMS_SLOT = 29,     // buffer slots, after the optics and wavefront mesh slots
  VOL_MAJORANT_SLOT = 30,
  VOL_TEXTURE_BASE = 8,       // texture slots 8 .. 8 + 2 * VOL_MAX - 1: frame A, frame B per volume
  VOL_PUFF_MAX = 512,
};

typedef struct {
  float toGrid[3][4];         // rows of the world (CleverFX Z-up, metres) -> voxel-unit affine map
  float boundsMin[4];         // world AABB; w = temporal blend between texture A and B
  float boundsMax[4];         // w = density scale
  float albedo[4];            // single-scattering albedo; w = Henyey-Greenstein g
  float dims[4];              // nx, ny, nz voxels; w = multiple-scattering strength (0..1)
  vol_u32 cells[4];           // majorant cells along x, y, z; w = first majorant in the buffer
  float voxel[4];             // x = smallest voxel edge in metres, y = puff field flag, zw unused
} VolumeGrid;

typedef struct {
  vol_u32 count, frame, pad0, pad1;
  float ambient[4];           // sky light for the in-scatter ambient term (rgb), w unused
  VolumeGrid grid[VOL_MAX];
} VolumeUniforms;

// One impact dust puff, as the bake kernel reads it (all in CleverFX world space).
typedef struct {
  float pos[4];               // spawn point; w = spawn time (s)
  float drift[4];             // horizontal drift (m/s); w = rise speed (m/s)
  float shape[4];             // radius (m), peak density (m^-1), growth (radius gain over life), life (s)
  float seed[4];              // noise offset xyz; w = unused
} DustPuff;

// Parameters of one bake of the procedural puff field into a density grid.
typedef struct {
  float origin[4];            // world position of voxel corner (0,0,0); w = film time (s)
  float step[4];              // voxel size in metres; w = noise frequency (1/m)
  vol_u32 dims[4];            // nx, ny, nz; w = active puff count
} DustBake;

// Parameters of one majorant pass.
typedef struct {
  vol_u32 dims[4];            // nx, ny, nz; w = first majorant cell in the output
  vol_u32 cells[4];           // cells along x, y, z; w = 1 when texture B differs from A
  float scale[4];             // x = density scale
} VolumeMajorantParams;

#endif
