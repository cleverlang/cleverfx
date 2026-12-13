/* Native 2D motion-graphics overlay: CoreText and CoreGraphics draw straight into shared
 * MTLBuffer memory, the same bytes back a BGRA8 MTLTexture, and one blended render pass
 * composites the premultiplied layer over the tonemapped frame before VideoToolbox encodes
 * it. Nothing is copied between the CPU raster and the GPU composite.
 *
 * Items come from `overlay` statements in the .cfx scene (every frame) and from the
 * "overlay" array of a stream record (that frame only). Both use the same keys:
 *   k (text | badge | bar | panel), text, x, y, w, h, size, weight, color, bg, alpha, align,
 *   tracking, shadow, radius, track, progress, start, end, fadein, fadeout, slide, typeon
 * x and y are fractions of the frame with y up; sizes are pixels at 1080p. */
#pragma once
#import <CoreText/CoreText.h>

typedef struct {
  NSArray<NSDictionary *> *items;      // static items from the scene
  id<MTLBuffer> buffer[2];
  id<MTLTexture> texture[2];
  CGContextRef context[2];
  CGRect dirty[2];                     // area drawn last time into each slot (pixels, y up)
  NSString *drawn[2];                  // signature of what each slot holds
  CGRect current;                      // area drawn for the frame being encoded
  id<MTLRenderPipelineState> pso;
  NSMutableDictionary<NSString *, id> *fonts;
  CGColorSpaceRef space;
  uint32_t width, height;
  float scale, duration;
  double rasterMs;
  uint32_t rasterFrames, reusedFrames, compositedFrames;
} Overlay2D;

static NSArray<NSDictionary *> *overlay_parse(const char *path) {
  NSString *source = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:NULL];
  NSMutableArray *items = [NSMutableArray array];
  NSSet *kinds = [NSSet setWithArray:@[@"text", @"badge", @"bar", @"panel"]];
  NSSet *words = [NSSet setWithArray:@[@"text", @"weight", @"align"]];
  NSSet *colors = [NSSet setWithArray:@[@"color", @"bg"]];
  NSUInteger line = 0;
  for (NSString *statement in [source componentsSeparatedByString:@"\n"]) {
    ++line;
    if (![statement hasPrefix:@"overlay"]) continue;
    NSArray<NSString *> *t = optics_tokens(statement);
    if (!t || t.count < 2 || ![t[0] isEqualToString:@"overlay"]) continue;
    if (![kinds containsObject:t[1]]) optics_error(path, line, @"overlay needs text, badge, bar or panel");
    NSMutableDictionary *item = [NSMutableDictionary dictionaryWithObject:t[1] forKey:@"k"];
    for (NSUInteger k = 2; k < t.count; ++k) {
      NSString *key = t[k];
      if (k + 1 >= t.count) optics_error(path, line, @"overlay key without a value");
      if ([words containsObject:key]) {
        item[key] = t[++k];
      } else if ([colors containsObject:key]) {
        float c[3];
        optics_values(t, k + 1, c, 3, path, line);
        item[key] = @[@(c[0]), @(c[1]), @(c[2])];
        k += 3;
      } else {
        float v;
        optics_values(t, ++k, &v, 1, path, line);
        item[key] = @(v);
      }
    }
    [items addObject:item];
  }
  return items;
}

static double ov_num(NSDictionary *item, NSString *key, double fallback) {
  id v = item[key];
  return [v isKindOfClass:NSNumber.class] ? [v doubleValue] : fallback;
}

static CGColorRef ov_color(Overlay2D *o, NSDictionary *item, NSString *key, const CGFloat *fallback, CGFloat alpha) {
  CGFloat c[4] = {fallback[0], fallback[1], fallback[2], alpha};
  NSArray *v = item[key];
  if ([v isKindOfClass:NSArray.class] && v.count == 3)
    for (int i = 0; i < 3; ++i) c[i] = fmin(fmax([v[i] doubleValue], 0.0), 1.0);
  return CGColorCreate(o->space, c);
}

static double ov_smooth(double x) { x = fmin(fmax(x, 0.0), 1.0); return x * x * (3.0 - 2.0 * x); }
static double ov_ease_out(double x) { x = 1.0 - fmin(fmax(x, 0.0), 1.0); return 1.0 - x * x * x; }

static CTFontRef ov_font(Overlay2D *o, double px, NSString *weight) {
  NSString *key = [NSString stringWithFormat:@"%@/%.2f", weight ?: @"regular", px];
  id cached = o->fonts[key];
  if (cached) return (__bridge CTFontRef)cached;
  NSDictionary *weights = @{@"thin": @(-0.6), @"light": @(-0.4), @"regular": @0.0, @"medium": @0.23,
                            @"semibold": @0.3, @"bold": @0.4, @"heavy": @0.56, @"black": @0.62};
  NSNumber *w = weights[weight.lowercaseString] ?: @0.0;
  CTFontRef system = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, px, NULL);
  CTFontDescriptorRef base = CTFontCopyFontDescriptor(system);
  NSDictionary *attrs = @{(id)kCTFontTraitsAttribute: @{(id)kCTFontWeightTrait: w}};
  CTFontDescriptorRef weighted = CTFontDescriptorCreateCopyWithAttributes(base, (__bridge CFDictionaryRef)attrs);
  CTFontRef font = CTFontCreateWithFontDescriptor(weighted, px, NULL);
  CFRelease(weighted);
  CFRelease(base);
  CFRelease(system);
  o->fonts[key] = (__bridge_transfer id)font;
  return font;
}

// Opacity and horizontal offset (fraction of width) at time t.
static double ov_envelope(Overlay2D *o, NSDictionary *item, double t, double *slide) {
  double start = ov_num(item, @"start", 0), end = ov_num(item, @"end", 0);
  double fadeIn = ov_num(item, @"fadein", 0), fadeOut = ov_num(item, @"fadeout", 0);
  double local = t - start, stop = end > 0 ? end : o->duration;
  *slide = 0;
  if (local < 0 || (end > 0 && t > end)) return 0;
  double a = fadeIn > 0 ? ov_smooth(local / fadeIn) : 1.0;
  if (fadeOut > 0) a *= ov_smooth((stop - t) / fadeOut);
  double s = ov_num(item, @"slide", 0);
  if (s != 0) *slide = s * (1.0 - ov_ease_out(local / fmax(fadeIn, 0.45)));
  return a * fmin(fmax(ov_num(item, @"alpha", 1), 0), 1);
}

static void ov_union(Overlay2D *o, CGRect r, double pad) {
  r = CGRectIntegral(CGRectInset(r, -pad, -pad));
  o->current = CGRectIsNull(o->current) ? r : CGRectUnion(o->current, r);
}

static void ov_shadow(Overlay2D *o, CGContextRef ctx, double strength, double alpha) {
  if (strength <= 0 || alpha <= 0) { CGContextSetShadowWithColor(ctx, CGSizeZero, 0, NULL); return; }
  CGFloat c[4] = {0, 0, 0, fmin(strength * alpha, 1.0)};
  CGColorRef shadow = CGColorCreate(o->space, c);
  CGContextSetShadowWithColor(ctx, CGSizeMake(0, -3 * o->scale), 10 * o->scale, shadow);
  CGColorRelease(shadow);
}

static CTLineRef ov_line(Overlay2D *o, NSDictionary *item, NSString *text, double px, CGColorRef color) {
  CTFontRef font = ov_font(o, px, item[@"weight"]);
  NSDictionary *attrs = @{(id)kCTFontAttributeName: (__bridge id)font,
                          (id)kCTForegroundColorAttributeName: (__bridge id)color,
                          (id)kCTKernAttributeName: @(ov_num(item, @"tracking", 0) * o->scale)};
  NSAttributedString *s = [[NSAttributedString alloc] initWithString:text attributes:attrs];
  return CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)s);
}

static void ov_draw_item(Overlay2D *o, CGContextRef ctx, NSDictionary *item, double t) {
  double slide = 0, alpha = ov_envelope(o, item, t, &slide);
  if (alpha <= 0.002) return;
  NSString *kind = item[@"k"];
  double W = o->width, H = o->height, S = o->scale;
  double x = (ov_num(item, @"x", 0) + slide) * W, y = ov_num(item, @"y", 0) * H;
  static const CGFloat white[3] = {1, 1, 1}, ink[3] = {0.04, 0.045, 0.06}, orange[3] = {0.95, 0.35, 0.15};
  CGContextSaveGState(ctx);
  if ([kind isEqualToString:@"text"] || [kind isEqualToString:@"badge"]) {
    NSString *text = [item[@"text"] isKindOfClass:NSString.class] ? item[@"text"] : @"";
    double typeOn = ov_num(item, @"typeon", 0);
    if (typeOn > 0) {
      double shown = fmin(fmax((t - ov_num(item, @"start", 0)) / typeOn, 0), 1);
      NSUInteger n = 0, chars = 0, target = (NSUInteger)ceil(shown * text.length);
      while (n < text.length && chars < target) {
        n = NSMaxRange([text rangeOfComposedCharacterSequenceAtIndex:n]);
        chars = n;
      }
      text = [text substringToIndex:n];
    }
    double px = ov_num(item, @"size", 32) * S;
    BOOL badge = [kind isEqualToString:@"badge"];
    CGColorRef color = ov_color(o, item, @"color", white, alpha);
    CTLineRef line = ov_line(o, item, text, px, color);
    CGFloat ascent = 0, descent = 0, leading = 0;
    double width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
    if (badge) {
      // The pill's left edge is x and its vertical centre is y.
      double padX = px * 0.62, h = px * 1.72;
      CGRect pill = CGRectMake(x, y - h * 0.5, width + 2 * padX, h);
      CGPathRef path = CGPathCreateWithRoundedRect(pill, h * 0.5, h * 0.5, NULL);
      ov_shadow(o, ctx, 0.45, alpha);
      CGColorRef bg = ov_color(o, item, @"bg", orange, alpha);
      CGContextSetFillColorWithColor(ctx, bg);
      CGContextAddPath(ctx, path);
      CGContextFillPath(ctx);
      CGColorRelease(bg);
      CGPathRelease(path);
      ov_shadow(o, ctx, 0, 0);
      CGContextSetTextPosition(ctx, x + padX, y - (ascent - descent) * 0.5);
      CTLineDraw(line, ctx);
      ov_union(o, pill, 22 * S);
    } else {
      NSString *align = item[@"align"];
      if ([align isEqualToString:@"center"]) x -= width * 0.5;
      else if ([align isEqualToString:@"right"]) x -= width;
      ov_shadow(o, ctx, ov_num(item, @"shadow", 0.55), alpha);
      CGContextSetTextPosition(ctx, x, y);
      CTLineDraw(line, ctx);
      ov_union(o, CGRectMake(x, y - descent, width, ascent + descent), 24 * S);
    }
    CFRelease(line);
    CGColorRelease(color);
  } else if ([kind isEqualToString:@"bar"]) {
    double w = ov_num(item, @"w", 0.3) * W, h = fmax(ov_num(item, @"h", 0.012) * H, 1.0);
    double p = ov_num(item, @"progress", -1);
    if (p < 0) p = o->duration > 0 ? t / o->duration : 0;
    p = fmin(fmax(p, 0), 1);
    CGRect track = CGRectMake(x, y, w, h);
    CGFloat trackColor[4] = {1, 1, 1, ov_num(item, @"track", 0.22) * alpha};
    CGColorRef tc = CGColorCreate(o->space, trackColor);
    CGPathRef path = CGPathCreateWithRoundedRect(track, h * 0.5, h * 0.5, NULL);
    CGContextSetFillColorWithColor(ctx, tc);
    CGContextAddPath(ctx, path);
    CGContextFillPath(ctx);
    CGPathRelease(path);
    CGColorRelease(tc);
    if (p * w >= 0.5) {
      CGRect fill = CGRectMake(x, y, fmax(p * w, h), h);
      CGColorRef fc = ov_color(o, item, @"color", white, alpha);
      ov_shadow(o, ctx, 0.35, alpha);
      path = CGPathCreateWithRoundedRect(fill, h * 0.5, h * 0.5, NULL);
      CGContextSetFillColorWithColor(ctx, fc);
      CGContextAddPath(ctx, path);
      CGContextFillPath(ctx);
      CGPathRelease(path);
      CGColorRelease(fc);
    }
    ov_union(o, track, 18 * S);
  } else if ([kind isEqualToString:@"panel"]) {
    double w = ov_num(item, @"w", 0.36) * W, h = ov_num(item, @"h", 0.12) * H;
    double r = fmin(ov_num(item, @"radius", 14) * S, fmin(w, h) * 0.5);
    CGRect rect = CGRectMake(x, y, w, h);
    CGColorRef c = ov_color(o, item, @"color", ink, alpha);
    CGPathRef path = CGPathCreateWithRoundedRect(rect, r, r, NULL);
    CGContextSetFillColorWithColor(ctx, c);
    CGContextAddPath(ctx, path);
    CGContextFillPath(ctx);
    CGPathRelease(path);
    CGColorRelease(c);
    ov_union(o, rect, 2 * S);
  }
  CGContextRestoreGState(ctx);
}

static Overlay2D overlay_create(id<MTLDevice> dev, const char *scenePath, uint32_t width, uint32_t height,
                                float duration) {
  Overlay2D o = {0};
  o.items = overlay_parse(scenePath);
  o.width = width;
  o.height = height;
  o.scale = (float)height / 1080.0f;
  o.duration = duration;
  o.current = CGRectNull;
  return o;
}

static BOOL overlay_active(const Overlay2D *o, NSArray *frameItems) {
  return o->items.count > 0 || frameItems.count > 0;
}

static void overlay_prepare(Overlay2D *o, id<MTLDevice> dev) {
  if (o->pso) return;
  NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
  size_t bpr = ((size_t)o->width * 4 + align - 1) / align * align;
  o->space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  o->fonts = [NSMutableDictionary dictionary];
  for (int k = 0; k < 2; ++k) {
    o->buffer[k] = [dev newBufferWithLength:bpr * o->height options:MTLResourceStorageModeShared];
    if (!o->buffer[k]) die("could not allocate the overlay layer");
    memset(o->buffer[k].contents, 0, bpr * o->height);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:o->width height:o->height
                                                                              mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    o->texture[k] = [o->buffer[k] newTextureWithDescriptor:d offset:0 bytesPerRow:bpr];
    // BGRA in memory, premultiplied, sRGB: the layout the frame texture already uses.
    o->context[k] = CGBitmapContextCreate(o->buffer[k].contents, o->width, o->height, 8, bpr, o->space,
                                          kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    if (!o->texture[k] || !o->context[k]) die("could not create the overlay layer");
    CGContextSetShouldAntialias(o->context[k], true);
    CGContextSetAllowsFontSmoothing(o->context[k], false);
    CGContextSetShouldSubpixelPositionFonts(o->context[k], true);
    o->dirty[k] = CGRectNull;
  }
  NSError *error = nil;
  id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:cfx_metallib_path(@"cleverfx_fx_bridge.metallib")] error:&error];
  if (!lib) die(error.localizedDescription.UTF8String ?: "could not load the overlay shaders");
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:@"cleverfx_overlay_vertex"];
  pd.fragmentFunction = [lib newFunctionWithName:@"cleverfx_overlay_fragment"];
  MTLRenderPipelineColorAttachmentDescriptor *c = pd.colorAttachments[0];
  c.pixelFormat = MTLPixelFormatBGRA8Unorm;
  c.blendingEnabled = YES;
  c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = MTLBlendFactorOne;
  c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  o->pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
  if (!o->pso) die(error.localizedDescription.UTF8String ?: "could not build the overlay pipeline");
}

// Rasterize the frame's layer into slot k. The GPU reads slot k for this frame only, and
// the render loop retires a frame before its slot comes around again.
static BOOL overlay_raster(Overlay2D *o, id<MTLDevice> dev, int k, NSArray *frameItems, double t) {
  if (!overlay_active(o, frameItems)) return NO;
  overlay_prepare(o, dev);
  double start = now_s();
  NSMutableArray *items = [NSMutableArray arrayWithArray:o->items];
  if (frameItems) [items addObjectsFromArray:frameItems];
  // Items whose envelope and content are unchanged reuse the slot's raster.
  NSMutableString *signature = [NSMutableString string];
  for (NSDictionary *item in items) {
    double slide = 0, alpha = ov_envelope(o, item, t, &slide);
    double typeOn = ov_num(item, @"typeon", 0), p = ov_num(item, @"progress", -1);
    double shown = typeOn > 0 ? fmin(fmax((t - ov_num(item, @"start", 0)) / typeOn, 0), 1) : 1;
    if (p < 0 && [item[@"k"] isEqualToString:@"bar"]) p = o->duration > 0 ? t / o->duration : 0;
    [signature appendFormat:@"%p:%.4f:%.5f:%.4f:%.5f|", item, alpha, slide, shown, p];
  }
  if ([o->drawn[k] isEqualToString:signature]) {
    o->current = o->dirty[k];
    o->reusedFrames++;
    return !CGRectIsNull(o->current);
  }
  CGContextRef ctx = o->context[k];
  if (!CGRectIsNull(o->dirty[k])) CGContextClearRect(ctx, o->dirty[k]);
  o->current = CGRectNull;
  for (NSDictionary *item in items) ov_draw_item(o, ctx, item, t);
  CGContextFlush(ctx);
  o->current = CGRectIntersection(o->current, CGRectMake(0, 0, o->width, o->height));
  o->dirty[k] = o->current;
  o->drawn[k] = signature;
  o->rasterMs += (now_s() - start) * 1000.0;
  o->rasterFrames++;
  return !CGRectIsNull(o->current) && !CGRectIsEmpty(o->current);
}

// Composite slot k over the frame with premultiplied "over" blending, limited to the drawn area.
static void overlay_encode(Overlay2D *o, id<MTLCommandBuffer> cb, id<MTLTexture> target, int k) {
  if (CGRectIsNull(o->current) || CGRectIsEmpty(o->current)) return;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = target;
  rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
  enc.label = @"CleverFX overlay";
  [enc setRenderPipelineState:o->pso];
  CGRect r = o->current; // y up -> Metal's top-left origin
  MTLScissorRect sc = {(NSUInteger)r.origin.x, (NSUInteger)(o->height - CGRectGetMaxY(r)),
                       (NSUInteger)r.size.width, (NSUInteger)r.size.height};
  [enc setScissorRect:sc];
  [enc setFragmentTexture:o->texture[k] atIndex:0];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
  o->compositedFrames++;
}

static void overlay_release(Overlay2D *o) {
  for (int k = 0; k < 2; ++k) if (o->context[k]) CGContextRelease(o->context[k]);
  if (o->space) CGColorSpaceRelease(o->space);
  *o = (Overlay2D){0};
}
