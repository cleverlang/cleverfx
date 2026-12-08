/* A second TLAS keeps endpoint geometry available to the existing guide pass. */
#pragma once

typedef struct {
  id<MTLAccelerationStructure> tlas;
  id<MTLBuffer> scratch;
  MTLInstanceAccelerationStructureDescriptor *desc[2];
} OpticsMotion;

static OpticsMotion make_optics_motion(id<MTLDevice> dev, const HwRtAccel *hw) {
  OpticsMotion motion = {0};
  NSUInteger count = hw->desc[0].instanceCount;
  for (int slot = 0; slot < 2; ++slot) {
    MTLInstanceAccelerationStructureDescriptor *desc = [MTLInstanceAccelerationStructureDescriptor descriptor];
    desc.instancedAccelerationStructures = hw->desc[slot].instancedAccelerationStructures;
    desc.instanceCount = count;
    desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeMotion;
    desc.instanceDescriptorBuffer =
      [dev newBufferWithLength:count * sizeof(MTLAccelerationStructureMotionInstanceDescriptor)
                       options:MTLResourceStorageModeShared];
    desc.motionTransformCount = count * 2;
    desc.motionTransformBuffer = [dev newBufferWithLength:count * 2 * sizeof(MTLPackedFloat4x3)
                                                 options:MTLResourceStorageModeShared];
    desc.usage = MTLAccelerationStructureUsagePreferFastBuild;
    if (!desc.instanceDescriptorBuffer || !desc.motionTransformBuffer) die("could not allocate motion instances");
    motion.desc[slot] = desc;
  }
  MTLAccelerationStructureSizes size = [dev accelerationStructureSizesWithDescriptor:motion.desc[0]];
  motion.tlas = [dev newAccelerationStructureWithSize:size.accelerationStructureSize];
  motion.scratch = [dev newBufferWithLength:MAX(size.buildScratchBufferSize, 1u)
                                   options:MTLResourceStorageModePrivate];
  if (!motion.tlas || !motion.scratch) die("could not allocate motion TLAS");
  return motion;
}

static void encode_optics_motion(const OpticsMotion *motion, const HwRtAccel *hw, int slot,
                                  id<MTLCommandBuffer> cb, MTLAccelerationStructurePassDescriptor *timed) {
  MTLInstanceAccelerationStructureDescriptor *desc = motion->desc[slot];
  MTLAccelerationStructureMotionInstanceDescriptor *instances = desc.instanceDescriptorBuffer.contents;
  MTLPackedFloat4x3 *keys = desc.motionTransformBuffer.contents;
  const MTLAccelerationStructureUserIDInstanceDescriptor *current = hw->desc[slot].instanceDescriptorBuffer.contents;
  const HwRtInstance *previous = hw->bufInstInvXform[slot].contents;
  // Scene primitives only: the cfx_take_instances kernel writes the take bodies' entries.
  for (uint32_t pi = 0; pi < hw->primInstances; ++pi) {
    instances[pi] = (MTLAccelerationStructureMotionInstanceDescriptor){
      .options = current[pi].options, .mask = current[pi].mask,
      .accelerationStructureIndex = current[pi].accelerationStructureIndex, .userID = current[pi].userID,
      .motionTransformsStartIndex = pi * 2, .motionTransformsCount = 2,
      .motionStartBorderMode = MTLMotionBorderModeClamp, .motionEndBorderMode = MTLMotionBorderModeClamp,
      .motionStartTime = 0, .motionEndTime = 1
    };
    keys[pi * 2 + 1] = current[pi].transformationMatrix;
    for (int c = 0; c < 4; ++c) {
      simd_float3 v = previous[pi].previous.columns[c];
      keys[pi * 2].columns[c] = MTLPackedFloat3Make(v.x, v.y, v.z);
    }
  }
  id<MTLAccelerationStructureCommandEncoder> enc = timed ? [cb accelerationStructureCommandEncoderWithDescriptor:timed]
                                                         : [cb accelerationStructureCommandEncoder];
  [enc buildAccelerationStructure:motion->tlas descriptor:desc scratchBuffer:motion->scratch scratchBufferOffset:0];
  [enc endEncoding];
}

static void optics_disable_moving_light_nee(const HwRtAccel *hw, int slot, const uint32_t *base, uint32_t *sc) {
  const HwRtInstance *transforms = hw->bufInstInvXform[slot].contents;
  for (uint32_t pi = 0; pi < sc[0]; ++pi) {
    uint32_t light = base[64u + pi * 20u + 3u];
    // The legacy area-light table describes the endpoint. Let BSDF paths sample
    // a moving emitter until its geometry can be sampled at the actual ray time.
    if (light < sc[1] && (transforms[pi].moved & 2u)) sc[sc[4] + light * 20u + 14u] = 0u;
  }
}
