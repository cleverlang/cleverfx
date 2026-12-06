// GPU queue scheduler for the optional wavefront hardware RT backend.
#include "wavefront_shared.h"

typedef struct {
  id<MTLComputePipelineState> begin, prepareShade, prepareNext;
  id<MTLComputePipelineState> stages[WF_DISPATCH_COUNT];
  id<MTLBuffer> paths, roots, queues, control, shadows;
} Wavefront;

static id<MTLBuffer> wf_buffer(id<MTLDevice> dev, NSUInteger size) {
  id<MTLBuffer> buf = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
  if (!buf) die("could not allocate wavefront scratch buffer");
  return buf;
}

static NSString *wavefront_library(BOOL meshes, BOOL optics) {
  if (optics) return meshes ? @"out/build/cleverfx_optics_mesh.metallib" : @"out/build/cleverfx_optics.metallib";
  return meshes ? @"out/build/cleverfx_wavefront_mesh.metallib" : @"out/build/cleverfx_wavefront.metallib";
}

static void load_wavefront_pipelines(Wavefront *wf, id<MTLDevice> dev, NSString *library) {
  NSString *names[WF_DISPATCH_COUNT] = {
    @"wf_generate_primary", @"wf_intersect", @"wf_shade_emit", @"wf_shade_glass",
    @"wf_shade_opaque", @"wf_trace_shadow", @"wf_resolve",
  };
  for (unsigned i = 0; i < WF_DISPATCH_COUNT; ++i) {
    wf->stages[i] = load_pso(dev, library, names[i]);
    if (wf->stages[i].threadExecutionWidth != WF_SIMD ||
        wf->stages[i].maxTotalThreadsPerThreadgroup < WF_GROUP)
      die("wavefront requires 32-wide SIMD groups");
  }
  wf->begin = load_pso(dev, library, @"wf_begin");
  wf->prepareShade = load_pso(dev, library, @"wf_prepare_shade");
  wf->prepareNext = load_pso(dev, library, @"wf_prepare_next");
}

static Wavefront make_wavefront(id<MTLDevice> dev, BOOL meshes) {
  Wavefront wf = {0};
  wf.paths = wf_buffer(dev, WF_CAPACITY * (WF_PATH_WORDS + (meshes ? WF_MESH_HIT_WORDS : 0)) * sizeof(uint32_t));
  wf.roots = wf_buffer(dev, WF_CAPACITY * WF_ROOT_WORDS * sizeof(uint32_t));
  wf.queues = wf_buffer(dev, WF_CAPACITY * WF_QUEUE_WORDS * sizeof(uint32_t));
  wf.shadows = wf_buffer(dev, WF_CAPACITY * WF_SHADOW_WORDS * sizeof(uint32_t));
  wf.control = wf_buffer(dev, WF_CONTROL_WORDS * sizeof(uint32_t));
  return wf;
}

static void wf_control(id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> pso) {
  [enc setComputePipelineState:pso];
  [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}

static void wf_dispatch(id<MTLComputeCommandEncoder> enc, const Wavefront *wf, enum WfDispatch stage) {
  [enc setComputePipelineState:wf->stages[stage]];
  [enc dispatchThreadgroupsWithIndirectBuffer:wf->control
                        indirectBufferOffset:stage * WF_DISPATCH_WORDS * sizeof(uint32_t)
                       threadsPerThreadgroup:MTLSizeMake(WF_GROUP, 1, 1)];
}

static void encode_wavefront(id<MTLCommandBuffer> cb, const Wavefront *wf,
                             const HwRtAccel *hw, const OpticsFrame *optics, int slot, id<MTLBuffer> scene,
                             id<MTLBuffer> accumulation, id<MTLBuffer> tiles, id<MTLBuffer> indirect,
                             uint32_t w, uint32_t h, uint32_t first, uint32_t count, uint32_t seed) {
  const uint32_t *words = scene.contents;
  uint32_t maxTotal = words[33];
  // The integrator shades one extra surface to test for emission after the
  // last continuation, and has a separate hard limit of 32 intersections.
  uint32_t mainRounds = MIN(maxTotal, 30u) + 2u;
  uint32_t tilesInFrame = ((uint64_t)w * h + 31u) / 32u;

  // A serial encoder orders indirect argument writes before their dispatches.
  // One scratch allocation can be reused across waves, sample passes and frames.
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  enc.label = @"CleverFX wavefront sample pass";
  [enc setBuffer:wf->paths offset:0 atIndex:0];
  [enc setBuffer:scene offset:0 atIndex:1];
  [enc setBuffer:wf->roots offset:0 atIndex:2];
  [enc setBuffer:wf->queues offset:0 atIndex:3];
  bind_hwrt(enc, hw, slot);
  if (optics) bind_optics(enc, optics, hw);
  [enc setBuffer:wf->control offset:0 atIndex:6];
  [enc setBuffer:tiles offset:0 atIndex:8];
  [enc setBuffer:indirect offset:0 atIndex:9];
  BOOL meshes = hw->mesh.arguments != nil;
  [enc setBuffer:wf->shadows offset:0 atIndex:meshes ? WF_MESH_SHADOW_SLOT : 10];
  [enc setBuffer:accumulation offset:0 atIndex:meshes ? WF_MESH_ACCUM_SLOT : 11];

  for (uint32_t done = 0; done < count;) {
    uint32_t start = first + done;
    BOOL split = !optics && start < 32u && !(words[60] & 2u);
    uint32_t stride = (WF_CAPACITY / (split ? WF_BRANCHES : 1) / 32u) * 32u;
    uint32_t samples = MIN(count - done, stride / 32u);
    if (split) samples = MIN(samples, 32u - start);
    // In the last split, its outer probe can branch on its second hit,
    // after which the inner probe can still intersect three surfaces.
    uint32_t rounds = split ? MAX(mainRounds, MIN(maxTotal, 3u) + 6u) : mainRounds;
    WfParams p = {w, h, start, samples, seed, 0, stride / (32u * samples), stride, start == 0};
    for (p.firstTile = 0; p.firstTile < tilesInFrame; p.firstTile += p.tilesPerWave) {
      [enc setBytes:&p length:sizeof(p) atIndex:7];
      wf_control(enc, wf->begin);
      wf_dispatch(enc, wf, WF_GENERATE);
      for (uint32_t bounce = 0; bounce < rounds; ++bounce) {
        wf_dispatch(enc, wf, WF_ACTIVE);
        wf_control(enc, wf->prepareShade);
        wf_dispatch(enc, wf, WF_EMIT);
        wf_dispatch(enc, wf, WF_GLASS);
        wf_dispatch(enc, wf, WF_OPAQUE);
        wf_control(enc, wf->prepareNext);
        wf_dispatch(enc, wf, WF_SHADOW);
      }
      wf_dispatch(enc, wf, WF_RESOLVE);
    }
    done += samples;
  }
  [enc endEncoding];
}
