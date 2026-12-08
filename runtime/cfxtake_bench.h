/* --bench-tlas: GPU timings of the dynamic take TLAS path, isolated from ray tracing. */
#pragma once

static int bench_cmp(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

static void bench_report(const char *name, double *ms, uint32_t n) {
  double sum = 0;
  for (uint32_t i = 0; i < n; ++i) sum += ms[i];
  qsort(ms, n, sizeof(double), bench_cmp);
  fprintf(stderr, "  %-44s mean %7.3f ms | median %7.3f | p95 %7.3f | min %7.3f\n", name, sum / n,
          ms[n / 2], ms[(uint32_t)((n - 1) * 0.95)], ms[0]);
}

static double bench_gpu(id<MTLCommandBuffer> cb) {
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) die(cb.error.localizedDescription.UTF8String ?: "bench failed");
  return (cb.GPUEndTime - cb.GPUStartTime) * 1000.0;
}

// Each sample advances film time by one frame so every update streams new poses.
static void bench_tlas(id<MTLDevice> dev, id<MTLCommandQueue> queue, HwRtAccel *hw, CfxTakeSet *takes,
                       uint32_t n, uint32_t fps) {
  uint32_t instances = (uint32_t)hw->desc[0].instanceCount;
  OpticsMotion motion = make_optics_motion(dev, hw);
  // A refit-capable twin of the dynamic TLAS, built once from the same instance buffers.
  MTLInstanceAccelerationStructureDescriptor *refitDesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
  refitDesc.instancedAccelerationStructures = hw->desc[0].instancedAccelerationStructures;
  refitDesc.instanceCount = instances;
  refitDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
  refitDesc.instanceDescriptorBuffer = hw->desc[0].instanceDescriptorBuffer;
  refitDesc.usage = MTLAccelerationStructureUsageRefit | MTLAccelerationStructureUsagePreferFastBuild;
  MTLAccelerationStructureSizes rs = [dev accelerationStructureSizesWithDescriptor:refitDesc];
  id<MTLAccelerationStructure> refitTlas = [dev newAccelerationStructureWithSize:rs.accelerationStructureSize];
  id<MTLBuffer> refitScratch = [dev newBufferWithLength:MAX(MAX(rs.buildScratchBufferSize, rs.refitScratchBufferSize), 1u)
                                                options:MTLResourceStorageModePrivate];
  {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:refitTlas descriptor:refitDesc scratchBuffer:refitScratch scratchBufferOffset:0];
    [enc endEncoding];
    bench_gpu(cb);
  }
  double *kernel = calloc(n, sizeof(double)), *rebuild = calloc(n, sizeof(double));
  double *refit = calloc(n, sizeof(double)), *motionBuild = calloc(n, sizeof(double));
  double *frame = calloc(n, sizeof(double)), *cpu = calloc(n, sizeof(double));
  double *passKernel = calloc(n, sizeof(double)), *passRebuild = calloc(n, sizeof(double));
  for (uint32_t warm = 0, i = 0; i < n; warm < 8 ? ++warm : ++i) @autoreleasepool {
    double t = (double)(i + warm) / fps;
    int slot = 0;
    id<MTLBuffer> inst = hw->desc[slot].instanceDescriptorBuffer, shade = hw->bufInstInvXform[slot];
    id<MTLBuffer> mdesc = motion.desc[slot].instanceDescriptorBuffer, mkeys = motion.desc[slot].motionTransformBuffer;

    // 1. take kernel alone, 2. static TLAS rebuild alone, 3. refit alone, 4. motion TLAS rebuild alone
    double c0 = now_s();
    id<MTLCommandBuffer> a = [queue commandBuffer];
    cfx_takes_encode(takes, a, inst, shade, t, 1.0 / fps, mdesc, mkeys);
    double c1 = now_s();
    double ka = bench_gpu(a);
    id<MTLCommandBuffer> b = [queue commandBuffer];
    hwrt_encode_tlas(hw, slot, b, NO);
    double kb = bench_gpu(b);
    id<MTLCommandBuffer> r = [queue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> renc = [r accelerationStructureCommandEncoder];
    [renc refitAccelerationStructure:refitTlas descriptor:refitDesc destination:nil
                       scratchBuffer:refitScratch scratchBufferOffset:0];
    [renc endEncoding];
    double kr = bench_gpu(r);
    id<MTLCommandBuffer> m = [queue commandBuffer];
    encode_optics_motion(&motion, hw, slot, m, nil);
    double km = bench_gpu(m);
    // 5. the whole per-frame update in one command buffer, as the renderer submits it
    id<MTLCommandBuffer> all = [queue commandBuffer];
    cfx_takes_encode(takes, all, inst, shade, t + 0.5 / fps, 1.0 / fps, mdesc, mkeys);
    hwrt_encode_tlas(hw, slot, all, YES);
    encode_optics_motion(&motion, hw, slot, all, nil);
    double kall = bench_gpu(all);
    double pass = hw->timedPass[slot] ? hwrt_update_ms(hw, slot, nil) : kb;
    if (warm < 8) continue;
    kernel[i] = ka; rebuild[i] = kb; refit[i] = kr; motionBuild[i] = km; frame[i] = kall;
    cpu[i] = (c1 - c0) * 1000.0; passKernel[i] = pass; passRebuild[i] = kb;
  }
  // Steady state: 16 consecutive frame updates per command buffer keep the GPU clocked up,
  // as it is during a film render where ray tracing saturates it.
  enum { BATCH = 16 };
  uint32_t nb = MAX(n / 8u, 4u);
  double *bKernel = calloc(nb, sizeof(double)), *bRebuild = calloc(nb, sizeof(double));
  double *bRefit = calloc(nb, sizeof(double)), *bMotion = calloc(nb, sizeof(double)), *bAll = calloc(nb, sizeof(double));
  for (uint32_t i = 0; i < nb; ++i) @autoreleasepool {
    id<MTLBuffer> inst = hw->desc[0].instanceDescriptorBuffer, shade = hw->bufInstInvXform[0];
    id<MTLBuffer> mdesc = motion.desc[0].instanceDescriptorBuffer, mkeys = motion.desc[0].motionTransformBuffer;
    double t0 = (double)(i * BATCH) / fps;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int k = 0; k < BATCH; ++k) cfx_takes_encode(takes, cb, inst, shade, t0 + (double)k / fps, 1.0 / fps, mdesc, mkeys);
    bKernel[i] = bench_gpu(cb) / BATCH;
    cb = [queue commandBuffer];
    for (int k = 0; k < BATCH; ++k) hwrt_encode_tlas(hw, 0, cb, NO);
    bRebuild[i] = bench_gpu(cb) / BATCH;
    cb = [queue commandBuffer];
    for (int k = 0; k < BATCH; ++k) {
      id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
      [e refitAccelerationStructure:refitTlas descriptor:refitDesc destination:nil scratchBuffer:refitScratch scratchBufferOffset:0];
      [e endEncoding];
    }
    bRefit[i] = bench_gpu(cb) / BATCH;
    cb = [queue commandBuffer];
    for (int k = 0; k < BATCH; ++k) {
      id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
      [e buildAccelerationStructure:motion.tlas descriptor:motion.desc[0] scratchBuffer:motion.scratch scratchBufferOffset:0];
      [e endEncoding];
    }
    bMotion[i] = bench_gpu(cb) / BATCH;
    cb = [queue commandBuffer];
    for (int k = 0; k < BATCH; ++k) {
      cfx_takes_encode(takes, cb, inst, shade, t0 + (double)k / fps, 1.0 / fps, mdesc, mkeys);
      hwrt_encode_tlas(hw, 0, cb, NO);
      id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
      [e buildAccelerationStructure:motion.tlas descriptor:motion.desc[0] scratchBuffer:motion.scratch scratchBufferOffset:0];
      [e endEncoding];
    }
    bAll[i] = bench_gpu(cb) / BATCH;
  }

  fprintf(stderr, "cleverfx-rt --bench-tlas: %u TLAS instances (%u take bodies, %u BLASes), %u samples, %s\n",
          instances, takes->bodies, (unsigned)hw->desc[0].instancedAccelerationStructures.count, n,
          dev.name.UTF8String);
  fprintf(stderr, "  one update per command buffer (includes GPU wake-up between submissions):\n");
  bench_report("take pose kernel (command buffer GPU time)", kernel, n);
  bench_report("TLAS rebuild, PreferFastBuild (cmd buffer)", rebuild, n);
  bench_report("TLAS rebuild, encoder timestamps", passKernel, n);
  bench_report("TLAS refit (Refit usage, cmd buffer)", refit, n);
  bench_report("motion TLAS rebuild, 2 keys (cmd buffer)", motionBuild, n);
  bench_report("full update: kernel+TLAS+motion TLAS", frame, n);
  bench_report("CPU encode of take kernel", cpu, n);
  fprintf(stderr, "  steady state, %d updates per command buffer (%u batches):\n", BATCH, nb);
  bench_report("take pose kernel", bKernel, nb);
  bench_report("TLAS rebuild, PreferFastBuild", bRebuild, nb);
  bench_report("TLAS refit", bRefit, nb);
  bench_report("motion TLAS rebuild, 2 keys", bMotion, nb);
  bench_report("full update: kernel+TLAS+motion TLAS", bAll, nb);
  (void)passRebuild;
}
