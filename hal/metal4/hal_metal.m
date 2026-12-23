/* hal_metal.m: the Apple Silicon driver of cfx_hal.h. Metal command queue API, Metal 4 family
 * shaders, hardware ray tracing (UserID and two-key motion instances), 3D f16 volumes, MetalFX
 * spatial upscaling, OIDN on the Metal queue and VideoToolbox through AVAssetWriter.
 * Compiled with ARC: Objective-C fields in the C structs below are strong references and are
 * cleared before free(). */
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include "hal_internal.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  DevBase b;
  id<MTLDevice> dev;
  id<MTLCommandQueue> queue;
  id<MTLSamplerState> sampler;
  id<MTLFXSpatialScaler> scaler; /* cached for one size/format combination */
  uint64_t scaler_key;
} MDev;
typedef struct { BufBase b; id<MTLBuffer> buf; } MBuf;
typedef struct { TexBase b; id<MTLTexture> tex; } MTex;
typedef struct {
  Obj o;
  MDev *dev;
  id<MTLAccelerationStructure> as;
  MTLPrimitiveAccelerationStructureDescriptor *desc; /* refittable BLAS only */
  NSArray<id<MTLAccelerationStructure>> *children;  /* TLAS: BLASes made resident on use */
} MAccel;
typedef struct {
  PipeBase b;
  id<MTLLibrary> lib;
  id<MTLComputePipelineState> compute;
  id<MTLRenderPipelineState> render; /* created for the first target format, then on change */
  MTLPixelFormat render_format;
} MPipe;
typedef struct { Obj o; MDev *dev; id<MTLCommandBuffer> cb; id<MTLComputeCommandEncoder> ce; } MCmd;
typedef struct {
  VideoBase b;
  AVAssetWriter *writer;
  AVAssetWriterInput *input;
  AVAssetWriterInputPixelBufferAdaptor *adaptor;
  int64_t frame, fps;
} MVideo;

static bool ns_fail(const char *what, NSError *e) {
  return cfx_fail("%s: %s", what, e ? e.localizedDescription.UTF8String : "failed");
}

/* ---- lifecycle ---- */
cfx_dev cfx_hal_init(uint32_t backend) {
  if (backend == CFX_BACKEND_VULKAN) return cfx_fail("this is the Metal driver"), 0;
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (!d) return cfx_fail("no Metal device is visible to this process"), 0;
    MDev *m = cfx_new(sizeof *m, K_DEV);
    m->b.backend = CFX_BACKEND_METAL;
    m->dev = d;
    m->queue = [d newCommandQueue];
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
    s.sAddressMode = s.tAddressMode = s.rAddressMode = MTLSamplerAddressModeClampToEdge;
    m->sampler = [d newSamplerStateWithDescriptor:s];
    return H(m);
  }
}
void cfx_hal_shutdown(cfx_dev dev) {
  MDev *m = cfx_obj(dev, K_DEV);
  if (!m) return;
  cfx_oidn_release(&m->b);
  m->dev = nil, m->queue = nil, m->sampler = nil, m->scaler = nil;
  cfx_delete(m);
}
uint64_t cfx_be_info(DevBase *dev, uint32_t key) {
  id<MTLDevice> d = ((MDev *)dev)->dev;
  return key == CFX_INFO_RAY_QUERY || key == CFX_INFO_MOTION ? d.supportsRaytracing
       : key == CFX_INFO_METALFX ? [MTLFXSpatialScalerDescriptor supportsDevice:d]
       : key == CFX_INFO_MAX_BUFFER ? d.maxBufferLength : 0;
}
int cfx_be_describe(DevBase *dev, char *out, size_t cap) {
  @autoreleasepool {
    id<MTLDevice> d = ((MDev *)dev)->dev;
    return snprintf(out, cap, "metal|%s|%s", d.name.UTF8String,
                    [d supportsFamily:MTLGPUFamilyMetal4] ? "Metal 4 family" : "Metal 3 family");
  }
}

/* ---- buffers and textures ---- */
static cfx_buf make_buffer(cfx_dev dev, uint64_t bytes, bool host) {
  @autoreleasepool {
    MDev *m = cfx_obj(dev, K_DEV);
    if (!m || !bytes) return cfx_fail("buffer needs a device and a size"), 0;
    id<MTLBuffer> buf = [m->dev newBufferWithLength:bytes options:host ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate];
    if (!buf) return cfx_fail("cannot allocate %llu bytes", (unsigned long long)bytes), 0;
    MBuf *b = cfx_new(sizeof *b, K_BUF);
    *b = (MBuf){{{K_BUF}, &m->b, bytes, host ? buf.contents : NULL}, buf};
    return H(b);
  }
}
cfx_buf cfx_hal_buffer_create(cfx_dev dev, uint64_t bytes) { return make_buffer(dev, bytes, true); }
cfx_buf cfx_hal_buffer_create_gpu(cfx_dev dev, uint64_t bytes) { return make_buffer(dev, bytes, false); }
static MTLPixelFormat pixel_format(uint32_t f) {
  static const MTLPixelFormat map[] = {MTLPixelFormatInvalid, MTLPixelFormatRGBA8Unorm,
      MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA32Float, MTLPixelFormatR16Float, MTLPixelFormatR32Float};
  return f <= CFX_FMT_R32F ? map[f] : MTLPixelFormatInvalid;
}
cfx_tex cfx_hal_tex_create(cfx_dev dev, uint32_t w, uint32_t h, uint32_t d, uint32_t fmt,
                           uint32_t usage) {
  @autoreleasepool {
    MDev *m = cfx_obj(dev, K_DEV);
    if (!m || !w || !h || !d || !pixel_format(fmt)) return cfx_fail("invalid texture"), 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = d > 1 ? MTLTextureType3D : MTLTextureType2D;
    td.pixelFormat = pixel_format(fmt);
    td.width = w, td.height = h, td.depth = d;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | (usage & CFX_TEX_RENDER ? MTLTextureUsageRenderTarget : 0) |
               (usage & CFX_TEX_STORAGE ? MTLTextureUsageShaderWrite : 0);
    id<MTLTexture> tex = [m->dev newTextureWithDescriptor:td];
    if (!tex) return cfx_fail("cannot allocate %ux%ux%u texture", w, h, d), 0;
    MTex *t = cfx_new(sizeof *t, K_TEX);
    *t = (MTex){{{K_TEX}, &m->b, w, h, d, fmt, usage}, tex};
    return H(t);
  }
}
static bool finish(MDev *m, id<MTLCommandBuffer> cb) {
  [cb commit];
  [cb waitUntilCompleted];
  m->b.last_gpu_ns = (uint64_t)((cb.GPUEndTime - cb.GPUStartTime) * 1e9);
  return cb.status == MTLCommandBufferStatusCompleted ? true : ns_fail("command buffer", cb.error);
}
/* Private textures move through a shared staging buffer and a blit. */
bool cfx_be_tex_copy(TexBase *base, uint8_t *data, uint64_t len, bool upload) {
  MTex *t = (MTex *)base;
  MDev *m = (MDev *)t->b.dev;
  NSUInteger row = (NSUInteger)t->b.w * cfx_texel_bytes(t->b.fmt), image = row * t->b.h;
  @autoreleasepool {
    id<MTLBuffer> st = upload ? [m->dev newBufferWithBytes:data length:len options:MTLResourceStorageModeShared]
                              : [m->dev newBufferWithLength:len options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [m->queue commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    MTLSize size = MTLSizeMake(t->b.w, t->b.h, t->b.d);
    NSUInteger per = t->b.d > 1 ? image : 0;
    if (upload)
      [bl copyFromBuffer:st sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:per sourceSize:size
               toTexture:t->tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    else
      [bl copyFromTexture:t->tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                 toBuffer:st destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:per];
    [bl endEncoding];
    if (!finish(m, cb)) return false;
    if (!upload) memcpy(data, st.contents, len);
  }
  return true;
}

/* ---- command buffers ---- */
cfx_cmd cfx_hal_cmd_begin(cfx_dev dev) {
  @autoreleasepool {
    MDev *m = cfx_obj(dev, K_DEV);
    if (!m) return 0;
    MCmd *c = cfx_new(sizeof *c, K_CMD);
    c->dev = m;
    c->cb = [m->queue commandBuffer];
    return H(c);
  }
}
static void end_compute(MCmd *c) { /* messaging nil is a no-op */
  [c->ce endEncoding];
  c->ce = nil;
}
void cfx_hal_barrier(cfx_cmd cmd) {
  MCmd *c = cfx_obj(cmd, K_CMD);
  if (c && c->ce) [c->ce memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
}
bool cfx_hal_submit_wait(cfx_cmd cmd) {
  @autoreleasepool {
    MCmd *c = cfx_obj(cmd, K_CMD);
    if (c) end_compute(c);
    bool ok = c && finish(c->dev, c->cb);
    cfx_hal_release(cmd);
    return ok;
  }
}

/* ---- acceleration structures ---- */
/* Builds a new structure, or refits `refit` in place. The command buffer retains the scratch. */
static MAccel *build(MCmd *c, MTLAccelerationStructureDescriptor *d, uint32_t kind, MAccel *refit) {
  MTLAccelerationStructureSizes s = [c->dev->dev accelerationStructureSizesWithDescriptor:d];
  id<MTLAccelerationStructure> as = refit ? refit->as : [c->dev->dev newAccelerationStructureWithSize:s.accelerationStructureSize];
  id<MTLBuffer> scratch = [c->dev->dev newBufferWithLength:MAX(refit ? s.refitScratchBufferSize : s.buildScratchBufferSize, 16)
                                                    options:MTLResourceStorageModePrivate];
  if (!as || !scratch) return cfx_fail("cannot allocate acceleration structure"), NULL;
  end_compute(c);
  id<MTLAccelerationStructureCommandEncoder> e = [c->cb accelerationStructureCommandEncoder];
  if (refit) [e refitAccelerationStructure:as descriptor:(id)d destination:nil scratchBuffer:scratch scratchBufferOffset:0];
  else [e buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
  [e endEncoding];
  MAccel *a = refit ? refit : cfx_new(sizeof *a, kind);
  a->dev = c->dev;
  a->as = as;
  return a;
}
cfx_blas cfx_hal_blas_build(cfx_cmd cmd, cfx_buf vertices, uint32_t vertex_count, uint32_t stride,
                            cfx_buf indices, uint32_t triangles, uint32_t flags) {
  MCmd *c = cfx_obj(cmd, K_CMD);
  MBuf *v = c ? cfx_obj(vertices, K_BUF) : NULL, *ix = indices ? cfx_obj(indices, K_BUF) : NULL;
  if (!v || (indices && !ix) || !cfx_blas_ok(&v->b, ix ? &ix->b : NULL, vertex_count, stride, triangles)) return 0;
  @autoreleasepool {
    MTLAccelerationStructureTriangleGeometryDescriptor *g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    g.vertexBuffer = v->buf;
    g.vertexStride = stride;
    g.vertexFormat = MTLAttributeFormatFloat3;
    g.indexBuffer = ix ? ix->buf : nil;
    g.indexType = MTLIndexTypeUInt32;
    g.triangleCount = triangles;
    g.opaque = YES;
    MTLPrimitiveAccelerationStructureDescriptor *d = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    d.geometryDescriptors = @[ g ];
    if (flags & CFX_BLAS_REFIT) d.usage = MTLAccelerationStructureUsageRefit;
    MAccel *a = build(c, d, K_BLAS, NULL);
    if (a && (flags & CFX_BLAS_REFIT)) a->desc = d;
    return H(a);
  }
}
bool cfx_hal_blas_refit(cfx_cmd cmd, cfx_blas blas) {
  MCmd *c = cfx_obj(cmd, K_CMD);
  MAccel *a = c ? cfx_obj(blas, K_BLAS) : NULL;
  if (!a) return false;
  if (!a->desc) return cfx_fail("BLAS was not built with CFX_BLAS_REFIT");
  @autoreleasepool {
    return build(c, a->desc, K_BLAS, a) != NULL;
  }
}
static MTLPackedFloat4x3 packed(const float *m) { /* row-major 3x4 -> four packed columns */
  MTLPackedFloat4x3 p;
  for (int c = 0; c < 4; c++) p.columns[c] = (MTLPackedFloat3){{{m[c], m[4 + c], m[8 + c]}}};
  return p;
}
cfx_tlas cfx_hal_tlas_build(cfx_cmd cmd, const uint8_t *records, uint64_t bytes, uint32_t flags) {
  MCmd *c = cfx_obj(cmd, K_CMD);
  uint64_t n = 0;
  cfx_instance *in = c ? cfx_instances(records, bytes, &n) : NULL;
  if (!in) return 0;
  bool motion = flags & CFX_TLAS_MOTION;
  @autoreleasepool {
    NSMutableArray<id<MTLAccelerationStructure>> *children = [NSMutableArray array];
    id<MTLBuffer> ib = [c->dev->dev newBufferWithLength:n * (motion ? sizeof(MTLAccelerationStructureMotionInstanceDescriptor)
                                                                     : sizeof(MTLAccelerationStructureUserIDInstanceDescriptor))
                                                 options:MTLResourceStorageModeShared];
    id<MTLBuffer> mb = motion ? [c->dev->dev newBufferWithLength:n * 2 * sizeof(MTLPackedFloat4x3)
                                                         options:MTLResourceStorageModeShared] : nil;
    for (uint64_t i = 0; i < n; i++) {
      MAccel *b = (MAccel *)(uintptr_t)in[i].blas;
      NSUInteger k = [children indexOfObjectIdenticalTo:b->as];
      if (k == NSNotFound) k = children.count, [children addObject:b->as];
      uint32_t mask = in[i].mask & 0xff ? in[i].mask & 0xff : 0xff;
      if (motion) {
        MTLAccelerationStructureMotionInstanceDescriptor *d = (MTLAccelerationStructureMotionInstanceDescriptor *)ib.contents + i;
        *d = (MTLAccelerationStructureMotionInstanceDescriptor){.options = MTLAccelerationStructureInstanceOptionOpaque,
            .mask = mask, .accelerationStructureIndex = (uint32_t)k, .userID = in[i].user_id,
            .motionTransformsStartIndex = (uint32_t)(2 * i), .motionTransformsCount = 2,
            .motionStartBorderMode = MTLMotionBorderModeClamp, .motionEndBorderMode = MTLMotionBorderModeClamp,
            .motionStartTime = 0, .motionEndTime = 1};
        ((MTLPackedFloat4x3 *)mb.contents)[2 * i] = packed(in[i].key0);
        ((MTLPackedFloat4x3 *)mb.contents)[2 * i + 1] = packed(in[i].key1);
      } else {
        ((MTLAccelerationStructureUserIDInstanceDescriptor *)ib.contents)[i] = (MTLAccelerationStructureUserIDInstanceDescriptor){
            .transformationMatrix = packed(in[i].key0), .options = MTLAccelerationStructureInstanceOptionOpaque,
            .mask = mask, .accelerationStructureIndex = (uint32_t)k, .userID = in[i].user_id};
      }
    }
    MTLInstanceAccelerationStructureDescriptor *d = [MTLInstanceAccelerationStructureDescriptor descriptor];
    d.instancedAccelerationStructures = children;
    d.instanceCount = (NSUInteger)n;
    d.instanceDescriptorBuffer = ib;
    d.instanceDescriptorType = motion ? MTLAccelerationStructureInstanceDescriptorTypeMotion
                                      : MTLAccelerationStructureInstanceDescriptorTypeUserID;
    if (motion) d.motionTransformBuffer = mb, d.motionTransformCount = (NSUInteger)(2 * n);
    MAccel *a = build(c, d, K_TLAS, NULL);
    if (a) a->children = children;
    free(in);
    return H(a);
  }
}

/* ---- pipelines ---- */
cfx_pipe cfx_hal_pipeline_load(cfx_dev dev, const uint8_t *bin, uint64_t len, const uint8_t *json,
                               uint64_t json_len, const uint8_t *entry, uint64_t entry_len) {
  return cfx_hal_pipeline_specialize(dev, bin, len, json, json_len, entry, entry_len, NULL, 0);
}
cfx_pipe cfx_hal_pipeline_specialize(cfx_dev dev, const uint8_t *bin, uint64_t len, const uint8_t *json,
                                     uint64_t json_len, const uint8_t *entry, uint64_t entry_len,
                                     const uint32_t *constants, uint32_t count) {
  MDev *m = cfx_obj(dev, K_DEV);
  Reflect r;
  if (!m || !cfx_reflect(json, json_len, "msl", entry, entry_len, &r)) return 0;
  if (r.ray && !m->dev.supportsRaytracing) return cfx_fail("%s needs ray tracing", m->dev.name.UTF8String), 0;
  @autoreleasepool {
    NSError *err = nil;
    id<MTLLibrary> lib; /* a .metallib, or MSL source compiled at load time */
    if (len >= 4 && !memcmp(bin, "MTLB", 4)) {
      dispatch_data_t data = dispatch_data_create(bin, len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
      lib = [m->dev newLibraryWithData:data error:&err];
    } else {
      MTLCompileOptions *o = [MTLCompileOptions new];
      o.languageVersion = MTLLanguageVersion4_0;
      lib = [m->dev newLibraryWithSource:[[NSString alloc] initWithBytes:bin length:len encoding:NSUTF8StringEncoding]
                                 options:o error:&err];
    }
    if (!lib) return ns_fail("Metal library", err), 0;
    id<MTLComputePipelineState> cs = nil;
    if (!r.graphics) {
      MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
      for (uint32_t i = 0; i < count; i++) [values setConstantValue:&constants[i] type:MTLDataTypeUInt atIndex:i];
      id<MTLFunction> fn = [lib newFunctionWithName:@(r.entry) constantValues:values error:&err];
      if (!fn) return cfx_fail("library lacks %s", r.entry), 0;
      if (!(cs = [m->dev newComputePipelineStateWithFunction:fn error:&err])) return ns_fail("compute pipeline", err), 0;
      if (cs.maxTotalThreadsPerThreadgroup < (NSUInteger)r.wg[0] * r.wg[1] * r.wg[2])
        return cfx_fail("workgroup exceeds %lu threads", (unsigned long)cs.maxTotalThreadsPerThreadgroup), 0;
    } else if (![lib newFunctionWithName:@(r.entry)] || ![lib newFunctionWithName:@(r.fragment)]) {
      return cfx_fail("library lacks %s or %s", r.entry, r.fragment), 0;
    }
    MPipe *p = cfx_new(sizeof *p, K_PIPE);
    p->b.dev = &m->b;
    p->b.r = r;
    p->lib = lib;
    p->compute = cs;
    return H(p);
  }
}
/* Applies the pipeline's bindings to an encoder. Render encoders receive every binding in both
 * stages; residency of BLASes below a TLAS is declared with useResource. */
static void apply(MPipe *p, id<MTLComputeCommandEncoder> ce, id<MTLRenderCommandEncoder> re) {
  MDev *m = (MDev *)p->b.dev;
  bool render = re != nil;
  for (NSUInteger i = 0; i < CFX_SLOTS; i++) {
    uint32_t kind = p->b.r.slot[i].kind;
    Obj *o = (Obj *)(uintptr_t)p->b.res[i];
    if (kind == S_BUFFER && render) {
      [re setVertexBuffer:((MBuf *)o)->buf offset:p->b.off[i] atIndex:i];
      [re setFragmentBuffer:((MBuf *)o)->buf offset:p->b.off[i] atIndex:i];
    } else if (kind == S_BUFFER) {
      [ce setBuffer:((MBuf *)o)->buf offset:p->b.off[i] atIndex:i];
    } else if (kind == S_TEXTURE && render) {
      [re setVertexTexture:((MTex *)o)->tex atIndex:i];
      [re setFragmentTexture:((MTex *)o)->tex atIndex:i];
    } else if (kind == S_TEXTURE) {
      [ce setTexture:((MTex *)o)->tex atIndex:i];
    } else if (kind == S_SAMPLER && render) {
      [re setVertexSamplerState:m->sampler atIndex:i];
      [re setFragmentSamplerState:m->sampler atIndex:i];
    } else if (kind == S_SAMPLER) {
      [ce setSamplerState:m->sampler atIndex:i];
    } else if (kind == S_ACCEL) {
      MAccel *t = (MAccel *)o;
      if (render) {
        [re setVertexAccelerationStructure:t->as atBufferIndex:i];
        [re setFragmentAccelerationStructure:t->as atBufferIndex:i];
        for (id<MTLAccelerationStructure> b in t->children)
          [re useResource:b usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
      } else {
        [ce setAccelerationStructure:t->as atBufferIndex:i];
        for (id<MTLAccelerationStructure> b in t->children) [ce useResource:b usage:MTLResourceUsageRead];
      }
    }
  }
}
bool cfx_hal_dispatch(cfx_cmd cmd, cfx_pipe pipe, uint32_t x, uint32_t y, uint32_t z) {
  @autoreleasepool {
    MCmd *c = cfx_obj(cmd, K_CMD);
    MPipe *p = c ? cfx_obj(pipe, K_PIPE) : NULL;
    if (!p || !cfx_bound(&p->b)) return false;
    if (!p->compute) return cfx_fail("dispatch needs a compute pipeline");
    if (!c->ce) c->ce = [c->cb computeCommandEncoder];
    [c->ce setComputePipelineState:p->compute];
    apply(p, c->ce, nil);
    uint32_t n[3], *g = p->b.r.wg;
    cfx_groups(&p->b, x, y, z, n);
    [c->ce dispatchThreadgroups:MTLSizeMake(n[0], n[1], n[2]) threadsPerThreadgroup:MTLSizeMake(g[0], g[1], g[2])];
    return true;
  }
}
bool cfx_hal_dispatch_indirect(cfx_cmd cmd, cfx_pipe pipe, cfx_buf args, uint64_t off) {
  @autoreleasepool {
    MCmd *c = cfx_obj(cmd, K_CMD);
    MPipe *p = c ? cfx_obj(pipe, K_PIPE) : NULL;
    MBuf *a = p ? cfx_obj(args, K_BUF) : NULL;
    if (!a || !cfx_bound(&p->b)) return false;
    if (!p->compute || off % 4 || a->b.bytes < 12 || off > a->b.bytes - 12) return cfx_fail("invalid indirect dispatch");
    if (!c->ce) c->ce = [c->cb computeCommandEncoder];
    [c->ce setComputePipelineState:p->compute];
    apply(p, c->ce, nil);
    uint32_t *g = p->b.r.wg;
    [c->ce dispatchThreadgroupsWithIndirectBuffer:a->buf indirectBufferOffset:off threadsPerThreadgroup:MTLSizeMake(g[0], g[1], g[2])];
    return true;
  }
}
bool cfx_hal_copy(cfx_cmd cmd, cfx_buf src, uint64_t so, cfx_buf dst, uint64_t dof, uint64_t n) {
  @autoreleasepool {
    MCmd *c = cfx_obj(cmd, K_CMD);
    MBuf *s = c ? cfx_obj(src, K_BUF) : NULL, *d = s ? cfx_obj(dst, K_BUF) : NULL;
    if (!d || !cfx_copy_ok(&s->b, so, &d->b, dof, n)) return false;
    end_compute(c);
    id<MTLBlitCommandEncoder> e = [c->cb blitCommandEncoder];
    [e copyFromBuffer:s->buf sourceOffset:so toBuffer:d->buf destinationOffset:dof size:n];
    [e endEncoding];
    return true;
  }
}
bool cfx_hal_render_pass(cfx_cmd cmd, cfx_pipe pipe, cfx_tex color, uint32_t vertices, uint32_t clear) {
  MCmd *c = cfx_obj(cmd, K_CMD);
  MPipe *p = c ? cfx_obj(pipe, K_PIPE) : NULL;
  MTex *t = p ? cfx_obj(color, K_TEX) : NULL;
  if (!t || !cfx_render_ok(&p->b, &t->b)) return false;
  @autoreleasepool {
    if (!p->render || p->render_format != t->tex.pixelFormat) {
      MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
      rd.vertexFunction = [p->lib newFunctionWithName:@(p->b.r.entry)];
      rd.fragmentFunction = [p->lib newFunctionWithName:@(p->b.r.fragment)];
      rd.colorAttachments[0].pixelFormat = t->tex.pixelFormat;
      NSError *err = nil;
      if (!(p->render = [c->dev->dev newRenderPipelineStateWithDescriptor:rd error:&err])) return ns_fail("render pipeline", err);
      p->render_format = t->tex.pixelFormat;
    }
    end_compute(c);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t->tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake((clear & 255) / 255.0, (clear >> 8 & 255) / 255.0,
                                                          (clear >> 16 & 255) / 255.0, (clear >> 24) / 255.0);
    id<MTLRenderCommandEncoder> e = [c->cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:p->render];
    apply(p, nil, e);
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices];
    [e endEncoding];
  }
  return true;
}

void cfx_hal_release(uint64_t handle) {
  @autoreleasepool {
    Obj *o = (Obj *)(uintptr_t)handle;
    if (!o) return;
    switch (o->kind) {
    case K_BUF: cfx_oidn_forget((BufBase *)o), ((MBuf *)o)->buf = nil; break;
    case K_TEX: ((MTex *)o)->tex = nil; break;
    case K_BLAS:
    case K_TLAS: {
      MAccel *a = (MAccel *)o;
      a->as = nil, a->desc = nil, a->children = nil;
      break;
    }
    case K_PIPE: ((MPipe *)o)->lib = nil, ((MPipe *)o)->compute = nil, ((MPipe *)o)->render = nil; break;
    case K_CMD: end_compute((MCmd *)o), ((MCmd *)o)->cb = nil; break;
    default: cfx_fail("cfx_hal_release: not a releasable handle"); return;
    }
    cfx_delete(o);
  }
}

/* ---- MetalFX, OIDN hooks, VideoToolbox ---- */
bool cfx_hal_upscale(cfx_cmd cmd, cfx_tex src, cfx_tex dst) {
  @autoreleasepool {
    MCmd *c = cfx_obj(cmd, K_CMD);
    MTex *s = c ? cfx_obj(src, K_TEX) : NULL, *d = s ? cfx_obj(dst, K_TEX) : NULL;
    if (!d) return false;
    MDev *m = c->dev;
    uint64_t key = (uint64_t)s->b.w | (uint64_t)s->b.h << 16 | (uint64_t)d->b.w << 32 | (uint64_t)d->b.h << 48;
    key ^= (uint64_t)s->b.fmt << 60 ^ (uint64_t)d->b.fmt << 56;
    if (!m->scaler || m->scaler_key != key) {
      MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
      sd.inputWidth = s->b.w, sd.inputHeight = s->b.h, sd.outputWidth = d->b.w, sd.outputHeight = d->b.h;
      sd.colorTextureFormat = s->tex.pixelFormat;
      sd.outputTextureFormat = d->tex.pixelFormat;
      if (!(m->scaler = [sd newSpatialScalerWithDevice:m->dev])) return cfx_fail("MetalFX spatial scaler unavailable");
      m->scaler_key = key;
    }
    if ((d->tex.usage & m->scaler.outputTextureUsage) != m->scaler.outputTextureUsage)
      return cfx_fail("upscale target needs CFX_TEX_RENDER | CFX_TEX_STORAGE");
    end_compute(c);
    m->scaler.colorTexture = s->tex;
    m->scaler.outputTexture = d->tex;
    [m->scaler encodeToCommandBuffer:c->cb];
    return true;
  }
}
void *cfx_be_oidn_device(DevBase *dev, const Oidn *api) {
  if (!api->newMetalDevice || !api->newSharedBufferFromMetal) return api->newDevice(1 /* CPU */);
  const void *q = (__bridge const void *)((MDev *)dev)->queue;
  return api->newMetalDevice(&q, 1);
}
void *cfx_be_oidn_buffer(const Oidn *api, void *odev, BufBase *b) {
  if (!api->newMetalDevice || !api->newSharedBufferFromMetal) return api->newSharedBuffer(odev, b->map, b->bytes);
  return api->newSharedBufferFromMetal(odev, (__bridge void *)((MBuf *)b)->buf);
}
VideoBase *cfx_be_video_open(DevBase *dev, const char *file, uint32_t w, uint32_t h, uint32_t fps, uint32_t flags) {
  (void)dev;
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithPath:@(file)];
    NSError *err = nil;
    AVAssetWriter *wr = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:&err];
    if (!wr) return ns_fail("AVAssetWriter", err), NULL;
    NSDictionary *settings = @{AVVideoCodecKey : flags & CFX_VIDEO_HEVC ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264,
                               AVVideoWidthKey : @(w), AVVideoHeightKey : @(h),
                               AVVideoCompressionPropertiesKey : @{AVVideoAverageBitRateKey : @(30000000)}};
    AVAssetWriterInput *in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings];
    NSDictionary *pixels = @{(NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                             (NSString *)kCVPixelBufferWidthKey : @(w), (NSString *)kCVPixelBufferHeightKey : @(h)};
    MVideo *v = cfx_new(sizeof *v, K_VIDEO);
    v->b.w = w, v->b.h = h, v->fps = fps;
    v->writer = wr, v->input = in;
    v->adaptor = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:in
                                                                                  sourcePixelBufferAttributes:pixels];
    [wr addInput:in];
    if (![wr startWriting]) return ns_fail("startWriting", wr.error), cfx_be_video_close(&v->b), NULL;
    [wr startSessionAtSourceTime:kCMTimeZero];
    return &v->b;
  }
}
bool cfx_be_video_write(VideoBase *base, const void *rgba) {
  @autoreleasepool {
    MVideo *v = (MVideo *)base;
    while (!v->input.readyForMoreMediaData && v->writer.status == AVAssetWriterStatusWriting) usleep(200);
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(NULL, v->adaptor.pixelBufferPool, &pb)) return cfx_fail("no pixel buffer");
    CVPixelBufferLockBaseAddress(pb, 0); /* RGBA -> BGRA */
    vImage_Buffer src = {(void *)rgba, v->b.h, v->b.w, (size_t)v->b.w * 4},
                  dst = {CVPixelBufferGetBaseAddress(pb), v->b.h, v->b.w, CVPixelBufferGetBytesPerRow(pb)};
    vImagePermuteChannels_ARGB8888(&src, &dst, (const uint8_t[4]){2, 1, 0, 3}, kvImageNoFlags);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    BOOL ok = [v->adaptor appendPixelBuffer:pb withPresentationTime:CMTimeMake(v->frame++, (int32_t)v->fps)];
    CVPixelBufferRelease(pb);
    return ok ? true : ns_fail("appendPixelBuffer", v->writer.error);
  }
}
bool cfx_be_video_close(VideoBase *base) {
  @autoreleasepool {
    MVideo *v = (MVideo *)base;
    bool ok = true;
    if (v->writer.status == AVAssetWriterStatusWriting) {
      [v->input markAsFinished];
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      [v->writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
      dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
      ok = v->writer.status == AVAssetWriterStatusCompleted ? true : ns_fail("finishWriting", v->writer.error);
    } else
      ok = ns_fail("AVAssetWriter", v->writer.error); /* it failed after the last frame it took */
    v->writer = nil, v->input = nil, v->adaptor = nil;
    cfx_delete(v);
    return ok;
  }
}
