/* Layouts shared by the .cfxtake streaming host (cfxtake_rt.h) and kernel (cfxtake.metal).
 *
 * Wire formats follow clever-world SPEC.md v1 exactly (little-endian, tightly packed):
 *   CGEO0001  .cgeo     64-byte header, then 16-byte aligned vertex / triangle / meshlet /
 *                       part / bond sections.
 *   CFXT0001  .cfxtake  64-byte header, body_count x 32-byte metadata at offset 64, and a
 *                       u64 frame index of per-frame BodyPose48[body_count] blocks.
 */
#ifndef CLEVERFX_CFXTAKE_SHARED_H
#define CLEVERFX_CFXTAKE_SHARED_H

#ifdef __METAL_VERSION__
typedef uint cfx_u32;
#else
#include <stdint.h>
typedef uint32_t cfx_u32;
#endif

// Exact 48-byte BodyPose48 (SPEC.md section 2). Identity quaternion = (0, 0, 0, 1).
typedef struct {
  float px, py, pz;     // 0..12  world translation of the body's part-local origin (its COM)
  float qx, qy, qz, qw; // 12..28 unit quaternion
  float vx, vy, vz;     // 28..40 linear velocity, m/s (shutter motion blur)
  float scale;          // 40..44 uniform scale, 1 by default
  cfx_u32 flags;        // 44..48 bit 0 visible, bit 1 sleeping, bit 2 fractured-detached
} BodyPose48;

enum {
  CFXT_HAS_VELOCITIES = 1u, CFXT_HAS_ACTIVE_MASK = 2u, CFXT_DELTA_KEYFRAME32 = 4u,
  CFX_POSE_VISIBLE = 1u, CFX_POSE_SLEEPING = 2u, CFX_POSE_FRACTURED = 4u,
  CFX_TAKE_MOTION = 1u, // also write instance-motion descriptors and keys
  CFX_TAKE_Y_UP = 2u,   // the take is +Y up (clever-sim): map (x, y, z) -> CleverFX Z-up (x, -z, y)
};

// Per-body constants uploaded once at load time.
typedef struct {
  cfx_u32 blas;        // index into the TLAS's instanced acceleration structures
  float sx, sy, sz;    // object scale applied before the pose (domino_box: half extents / template)
  cfx_u32 userID;      // shading template primitive: the take's material table entry for material_id
} CfxTakeBody;

// Per-frame dispatch parameters for one take.
typedef struct {
  cfx_u32 bodyCount, instanceBase, userID, mask;
  cfx_u32 stride, cur0, cur1, prev0;   // byte offsets of the pose blocks in the mapped take
  cfx_u32 prev1, hasPrev, flags, motionBase;
  float curAlpha, prevAlpha, dt, teleport;
} CfxTakeFrame;

// Metal's MTLAccelerationStructureUserIDInstanceDescriptor (68 bytes).
typedef struct {
  float m[12];         // MTLPackedFloat4x3, column major
  cfx_u32 options, mask, intersectionFunctionTableOffset, accelerationStructureIndex, userID;
} CfxUserIDInstance;

// Metal's MTLAccelerationStructureMotionInstanceDescriptor (44 bytes).
typedef struct {
  cfx_u32 options, mask, intersectionFunctionTableOffset, accelerationStructureIndex, userID;
  cfx_u32 motionTransformsStartIndex, motionTransformsCount, motionStartBorderMode, motionEndBorderMode;
  float motionStartTime, motionEndTime;
} CfxMotionInstance;

#endif
