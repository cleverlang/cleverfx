/* canvas2d: the CleverLang 2D canvas on the GPU.
 *
 * Everything that decides a pixel lives in src/canvas2d: the display list, the MSDF font
 * atlas (baked by tools/canvas2d_bake) and the `canvasPass` kernel, which `clever metal`
 * compiles to out/build/cleverfx_canvas2d.metallib (and `clever wgsl` to canvas2d.wgsl for
 * Vulkan/WebGPU hosts). This file is only the host side: it concatenates
 * [header | items | atlas] into a buffer, dispatches the kernel over a premultiplied BGRA8
 * layer, and blends that layer over the tonemapped frame with the overlay pipeline.
 *
 * Items come from "#@canvas2d HEX" lines of the .cfx (every frame) and from
 * {"k":"canvas","words":"HEX"} entries of a stream record's overlay array (that frame).
 * CFX_CANVAS_DUMP=FILE writes the raw layer of frame CFX_CANVAS_DUMP_FRAME (default 0). */
#pragma once

typedef struct {
  NSData *atlas;                 // u32 width, height, range bits, 0, texels
  NSMutableData *fixed;          // item words from the scene
  id<MTLComputePipelineState> kernel;
  id<MTLRenderPipelineState> blend;
  id<MTLBuffer> list[2], layer[2], trap;
  id<MTLTexture> texture[2];
  uint64_t words[2];
  uint32_t width, height, stride, frame;
  uint32_t shaded;
  uint64_t itemsShaded;
} Canvas2DLayer;

static void canvas_hex(NSMutableData *out, const char *hex, size_t n) {
  for (size_t i = 0; i + 8 <= n; i += 8) {
    uint32_t w = 0;
    for (int k = 0; k < 8; ++k) {
      char c = hex[i + k];
      uint32_t d = c >= '0' && c <= '9' ? (uint32_t)(c - '0') : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10) : 16u;
      if (d > 15u) return;
      w = (w << 4) | d;
    }
    [out appendBytes:&w length:4];
  }
}

static Canvas2DLayer canvas_create(const char *scenePath, uint32_t width, uint32_t height) {
  Canvas2DLayer c = {0};
  c.width = width;
  c.height = height;
  c.fixed = [NSMutableData data];
  NSData *scene = scenePath ? [NSData dataWithContentsOfFile:@(scenePath)] : nil;
  const char *p = scene.bytes, *end = p + scene.length;
  static const char tag[] = "#@canvas2d ";
  while (p && p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    const char *stop = nl ? nl : end;
    if ((size_t)(stop - p) > sizeof(tag) - 1 && !memcmp(p, tag, sizeof(tag) - 1))
      canvas_hex(c.fixed, p + sizeof(tag) - 1, (size_t)(stop - p) - (sizeof(tag) - 1));
    p = nl ? nl + 1 : end;
  }
  return c;
}

static void canvas_setup(Canvas2DLayer *c, id<MTLDevice> dev) {
  if (c->kernel) return;
  NSError *error = nil;
  NSString *atlasPath = cfx_data_path(@"canvas2d_atlas.bin") ?: @"out/build/canvas2d_atlas.bin";
  c->atlas = [NSData dataWithContentsOfFile:atlasPath];
  if (c->atlas.length < 16) die("canvas2d: canvas2d_atlas.bin is missing (run ./cleverfx build)");
  id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:cfx_metallib_path(@"cleverfx_canvas2d.metallib")] error:&error];
  if (!lib) die(error.localizedDescription.UTF8String ?: "canvas2d: could not load the kernel");
  c->kernel = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"clever_metal_canvasPass_k0"] error:&error];
  if (!c->kernel) die(error.localizedDescription.UTF8String ?: "canvas2d: could not build the kernel");
  id<MTLLibrary> bridge = [dev newLibraryWithURL:[NSURL fileURLWithPath:cfx_metallib_path(@"cleverfx_fx_bridge.metallib")] error:&error];
  if (!bridge) die(error.localizedDescription.UTF8String ?: "canvas2d: could not load the blend shaders");
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [bridge newFunctionWithName:@"cleverfx_overlay_vertex"];
  pd.fragmentFunction = [bridge newFunctionWithName:@"cleverfx_overlay_fragment"];
  MTLRenderPipelineColorAttachmentDescriptor *a = pd.colorAttachments[0];
  a.pixelFormat = MTLPixelFormatBGRA8Unorm;
  a.blendingEnabled = YES;
  a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorOne;
  a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  c->blend = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
  if (!c->blend) die(error.localizedDescription.UTF8String ?: "canvas2d: could not build the blend pipeline");
  // The kernel indexes the layer as y * stride + x, so rows are exactly stride pixels.
  NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
  size_t bpr = ((size_t)c->width * 4 + align - 1) / align * align;
  c->stride = (uint32_t)(bpr / 4);
  for (int k = 0; k < 2; ++k) {
    c->layer[k] = [dev newBufferWithLength:bpr * c->height options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:c->width height:c->height
                                                                              mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    c->texture[k] = [c->layer[k] newTextureWithDescriptor:d offset:0 bytesPerRow:bpr];
    if (!c->layer[k] || !c->texture[k]) die("canvas2d: could not allocate the layer");
  }
  c->trap = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
  memset(c->trap.contents, 0, 16);
}

// Assemble slot k's display list for this frame. Returns NO when there is nothing to draw.
static BOOL canvas_prepare(Canvas2DLayer *c, id<MTLDevice> dev, int k, NSArray *frameItems) {
  NSMutableData *items = nil;
  for (NSDictionary *item in frameItems) {
    if (![item isKindOfClass:NSDictionary.class] || ![item[@"k"] isEqual:@"canvas"]) continue;
    NSString *hex = item[@"words"];
    if (![hex isKindOfClass:NSString.class]) continue;
    if (!items) items = [NSMutableData dataWithData:c->fixed];
    const char *text = hex.UTF8String;
    canvas_hex(items, text, strlen(text));
  }
  NSData *all = items ?: c->fixed;
  uint32_t count = (uint32_t)(all.length / 64);
  if (!count) return NO;
  canvas_setup(c, dev);
  const uint32_t *atlas = c->atlas.bytes;
  size_t texels = c->atlas.length / 4 - 4;
  uint64_t words = 8 + (uint64_t)count * 16 + texels;
  if (!c->list[k] || c->list[k].length < words * 4) {
    c->list[k] = [dev newBufferWithLength:(words + 4096) * 4 options:MTLResourceStorageModeShared];
    if (!c->list[k]) die("canvas2d: could not allocate the display list");
  }
  uint32_t *w = c->list[k].contents;
  float reference = 1080.0f;
  w[0] = count;
  w[1] = 8 + count * 16;
  w[2] = atlas[0];
  w[3] = atlas[1];
  w[4] = atlas[2];
  memcpy(&w[5], &reference, 4);
  w[6] = (uint32_t)words;
  w[7] = 0;
  memcpy(w + 8, all.bytes, (size_t)count * 64);
  // Image items sample a layer block that this host does not load yet: drop them.
  for (uint32_t i = 0; i < count; ++i)
    if (w[8 + i * 16] == 6u) w[8 + i * 16] = 0u;
  memcpy(w + 8 + count * 16, atlas + 4, texels * 4);
  c->words[k] = words;
  c->itemsShaded += count;
  return YES;
}

// Shade slot k's layer and blend it over the frame.
static void canvas_encode(Canvas2DLayer *c, id<MTLCommandBuffer> cb, id<MTLTexture> target, int k) {
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  enc.label = @"CleverFX canvas2d";
  [enc setComputePipelineState:c->kernel];
  [enc setBuffer:c->layer[k] offset:0 atIndex:0];
  [enc setBuffer:c->list[k] offset:0 atIndex:1];
  uint64_t caps[4] = {0, c->words[k], c->stride, c->height};
  [enc setBytes:caps length:sizeof(caps) atIndex:2];
  [enc setBuffer:c->trap offset:0 atIndex:3];
  NSUInteger group = MIN((NSUInteger)256, c->kernel.maxTotalThreadsPerThreadgroup);
  [enc dispatchThreads:MTLSizeMake((NSUInteger)c->stride * c->height, 1, 1) threadsPerThreadgroup:MTLSizeMake(group, 1, 1)];
  [enc endEncoding];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = target;
  rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> draw = [cb renderCommandEncoderWithDescriptor:rp];
  draw.label = @"CleverFX canvas2d blend";
  [draw setRenderPipelineState:c->blend];
  [draw setFragmentTexture:c->texture[k] atIndex:0];
  [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [draw endEncoding];
  const char *dump = getenv("CFX_CANVAS_DUMP");
  const char *which = getenv("CFX_CANVAS_DUMP_FRAME");
  if (dump && c->frame == (uint32_t)(which ? atoi(which) : 0)) {
    id<MTLBuffer> layer = c->layer[k];
    NSString *path = @(dump);
    uint32_t stride = c->stride, width = c->width, height = c->height;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      NSMutableData *rows = [NSMutableData dataWithCapacity:(size_t)width * height * 4];
      for (uint32_t y = 0; y < height; ++y)
        [rows appendBytes:(const uint8_t *)layer.contents + (size_t)y * stride * 4 length:(size_t)width * 4];
      [rows writeToFile:path atomically:YES];
    }];
  }
  c->frame++;
  c->shaded++;
}

static void canvas_report(const Canvas2DLayer *c) {
  if (!c->shaded) return;
  fprintf(stderr, "  canvas2d: %u frames shaded on the GPU (%.0f items/frame, MSDF atlas %ux%u)%s\n", c->shaded,
          (double)c->itemsShaded / c->shaded, ((const uint32_t *)c->atlas.bytes)[0], ((const uint32_t *)c->atlas.bytes)[1],
          *(const uint32_t *)c->trap.contents ? " [kernel trapped]" : "");
}
