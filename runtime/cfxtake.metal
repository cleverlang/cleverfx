// Streams mapped .cfxtake BodyPose48 frames into dynamic Metal TLAS instance descriptors.
// One thread per body: sample the take at the frame time and at the shutter-open time,
// then write the user-ID instance descriptor, the shading transform record and, when the
// frame has a shutter, the two-key instance-motion descriptor. No CPU work per body.
#include <metal_stdlib>
#include "cfxtake_shared.h"
using namespace metal;

// Matches HwRtInstance in hwrt_accel.h and the generated shaders (16-byte SIMD columns).
struct HwRtInstance {
  float4x3 inverse;
  float3x3 normal;
  float4x3 previous;
  float3 origin;
  uint moved;
};

struct Pose {
  float3 p, v;
  float4 q;
  float scale;
  uint flags;
};

static Pose read_pose(device const uchar* take, uint offset, uint stride, uint i) {
  device const float* f = (device const float*)(take + offset + i * stride);
  Pose r;
  r.p = float3(f[0], f[1], f[2]);
  r.q = float4(f[3], f[4], f[5], f[6]);
  if (stride >= 48u) {
    r.v = float3(f[7], f[8], f[9]);
    r.scale = f[10];
    r.flags = as_type<uint>(f[11]);
  } else { // 32-byte stride without velocities: px..qw, then u32 flags at byte 28
    r.v = 0.0f;
    r.scale = 1.0f;
    r.flags = as_type<uint>(f[7]);
  }
  return r;
}

// Y-up -> Z-up change of basis applied on the left of the body transform.
constant float3x3 Y_UP_TO_Z_UP = float3x3(float3(1, 0, 0), float3(0, 0, 1), float3(0, -1, 0));

static Pose sample_pose(device const uchar* take, uint a, uint b, float alpha, uint stride, uint i) {
  Pose p0 = read_pose(take, a, stride, i);
  if (alpha <= 0.0f || a == b) return p0;
  Pose p1 = read_pose(take, b, stride, i);
  float4 q1 = dot(p0.q, p1.q) < 0.0f ? -p1.q : p1.q;
  Pose r;
  r.p = mix(p0.p, p1.p, alpha);
  r.v = mix(p0.v, p1.v, alpha);
  r.q = mix(p0.q, q1, alpha);
  r.scale = mix(p0.scale, p1.scale, alpha);
  r.flags = alpha < 0.5f ? p0.flags : p1.flags;
  return r;
}

static float3x3 rotation(float4 q) {
  float n = dot(q, q);
  q = n > 1e-20f ? q * rsqrt(n) : float4(0, 0, 0, 1);
  float x = q.x, y = q.y, z = q.z, w = q.w;
  return float3x3(float3(1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)),
                  float3(2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)),
                  float3(2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)));
}

static void write_packed(device float* m, float4x3 x) {
  for (uint c = 0; c < 4; ++c) {
    m[c * 3 + 0] = x[c].x;
    m[c * 3 + 1] = x[c].y;
    m[c * 3 + 2] = x[c].z;
  }
}

kernel void cfx_take_instances(device const uchar* take [[buffer(0)]],
                               device const CfxTakeBody* bodies [[buffer(1)]],
                               constant CfxTakeFrame& fr [[buffer(2)]],
                               device CfxUserIDInstance* instances [[buffer(3)]],
                               device HwRtInstance* shading [[buffer(4)]],
                               device CfxMotionInstance* motion [[buffer(5)]],
                               device float* motionKeys [[buffer(6)]],
                               uint i [[thread_position_in_grid]]) {
  if (i >= fr.bodyCount) return;
  CfxTakeBody body = bodies[i];
  bool yUp = fr.flags & CFX_TAKE_Y_UP;
  Pose cur = sample_pose(take, fr.cur0, fr.cur1, fr.curAlpha, fr.stride, i);
  float3 s = float3(body.sx, body.sy, body.sz) * cur.scale;
  if (any(abs(s) < 1e-12f)) s = select(s, float3(1e-12f), abs(s) < 1e-12f);
  float3x3 r = rotation(cur.q);
  if (yUp) {
    r = Y_UP_TO_Z_UP * r;
    cur.p = Y_UP_TO_Z_UP * cur.p;
    cur.v = Y_UP_TO_Z_UP * cur.v;
  }
  float4x3 world(r[0] * s.x, r[1] * s.y, r[2] * s.z, cur.p);

  // Shutter-open pose: the exact take sample one film frame earlier, unless it is absent,
  // hidden, or a teleport; then extrapolate backwards along the body's linear velocity.
  float4x3 previous(world[0], world[1], world[2], cur.p - cur.v * fr.dt);
  if (fr.hasPrev) {
    Pose prev = sample_pose(take, fr.prev0, fr.prev1, fr.prevAlpha, fr.stride, i);
    float jump = length((yUp ? Y_UP_TO_Z_UP * prev.p : prev.p) - cur.p);
    if ((prev.flags & CFX_POSE_VISIBLE) && jump <= fr.teleport + 4.0f * length(cur.v) * fr.dt) {
      float3 ps = float3(body.sx, body.sy, body.sz) * prev.scale;
      float3x3 pr = yUp ? Y_UP_TO_Z_UP * rotation(prev.q) : rotation(prev.q);
      if (yUp) prev.p = Y_UP_TO_Z_UP * prev.p;
      previous = float4x3(pr[0] * ps.x, pr[1] * ps.y, pr[2] * ps.z, prev.p);
    }
  }

  uint index = fr.instanceBase + i;
  uint mask = (cur.flags & CFX_POSE_VISIBLE) ? fr.mask : 0u;
  device CfxUserIDInstance& inst = instances[index];
  write_packed(inst.m, world);
  inst.options = 4u; // MTLAccelerationStructureInstanceOptionOpaque
  inst.mask = mask;
  inst.intersectionFunctionTableOffset = 0u;
  inst.accelerationStructureIndex = body.blas;
  inst.userID = body.userID;

  float3x3 normal(r[0] / s.x, r[1] / s.y, r[2] / s.z);
  float3x3 inv = transpose(normal);
  device HwRtInstance& sh = shading[index];
  sh.inverse = float4x3(inv[0], inv[1], inv[2], -(inv * cur.p));
  sh.normal = normal;
  sh.previous = previous;
  sh.origin = 0.0f;
  bool moved = any(previous[0] != world[0]) || any(previous[1] != world[1]) ||
               any(previous[2] != world[2]) || any(previous[3] != world[3]);
  sh.moved = 1u | (moved ? 2u : 0u);

  if (fr.flags & CFX_TAKE_MOTION) {
    uint m = fr.motionBase + i;
    device CfxMotionInstance& mi = motion[m];
    mi.options = 4u;
    mi.mask = mask;
    mi.intersectionFunctionTableOffset = 0u;
    mi.accelerationStructureIndex = body.blas;
    mi.userID = body.userID;
    mi.motionTransformsStartIndex = m * 2u;
    mi.motionTransformsCount = 2u;
    mi.motionStartBorderMode = 0u; // MTLMotionBorderModeClamp
    mi.motionEndBorderMode = 0u;
    mi.motionStartTime = 0.0f;
    mi.motionEndTime = 1.0f;
    write_packed(motionKeys + m * 24u, previous);
    write_packed(motionKeys + m * 24u + 12u, world);
  }
}
