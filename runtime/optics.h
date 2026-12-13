/* Renderer sidecar for optical extensions to the .cfx scene format. */
#pragma once
#include "restir_shared.h"
#include "hdri_loader.h"
#include "optics_shared.h"

_Static_assert(sizeof(OpticsUniforms) == 208 && sizeof(OpticsSurface) == 128, "optics layout");

typedef struct {
  OpticsUniforms defaults;
  float shutter, endShutter;
  BOOL shutterAuthored;
  BOOL spectral;                // dispersive or thin-film glass in the scene
  id<MTLBuffer> surface, cdf;
  id<MTLTexture> hdri;
} Optics;

// Session mode keeps decoded HDRIs (texture + sampling CDF) warm across scene edits.
static NSMutableDictionary<NSString *, NSArray *> *g_hdri_cache;

static void optics_error(const char *path, NSUInteger line, NSString *message) {
  fprintf(stderr, "cleverfx-rt: %s:%lu: %s\n", path, (unsigned long)line, message.UTF8String);
  exit(1);
}

static NSArray<NSString *> *optics_tokens(NSString *line) {
  NSMutableArray<NSString *> *tokens = [NSMutableArray array];
  NSUInteger i = 0;
  while (i < line.length) {
    unichar c = [line characterAtIndex:i];
    if (c == '#') break;
    if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
    NSMutableString *token = [NSMutableString string];
    if (c == '"') {
      BOOL closed = NO;
      while (++i < line.length) {
        c = [line characterAtIndex:i];
        if (c == '"') { ++i; closed = YES; break; }
        if (c == '\\' && ++i < line.length) {
          c = [line characterAtIndex:i];
          if (c == 'n') c = '\n';
          if (c == 'r') c = '\r';
        }
        [token appendFormat:@"%C", c];
      }
      if (!closed) return nil;
    } else {
      NSUInteger start = i;
      for (; i < line.length; ++i) {
        c = [line characterAtIndex:i];
        if (c == '#' || c == ' ' || c == '\t' || c == '\r') break;
      }
      [token appendString:[line substringWithRange:NSMakeRange(start, i - start)]];
    }
    [tokens addObject:token];
  }
  return tokens;
}

static float optics_number(NSString *token, const char *path, NSUInteger line) {
  const char *p = token.UTF8String;
  char *end;
  float x = strtof(p, &end);
  if (p == end || *end || !isfinite(x)) optics_error(path, line, @"expected a finite optics number");
  return x;
}

static void optics_values(NSArray<NSString *> *t, NSUInteger at, float *out, NSUInteger count,
                          const char *path, NSUInteger line) {
  if (at + count > t.count) optics_error(path, line, @"missing optics parameter value");
  for (NSUInteger j = 0; j < count; ++j) out[j] = optics_number(t[at + j], path, line);
}

#include "volume.h" // after optics_tokens, which it shares

static Optics parse_optics(const char *path, const char *assetRoot, const uint32_t *scene,
                            id<MTLDevice> dev, BOOL mayEnableOptics) {
  NSString *source = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:NULL];
  if (!source) die("could not read scene optics");
  Optics opt = {0};
  OpticsUniforms *u = &opt.defaults;
  NSString *hdriPath = nil;
  NSUInteger hdriLine = 0;
  NSMutableData *materials = [NSMutableData data];
  NSUInteger line = 0;
  BOOL endHasShutter = NO;
  for (NSString *statement in [source componentsSeparatedByString:@"\n"]) {
    ++line;
    NSArray<NSString *> *t = optics_tokens(statement);
    if (!t) optics_error(path, line, @"unterminated quoted path");
    NSString *kind = t.firstObject;
    if (!kind) continue;
    if ([kind isEqualToString:@"arealight"]) {
      materials.length += sizeof(OpticsSurface);
    } else if ([kind isEqualToString:@"mesh"]) {
      BOOL explicitMaterial = NO;
      for (NSUInteger k = 1; k < t.count; ++k) {
        NSString *key = t[k];
        if ([key isEqualToString:@"mat"]) { explicitMaterial = YES; break; }
        if ([@[@"pos", @"rot", @"scale"] containsObject:key]) k += 3;
        else if (![key isEqualToString:@"nosmooth"]) ++k;
      }
      if (!explicitMaterial) materials.length += sizeof(OpticsSurface);
    } else if ([kind isEqualToString:@"material"]) {
      OpticsSurface mat = { .scale = 1, .anisoAxis = {0, 0, 1}, .sheenRough = 0.5f, .sheenCol = {1, 1, 1},
                            .sssScale = 1, .sssRadius = {1, 1, 1} };
      BOOL openpbr = NO;
      for (NSUInteger k = 3; k < t.count; ++k) {
        NSString *key = t[k];
        if ([key isEqualToString:@"pattern"]) {
          float ptn;
          optics_values(t, ++k, &ptn, 1, path, line);
          if (ptn < 0 || ptn > 5 || ptn != floorf(ptn)) optics_error(path, line, @"pattern must be 0 through 5");
          mat.pattern = (unsigned)ptn;
        } else if ([key isEqualToString:@"patscale"]) {
          optics_values(t, ++k, &mat.scale, 1, path, line);
        } else if ([key isEqualToString:@"patcol2"]) {
          optics_values(t, k + 1, mat.color, 3, path, line);
          mat.color[3] = 1;
          k += 3;
        } else if ([key isEqualToString:@"wetness"]) {
          optics_values(t, ++k, &mat.wetness, 1, path, line);
        } else if ([key isEqualToString:@"filmnm"]) {
          optics_values(t, ++k, &mat.filmNm, 1, path, line);
        } else if ([key isEqualToString:@"abbe"]) {
          optics_values(t, ++k, &mat.abbe, 1, path, line);
        } else if ([key isEqualToString:@"filmior"]) {
          optics_values(t, ++k, &mat.filmIor, 1, path, line);
        } else if ([key isEqualToString:@"filmvar"]) {
          optics_values(t, ++k, &mat.filmVar, 1, path, line);
        } else if ([key isEqualToString:@"aniso"]) {
          optics_values(t, ++k, &mat.aniso, 1, path, line);
          openpbr = YES;
        } else if ([key isEqualToString:@"anisorot"]) {
          optics_values(t, ++k, &mat.anisoRot, 1, path, line);
        } else if ([key isEqualToString:@"anisoaxis"]) {
          optics_values(t, k + 1, mat.anisoAxis, 3, path, line);
          k += 3;
        } else if ([key isEqualToString:@"anisomode"]) {
          NSString *mode = k + 1 < t.count ? t[++k] : @"";
          if ([mode isEqualToString:@"linear"]) mat.anisoMode = OPT_ANISO_LINEAR;
          else if ([mode isEqualToString:@"circular"]) mat.anisoMode = OPT_ANISO_CIRCULAR;
          else optics_error(path, line, @"anisomode must be linear or circular");
        } else if ([key isEqualToString:@"sheen"]) {
          optics_values(t, ++k, &mat.sheen, 1, path, line);
          openpbr = YES;
        } else if ([key isEqualToString:@"sheencol"]) {
          optics_values(t, k + 1, mat.sheenCol, 3, path, line);
          k += 3;
        } else if ([key isEqualToString:@"sheenrough"]) {
          optics_values(t, ++k, &mat.sheenRough, 1, path, line);
        } else if ([key isEqualToString:@"subsurface"]) {
          optics_values(t, ++k, &mat.sss, 1, path, line);
          openpbr = YES;
        } else if ([key isEqualToString:@"sssradius"]) {
          optics_values(t, k + 1, mat.sssRadius, 3, path, line);
          k += 3;
        } else if ([key isEqualToString:@"sssscale"]) {
          optics_values(t, ++k, &mat.sssScale, 1, path, line);
        } else if ([key isEqualToString:@"sssaniso"]) {
          optics_values(t, ++k, &mat.sssAniso, 1, path, line);
        }
      }
      if (mat.abbe < 0 || (mat.abbe > 0 && mat.abbe < 5) || mat.filmIor < 0 ||
          (mat.filmIor > 0 && mat.filmIor < 1) || mat.filmVar < 0 || mat.filmVar > 1)
        optics_error(path, line, @"abbe must be 0 or at least 5, filmior at least 1, filmvar within 0..1");
      if ((mat.filmIor > 0 || mat.filmVar > 0) && !mat.filmNm)
        optics_error(path, line, @"filmior and filmvar require filmnm");
      if (mat.abbe > 0 && ![t[2] isEqualToString:@"glass"])
        optics_error(path, line, @"abbe requires a glass material");
      if (openpbr) {
        BOOL plastic = [t[2] isEqualToString:@"plastic"], lambert = [t[2] isEqualToString:@"lambert"];
        if (mat.aniso < 0 || mat.aniso >= 1 || mat.sheen < 0 || mat.sheen > 1 || mat.sss < 0 || mat.sss > 1 ||
            mat.sheenRough < 0 || mat.sheenRough > 1 || mat.sssScale <= 0 || fabsf(mat.sssAniso) >= 0.95f ||
            fminf(mat.sssRadius[0], fminf(mat.sssRadius[1], mat.sssRadius[2])) <= 0 ||
            fminf(mat.sheenCol[0], fminf(mat.sheenCol[1], mat.sheenCol[2])) < 0)
          optics_error(path, line, @"aniso in [0,1), sheen, sheenrough and subsurface in [0,1], positive sssradius/sssscale");
        if (mat.aniso > 0 && !plastic && ![t[2] isEqualToString:@"metal"])
          optics_error(path, line, @"aniso requires a metal or plastic material");
        if ((mat.sheen > 0 || mat.sss > 0) && !plastic && !lambert)
          optics_error(path, line, @"sheen and subsurface require a plastic or lambert material");
        float axis = hypotf(hypotf(mat.anisoAxis[0], mat.anisoAxis[1]), mat.anisoAxis[2]);
        if (!(axis > 0)) optics_error(path, line, @"anisoaxis must be nonzero");
        for (int c = 0; c < 3; ++c) mat.anisoAxis[c] /= axis;
        if (mat.aniso > 0 || mat.sheen > 0 || mat.sss > 0) u->flags |= OPT_OPENPBR;
      }
      if ([t[2] isEqualToString:@"glass"]) {
        if (mat.pattern || mat.wetness || mat.filmNm < 0)
          optics_error(path, line, @"glass supports abbe, filmnm, filmior and filmvar only");
        if (mat.abbe > 0 || mat.filmNm > 0) {
          mat.glassFx = 1;
          opt.spectral = YES;
          u->flags |= OPT_GLASSFX;
        }
        if (!mat.filmIor) mat.filmIor = 1.38f;
        [materials appendBytes:&mat length:sizeof(mat)];
        continue;
      }
      if (!mat.filmIor) mat.filmIor = 1.38f;
      if (mat.pattern || mat.wetness || mat.filmNm) {
        if (mat.scale <= 0 || mat.wetness < 0 || mat.wetness > 1 || mat.filmNm < 0 ||
            fminf(mat.color[0], fminf(mat.color[1], mat.color[2])) < 0)
          optics_error(path, line, @"invalid surface scale, color, wetness, or film thickness");
        if (![@[@"plastic", @"metal", @"clay"] containsObject:t[2]])
          optics_error(path, line, @"surface optics require plastic, metal, or clay");
        u->flags |= OPT_SURFACE;
      }
      [materials appendBytes:&mat length:sizeof(mat)];
    } else if ([kind isEqualToString:@"camera"] || [kind isEqualToString:@"animate"]) {
      NSUInteger k = [t indexOfObject:@"shutter"];
      if ([kind isEqualToString:@"camera"]) {
        opt.shutter = 0;
        opt.shutterAuthored = k != NSNotFound;
        if (k != NSNotFound) optics_values(t, k + 1, &opt.shutter, 1, path, line);
      } else if ((endHasShutter = k != NSNotFound)) {
        optics_values(t, k + 1, &opt.endShutter, 1, path, line);
      }
      if (opt.shutter < 0 || opt.shutter > 1 || opt.endShutter < 0 || opt.endShutter > 1)
        optics_error(path, line, @"shutter must be between 0 and 1");
    } else if ([kind isEqualToString:@"sunsky"]) {
      float dir[3] = {-0.45f, 0.62f, 0.64f}, radius = 0.015f;
      memcpy(u->solar, (float[]){1, 0.98f, 0.94f, 1}, sizeof(u->solar));
      u->air[0] = 2.5f;
      u->air[1] = 0.35f;
      for (NSUInteger k = 1; k < t.count; ++k) {
        NSString *key = t[k];
        if ([key isEqualToString:@"sundir"] || [key isEqualToString:@"suncolor"]) {
          optics_values(t, k + 1, [key isEqualToString:@"sundir"] ? dir : u->solar, 3, path, line);
          k += 3;
        } else {
          float *dest = [key isEqualToString:@"sunradius"] ? &radius :
            [key isEqualToString:@"turbidity"] ? &u->air[0] :
            [key isEqualToString:@"clouds"] ? &u->air[1] :
            [key isEqualToString:@"exposure"] ? &u->solar[3] : NULL;
          if (!dest) optics_error(path, line, @"unknown sunsky parameter");
          optics_values(t, ++k, dest, 1, path, line);
        }
      }
      float len = hypotf(hypotf(dir[0], dir[1]), dir[2]);
      if (!isfinite(len) || len <= 0 || radius < 0.0005f || radius > 0.5f ||
          u->air[0] < 1 || u->air[0] > 20 || u->air[1] < 0 || u->air[1] > 1 ||
          fminf(fminf(u->solar[0], u->solar[1]), fminf(u->solar[2], u->solar[3])) < 0)
        optics_error(path, line, @"invalid sun direction, radius, turbidity, clouds, color, or exposure");
      for (unsigned i = 0; i < 3; ++i) u->sun[i] = dir[i] / len;
      u->sun[3] = cosf(radius);
      u->flags = (u->flags & ~OPT_SUN) | (u->solar[3] > 0 ? OPT_SUN : 0);
    } else if ([kind isEqualToString:@"haze"]) {
      memcpy(u->haze, (float[]){1, 1, 1, 0.004f}, sizeof(u->haze));
      u->volume[0] = 0.08f;
      u->volume[1] = 0.6f;
      u->volume[3] = 0;
      for (NSUInteger k = 1; k < t.count; ++k) {
        NSString *key = t[k];
        if ([key isEqualToString:@"color"]) {
          optics_values(t, k + 1, u->haze, 3, path, line);
          u->volume[3] = 1;
          k += 3;
        } else {
          float *dest = [key isEqualToString:@"density"] ? &u->haze[3] :
            [key isEqualToString:@"heightfalloff"] ? &u->volume[0] :
            [key isEqualToString:@"sunscatter"] ? &u->volume[1] : NULL;
          if (!dest) optics_error(path, line, @"unknown haze parameter");
          optics_values(t, ++k, dest, 1, path, line);
        }
      }
      if (fminf(fminf(u->haze[0], u->haze[1]), fminf(u->haze[2], u->haze[3])) < 0 ||
          u->volume[0] < 0 || u->volume[1] < 0)
        optics_error(path, line, @"haze parameters must be nonnegative");
      u->flags = (u->flags & ~OPT_HAZE) | (u->haze[3] > 0 ? OPT_HAZE : 0);
    } else if ([kind isEqualToString:@"volume"] || [kind isEqualToString:@"dustpuffs"] ||
               [kind isEqualToString:@"dustpuff"]) {
      u->flags |= OPT_VOLUME; // volume.h parses and loads them
    } else if ([kind isEqualToString:@"hdri"]) {
      hdriPath = nil;
      u->air[2] = 0;
      u->air[3] = 1;
      for (NSUInteger k = 1; k < t.count; ++k) {
        NSString *key = t[k];
        if ([key isEqualToString:@"path"] && k + 1 < t.count) {
          hdriPath = t[++k];
        } else if ([key isEqualToString:@"rot"] || [key isEqualToString:@"strength"]) {
          optics_values(t, ++k, &u->air[[key isEqualToString:@"rot"] ? 2 : 3], 1, path, line);
        } else {
          optics_error(path, line, @"expected hdri path, rot, or strength");
        }
      }
      if (!hdriPath.length || u->air[3] < 0) optics_error(path, line, @"HDRI requires a path and nonnegative strength");
      hdriLine = line;
      u->flags = (u->flags & ~OPT_HDRI) | (u->air[3] > 0 ? OPT_HDRI : 0);
    }
  }
  if (!endHasShutter) opt.endShutter = opt.shutter;
  opt.shutterAuthored |= endHasShutter;
  if (!u->flags && !mayEnableOptics && opt.shutter == 0 && opt.endShutter == 0) return opt;
  OpticsSurface fallback = {0};
  NSUInteger count = (u->flags & (OPT_SURFACE | OPT_GLASSFX | OPT_OPENPBR)) ? scene[0] : 0;
  if (count) {
    opt.surface = [dev newBufferWithLength:count * sizeof(OpticsSurface) options:MTLResourceStorageModeShared];
    if (!opt.surface) die("could not allocate optical surface table");
    OpticsSurface *table = opt.surface.contents;
    const OpticsSurface *base = materials.bytes;
    for (NSUInteger pi = 0; pi < count; ++pi) {
      unsigned mi = scene[64 + pi * 20 + 1];
      table[pi] = mi < materials.length / sizeof(*base) ? base[mi] : fallback;
      // Circular brushing turns about the primitive's own origin.
      simd_float3 origin = primitive_origin(scene, 64u + (uint32_t)pi * 20u + 4u, scene[64 + pi * 20]);
      table[pi].anisoCenter[0] = origin.x;
      table[pi].anisoCenter[1] = origin.y;
      table[pi].anisoCenter[2] = origin.z;
    }
  } else {
    opt.surface = [dev newBufferWithBytes:&fallback length:sizeof(fallback) options:MTLResourceStorageModeShared];
  }

  if (!opt.surface) die("could not allocate optical surface table");

  HdriImage im = {0};
  NSString *hdriKey = nil;
  if (u->flags & OPT_HDRI) {
    if (!hdriPath.isAbsolutePath) {
      NSString *dir = assetRoot ? @(assetRoot) : [@(path) stringByDeletingLastPathComponent];
      hdriPath = [dir stringByAppendingPathComponent:hdriPath];
    }
    hdriPath = cfx_jail_check(hdriPath, "hdri");
    if (g_hdri_cache) {
      NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:hdriPath error:NULL];
      hdriKey = [NSString stringWithFormat:@"%@|%@|%@", hdriPath.stringByStandardizingPath, attrs[NSFileSize],
                 @([attrs[NSFileModificationDate] timeIntervalSince1970])];
      NSArray *hit = g_hdri_cache[hdriKey];
      if (hit) {
        opt.hdri = hit[0];
        opt.cdf = hit[1];
        const float *mean = [hit[2] bytes];
        for (unsigned c = 0; c < 3; ++c) u->hazeEnv[c] = mean[c] * u->air[3];
        u->width = [hit[3] unsignedIntValue];
        u->height = [hit[4] unsignedIntValue];
        return opt;
      }
    }
    FILE *file = fopen(hdriPath.fileSystemRepresentation, "rb");
    BOOL ok = file && hdri_read(file, &im);
    if (file) fclose(file);
    if (!ok) optics_error(path, hdriLine, [@"could not decode Radiance RGBE file " stringByAppendingString:hdriPath]);
    for (unsigned c = 0; c < 3; ++c) u->hazeEnv[c] = im.mean[c] * u->air[3];
  }
  unsigned w = MAX(im.width, 1u), h = MAX(im.height, 1u);
  u->width = w;
  u->height = h;
  const float black[4] = {0, 0, 0, 1};
  opt.hdri = make_tex(dev, MTLPixelFormatRGBA32Float, w, h, MTLTextureUsageShaderRead, MTLStorageModeShared);
  if (!opt.hdri) die("could not allocate HDRI texture");
  [opt.hdri replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0
                withBytes:im.rgba ?: black bytesPerRow:w * 4 * sizeof(float)];
  size_t cdfLength = im.rgba ? ((size_t)h + 1 + (size_t)h * (w + 1)) * sizeof(float) : sizeof(float);
  opt.cdf = [dev newBufferWithLength:cdfLength options:MTLResourceStorageModeShared];
  if (!opt.cdf) die("could not allocate HDRI sampling table");
  if (im.rgba) {
    float *cdf = opt.cdf.contents;
    memcpy(cdf, im.marginal, (h + 1) * sizeof(float));
    memcpy(cdf + h + 1, im.conditional, (size_t)h * (w + 1) * sizeof(float));
  }
  if (hdriKey && im.rgba)
    g_hdri_cache[hdriKey] = @[opt.hdri, opt.cdf, [NSData dataWithBytes:im.mean length:sizeof(im.mean)], @(w), @(h)];
  hdri_free(&im);
  return opt;
}

struct LightTree;

typedef struct {
  OpticsUniforms uniforms;
  const Optics *assets;
  id<MTLAccelerationStructure> motion;
  const VolumeSet *volumes;   // attach with optics_attach_volumes; NULL renders without them
  VolumeUniforms volume;
  const struct LightTree *tree; // the many-light tree (light_tree.h), bound for the optical megakernel
  id<MTLBuffer> restirFinal;    // ReSTIR DI reservoirs the megakernel shades (optics_restir.h)
  RestirParams restirParams;
} OpticsFrame;

static void optics_vec(float out[4], simd_float3 v) {
  out[0] = v.x;
  out[1] = v.y;
  out[2] = v.z;
}

static OpticsFrame optics_frame(const Optics *assets, PenStreamCam prev, float shutter,
                                uint32_t width, uint32_t height, id<MTLAccelerationStructure> motion) {
  OpticsFrame frame = {.uniforms = assets->defaults, .assets = assets, .motion = motion};
  OpticsUniforms *u = &frame.uniforms;
  u->renderWidth = width;
  u->flags &= ~OPT_VOLUME;
  u->volume[2] = shutter;
  if (motion) u->flags |= OPT_MOTION;
  if (shutter > 0) {
    PenCam c = prev.base;
    simd_float3 p = v3_make(c.px, c.py, c.pz);
    simd_float3 fwd = simd_normalize(v3_make(c.tx, c.ty, c.tz) - p);
    simd_float3 right = camera_right(fwd), up = simd_cross(right, fwd);
    bank_camera(&right, &up, prev.roll);
    optics_vec(u->prevPos, p);
    optics_vec(u->prevRight, right);
    optics_vec(u->prevUp, up);
    optics_vec(u->prevForward, fwd);
    u->prevLens[0] = 18.0f / c.lensMm;
    u->prevLens[1] = u->prevLens[0] * (float)height / (float)width;
    u->prevLens[2] = c.fstop > 0 ? (c.lensMm * 0.001f / (2.0f * c.fstop)) : 0.0f;
    u->prevLens[3] = simd_dot(v3_make(c.fx, c.fy, c.fz) - p, fwd);
    u->prevShift[0] = prev.shift[0];
    u->prevShift[1] = prev.shift[1];
    u->prevShift[2] = prev.bokeh;
  }
  return frame;
}

// Volumes for this frame: volume_encode must already have run for it.
static void optics_attach_volumes(OpticsFrame *frame, const VolumeSet *set) {
  if (!set || !set->count) return;
  frame->volumes = set;
  frame->volume = set->frame;
  frame->uniforms.flags |= OPT_VOLUME;
}

static void bind_optics(id<MTLComputeCommandEncoder> enc, const OpticsFrame *opt, const HwRtAccel *hw) {
  [enc setBytes:&opt->uniforms length:sizeof(opt->uniforms) atIndex:OPT_UNIFORMS_SLOT];
  bind_volumes(enc, opt->volumes, &opt->volume);
  [enc setBuffer:opt->assets->surface offset:0 atIndex:OPT_SURFACE_SLOT];
  [enc setBuffer:opt->assets->cdf offset:0 atIndex:OPT_CDF_SLOT];
  [enc setTexture:opt->assets->hdri atIndex:OPT_HDRI_TEXTURE];
  [enc setAccelerationStructure:opt->motion ?: hw->tlas atBufferIndex:OPT_MOTION_SLOT];
}
