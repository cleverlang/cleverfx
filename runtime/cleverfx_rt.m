/*
 * cleverfx-rt: Zero-copy Metal 4 + (Metal OIDN 2.5 | MetalFX Temporal Denoised Scaler) +
 * VideoToolbox Hardware HEVC/H.264 video rendering engine for CleverFX CleverLang kernels.
 *
 * Zero CPU pixel copies, zero Unix pipes, zero PPM files:
 *   --denoiser oidn     (default, cinema quality): Fresnel-split RT + 4x AA guides +
 *                       zero-copy Metal OIDN 2.5 (oidnNewSharedBufferFromMetal) + VideoToolbox
 *   --denoiser metalfx  (ultra-fast preview / 4K): RT + G-buffer + MetalFX Neural Accelerator
 *                       (MTLFXTemporalDenoisedScaler) + VideoToolbox
 *   --denoiser none     (raw unbiased path tracing + VideoToolbox)
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <simd/simd.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// OpenImageDenoise 2.5 C API (loaded dynamically from Blender's bundled dylib — zero installs!)
typedef void *OIDNH;
static OIDNH (*pOidnNewMetalDevice)(const void *const *, int);
static void  (*pOidnCommitDevice)(OIDNH);
static int   (*pOidnGetDeviceError)(OIDNH, const char **);
static void  (*pOidnSyncDevice)(OIDNH);
static OIDNH (*pOidnNewSharedBufferFromMetal)(OIDNH, void *);
static OIDNH (*pOidnNewFilter)(OIDNH, const char *);
static void  (*pOidnSetFilterImage)(OIDNH, const char *, OIDNH, int, size_t, size_t, size_t, size_t, size_t);
static void  (*pOidnSetFilterBool)(OIDNH, const char *, int);
static void  (*pOidnSetFilterInt)(OIDNH, const char *, int);
static void  (*pOidnCommitFilter)(OIDNH);
static void  (*pOidnExecuteFilterAsync)(OIDNH);
static void  (*pOidnReleaseBuffer)(OIDNH);
static void  (*pOidnReleaseFilter)(OIDNH);
static void  (*pOidnReleaseDevice)(OIDNH);

typedef struct {
  float px, py, pz;
  float tx, ty, tz;
  float lensMm, fstop;
  float fx, fy, fz;
} PenCam;

typedef struct {
  uint32_t w;
  uint32_t h;
  float alpha;
  float exposure;
} StabParams;

typedef struct {
  uint32_t w, h, w4, h4;
  float exposure;
  uint32_t radius, horizontal, seed;
} GradeParams;

// one quarter-resolution compute pass of the film grade
static void grade_pass(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> pso, id<MTLBuffer> src, id<MTLBuffer> dst,
                       GradeParams gp, uint32_t radius, uint32_t horizontal) {
  gp.radius = radius;
  gp.horizontal = horizontal;
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:src offset:0 atIndex:0];
  [enc setBuffer:dst offset:0 atIndex:1];
  [enc setBytes:&gp length:sizeof(gp) atIndex:2];
  [enc dispatchThreads:MTLSizeMake(gp.w4, gp.h4, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [enc endEncoding];
}

typedef struct {
  uint32_t w;
  uint32_t h;
  uint32_t nextN;
  uint32_t nextIsEven;
  uint32_t tpg;
  float threshold;
  float exposure;
} AdaptParams;

typedef struct {
  uint32_t w;
  uint32_t h;
  float invSpp;
  float nearPlane;
  float exposure;
} PackParams;

static void die(const char *msg);

typedef struct {
  uint32_t w, h;
  float exposure;
  uint32_t lutSize;
} AgxParams;

static void encode_agx(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> pso, id<MTLBuffer> rgb,
                       id<MTLBuffer> lut, AgxParams ap, id<MTLTexture> out) {
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:rgb offset:0 atIndex:0];
  [enc setBuffer:lut offset:0 atIndex:1];
  [enc setBytes:&ap length:sizeof(ap) atIndex:2];
  [enc setTexture:out atIndex:0];
  [enc dispatchThreads:MTLSizeMake(ap.w, ap.h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [enc endEncoding];
}

// Little-endian PFM of a linear RGB float buffer (rows bottom-up, as the format requires).
static void save_pfm(const float *rgb, uint32_t w, uint32_t h, const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) die(path);
  fprintf(f, "PF\n%u %u\n-1.0\n", w, h);
  for (uint32_t y = h; y-- > 0;) fwrite(rgb + (size_t)y * w * 3, sizeof(float), (size_t)w * 3, f);
  if (fclose(f)) die(path);
}

static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void die(const char *msg) {
  fprintf(stderr, "cleverfx-rt: %s\n", msg);
  exit(1);
}

#include "cfx_paths.h"
#include "../hal/common/film_file.h"

// The film under way: dropped when the program ends without it, by an error or a signal.
static FilmFile film;
static void drop_film(void) { film_close(&film, false); }
static void stop_film(int sig) { unlink(film.file), rmdir(film.dir); _exit(128 + sig); }

static BOOL oidn_try_load(void) {
  static BOOL loaded = NO;
  if (loaded) return YES;
  const char *lib = getenv("OIDN_LIB");
  NSString *exe = cfx_exe_dir();
  NSMutableArray<NSString *> *candidates = [NSMutableArray array];
  if (lib && *lib) [candidates addObject:@(lib)];
  [candidates addObject:[exe stringByAppendingPathComponent:@"../lib/libOpenImageDenoise.dylib"].stringByStandardizingPath];
  [candidates addObject:[exe stringByAppendingPathComponent:@"lib/libOpenImageDenoise.dylib"].stringByStandardizingPath];
  [candidates addObject:@"/opt/homebrew/lib/libOpenImageDenoise.dylib"];
  [candidates addObject:@"/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib"];
  void *h = NULL;
  for (NSString *c in candidates) {
    h = dlopen(c.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    if (h) break;
  }
  if (!h) return NO;
#define SYM(v, n) if (!(*(void **)&v = dlsym(h, n))) die("OIDN missing " n)
  SYM(pOidnNewMetalDevice, "oidnNewMetalDevice");
  SYM(pOidnCommitDevice, "oidnCommitDevice");
  SYM(pOidnGetDeviceError, "oidnGetDeviceError");
  SYM(pOidnSyncDevice, "oidnSyncDevice");
  SYM(pOidnNewSharedBufferFromMetal, "oidnNewSharedBufferFromMetal");
  SYM(pOidnNewFilter, "oidnNewFilter");
  SYM(pOidnSetFilterImage, "oidnSetFilterImage");
  SYM(pOidnSetFilterBool, "oidnSetFilterBool");
  SYM(pOidnSetFilterInt, "oidnSetFilterInt");
  SYM(pOidnCommitFilter, "oidnCommitFilter");
  SYM(pOidnExecuteFilterAsync, "oidnExecuteFilterAsync");
  SYM(pOidnReleaseBuffer, "oidnReleaseBuffer");
  SYM(pOidnReleaseFilter, "oidnReleaseFilter");
  SYM(pOidnReleaseDevice, "oidnReleaseDevice");
#undef SYM
  loaded = YES;
  return YES;
}

static void oidn_load(void) {
  if (!oidn_try_load()) {
    die("libOpenImageDenoise.dylib not found (bundle lib/, set OIDN_LIB, or pass --denoiser metalfx)");
  }
}

static void oidn_check(OIDNH dev) {
  const char *m = NULL;
  if (pOidnGetDeviceError(dev, &m)) die(m ? m : "OIDN error");
}

static uint32_t f32_bits(float x) {
  uint32_t u;
  memcpy(&u, &x, 4);
  return u;
}

#include "hwrt_accel.h"
#include "stream.h"

static float halton(uint32_t idx, uint32_t base) {
  float f = 1.0f, r = 0.0f;
  uint32_t i = idx;
  while (i > 0) {
    f /= (float)base;
    r += f * (float)(i % base);
    i /= base;
  }
  return r;
}

static simd_float3 v3_make(float x, float y, float z) { return simd_make_float3(x, y, z); }

static PenCam lerp_cam(PenCam a, PenCam b, float t) {
  PenCam r;
  r.px = a.px + (b.px - a.px) * t;
  r.py = a.py + (b.py - a.py) * t;
  r.pz = a.pz + (b.pz - a.pz) * t;
  r.tx = a.tx + (b.tx - a.tx) * t;
  r.ty = a.ty + (b.ty - a.ty) * t;
  r.tz = a.tz + (b.tz - a.tz) * t;
  r.lensMm = a.lensMm + (b.lensMm - a.lensMm) * t;
  r.fstop = a.fstop;
  r.fx = a.fx + (b.fx - a.fx) * t;
  r.fy = a.fy + (b.fy - a.fy) * t;
  r.fz = a.fz + (b.fz - a.fz) * t;
  return r;
}

static simd_float3 camera_right(simd_float3 fwd) {
  simd_float3 right = simd_cross(fwd, v3_make(0, 0, 1));
  if (simd_length_squared(right) == 0.0f) return v3_make(1, 0, 0);
  return simd_normalize(right);
}

static void bank_camera(simd_float3 *right, simd_float3 *up, float roll) {
  if (roll == 0.0f) return;
  float c = cosf(roll), s = sinf(roll);
  simd_float3 unbankedRight = *right;
  *right = unbankedRight * c - *up * s;
  *up = *up * c + unbankedRight * s;
}

static void write_cam_to_scene(uint32_t *sc, PenStreamCam current, PenStreamCam previous,
                               uint32_t w, uint32_t h, float jx, float jy,
                               int useFixedJ, float nearPlane,
                               simd_float4x4 *outW2V, simd_float4x4 *outV2C) {
  PenCam cam = current.base, prevCam = previous.base;
  simd_float3 pos = v3_make(cam.px, cam.py, cam.pz);
  simd_float3 tgt = v3_make(cam.tx, cam.ty, cam.tz);
  simd_float3 foc = v3_make(cam.fx, cam.fy, cam.fz);
  simd_float3 fwd = simd_normalize(tgt - pos);
  simd_float3 right = camera_right(fwd);
  simd_float3 up = simd_cross(right, fwd);
  bank_camera(&right, &up, current.roll);
  float lensR = (cam.fstop > 0.0f) ? (cam.lensMm * 0.001f / (2.0f * cam.fstop)) : 0.0f;
  float focusDist = simd_dot(foc - pos, fwd);
  float tx = 18.0f / cam.lensMm;
  float ty = tx * (float)h / (float)w;

  sc[8]  = f32_bits(pos.x);   sc[9]  = f32_bits(pos.y);   sc[10] = f32_bits(pos.z);
  sc[11] = f32_bits(right.x); sc[12] = f32_bits(right.y); sc[13] = f32_bits(right.z);
  sc[14] = f32_bits(up.x);    sc[15] = f32_bits(up.y);    sc[16] = f32_bits(up.z);
  sc[17] = f32_bits(fwd.x);   sc[18] = f32_bits(fwd.y);   sc[19] = f32_bits(fwd.z);
  sc[20] = f32_bits(lensR);
  sc[21] = f32_bits(focusDist);
  sc[22] = f32_bits(tx);
  sc[23] = f32_bits(ty);

  simd_float3 ppos = v3_make(prevCam.px, prevCam.py, prevCam.pz);
  simd_float3 ptgt = v3_make(prevCam.tx, prevCam.ty, prevCam.tz);
  simd_float3 pfwd = simd_normalize(ptgt - ppos);
  simd_float3 pright = camera_right(pfwd);
  simd_float3 pup = simd_cross(pright, pfwd);
  bank_camera(&pright, &pup, previous.roll);
  float ptx = 18.0f / prevCam.lensMm;
  float pty = ptx * (float)h / (float)w;
  // Shift in screen coordinates, with the same sign as the primary ray offset.
  pright -= pfwd * (previous.shift[0] * ptx);
  pup -= pfwd * (previous.shift[1] * pty);

  sc[36] = f32_bits(ppos.x);   sc[37] = f32_bits(ppos.y);   sc[38] = f32_bits(ppos.z);
  sc[39] = f32_bits(pright.x); sc[40] = f32_bits(pright.y); sc[41] = f32_bits(pright.z);
  sc[42] = f32_bits(pup.x);    sc[43] = f32_bits(pup.y);    sc[44] = f32_bits(pup.z);
  sc[45] = f32_bits(pfwd.x);   sc[46] = f32_bits(pfwd.y);   sc[47] = f32_bits(pfwd.z);
  sc[48] = f32_bits(ptx);
  sc[49] = f32_bits(pty);
  sc[50] = f32_bits(jx);
  sc[51] = f32_bits(jy);
  sc[52] = (uint32_t)(useFixedJ ? 1u : 0u);
  sc[57] = f32_bits(current.shift[0]);
  sc[58] = f32_bits(current.shift[1]);
  sc[59] = f32_bits(current.bokeh);

  simd_float3 zax = -fwd;
  simd_float4x4 w2v = {
    simd_make_float4(right.x, up.x, zax.x, 0.0f),
    simd_make_float4(right.y, up.y, zax.y, 0.0f),
    simd_make_float4(right.z, up.z, zax.z, 0.0f),
    simd_make_float4(-simd_dot(right, pos), -simd_dot(up, pos), -simd_dot(zax, pos), 1.0f)
  };
  simd_float4x4 v2c = {
    simd_make_float4(1.0f / tx, 0.0f, 0.0f, 0.0f),
    simd_make_float4(0.0f, 1.0f / ty, 0.0f, 0.0f),
    simd_make_float4(current.shift[0], current.shift[1], 0.0f, -1.0f),
    simd_make_float4(0.0f, 0.0f, nearPlane, 0.0f)
  };
  *outW2V = w2v;
  *outV2C = v2c;
}

static id<MTLTexture> make_tex(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h,
                               MTLTextureUsage usage, MTLStorageMode mode) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  d.usage = usage;
  d.storageMode = mode;
  id<MTLTexture> t = [dev newTextureWithDescriptor:d];
  if (!t) die("failed to allocate MTLTexture");
  return t;
}

static id<MTLComputePipelineState> load_pso(id<MTLDevice> dev, NSString *libPath, NSString *fnName) {
  libPath = cfx_metallib_path(libPath);
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:libPath] error:&err];
  if (!lib) {
    fprintf(stderr, "cleverfx-rt: load %s failed: %s\n", libPath.UTF8String,
            err ? err.localizedDescription.UTF8String : "unknown");
    exit(1);
  }
  id<MTLFunction> fn = [lib newFunctionWithName:fnName];
  if (!fn) {
    fprintf(stderr, "cleverfx-rt: function %s missing in %s\n", fnName.UTF8String, libPath.UTF8String);
    exit(1);
  }
  id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
  if (!pso) {
    fprintf(stderr, "cleverfx-rt: pipeline %s failed: %s\n", fnName.UTF8String,
            err ? err.localizedDescription.UTF8String : "unknown");
    exit(1);
  }
  return pso;
}

#include "optics.h"
#include "optics_motion.h"
#include "overlay2d.h"
#include "canvas2d.h"
#include "cfxtake_bench.h"
#include "wavefront.h"
#include "profile.h"
#include "agx.h"
#include "light_tree.h"
#include "caustics.h"

static void encode_trace_pass(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> pso,
                              const Wavefront *wf, const HwRtAccel *hw, const OpticsFrame *optics, int slot,
                              id<MTLBuffer> scene, id<MTLBuffer> acc, id<MTLBuffer> trap,
                              id<MTLBuffer> tiles, id<MTLBuffer> indirect, BOOL adaptive,
                              uint32_t w, uint32_t h, uint32_t first, uint32_t n, uint32_t seed,
                              NSUInteger tg) {
  if (wf) {
    encode_wavefront(cb, wf, hw, optics, slot, scene, acc, tiles, indirect, w, h, first, n, seed);
    return;
  }
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:acc offset:0 atIndex:0];
  [enc setBuffer:scene offset:0 atIndex:1];
  uint64_t caps[6] = { 0, w, h, first, n, seed };
  [enc setBytes:caps length:sizeof(caps) atIndex:2];
  [enc setBuffer:trap offset:0 atIndex:3];
  if (hw) {
    bind_hwrt(enc, hw, slot);
    if (optics) bind_optics(enc, optics, hw);
    if (optics && optics->tree) bind_light_tree(enc, optics->tree);
    if (optics && optics->restirFinal) {
      [enc setBuffer:optics->restirFinal offset:0 atIndex:RESTIR_FINAL_SLOT];
      [enc setBytes:&optics->restirParams length:sizeof(RestirParams) atIndex:RESTIR_PARAMS_SLOT];
    }
    [enc setBuffer:tiles offset:0 atIndex:7];
    [enc setBuffer:indirect offset:0 atIndex:8];
  }
  MTLSize group = MTLSizeMake(tg, 1, 1);
  if (adaptive) [enc dispatchThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:0 threadsPerThreadgroup:group];
  else [enc dispatchThreads:MTLSizeMake((NSUInteger)w * h, 1, 1) threadsPerThreadgroup:group];
  [enc endEncoding];
}

// ReSTIR DI: one of the reservoir passes that precede each shaded sample (optics_restir.h).
typedef struct {
  id<MTLComputePipelineState> candidates, spatial;
  id<MTLBuffer> canonical, final, surfaces[2];
  RestirParams params;
  uint32_t current;   // which surface buffer this sample writes
  uint64_t samples;   // samples traced so far (the first has no history)
} Restir;

static void encode_restir_pass(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> pso, const Restir *r,
                               const HwRtAccel *hw, const OpticsFrame *optics, int slot, id<MTLBuffer> scene,
                               RestirParams params, uint32_t w, uint32_t h, uint32_t sample, uint32_t seed) {
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setBuffer:scene offset:0 atIndex:1];
  uint64_t caps[6] = {0, w, h, sample, 1, seed};
  [enc setBytes:caps length:sizeof(caps) atIndex:2];
  bind_hwrt(enc, hw, slot);
  bind_optics(enc, optics, hw);
  bind_light_tree(enc, optics->tree);
  [enc setBuffer:r->canonical offset:0 atIndex:RESTIR_CANONICAL_SLOT];
  [enc setBuffer:r->final offset:0 atIndex:RESTIR_FINAL_SLOT];
  [enc setBuffer:r->surfaces[r->current] offset:0 atIndex:RESTIR_SURFACE_SLOT];
  [enc setBuffer:r->surfaces[r->current ^ 1u] offset:0 atIndex:RESTIR_PREVIOUS_SLOT];
  [enc setBytes:&params length:sizeof(params) atIndex:RESTIR_PARAMS_SLOT];
  NSUInteger tg = MIN((NSUInteger)64, pso.maxTotalThreadsPerThreadgroup);
  [enc dispatchThreads:MTLSizeMake((NSUInteger)w * h, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
  [enc endEncoding];
}

static void save_cvpb_ppm(CVPixelBufferRef pb, const char *path) {
  CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  size_t w = CVPixelBufferGetWidth(pb);
  size_t h = CVPixelBufferGetHeight(pb);
  size_t bpr = CVPixelBufferGetBytesPerRow(pb);
  const uint8_t *src = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
  uint8_t *rgb = malloc(w * h * 3);
  if (!rgb) die("could not allocate frame dump pixels");
  for (size_t y = 0; y < h; y++) {
    const uint8_t *row = src + y * bpr;
    uint8_t *dst = rgb + y * w * 3;
    for (size_t x = 0; x < w; x++) {
      dst[x * 3 + 0] = row[x * 4 + 2];
      dst[x * 3 + 1] = row[x * 4 + 1];
      dst[x * 3 + 2] = row[x * 4 + 0];
    }
  }
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  FILE *f = fopen(path, "wb");
  if (!f) die(path);
  int header = fprintf(f, "P6\n%zu %zu\n255\n", w, h);
  size_t written = fwrite(rgb, 1, w * h * 3, f);
  int closed = fclose(f);
  free(rgb);
  if (header < 0 || written != w * h * 3 || closed != 0) die(path);
}

static void finish_frame(id<MTLCommandBuffer> render, id<MTLCommandBuffer> rt,
                           id<MTLCommandBuffer> tlas, dispatch_group_t postSubmitted, int frame,
                           CVPixelBufferRef pb, CVMetalTextureRef cvTex, AVAssetWriter *writer,
                           AVAssetWriterInput *input, AVAssetWriterInputPixelBufferAdaptor *adaptor,
                           uint32_t fps, NSArray<NSString *> *dumpPaths, double *encWaitS) {
  if (postSubmitted) {
    dispatch_group_wait(postSubmitted, DISPATCH_TIME_FOREVER);
  } else if (rt) {
    [rt waitUntilCompleted];
    if (rt.status != MTLCommandBufferStatusCompleted)
      die(rt.error.localizedDescription.UTF8String ?: "GPU ray tracing failed");
  }
  [render waitUntilCompleted];
  if (render.status != MTLCommandBufferStatusCompleted)
    die(render.error.localizedDescription.UTF8String ?: "GPU frame failed");
  if (tlas && tlas.status != MTLCommandBufferStatusCompleted)
    die(tlas.error.localizedDescription.UTF8String ?: "GPU TLAS update failed");
  if (!pb) return;
  for (NSString *path in dumpPaths) save_cvpb_ppm(pb, path.fileSystemRepresentation);
  double start = now_s();
  while (!input.readyForMoreMediaData && writer.status == AVAssetWriterStatusWriting) usleep(200);
  if (![adaptor appendPixelBuffer:pb withPresentationTime:CMTimeMake(frame, (int32_t)fps)])
    die(writer.error.localizedDescription.UTF8String ?: "appendPixelBuffer failed");
  *encWaitS += now_s() - start;
  CFRelease(cvTex);
  CVPixelBufferRelease(pb);
}

static BOOL scene_has_water_waves(const uint32_t *scene) {
  for (uint32_t i = 0; i < scene[2]; i++) {
    const uint32_t *mat = scene + scene[5] + i * PEN_MAT_WORDS;
    if (mat[0] == 2u && bits_f32(mat[9]) > 0.0f) return YES;
  }
  return NO;
}

static int session_main(int argc, char **argv);

// --tonemap-test IN.pfm OUT.ppm: run the --grade view transform (agx, or ACES for none) on a linear PFM.
static int tonemap_test(const char *inPath, const char *outPath, const char *grade, float exposure) {
  FILE *f = fopen(inPath, "rb");
  if (!f) die(inPath);
  char magic[3] = {0};
  unsigned w = 0, h = 0;
  float scale = 0;
  if (fscanf(f, "%2s %u %u %f", magic, &w, &h, &scale) != 4 || strcmp(magic, "PF") || !w || !h) die("not an RGB PFM");
  fgetc(f);
  float *rgb = malloc((size_t)w * h * 3 * sizeof(float));
  for (unsigned y = h; y-- > 0;)
    if (fread(rgb + (size_t)y * w * 3, sizeof(float), (size_t)w * 3, f) != (size_t)w * 3) die("short PFM");
  fclose(f);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> queue = [dev newCommandQueue];
  id<MTLBuffer> buf = [dev newBufferWithBytes:rgb length:(size_t)w * h * 3 * sizeof(float) options:MTLResourceStorageModeShared];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  if (!strcmp(grade, "agx")) {
    uint32_t n = 0;
    id<MTLBuffer> lut = agx_load_lut(dev, &n);
    AgxParams ap = {w, h, exposure, n};
    encode_agx(cb, load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_grade_agx"), buf, lut, ap, tex);
  } else {
    PackParams tp = {w, h, 1.0f, 0.05f, exposure};
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_tonemap_buf_bgra")];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc setTexture:tex atIndex:0];
    [enc setBytes:&tp length:sizeof(tp) atIndex:1];
    [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
  }
  [cb commit];
  [cb waitUntilCompleted];
  uint16_t *px = malloc((size_t)w * h * 8);
  [tex getBytes:px bytesPerRow:w * 8 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  FILE *o = fopen(outPath, "wb");
  if (!o) die(outPath);
  fprintf(o, "P6\n%u %u\n65535\n", w, h);
  for (size_t i = 0; i < (size_t)w * h; ++i)
    for (int c = 0; c < 3; ++c) {
      __fp16 hv;
      memcpy(&hv, px + i * 4 + c, 2);
      float v = fminf(fmaxf((float)hv, 0.0f), 1.0f);
      uint16_t q = (uint16_t)lrintf(v * 65535.0f);
      uint8_t be[2] = {(uint8_t)(q >> 8), (uint8_t)q};
      fwrite(be, 1, 2, o);
    }
  fclose(o);
  free(px);
  free(rgb);
  return 0;
}

static void usage(void) {
  fprintf(stderr,
    "cleverfx-rt: zero-copy Metal 4 + (OIDN Metal | MetalFX-TD) + VideoToolbox renderer\n\n"
    "usage: cleverfx-rt [options]\n"
    "  --scene FILE        .cfx scene file (default benchmarks/door7_shot.cfx)\n"
    "  --asset-dir DIR     resolve relative mesh paths from DIR (default: scene directory)\n"
    "  --stream FILE       HW-RT NDJSON frames through EOF (- for stdin); a record's \"exposure\"\n"
    "                      overrides --exposure from that frame on\n"
    "  --out FILE          output .mp4 path (default out/cleverfx.mp4)\n"
    "  --denoiser MODE     oidn (default, film quality) | metalfx (fast preview/4K) | none\n"
    "  --oidn-q Q          fast | balanced | high (default high)\n"
    "  --w N --h N         output resolution (default 1920 x 1080)\n"
    "  --in-w N --in-h N   internal ray-trace resolution (default same as output)\n"
    "  --spp N             samples per pixel (default 24 for oidn, 8 for metalfx)\n"
    "  --pass N            samples per GPU dispatch (default 16)\n"
    "  --frames N          number of non-streamed frames (default 72)\n"
    "  --fps N             frame rate (default 24)\n"
    "  --ris N             RIS direct-light candidates (default 4)\n"
    "  --warmup N          temporal warmup passes for metalfx (default 6)\n"
    "  --exposure F        exposure multiplier (default 1.0)\n"
    "  --temporal F        post-OIDN motion-compensated temporal stability [0..0.9] (default 0.72)\n"
    "  --grade none|film|agx|film-agx  film: the gpu-rt finishing pass (glare, streak, vignette, saturation,\n"
    "                      grain) after OIDN; agx: Blender's AgX Base view (LUT read from Blender.app);\n"
    "                      film-agx: the film finish formed through AgX (default none: ACES)\n"
    "  --dump-linear N F   save frame N's linear Rec.709 radiance (the image fed to the tonemap) as PFM\n"
    "  --light-tree on|off|auto  direct light from a many-light BVH over every analytic light and\n"
    "                      emissive mesh triangle (O(log N) per sample); auto: when the scene has more\n"
    "                      than 16 lights or an emissive mesh (default auto)\n"
    "  --restir off|di     ReSTIR DI at the primary vertex: light-tree candidates (RIS), temporal and\n"
    "                      spatial reuse with pairwise MIS, one shadow ray (default off)\n"
    "  --restir-candidates N  initial light-tree candidates per pixel and sample (default 4)\n"
    "  --restir-spatial K  spatial neighbours (0-8, default 4)\n"
    "  --restir-radius R   spatial reuse radius in pixels (default width / 64)\n"
    "  --restir-mcap X     temporal history confidence cap, in multiples of the candidates (default 20; 0: none)\n"
    "  --restir-temporal frames|on|off  reuse the last frame's reservoirs at each frame's first\n"
    "                      sample (frames, default), the last sample's at every sample (on: correlates\n"
    "                      a frame's samples), or none (off)\n"
    "  --nee on|off        off: brute-force path tracing, emitters reached only by BSDF sampling\n"
    "  --caustics auto|lt|path  caustics of `caustics` lights by light tracing (lt: photons through the\n"
    "                      glass splat to the camera) or by camera paths alone (path); auto: lt when\n"
    "                      the scene has a caustic light\n"
    "  --caustic-photons N light-traced photons per sample (default: one per pixel)\n"
    "  --glass-split on|off on: the first 32 samples trace both Fresnel branches of smooth glass (less\n"
    "                      noise); off: one coin flip per hit, as a plain path tracer (default on)\n"
    "  --codec hevc|h264   VideoToolbox hardware codec (default hevc)\n"
    "  --bitrate N         target Mbps (default 24)\n"
    "  --tpg N             threads/threadgroup for RT kernel (default 64)\n"
    "  --adaptive F        GPU adaptive noise threshold (default 0.015 for hwrt spp>=32; 0=off)\n"
    "  --hwrt              use Apple Silicon Hardware RT cores (default)\n"
    "  --wavefront         use the compact hardware-RT wavefront backend (faster on raw glass-heavy scenes)\n"
    "  --megakernel        use the single-pass megakernel backend (default)\n"
    "  --motion-blur       use a half-frame shutter when the scene does not specify one\n"
    "  --swrt              use software stackless SAH BVH instead of Hardware RT\n"
    "  --dump-frame N F    save frame N as PPM to F (repeatable)\n"
    "  --profile P         fast (1 spp, capped bounces, fast OIDN) | final (4-8 spp, full bounces,\n"
    "                      high OIDN) | path (default: full path tracer, 24 spp)\n"
    "  --atrous N          final: N levels of the symmetric energy-conserving firefly exchange before\n"
    "                      OIDN (default 0 = off; measured to lower PSNR, see BENCH_SESSION_FINAL.md)\n"
    "  --bounce-cap D,G[,T,N] cap diffuse,glossy[,transmission,total] bounces (fast default 1,1,4,4)\n"
    "  --energy-audit      print the image energy before and after the a-trous exchange\n"
    "  --session           serve NDJSON render/pick requests on stdin with a warm GPU (see session.h)\n"
    "  --oidn-space S      auto (default: xyz for dispersion or thin films) | rgb | xyz\n"
    "  --no-overlay        skip the scene's 2D overlay layer\n"
    "  --bench-tlas N      time N dynamic TLAS updates (take kernel, rebuild, refit, motion) and exit\n");
}

int main(int argc, char **argv) {
  @autoreleasepool {
    const char *scenePath = "benchmarks/door7_shot.cfx";
    const char *assetDir = NULL;
    const char *sandboxWork = NULL;
    BOOL sandboxMode = NO;
    const char *streamPath = NULL;
    const char *outPath = "out/cleverfx.mp4";
    NSMutableDictionary<NSNumber *, NSMutableArray<NSString *> *> *frameDumps = nil;
    NSMutableDictionary<NSNumber *, NSString *> *linearDumps = nil;
    const char *tonemapTest[2] = {NULL, NULL};
    BOOL motionBlur = NO;
    const char *codecName = "hevc";
    const char *denoiserName = "oidn";
    const char *oidnQName = "high";
    const char *gradeName = "none";
    const char *lightTreeName = "auto";
    const char *restirName = "off", *neeName = "on";
    uint32_t restirCandidates = 4u, restirSpatial = 4u;
    float restirRadius = 0.0f, restirMaxM = 20.0f;
    const char *restirTemporal = "frames";
    const char *causticsName = "auto";
    uint32_t causticPhotons = 0; // per sample; 0: one per pixel
    int glassSplit = 1;
    uint32_t outW = 1920, outH = 1080;
    uint32_t inW = 0, inH = 0;
    uint32_t spp = 0, perPass = 16, frames = 72, fps = 24, risM = 4, warmup = 6, tpg = 0;
    int bitrateMbps = 24;
    float exposure = 1.0f;
    float temporalAlpha = 0.72f;
    float adaptiveThresh = -1.0f; // -1 = auto (0.015 when hwrt && spp >= 32)
    int useHwRt = 1;
    RenderProfile profile = PROFILE_PATH;
    int sppSet = 0, oidnQSet = 0, adaptiveSet = 0, energyAudit = 0;
    uint32_t atrousLevels = 0u;
    BounceCap bounceCap = BOUNCE_KEEP;
    int capSet = 0;
    const char *oidnSpaceName = "auto";
    BOOL overlayEnabled = YES;
    uint32_t benchTlas = 0;
    int useWavefrontOpt = 0; // default off: megakernel+stack-free RIS+async OIDN wins on adaptive/film; --wavefront wins on raw glass-heavy scenes

    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
      else if (!strcmp(argv[i], "--session")) return session_main(argc, argv);
      else if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = profile_parse(argv[++i]);
      else if (!strcmp(argv[i], "--atrous") && i + 1 < argc) atrousLevels = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--bounce-cap") && i + 1 < argc) { bounceCap = profile_parse_cap(argv[++i]); capSet = 1; }
      else if (!strcmp(argv[i], "--energy-audit")) energyAudit = 1;
      else if (!strcmp(argv[i], "--scene") && i + 1 < argc) scenePath = argv[++i];
      else if (!strcmp(argv[i], "--asset-dir") && i + 1 < argc) assetDir = argv[++i];
      else if (!strcmp(argv[i], "--stream") && i + 1 < argc) streamPath = argv[++i];
      else if (!strcmp(argv[i], "--asset-root") && i + 1 < argc) assetDir = argv[++i];
      else if (!strcmp(argv[i], "--sandbox")) sandboxMode = YES;
      else if (!strcmp(argv[i], "--no-sandbox")) sandboxMode = NO;
      else if (!strcmp(argv[i], "--sandbox-work") && i + 1 < argc) sandboxWork = argv[++i];
      else if (!strcmp(argv[i], "--motion-blur")) motionBlur = YES;
      else if (!strcmp(argv[i], "--out") && i + 1 < argc) outPath = argv[++i];
      else if (!strcmp(argv[i], "--denoiser") && i + 1 < argc) denoiserName = argv[++i];
      else if (!strcmp(argv[i], "--oidn-q") && i + 1 < argc) { oidnQName = argv[++i]; oidnQSet = 1; }
      else if (!strcmp(argv[i], "--w") && i + 1 < argc) outW = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--h") && i + 1 < argc) outH = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--in-w") && i + 1 < argc) inW = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--in-h") && i + 1 < argc) inH = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--spp") && i + 1 < argc) { spp = (uint32_t)atoi(argv[++i]); sppSet = 1; }
      else if (!strcmp(argv[i], "--pass") && i + 1 < argc) perPass = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--ris") && i + 1 < argc) risM = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--warmup") && i + 1 < argc) warmup = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--tpg") && i + 1 < argc) tpg = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--bitrate") && i + 1 < argc) bitrateMbps = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--exposure") && i + 1 < argc) exposure = (float)atof(argv[++i]);
      else if (!strcmp(argv[i], "--temporal") && i + 1 < argc) temporalAlpha = (float)atof(argv[++i]);
      else if (!strcmp(argv[i], "--adaptive") && i + 1 < argc) { adaptiveThresh = (float)atof(argv[++i]); adaptiveSet = 1; }
      else if (!strcmp(argv[i], "--codec") && i + 1 < argc) codecName = argv[++i];
      else if (!strcmp(argv[i], "--grade") && i + 1 < argc) gradeName = argv[++i];
      else if (!strcmp(argv[i], "--light-tree") && i + 1 < argc) lightTreeName = argv[++i];
      else if (!strcmp(argv[i], "--restir") && i + 1 < argc) restirName = argv[++i];
      else if (!strcmp(argv[i], "--restir-candidates") && i + 1 < argc) restirCandidates = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--restir-spatial") && i + 1 < argc) restirSpatial = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--restir-radius") && i + 1 < argc) restirRadius = (float)atof(argv[++i]);
      else if (!strcmp(argv[i], "--restir-mcap") && i + 1 < argc) restirMaxM = (float)atof(argv[++i]);
      else if (!strcmp(argv[i], "--restir-temporal") && i + 1 < argc) restirTemporal = argv[++i];
      else if (!strcmp(argv[i], "--caustics") && i + 1 < argc) causticsName = argv[++i];
      else if (!strcmp(argv[i], "--caustic-photons") && i + 1 < argc) causticPhotons = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--nee") && i + 1 < argc) neeName = argv[++i];
      else if (!strcmp(argv[i], "--glass-split") && i + 1 < argc) glassSplit = strcmp(argv[++i], "off") != 0;
      else if (!strcmp(argv[i], "--hwrt")) useHwRt = 1;
      else if (!strcmp(argv[i], "--wavefront")) useWavefrontOpt = 1;
      else if (!strcmp(argv[i], "--megakernel")) useWavefrontOpt = 0;
      else if (!strcmp(argv[i], "--swrt")) useHwRt = 0;
      else if (!strcmp(argv[i], "--no-fx")) denoiserName = "none";
      else if (!strcmp(argv[i], "--oidn-space") && i + 1 < argc) oidnSpaceName = argv[++i];
      else if (!strcmp(argv[i], "--no-overlay")) overlayEnabled = NO;
      else if (!strcmp(argv[i], "--bench-tlas") && i + 1 < argc) benchTlas = (uint32_t)atoi(argv[++i]);
      else if (!strcmp(argv[i], "--tonemap-test") && i + 2 < argc) {
        tonemapTest[0] = argv[++i];
        tonemapTest[1] = argv[++i];
      }
      else if (!strcmp(argv[i], "--dump-linear") && i + 2 < argc) {
        if (!linearDumps) linearDumps = [NSMutableDictionary dictionary];
        linearDumps[@(atoi(argv[i + 1]))] = @(argv[i + 2]);
        i += 2;
      }
      else if (!strcmp(argv[i], "--dump-frame") && i + 2 < argc) {
        const char *index = argv[++i];
        char *end;
        long frame = strtol(index, &end, 10);
        if (end == index || *end || frame < 0 || frame > INT32_MAX) die("invalid --dump-frame index");
        if (!frameDumps) frameDumps = [NSMutableDictionary dictionary];
        NSNumber *key = @(frame);
        if (!frameDumps[key]) frameDumps[key] = [NSMutableArray array];
        [frameDumps[key] addObject:@(argv[++i])];
      } else {
        fprintf(stderr, "unknown option: %s\n", argv[i]);
        usage();
        return 2;
      }
    }

    BOOL useWavefront = useWavefrontOpt ? YES : NO;
    if (useWavefront && !useHwRt) die("--wavefront requires hardware ray tracing");
    if (streamPath && !useHwRt) die("--stream requires hardware ray tracing");
    if (strcmp(gradeName, "none") && strcmp(gradeName, "film") && strcmp(gradeName, "agx") && strcmp(gradeName, "film-agx"))
      die("--grade must be none, film, agx or film-agx");
    if (strcmp(oidnSpaceName, "auto") && strcmp(oidnSpaceName, "rgb") && strcmp(oidnSpaceName, "xyz"))
      die("--oidn-space must be auto, rgb or xyz");
    if (!fps || (!streamPath && !frames)) die("frame rate and frame count must be positive");
    if (tonemapTest[0]) return tonemap_test(tonemapTest[0], tonemapTest[1], gradeName, exposure);
    if (profile != PROFILE_PATH) {
      if (!sppSet) spp = profile == PROFILE_FAST ? 1u : 4u;
      if (!capSet) bounceCap = profile_default_cap(profile);
      if (!oidnQSet) oidnQName = profile == PROFILE_FAST ? "fast" : "high";
      if (!adaptiveSet) adaptiveThresh = 0.0f;
    }
    int modeOidn = !strcmp(denoiserName, "oidn");
    int modeMfx  = !strcmp(denoiserName, "metalfx");
    if (spp == 0) spp = modeOidn ? 24u : 8u;
    if (tpg == 0) tpg = 64u;
    if (inW == 0) inW = outW;
    if (inH == 0) inH = outH;
    if (!modeMfx && (inW != outW || inH != outH)) {
      fprintf(stderr, "cleverfx-rt: --in-w/--in-h scaling requires --denoiser metalfx; using %ux%u\n", outW, outH);
      inW = outW; inH = outH;
    }
    if (perPass == 0 || perPass > spp) perPass = spp;
    if (adaptiveThresh < 0.0f) adaptiveThresh = (useHwRt && spp >= 32u) ? 0.020f : 0.0f;
    int useAdaptive = (useHwRt && adaptiveThresh > 0.0f && spp >= 24u && (inW % 8u == 0u) && (inH % 4u == 0u)) ? 1 : 0;

    double tStart = now_s();

    // 1. Parse .cfx scene + build SAH BVH + pack 32x32 blue noise via CleverLang cleverfx_core
    uint32_t sceneWords[PEN_SCENE_WORDS];
    PenCam cam0, cam1;
    NSData *exported = export_scene(scenePath, inW, inH, risM, NO);
    if (exported.length < sizeof(sceneWords) + sizeof(cam0) + sizeof(cam1))
      die("short read from cleverfx_core --dump-gpu-scene");
    const char *data = exported.bytes;
    memcpy(sceneWords, data, sizeof(sceneWords));
    memcpy(&cam0, data + sizeof(sceneWords), sizeof(cam0));
    memcpy(&cam1, data + sizeof(sceneWords) + sizeof(cam0), sizeof(cam1));
    size_t pathOffset = sizeof(sceneWords) + sizeof(cam0) + sizeof(cam1);
    BOOL hasMeshes = exported.length > pathOffset;
    if (hasMeshes && !useHwRt) die("mesh scenes require hardware ray tracing");
    NSString *assetBase = assetDir ? @(assetDir) : [NSURL fileURLWithPath:@(scenePath)].URLByDeletingLastPathComponent.path;
    cfx_sandbox_configure(sandboxMode, assetBase, sandboxWork ? @(sandboxWork) : nil);
    NSArray *meshAssets = hasMeshes ? mesh_paths(exported, pathOffset, assetBase) : nil;
    if (!glassSplit) sceneWords[60] |= 2u; // R_NO_GLASS_SPLIT
    profile_cap_bounces(sceneWords, bounceCap);

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) die("no Metal device");
    CfxTakeSet takes = cfx_parse_takes(scenePath, assetBase);
    material_maps_parse(scenePath, assetBase);
    if (takes.count) {
      if (!hasMeshes || !useHwRt) die("takes need hardware ray tracing and a template mesh primitive");
      if (useWavefrontOpt) die("takes render with the megakernel backend; drop --wavefront");
      takes.pso = load_pso(dev, @"out/build/cleverfx_take.metallib", @"cfx_take_instances");
    }
    BOOL dynamicTlas = streamPath || takes.count;
    // The light tree and ReSTIR can select optics after parsing a plain static scene.
    Optics optics = parse_optics(scenePath, assetDir, sceneWords, dev, useHwRt);
    if (!useHwRt && (optics.defaults.flags || optics.shutter > 0 || optics.endShutter > 0 || motionBlur))
      die("scene optics require hardware ray tracing");
    VolumeSet volumes = volume_parse(scenePath, assetBase);
    volume_load(&volumes, dev, scenePath);
    if (volumes.count && getenv("CFX_VOLUME_BENCH")) volume_bench(&volumes, dev, fps, frames);
    BOOL oidnXyz = !strcmp(oidnSpaceName, "xyz") || (!strcmp(oidnSpaceName, "auto") && optics.spectral);
    if (optics.defaults.flags & OPT_GLASSFX) {
      const OpticsSurface *table = optics.surface.contents;
      for (uint32_t pi = 0; pi < sceneWords[0]; pi++)
        if (table[pi].abbe > 0.0f) sceneWords[64u + pi * PEN_PRIM_WORDS + 2u] |= PEN_DISPERSIVE;
    }

    PenStream stream = {0};
    PenStreamCam baseCam = {.base = cam0, .shift = {bits_f32(sceneWords[57]), bits_f32(sceneWords[58])},
                            .bokeh = bits_f32(sceneWords[59]), .roll = bits_f32(sceneWords[62]),
                            .shutter = optics.shutter, .shutterAuthored = optics.shutterAuthored};
    const float endRoll = bits_f32(sceneWords[63]);
    PenStreamCam streamCam = baseCam;
    size_t sceneBytes = sizeof(sceneWords);
    if (streamPath) {
      stream.order = hasMeshes ? stream_source_order(sceneWords[0])
                              : stream_primitive_order(scenePath, sceneWords, inW, inH, risM);
      stream.objects = calloc(MAX(sceneWords[0], 1u), sizeof(*stream.objects));
      if (!stream.objects) die("could not allocate stream object state");
      for (uint32_t pi = 0; pi < sceneWords[0]; pi++)
        stream.objects[pi].pose = primitive_pose(sceneWords, 64u + pi * PEN_PRIM_WORDS);
      sceneBytes = (sceneWords[5] + (stream_material_first(sceneWords) + sceneWords[0]) * PEN_MAT_WORDS)
                   * sizeof(uint32_t);
      stream.file = !strcmp(streamPath, "-") ? stdin : fopen(streamPath, "r");
      if (!stream.file) die("could not open --stream file");
      if (!stream_next(&stream, &streamCam)) die("--stream contains no frames");
    }

    // 2. Metal queues and pipelines
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    int pipelineOidn = modeOidn && (streamPath || frames > 1u);
    id<MTLCommandQueue> postQueue = pipelineOidn ? [dev newCommandQueue] : queue;
    if (!postQueue) die("could not create Metal command queue");
    dispatch_queue_t postSubmitQueue = pipelineOidn ? dispatch_queue_create("cleverfx.oidn", DISPATCH_QUEUE_SERIAL) : nil;
    queue.label = @"CleverFX RT";
    if (pipelineOidn) postQueue.label = @"CleverFX OIDN and grade";

    BOOL plainGlass = useHwRt && !hasMeshes && !scene_has_water_waves(sceneWords);
    NSString *rtLibrary = hasMeshes ? @"out/build/cleverfx_rt_mesh.metallib" :
        (plainGlass ? @"out/build/cleverfx_rt_plain.metallib" :
         useHwRt ? @"out/build/cleverfx_rt_hwrt.metallib" : @"out/build/cleverfx_rt.metallib");
    NSString *gbufLibrary = hasMeshes ? @"out/build/cleverfx_gbuf_mesh.metallib" :
        (plainGlass ? @"out/build/cleverfx_gbuf_plain.metallib" :
         useHwRt ? @"out/build/cleverfx_gbuf_hwrt.metallib" : @"out/build/cleverfx_gbuf.metallib");
    id<MTLComputePipelineState> psoRT = useWavefront ? nil : load_pso(dev, rtLibrary, @"clever_metal_cleverfx_rt___rt__renderPass_k0");
    id<MTLComputePipelineState> psoGbuf = load_pso(dev, gbufLibrary, @"clever_metal_cleverfx_rt___rt__renderPrimaryGbuf_k2");
    HwRtAccel hwrt = {0};
    double hwrtBuildMs = 0.0;
    if (useHwRt) {
      if (!dev.supportsRaytracing) die("Hardware ray tracing not supported on this GPU");
      double b0 = now_s();
      hwrt = build_hwrt_accel(dev, queue, sceneWords, streamPath != NULL, meshAssets, &takes,
                               streamPath && stream.hasTime ? stream.time : 0.0f);
      hwrtBuildMs = (now_s() - b0) * 1000.0;
    }
    // The many-light tree: every analytic light and emissive mesh triangle, sampled in O(log N).
    LightTree lightTree = {0};
    uint32_t lightTreeRebuilds = 0;
    BOOL restirOn = NO;
    {
      BOOL emissiveMesh = NO;
      for (uint32_t pi = 0; pi < sceneWords[0]; ++pi) {
        uint32_t pb = 64u + pi * PEN_PRIM_WORDS;
        if (sceneWords[pb] == HWRT_MESH_TYPE && sceneWords[sceneWords[5] + sceneWords[pb + 1u] * PEN_MAT_WORDS] == 4u)
          emissiveMesh = YES;
      }
      restirOn = !strcmp(restirName, "di");
      if (!restirOn && strcmp(restirName, "off")) die("--restir must be off or di");
      if (strcmp(neeName, "on") && strcmp(neeName, "off")) die("--nee must be on or off");
      if (restirOn && !strcmp(lightTreeName, "off")) die("ReSTIR draws its candidates from the light tree");
      if (restirOn && !strcmp(neeName, "off")) die("--restir di needs --nee on");
      BOOL want = !strcmp(lightTreeName, "on") || restirOn ||
                  (!strcmp(lightTreeName, "auto") && (sceneWords[1] > 16u || emissiveMesh));
      if (!strcmp(neeName, "off")) optics.defaults.flags |= OPT_NO_NEE;
      if (strcmp(lightTreeName, "on") && strcmp(lightTreeName, "off") && strcmp(lightTreeName, "auto"))
        die("--light-tree must be on, off or auto");
      if (want && !useHwRt) die("the light tree requires hardware ray tracing");
      if (want && useWavefront) die("the light tree renders in the optical megakernel: drop --wavefront");
      if (want) {
        lightTree = build_light_tree(dev, sceneWords, &hwrt, 0);
        optics.defaults.flags |= OPT_LIGHTTREE;
        fprintf(stderr, "  light tree: %u emitters (%u lights, %u mesh triangles), %u nodes, built in %.1f ms\n",
                lightTree.params.emitters, lightTree.params.analytic, lightTree.meshEmitters,
                lightTree.params.nodes, lightTree.buildMs);
      } else if (useHwRt) {
        lightTree = build_light_tree(dev, (uint32_t[66]){0}, NULL, 0); // bound but unused
        if (sceneWords[1] > 16u)
          fprintf(stderr, "cleverfx-rt: warning: %u lights but --light-tree off: only the first 16 are sampled\n",
                  sceneWords[1]);
      }
    }
    // ReSTIR DI reservoirs and primary-vertex records (two, for the previous sample's).
    Restir restir = {0};
    if (restirOn) {
      if (useWavefront) die("ReSTIR DI renders in the optical megakernel: drop --wavefront");
      if (motionBlur || optics.shutter > 0 || optics.endShutter > 0) die("ReSTIR DI does not support motion blur");
      if (useAdaptive) {
        useAdaptive = 0;
        fprintf(stderr, "cleverfx-rt: ReSTIR DI shades every pixel each sample: adaptive sampling off\n");
      }
      size_t npix = (size_t)inW * inH;
      restir.canonical = [dev newBufferWithLength:npix * sizeof(RestirReservoir) options:MTLResourceStorageModeShared];
      restir.final = [dev newBufferWithLength:npix * sizeof(RestirReservoir) options:MTLResourceStorageModeShared];
      for (int k = 0; k < 2; ++k)
        restir.surfaces[k] = [dev newBufferWithLength:npix * RESTIR_SURFACE_BYTES options:MTLResourceStorageModeShared];
      if (!restir.canonical || !restir.final || !restir.surfaces[0] || !restir.surfaces[1])
        die("could not allocate ReSTIR buffers");
      memset(restir.canonical.contents, 0, restir.canonical.length);
      memset(restir.final.contents, 0, restir.final.length);
      memset(restir.surfaces[0].contents, 0, restir.surfaces[0].length);
      memset(restir.surfaces[1].contents, 0, restir.surfaces[1].length);
      uint32_t temporalMode = !strcmp(restirTemporal, "on") ? 1u : !strcmp(restirTemporal, "frames") ? 2u : 0u;
      if (!temporalMode && strcmp(restirTemporal, "off")) die("--restir-temporal must be on, off or frames");
      restir.params = (RestirParams){MAX(restirCandidates, 1u), MIN(restirSpatial, 8u), temporalMode, 0u,
                                     restirRadius > 0.0f ? restirRadius : fmaxf((float)inW / 64.0f, 4.0f),
                                     fmaxf(restirMaxM, 0.0f)};
      if (getenv("CFX_RESTIR_DEBUG")) restir.params.pad0 = (uint32_t)atoi(getenv("CFX_RESTIR_DEBUG"));
      optics.defaults.flags |= OPT_RESTIR;
      fprintf(stderr, "  restir: DI, %u candidates, %u spatial neighbours within %.0f px, M cap %.0fx\n",
              restir.params.candidates, restir.params.spatial, restir.params.radius, restir.params.maxM);
    } else if (useHwRt) {
      restir.final = [dev newBufferWithLength:sizeof(RestirReservoir) options:MTLResourceStorageModeShared];
    }
    // Caustic light tracing (caustics.h, optics_caustics.h).
    CausticLT caustic = {0};
    BOOL causticOn = NO;
    uint64_t causticPasses = 0;
    {
      BOOL wantLT = !strcmp(causticsName, "lt"), autoLT = !strcmp(causticsName, "auto");
      if (!wantLT && !autoLT && strcmp(causticsName, "path")) die("--caustics must be auto, lt or path");
      uint32_t found = (wantLT || autoLT) && useHwRt ? caustic_setup(&caustic.params, sceneWords, &hwrt, 0) : 0;
      if (found) {
        const char *why = useWavefront || motionBlur || optics.shutter > 0 || optics.endShutter > 0
                              ? "renders in the optical megakernel without motion blur"
                          : (optics.defaults.flags & OPT_HAZE) ? "does not trace haze"
                          : found > CAUSTIC_MAX_LIGHTS ? "covers at most 8 `caustics` lights"
                                                       : NULL;
        if (why && wantLT) {
          char msg[160];
          snprintf(msg, sizeof(msg), "--caustics lt %s", why);
          die(msg);
        }
        if (why) fprintf(stderr, "  caustics: path traced (light tracing %s)\n", why);
        if (!why) {
          causticOn = YES;
          if (getenv("CFX_CAUSTIC_TEST")) caustic.params.mode = 1u;
          caustic.photonsPerSample = causticPhotons ? causticPhotons : inW * inH;
          caustic.splat = [dev newBufferWithLength:(size_t)inW * inH * 3 * sizeof(float) options:MTLResourceStorageModeShared];
          if (!caustic.splat) die("could not allocate the caustic splat buffer");
          memset(caustic.splat.contents, 0, caustic.splat.length);
          optics.defaults.flags |= OPT_CAUSTIC_LT;
          if (useAdaptive) {
            useAdaptive = 0;
            fprintf(stderr, "cleverfx-rt: caustic light tracing splats over the whole frame: adaptive sampling off\n");
          }
          fprintf(stderr, "  caustics: light tracing from %u light(s) through %u glass target(s), %u photons/sample\n",
                  caustic.params.nLights, caustic.params.nTargets, caustic.photonsPerSample);
        }
      } else if (wantLT) {
        die("--caustics lt needs HW-RT and a light flagged `caustics`");
      }
    }
    int useAtrous = profile == PROFILE_FINAL && atrousLevels > 0 && useHwRt && !modeMfx;
    HybridFx hybrid = {0};
    if (useAtrous) hybrid = hybrid_make(dev, inW, inH, atrousLevels);
    if (benchTlas) {
      bench_tlas(dev, queue, &hwrt, &takes, benchTlas, fps);
      return 0;
    }
    Wavefront wavefront = {0};
    if (useWavefront) wavefront = make_wavefront(dev, hasMeshes);
    NSString *opticsLibrary = wavefront_library(hasMeshes, YES);
    Wavefront opticsWavefront = wavefront;
    id<MTLComputePipelineState> psoOptics = nil;
    if (optics.defaults.flags) {
      if (useWavefront) load_wavefront_pipelines(&opticsWavefront, dev, opticsLibrary);
      else psoOptics = load_pso(dev, opticsLibrary, @"cfx_optics_trace");
    }
    if (causticOn) {
      if (!psoOptics) psoOptics = load_pso(dev, opticsLibrary, @"cfx_optics_trace");
      caustic.photons = load_pso(dev, opticsLibrary, @"cfx_caustic_photons");
      caustic.resolve = load_pso(dev, opticsLibrary, @"cfx_caustic_resolve");
    }
    if (restirOn) {
      restir.candidates = load_pso(dev, opticsLibrary, @"cfx_restir_candidates");
      restir.spatial = load_pso(dev, opticsLibrary, @"cfx_restir_spatial");
    }
    OpticsMotion motion = {0};
    const HwRtAccel *traceHw = useHwRt ? &hwrt : NULL;
    id<MTLComputePipelineState> psoPackMfx    = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_pack_mfx");
    id<MTLComputePipelineState> psoUnpackOidn = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib",
                                                         modeOidn && oidnXyz ? @"cleverfx_unpack_oidn_xyz" : @"cleverfx_unpack_oidn");
    id<MTLComputePipelineState> psoXyzToRgb = modeOidn && oidnXyz
      ? load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_xyz_to_rec709") : nil;
    id<MTLComputePipelineState> psoToneTex    = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_tonemap_bgra");
    id<MTLComputePipelineState> psoToneBuf    = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_tonemap_buf_bgra");
    id<MTLComputePipelineState> psoTempTone   = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_temporal_tonemap");
    id<MTLComputePipelineState> psoAdaptInit  = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_adapt_init");
    id<MTLComputePipelineState> psoAdaptEval  = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_adapt_eval_tiles");
    id<MTLComputePipelineState> psoAdaptComp  = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_adapt_compact_tiles");
    id<MTLComputePipelineState> psoAdaptSet   = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_adapt_set_indirect");
    id<MTLComputePipelineState> psoAdaptRes   = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_adapt_resolve");
    int useAgx = !strcmp(gradeName, "agx") || !strcmp(gradeName, "film-agx");
    int useGrade = modeOidn && (!strcmp(gradeName, "film") || !strcmp(gradeName, "film-agx"));
    if (linearDumps.count && modeMfx) die("--dump-linear requires --denoiser none or oidn");
    if (useAgx && modeMfx) die("--grade agx needs --denoiser oidn or none");
    uint32_t agxLutSize = 0;
    id<MTLBuffer> agxLut = useAgx ? agx_load_lut(dev, &agxLutSize) : nil;
    id<MTLComputePipelineState> psoAgx = useAgx ? load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_grade_agx") : nil;
    id<MTLComputePipelineState> psoGlareDown = nil, psoBoxBlur = nil, psoGradeFilm = nil;
    id<MTLBuffer> bufGlare[3] = { nil, nil, nil };
    GradeParams gradeBase = { outW, outH, outW / 4u, outH / 4u, 1.0f, 0u, 0u, 0u };
    if (useGrade) {
      psoGlareDown = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_glare_down");
      psoBoxBlur   = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", @"cleverfx_box_blur");
      psoGradeFilm = load_pso(dev, @"out/build/cleverfx_fx_bridge.metallib", useAgx ? @"cleverfx_grade_film_agx" : @"cleverfx_grade_film");
      for (int k = 0; k < 3; k++)
        bufGlare[k] = [dev newBufferWithLength:(size_t)gradeBase.w4 * gradeBase.h4 * 3u * sizeof(float)
                                       options:MTLResourceStorageModePrivate];
    }

    size_t npix = (size_t)inW * (size_t)inH;
    size_t rgbBytes = npix * 3 * sizeof(float);
    BOOL validateRadiance = getenv("CFX_VALIDATE_RADIANCE") != NULL;
    id<MTLBuffer> bufAcc = [dev newBufferWithLength:rgbBytes options:validateRadiance ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate];
    id<MTLBuffer> bufOdd  = [dev newBufferWithLength:rgbBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufCnts = [dev newBufferWithLength:npix * 2 * sizeof(uint32_t) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufTileFlags = [dev newBufferWithLength:((npix + 31u) / 32u) * sizeof(uint32_t) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufAct  = [dev newBufferWithLength:((npix + 31u) / 32u) * sizeof(uint32_t) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufInd  = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    uint32_t linIndInit[4] = { 0u, 1u, 1u, 0xFFFFFFFFu };
    id<MTLBuffer> bufLinInd = [dev newBufferWithBytes:linIndInit length:sizeof(linIndInit) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufSumSpp[2];
    for (int k = 0; k < 2; k++) {
      bufSumSpp[k] = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
      memset(bufSumSpp[k].contents, 0, 16);
    }
    int postSlots = pipelineOidn ? 2 : 1;
    id<MTLBuffer> bufGbuf[2] = { nil, nil };
    for (int k = 0; k < postSlots; k++) {
      bufGbuf[k] = [dev newBufferWithLength:npix * 16u * sizeof(float) options:MTLResourceStorageModePrivate];
      if (!bufGbuf[k]) die("could not allocate G-buffer");
    }
    id<MTLBuffer> bufTrap = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    memset(bufTrap.contents, 0, 16);

    id<MTLBuffer> bufScene[2];
    for (int k = 0; k < 2; k++) {
      bufScene[k] = [dev newBufferWithLength:sceneBytes options:MTLResourceStorageModeShared];
      if (!bufScene[k]) die("could not allocate scene buffer");
      memcpy(bufScene[k].contents, sceneWords, sizeof(sceneWords));
    }

    // 3a. Zero-copy OIDN. Each in-flight frame owns its guides, color and filter.
    OIDNH oidnDev = NULL, oidnFlt[2] = { NULL, NULL };
    id<MTLBuffer> bufOidnCol[2] = { nil, nil }, bufOidnAlb[2] = { nil, nil };
    id<MTLBuffer> bufOidnNrm[2] = { nil, nil }, bufOidnOut[2] = { nil, nil };
    id<MTLBuffer> bufHist[2] = { nil, nil };
    if (!modeMfx) {
      for (int k = 0; k < postSlots; k++) {
        bufOidnCol[k] = [dev newBufferWithLength:rgbBytes options:MTLResourceStorageModeShared];
        bufOidnAlb[k] = [dev newBufferWithLength:rgbBytes options:MTLResourceStorageModeShared];
        bufOidnNrm[k] = [dev newBufferWithLength:rgbBytes options:MTLResourceStorageModeShared];
        if (!bufOidnCol[k] || !bufOidnAlb[k] || !bufOidnNrm[k]) die("could not allocate unpack buffers");
      }
    }
    if (modeOidn) {
      oidn_load();
      const void *qPtr = (__bridge const void *)postQueue;
      oidnDev = pOidnNewMetalDevice(&qPtr, 1);
      oidn_check(oidnDev);
      pOidnCommitDevice(oidnDev);
      oidn_check(oidnDev);
      int q = !strcmp(oidnQName, "fast") ? 4 : !strcmp(oidnQName, "balanced") ? 5 : 6;
      for (int k = 0; k < 2; k++) {
        bufHist[k] = [dev newBufferWithLength:rgbBytes options:MTLResourceStorageModePrivate];
        if (!bufHist[k]) die("could not allocate temporal history");
      }
      for (int k = 0; k < postSlots; k++) {
        bufOidnOut[k] = [dev newBufferWithLength:rgbBytes options:MTLResourceStorageModeShared];
        if (!bufOidnOut[k]) die("could not allocate OIDN output");
        OIDNH bCol = pOidnNewSharedBufferFromMetal(oidnDev, (__bridge void *)bufOidnCol[k]);
        OIDNH bAlb = pOidnNewSharedBufferFromMetal(oidnDev, (__bridge void *)bufOidnAlb[k]);
        OIDNH bNrm = pOidnNewSharedBufferFromMetal(oidnDev, (__bridge void *)bufOidnNrm[k]);
        OIDNH bOut = pOidnNewSharedBufferFromMetal(oidnDev, (__bridge void *)bufOidnOut[k]);
        oidn_check(oidnDev);
        OIDNH filter = oidnFlt[k] = pOidnNewFilter(oidnDev, "RT");
        pOidnSetFilterImage(filter, "color",  bCol, 3, inW, inH, 0, 0, 0);
        pOidnSetFilterImage(filter, "albedo", bAlb, 3, inW, inH, 0, 0, 0);
        pOidnSetFilterImage(filter, "normal", bNrm, 3, inW, inH, 0, 0, 0);
        pOidnSetFilterImage(filter, "output", bOut, 3, inW, inH, 0, 0, 0);
        pOidnSetFilterBool(filter, "hdr", 1);
        pOidnSetFilterBool(filter, "cleanAux", 1);
        pOidnSetFilterInt(filter, "quality", q);
        pOidnCommitFilter(filter);
        oidn_check(oidnDev);
        pOidnReleaseBuffer(bCol);
        pOidnReleaseBuffer(bAlb);
        pOidnReleaseBuffer(bNrm);
        pOidnReleaseBuffer(bOut);
      }
    }

    // 3b. MetalFX Temporal Denoised Scaler setup (only when --denoiser metalfx)
    id<MTLFXTemporalDenoisedScaler> scaler = nil;
    id<MTLTexture> texColor = nil, texDepth = nil, texMotion = nil, texDiffAlb = nil;
    id<MTLTexture> texSpecAlb = nil, texNormal = nil, texRough = nil, texReact = nil, texOutHdr = nil;
    if (modeMfx) {
      if (![MTLFXTemporalDenoisedScalerDescriptor supportsDevice:dev]) die("MetalFX-TD unsupported");
      MTLFXTemporalDenoisedScalerDescriptor *sd = [MTLFXTemporalDenoisedScalerDescriptor new];
      sd.colorTextureFormat          = MTLPixelFormatRGBA16Float;
      sd.depthTextureFormat          = MTLPixelFormatR32Float;
      sd.motionTextureFormat         = MTLPixelFormatRG16Float;
      sd.diffuseAlbedoTextureFormat  = MTLPixelFormatRGBA16Float;
      sd.specularAlbedoTextureFormat = MTLPixelFormatRGBA16Float;
      sd.normalTextureFormat         = MTLPixelFormatRGBA16Float;
      sd.roughnessTextureFormat      = MTLPixelFormatR16Float;
      sd.reactiveMaskTextureEnabled  = YES;
      sd.reactiveMaskTextureFormat   = MTLPixelFormatR8Unorm;
      sd.outputTextureFormat         = MTLPixelFormatRGBA16Float;
      sd.inputWidth = inW; sd.inputHeight = inH;
      sd.outputWidth = outW; sd.outputHeight = outH;
      sd.autoExposureEnabled = NO;
      sd.requiresSynchronousInitialization = YES;
      scaler = [sd newTemporalDenoisedScalerWithDevice:dev];
      if (!scaler) die("failed to create MTLFXTemporalDenoisedScaler");
      scaler.depthReversed = YES;
      scaler.motionVectorScaleX = 1.0f;
      scaler.motionVectorScaleY = 1.0f;
      scaler.preExposure = 1.0f;

      MTLTextureUsage rw = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      texColor   = make_tex(dev, MTLPixelFormatRGBA16Float, inW, inH, rw | scaler.colorTextureUsage, MTLStorageModePrivate);
      texDepth   = make_tex(dev, MTLPixelFormatR32Float,    inW, inH, rw | scaler.depthTextureUsage, MTLStorageModePrivate);
      texMotion  = make_tex(dev, MTLPixelFormatRG16Float,   inW, inH, rw | scaler.motionTextureUsage, MTLStorageModePrivate);
      texDiffAlb = make_tex(dev, MTLPixelFormatRGBA16Float, inW, inH, rw | scaler.diffuseAlbedoTextureUsage, MTLStorageModePrivate);
      texSpecAlb = make_tex(dev, MTLPixelFormatRGBA16Float, inW, inH, rw | scaler.specularAlbedoTextureUsage, MTLStorageModePrivate);
      texNormal  = make_tex(dev, MTLPixelFormatRGBA16Float, inW, inH, rw | scaler.normalTextureUsage, MTLStorageModePrivate);
      texRough   = make_tex(dev, MTLPixelFormatR16Float,    inW, inH, rw | scaler.roughnessTextureUsage, MTLStorageModePrivate);
      texReact   = make_tex(dev, MTLPixelFormatR8Unorm,     inW, inH, rw | scaler.reactiveMaskTextureUsage, MTLStorageModePrivate);
      texOutHdr  = make_tex(dev, MTLPixelFormatRGBA16Float, outW, outH, rw | scaler.outputTextureUsage, MTLStorageModePrivate);
      scaler.colorTexture          = texColor;
      scaler.depthTexture          = texDepth;
      scaler.motionTexture         = texMotion;
      scaler.diffuseAlbedoTexture  = texDiffAlb;
      scaler.specularAlbedoTexture = texSpecAlb;
      scaler.normalTexture         = texNormal;
      scaler.roughnessTexture      = texRough;
      scaler.reactiveMaskTexture   = texReact;
      scaler.outputTexture         = texOutHdr;
    }

    // 4. Hardware VideoToolbox AVAssetWriter + IOSurface Metal texture cache
    const char *refusal = film_open(&film, outPath);
    if (refusal) die([NSString stringWithFormat:@"cannot write %s: %s", outPath, refusal].UTF8String);
    atexit(drop_film);
    signal(SIGINT, stop_film), signal(SIGTERM, stop_film), signal(SIGHUP, stop_film);
    NSURL *outURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:film.file]];
    NSError *err = nil;
    AVAssetWriter *writer = [[AVAssetWriter alloc] initWithURL:outURL fileType:AVFileTypeMPEG4 error:&err];
    if (!writer) die(err ? err.localizedDescription.UTF8String : "AVAssetWriter init failed");

    AVVideoCodecType vcodec = (!strcmp(codecName, "h264")) ? AVVideoCodecTypeH264 : AVVideoCodecTypeHEVC;
    NSDictionary *vSettings = @{
      AVVideoCodecKey: vcodec,
      AVVideoWidthKey: @(outW),
      AVVideoHeightKey: @(outH),
      AVVideoCompressionPropertiesKey: @{
        AVVideoAverageBitRateKey: @(bitrateMbps * 1000000),
        AVVideoExpectedSourceFrameRateKey: @(fps),
      }
    };
    AVAssetWriterInput *vInput = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:vSettings];
    vInput.expectsMediaDataInRealTime = NO;

    NSDictionary *pbAttrs = @{
      (NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
      (NSString *)kCVPixelBufferWidthKey: @(outW),
      (NSString *)kCVPixelBufferHeightKey: @(outH),
      (NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
      (NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    AVAssetWriterInputPixelBufferAdaptor *adaptor =
      [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:vInput
                                                                       sourcePixelBufferAttributes:pbAttrs];
    [writer addInput:vInput];
    if (![writer startWriting]) die(writer.error ? writer.error.localizedDescription.UTF8String : "startWriting failed");
    [writer startSessionAtSourceTime:kCMTimeZero];

    CVMetalTextureCacheRef texCache = NULL;
    if (CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, dev, NULL, &texCache) != kCVReturnSuccess) {
      die("CVMetalTextureCacheCreate failed");
    }

    // 2D overlay layer. Its timeline spans the delivered frames.
    uint32_t timelineFrames = frames;
    if (streamPath && strcmp(streamPath, "-")) {
      FILE *count = fopen(streamPath, "r");
      char *row = NULL;
      size_t cap = 0;
      ssize_t len;
      timelineFrames = 0;
      while (count && (len = getline(&row, &cap, count)) >= 0)
        if (strspn(row, " \t\r\n") != (size_t)len) timelineFrames++;
      free(row);
      if (count) fclose(count);
    }
    Overlay2D overlay = overlay_create(dev, scenePath, outW, outH, (float)timelineFrames / (float)fps);
    Canvas2DLayer canvas = canvas_create(scenePath, outW, outH);
    BOOL overlayScene = overlayEnabled && (overlay.items.count > 0 || canvas.fixed.length > 0 || streamPath);
    NSDictionary *cvAttrs = overlayScene ? @{(NSString *)kCVMetalTextureUsage:
      @(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)} : nil;

    double tSetupEnd = now_s();
    double encWaitS = 0.0;
    uint32_t nWarm = modeMfx ? warmup : 0u;
    uint32_t totalSteps = nWarm + frames;
    PenStreamCam prevCam = streamPath ? streamCam : baseCam;
    float nearPlane = 0.05f;

    id<MTLCommandBuffer> pendingCB = nil, pendingRTCB = nil, pendingTlasCB = nil;
    dispatch_group_t pendingPost = nil;
    double tlasUpdateMs = 0.0;
    uint32_t renderedFrames = 0;
    CVPixelBufferRef pendingPB = NULL;
    CVMetalTextureRef pendingCvTex = NULL;
    int pendingFrame = -1;
    int pendingSlot = 0;
    uint64_t totalSamplesTraced = 0;
    uint32_t countedFrames = 0;
    // GPU start/end of each frame's trace command buffer: the span from the first start to the
    // last end over the frame count is the GPU-side frame time (pipelined buffers overlap, so
    // their individual durations would double count).
    enum { GPU_FRAME_CAP = 1u << 16 };
    double *gpuFrameSpan = calloc(2u * GPU_FRAME_CAP, sizeof(double));
    const BOOL gpuTimer = getenv("CFX_GPU_TIMER") != NULL; // CFX_GPU_TIMER=1: print gpu_frame_ms

    for (uint32_t step = 0; streamPath || step < totalSteps; step++) @autoreleasepool {
      int isWarmup = (modeMfx && step < nWarm);
      uint32_t f = isWarmup ? 0u : (step - nWarm);
      float tf = (frames > 1u) ? ((float)f / (float)(frames - 1u)) : 0.0f;
      PenStreamCam curCam = baseCam;
      if (streamPath) {
        if (step > nWarm && !stream_next(&stream, &streamCam)) break;
        curCam = streamCam;
      } else {
        curCam.base = lerp_cam(cam0, cam1, tf);
        curCam.roll += (endRoll - baseCam.roll) * tf;
        curCam.shutter += (optics.endShutter - baseCam.shutter) * tf;
      }
      float shutter = f ? (curCam.shutterAuthored ? curCam.shutter : motionBlur ? 0.5f : 0.0f) : 0.0f;
      BOOL useOptics = optics.defaults.flags || shutter > 0.0f;
      BOOL movingInstances = dynamicTlas && shutter > 0.0f;
      if (movingInstances && !motion.tlas) motion = make_optics_motion(dev, &hwrt);
      if (useWavefront) {
        if (optics.defaults.flags & OPT_OPENPBR)
          die("aniso, sheen and subsurface materials render in the optical megakernel: drop --wavefront");
        Wavefront *active = useOptics ? &opticsWavefront : &wavefront;
        if (!active->begin) load_wavefront_pipelines(active, dev, wavefront_library(hasMeshes, useOptics));
      } else if (useOptics && !psoOptics) {
        psoOptics = load_pso(dev, opticsLibrary, @"cfx_optics_trace");
      }
      const Wavefront *wf = useWavefront ? (useOptics ? &opticsWavefront : &wavefront) : NULL;
      id<MTLComputePipelineState> frameRT = useOptics ? psoOptics : psoRT;
      OpticsFrame frameOptics = optics_frame(&optics, prevCam, shutter, inW, inH,
                                             movingInstances ? motion.tlas : nil);
      frameOptics.tree = lightTree.nodes ? &lightTree : NULL;
      frameOptics.restirFinal = restir.final;
      frameOptics.restirParams = restir.params;
      const OpticsFrame *opt = useOptics ? &frameOptics : NULL;
      const float fexp = (streamPath && stream.exposure > 0.0f) ? stream.exposure : exposure;

      uint32_t jIdx = (step % 16u) + 1u;
      float jx = modeMfx ? (halton(jIdx, 2u) - 0.5f) : 0.0f;
      float jy = modeMfx ? (halton(jIdx, 3u) - 0.5f) : 0.0f;

      int slot = (int)(step & 1u);
      int postSlot = pipelineOidn ? slot : 0;
      simd_float4x4 w2v, v2c;
      uint32_t *frameScene = bufScene[slot].contents;
      id<MTLCommandBuffer> tlasCB = nil;
      const float filmTime = streamPath && stream.hasTime ? stream.time : (float)f / (float)fps;
      id<MTLBuffer> takeMotion = movingInstances ? motion.desc[slot].instanceDescriptorBuffer : nil;
      id<MTLBuffer> takeKeys = movingInstances ? motion.desc[slot].motionTransformBuffer : nil;
      if (dynamicTlas) {
        if (streamPath) {
          stream_apply(&stream, &hwrt, slot, sceneWords, frameScene, step == 0);
          skin_encode_frame(&hwrt.skins, queue, hwrt.mesh.vertices, slot, filmTime);
        }
        if (!hwrt.timedPass[slot]) {
          tlasCB = [queue commandBuffer];
          tlasCB.label = @"CleverFX TLAS update";
          cfx_takes_encode(&takes, tlasCB, hwrt.desc[slot].instanceDescriptorBuffer, hwrt.bufInstInvXform[slot],
                           filmTime, 1.0 / fps, takeMotion, takeKeys);
          hwrt_encode_tlas(&hwrt, slot, tlasCB, NO);
          [tlasCB commit];
        }
      }
      frameScene[61] = f32_bits(filmTime);
      write_cam_to_scene(frameScene, curCam, prevCam,
                         inW, inH, jx, jy, modeMfx ? 1 : 0, nearPlane, &w2v, &v2c);
      if ((optics.defaults.flags & OPT_LIGHTTREE) && streamPath && light_tree_stale(&lightTree, frameScene, &hwrt, slot)) {
        LightTree rebuilt = build_light_tree(dev, frameScene, &hwrt, slot);
        light_tree_free(&lightTree);
        lightTree = rebuilt;
        ++lightTreeRebuilds;
        // Reservoir samples contain world-space points on the previous emitters.
        restir.samples = 0;
      }

      if (stream.resetHistory) restir.samples = 0;

      CVPixelBufferRef pb = NULL;
      CVMetalTextureRef cvTex = NULL;
      id<MTLTexture> texBgra = nil;
      if (!isWarmup) {
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, adaptor.pixelBufferPool, &pb) != kCVReturnSuccess)
          die("CVPixelBufferPoolCreatePixelBuffer failed");
        if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, texCache, pb, (__bridge CFDictionaryRef)cvAttrs,
                                                      MTLPixelFormatBGRA8Unorm, outW, outH, 0, &cvTex) != kCVReturnSuccess)
          die("CVMetalTextureCacheCreateTextureFromImage failed");
        texBgra = CVMetalTextureGetTexture(cvTex);
      }
      BOOL drawOverlay = NO;
      if (overlayScene && !isWarmup) {
        double t = streamPath && stream.hasTime ? stream.time : (double)f / (double)fps;
        drawOverlay = overlay_raster(&overlay, dev, (int)(f & 1u), streamPath ? stream.overlay : nil, t);
      }
      BOOL drawCanvas = overlayScene && !isWarmup && canvas_prepare(&canvas, dev, (int)(f & 1u), streamPath ? stream.overlay : nil);

      // (1) CleverLang RT + G-buffer + Unpack command buffer
      id<MTLCommandBuffer> cb1 = [queue commandBuffer];
      cb1.label = @"CleverFX trace and guides";
      if (gpuTimer && !isWarmup && f < GPU_FRAME_CAP) {
        double *slot = gpuFrameSpan + 2u * f;
        [cb1 addCompletedHandler:^(id<MTLCommandBuffer> done) { slot[0] = done.GPUStartTime; slot[1] = done.GPUEndTime; }];
      }
      if (volumes.count) {
        volume_encode(&volumes, cb1, filmTime);
        optics_attach_volumes(&frameOptics, &volumes);
      }
      if (dynamicTlas && !tlasCB) {
        cfx_takes_encode(&takes, cb1, hwrt.desc[slot].instanceDescriptorBuffer, hwrt.bufInstInvXform[slot],
                         filmTime, 1.0 / fps, takeMotion, takeKeys);
        hwrt_encode_tlas(&hwrt, slot, cb1, YES);
      }
      NSUInteger tg = tpg;
      if (movingInstances) {
        optics_disable_moving_light_nee(&hwrt, slot, sceneWords, frameScene);
        encode_optics_motion(&motion, &hwrt, slot, cb1, nil);
      }
      if (frameRT && tg > frameRT.maxTotalThreadsPerThreadgroup) tg = frameRT.maxTotalThreadsPerThreadgroup;
      float normInvSpp = 1.0f / (float)spp;

      if (useAdaptive) {
        // Ensure >= 32 warmup samples (16 even + 16 odd) on high-spp renders to prevent early-stop survivor bias
        uint32_t initN = (spp >= 64u) ? 16u : 8u;
        uint32_t stepN = (perPass >= 8u && perPass <= 16u) ? perPass : 16u;
        if (spp <= 32u) stepN = 8u;

        // Zero bufOdd & set initial counts (even=initN, odd=initN) + zero frame sample counter
        {
          AdaptParams ap = { inW, inH, initN, 0u, (uint32_t)tg, adaptiveThresh, fexp };
          id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
          [enc setComputePipelineState:psoAdaptInit];
          [enc setBuffer:bufOdd offset:0 atIndex:0];
          [enc setBuffer:bufCnts offset:0 atIndex:1];
          [enc setBuffer:bufSumSpp[slot] offset:0 atIndex:2];
          [enc setBytes:&ap length:sizeof(ap) atIndex:3];
          [enc dispatchThreads:MTLSizeMake(npix, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          [enc endEncoding];
        }

        // Pass 0 (even, all pixels -> bufAcc) & Pass 1 (odd, all pixels -> bufOdd)
        uint32_t done = 0u;
        for (int pIdx = 0; pIdx < 2; pIdx++) {
          encode_trace_pass(cb1, frameRT, wf, traceHw, opt, slot, bufScene[slot],
                            pIdx == 0 ? bufAcc : bufOdd, bufTrap, bufAct, bufLinInd, NO,
                            inW, inH, done, initN, step + 1u, tg);
          done += initN;
        }

        // Adaptive 8x4-tile-compacted passes 2..K (zero CPU round-trips, 100% SIMD spatial coherence!)
        uint32_t passIdx = 2u;
        while (done < spp) {
          uint32_t m = (spp - done < stepN) ? (spp - done) : stepN;
          uint32_t isEven = ((passIdx & 1u) == 0u) ? 1u : 0u;
          {
            AdaptParams ap = { inW, inH, 0u, 0u, (uint32_t)tg, adaptiveThresh, fexp };
            id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
            [enc setComputePipelineState:psoAdaptSet];
            [enc setBuffer:bufInd offset:0 atIndex:0];
            [enc setBytes:&ap length:sizeof(ap) atIndex:1];
            [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [enc endEncoding];
          }
          {
            AdaptParams ap = { inW, inH, m, isEven, (uint32_t)tg, adaptiveThresh, fexp };
            id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
            [enc setComputePipelineState:psoAdaptEval];
            [enc setBuffer:bufAcc offset:0 atIndex:0];
            [enc setBuffer:bufOdd offset:0 atIndex:1];
            [enc setBuffer:bufCnts offset:0 atIndex:2];
            [enc setBuffer:bufTileFlags offset:0 atIndex:3];
            [enc setBytes:&ap length:sizeof(ap) atIndex:4];
            [enc dispatchThreads:MTLSizeMake(npix, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [enc endEncoding];
          }
          {
            AdaptParams ap = { inW, inH, m, isEven, (uint32_t)tg, adaptiveThresh, fexp };
            id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
            [enc setComputePipelineState:psoAdaptComp];
            [enc setBuffer:bufTileFlags offset:0 atIndex:0];
            [enc setBuffer:bufCnts offset:0 atIndex:1];
            [enc setBuffer:bufAct offset:0 atIndex:2];
            [enc setBuffer:bufInd offset:0 atIndex:3];
            [enc setBytes:&ap length:sizeof(ap) atIndex:4];
            [enc dispatchThreads:MTLSizeMake(npix, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [enc endEncoding];
          }
          {
            AdaptParams ap = { inW, inH, m, 2u, (uint32_t)tg, adaptiveThresh, fexp };
            id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
            [enc setComputePipelineState:psoAdaptSet];
            [enc setBuffer:bufInd offset:0 atIndex:0];
            [enc setBytes:&ap length:sizeof(ap) atIndex:1];
            [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [enc endEncoding];
          }
          encode_trace_pass(cb1, frameRT, wf, traceHw, opt, slot, bufScene[slot],
                            isEven ? bufAcc : bufOdd, bufTrap, bufAct, bufInd, YES,
                            inW, inH, done, m, step + 1u, tg);
          done += m;
          passIdx++;
        }

        // Resolve (bufAcc + bufOdd) / (cntEven + cntOdd) into bufAcc so downstream uses invSpp = 1.0
        {
          AdaptParams ap = { inW, inH, 0u, 0u, (uint32_t)tg, adaptiveThresh, fexp };
          id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
          [enc setComputePipelineState:psoAdaptRes];
          [enc setBuffer:bufAcc offset:0 atIndex:0];
          [enc setBuffer:bufOdd offset:0 atIndex:1];
          [enc setBuffer:bufCnts offset:0 atIndex:2];
          [enc setBuffer:bufSumSpp[slot] offset:0 atIndex:3];
          [enc setBytes:&ap length:sizeof(ap) atIndex:4];
          [enc dispatchThreads:MTLSizeMake(npix, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          [enc endEncoding];
        }
        normInvSpp = 1.0f;
      } else if (restirOn) {
        // ReSTIR DI: per sample, candidates + temporal reuse, spatial reuse, then the path.
        for (uint32_t s = 0; s < spp; ++s) {
          RestirParams params = restir.params;
          params.temporal = restir.samples > 0 && (restir.params.temporal == 1u || (restir.params.temporal == 2u && s == 0));
          params.reproject = s == 0; // the first sample of a frame looks up where the point was last frame
          encode_restir_pass(cb1, restir.candidates, &restir, traceHw, opt, slot, bufScene[slot], params,
                             inW, inH, s, step + 1u);
          encode_restir_pass(cb1, restir.spatial, &restir, traceHw, opt, slot, bufScene[slot], params,
                             inW, inH, s, step + 1u);
          encode_trace_pass(cb1, frameRT, wf, traceHw, opt, slot, bufScene[slot],
                            bufAcc, bufTrap, bufAct, bufLinInd, NO,
                            inW, inH, s, 1, step + 1u, tg);
          restir.current ^= 1u;
          restir.samples++;
        }
        if (getenv("CFX_RESTIR_STATS")) {
          [cb1 commit];
          [cb1 waitUntilCompleted];
          cb1 = [queue commandBuffer];
          const RestirReservoir *res = restir.final.contents;
          double sumW = 0, maxW = 0, sumM = 0;
          size_t valid = 0, n = (size_t)inW * inH, big = 0;
          for (size_t i = 0; i < n; ++i) {
            if (res[i].emitter == LT_ROOT) continue;
            valid++;
            sumW += res[i].W;
            sumM += res[i].M;
            if (res[i].W > maxW) maxW = res[i].W;
          }
          double meanW = valid ? sumW / valid : 0;
          for (size_t i = 0; i < n; ++i) if (res[i].emitter != LT_ROOT && res[i].W > 50 * meanW) big++;
          fprintf(stderr, "  restir stats: %zu valid, mean W %.4g, max W %.4g, W > 50x mean: %zu, mean M %.1f\n",
                  valid, meanW, maxW, big, valid ? sumM / valid : 0.0);
        }
      } else if (causticOn && caustic.params.mode == 1u) {
        id<MTLBlitCommandEncoder> blit = [cb1 blitCommandEncoder]; // normalisation test: the splats alone
        [blit fillBuffer:bufAcc range:NSMakeRange(0, bufAcc.length) value:0];
        [blit endEncoding];
      } else {
        uint32_t done = 0;
        while (done < spp) {
          uint32_t m = (spp - done < perPass) ? (spp - done) : perPass;
          encode_trace_pass(cb1, frameRT, wf, traceHw, opt, slot, bufScene[slot],
                            bufAcc, bufTrap, bufAct, bufLinInd, NO,
                            inW, inH, done, m, step + 1u, tg);
          done += m;
        }
      }
      if (causticOn) {
        if (dynamicTlas) caustic_setup(&caustic.params, frameScene, traceHw, slot); // glass may have moved
        encode_caustics(cb1, &caustic, traceHw, opt, slot, bufScene[slot], bufAcc, inW, inH, spp, step + 1u,
                        &causticPasses);
      }

      if (modeOidn || modeMfx) {
        id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
        [enc setComputePipelineState:psoGbuf];
        [enc setBuffer:bufGbuf[postSlot] offset:0 atIndex:0];
        [enc setBuffer:bufScene[slot] offset:0 atIndex:1];
        uint64_t caps[3] = { 0ull, (uint64_t)inW, (uint64_t)inH };
        [enc setBytes:caps length:sizeof(caps) atIndex:2];
        [enc setBuffer:bufTrap offset:0 atIndex:3];
        if (useHwRt) {
          bind_hwrt(enc, &hwrt, slot);
        }
        [enc dispatchThreads:MTLSizeMake(npix, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
      }

      id<MTLCommandBuffer> finalCB = cb1;
      dispatch_group_t postSubmitted = nil;

      if (modeMfx) {
        PackParams pp = { inW, inH, normInvSpp, nearPlane, fexp };
        id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
        [enc setComputePipelineState:psoPackMfx];
        [enc setBuffer:bufAcc offset:0 atIndex:0];
        [enc setBuffer:bufGbuf[postSlot] offset:0 atIndex:1];
        [enc setBytes:&pp length:sizeof(pp) atIndex:2];
        [enc setTexture:texColor   atIndex:0];
        [enc setTexture:texDepth   atIndex:1];
        [enc setTexture:texMotion  atIndex:2];
        [enc setTexture:texDiffAlb atIndex:3];
        [enc setTexture:texSpecAlb atIndex:4];
        [enc setTexture:texNormal  atIndex:5];
        [enc setTexture:texRough   atIndex:6];
        [enc setTexture:texReact   atIndex:7];
        [enc dispatchThreads:MTLSizeMake(inW, inH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];

        scaler.worldToViewMatrix = w2v;
        scaler.viewToClipMatrix  = v2c;
        scaler.jitterOffsetX = -jx;
        scaler.jitterOffsetY = -jy;
        scaler.shouldResetHistory = step == 0u || stream.resetHistory;
        [scaler encodeToCommandBuffer:cb1];

        if (!isWarmup) {
          PackParams tp = { outW, outH, 1.0f, nearPlane, fexp };
          id<MTLComputeCommandEncoder> enc2 = [cb1 computeCommandEncoder];
          [enc2 setComputePipelineState:psoToneTex];
          [enc2 setTexture:texOutHdr atIndex:0];
          [enc2 setTexture:texBgra atIndex:1];
          [enc2 setBytes:&tp length:sizeof(tp) atIndex:0];
          [enc2 dispatchThreads:MTLSizeMake(outW, outH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
          [enc2 endEncoding];
          if (drawOverlay) overlay_encode(&overlay, cb1, texBgra, (int)(f & 1u));
          if (drawCanvas) canvas_encode(&canvas, cb1, texBgra, (int)(f & 1u));
        }
        [cb1 commit];
      } else {
        // Unpack the linear color and guides into zero-copy Metal buffers.
        PackParams pp = { inW, inH, normInvSpp, nearPlane, fexp };
        id<MTLComputeCommandEncoder> enc = [cb1 computeCommandEncoder];
        [enc setComputePipelineState:psoUnpackOidn];
        [enc setBuffer:bufAcc offset:0 atIndex:0];
        [enc setBuffer:bufGbuf[postSlot] offset:0 atIndex:1];
        [enc setBuffer:bufOidnCol[postSlot] offset:0 atIndex:2];
        [enc setBuffer:bufOidnAlb[postSlot] offset:0 atIndex:3];
        [enc setBuffer:bufOidnNrm[postSlot] offset:0 atIndex:4];
        [enc setBytes:&pp length:sizeof(pp) atIndex:5];
        [enc dispatchThreads:MTLSizeMake(inW, inH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        if (useAtrous) {
          hybrid_encode_pick(cb1, &hybrid, hwrt.tlas, hwrt.desc[slot].instancedAccelerationStructures, frameScene);
          if (energyAudit) hybrid_encode_sum(cb1, &hybrid, bufOidnCol[postSlot], 0);
          hybrid_encode_atrous(cb1, &hybrid, bufOidnCol[postSlot], bufGbuf[postSlot], frameScene);
          if (energyAudit) hybrid_encode_sum(cb1, &hybrid, bufOidnCol[postSlot], 1);
        }

        if (modeOidn) {
          [cb1 commit];
          if (energyAudit && useAtrous) {
            [cb1 waitUntilCompleted];
            double before = hybrid_read_sum(&hybrid, 0), after = hybrid_read_sum(&hybrid, 1);
            fprintf(stderr, "cleverfx-rt: energy audit frame %u: before %.6e after %.6e rel %.3e\n", f, before, after,
                    fabs(after - before) / fmax(fabs(before), 1e-30));
          }
          id<MTLCommandBuffer> cb2 = [postQueue commandBuffer];
          cb2.label = @"CleverFX temporal tone and grade";
          int hCur = (int)(f & 1u);
          int hPrev = 1 - hCur;
          StabParams sp = { outW, outH, (f == 0u || stream.resetHistory) ? 0.0f : temporalAlpha, fexp };
          if (psoXyzToRgb) {
            id<MTLComputeCommandEncoder> encX = [cb2 computeCommandEncoder];
            uint32_t size[2] = { inW, inH };
            [encX setComputePipelineState:psoXyzToRgb];
            [encX setBuffer:bufOidnOut[postSlot] offset:0 atIndex:0];
            [encX setBytes:size length:sizeof(size) atIndex:1];
            [encX dispatchThreads:MTLSizeMake(inW, inH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [encX endEncoding];
          }
          id<MTLComputeCommandEncoder> enc2 = [cb2 computeCommandEncoder];
          [enc2 setComputePipelineState:psoTempTone];
          [enc2 setBuffer:bufOidnOut[postSlot] offset:0 atIndex:0];
          [enc2 setBuffer:bufHist[hPrev] offset:0 atIndex:1];
          [enc2 setBuffer:bufGbuf[postSlot] offset:0 atIndex:2];
          [enc2 setBuffer:bufHist[hCur] offset:0 atIndex:3];
          [enc2 setBytes:&sp length:sizeof(sp) atIndex:4];
          [enc2 setTexture:texBgra atIndex:0];
          [enc2 dispatchThreads:MTLSizeMake(outW, outH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
          [enc2 endEncoding];
          if (useGrade) {
            // finish.mjs: a = 4x4 highlights; streak = H(9R) H(5R) V(2) V(2); bloom = (H V)(R) (H V)(2R) (H V)(R) (H V)(R)
            GradeParams gp = gradeBase;
            gp.exposure = fexp;
            gp.seed = f * 33u + 7u;
            uint32_t R = MAX(2u, (uint32_t)lround(gp.w4 / 60.0));
            id<MTLBuffer> a = bufGlare[0], b = bufGlare[1], t = bufGlare[2];
            grade_pass(cb2, psoGlareDown, bufHist[hCur], a, gp, 0u, 0u);
            grade_pass(cb2, psoBoxBlur, a, t, gp, R * 9u, 1u);
            grade_pass(cb2, psoBoxBlur, t, b, gp, R * 5u, 1u);
            grade_pass(cb2, psoBoxBlur, b, t, gp, 2u, 0u);
            grade_pass(cb2, psoBoxBlur, t, b, gp, 2u, 0u);   // b: streak
            const uint32_t radii[4] = { R, 2u * R, R, R };
            for (int k = 0; k < 4; k++) {
              grade_pass(cb2, psoBoxBlur, a, t, gp, radii[k], 1u);
              grade_pass(cb2, psoBoxBlur, t, a, gp, radii[k], 0u);   // a: bloom
            }
            id<MTLComputeCommandEncoder> enc3 = [cb2 computeCommandEncoder];
            [enc3 setComputePipelineState:psoGradeFilm];
            [enc3 setBuffer:bufHist[hCur] offset:0 atIndex:0];
            [enc3 setBuffer:a offset:0 atIndex:1];
            [enc3 setBuffer:b offset:0 atIndex:2];
            [enc3 setBytes:&gp length:sizeof(gp) atIndex:3];
            if (useAgx) {
              [enc3 setBuffer:agxLut offset:0 atIndex:4];
              [enc3 setBytes:&agxLutSize length:sizeof(agxLutSize) atIndex:5];
            }
            [enc3 setTexture:texBgra atIndex:0];
            [enc3 dispatchThreads:MTLSizeMake(outW, outH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [enc3 endEncoding];
          } else if (useAgx) {
            AgxParams ap = { outW, outH, fexp, agxLutSize };
            encode_agx(cb2, psoAgx, bufHist[hCur], agxLut, ap, texBgra);
          }
          if (drawOverlay) overlay_encode(&overlay, cb2, texBgra, (int)(f & 1u));
          if (drawCanvas) canvas_encode(&canvas, cb2, texBgra, (int)(f & 1u));
          OIDNH filter = oidnFlt[postSlot];
          void (^submitPost)(void) = ^{
            pOidnExecuteFilterAsync(filter);
            if (pipelineOidn) pOidnSyncDevice(oidnDev);
            oidn_check(oidnDev);
            [cb2 commit];
          };
          if (pipelineOidn) {
            // Wait for the guides and OIDN off the render thread. The serial
            // worker keeps post-processing in order while the next RT frame runs.
            postSubmitted = dispatch_group_create();
            dispatch_group_async(postSubmitted, postSubmitQueue, ^{
              @autoreleasepool {
                [cb1 waitUntilCompleted];
                if (cb1.status != MTLCommandBufferStatusCompleted)
                  die(cb1.error.localizedDescription.UTF8String ?: "GPU ray tracing failed");
                submitPost();
              }
            });
          } else {
            submitPost();
          }
          finalCB = cb2;
        } else {
          // Raw (no denoiser)
          if (useAgx) {
            AgxParams ap = { outW, outH, fexp, agxLutSize };
            encode_agx(cb1, psoAgx, bufOidnCol[postSlot], agxLut, ap, texBgra);
          } else {
            PackParams tp = { outW, outH, 1.0f, nearPlane, fexp };
            id<MTLComputeCommandEncoder> enc2 = [cb1 computeCommandEncoder];
            [enc2 setComputePipelineState:psoToneBuf];
            [enc2 setBuffer:bufOidnCol[postSlot] offset:0 atIndex:0];
            [enc2 setTexture:texBgra atIndex:0];
            [enc2 setBytes:&tp length:sizeof(tp) atIndex:1];
            [enc2 dispatchThreads:MTLSizeMake(outW, outH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [enc2 endEncoding];
          }
          if (drawOverlay) overlay_encode(&overlay, cb1, texBgra, (int)(f & 1u));
          if (drawCanvas) canvas_encode(&canvas, cb1, texBgra, (int)(f & 1u));
          [cb1 commit];
        }
      }

      // The raw path reuses one linear buffer. Finish a requested readback before
      // the next frame can overwrite it.
      if (!isWarmup && (validateRadiance || linearDumps[@(f)])) {
        if (postSubmitted) dispatch_group_wait(postSubmitted, DISPATCH_TIME_FOREVER);
        [finalCB waitUntilCompleted];
        if (finalCB.status != MTLCommandBufferStatusCompleted) die("linear frame readback failed");
        if (validateRadiance) {
          const float *radiance = bufAcc.contents;
          for (size_t i = 0; i < 3 * npix; ++i) {
            if (!isfinite(radiance[i])) {
              fprintf(stderr, "frame %u, pixel %zu, channel %zu\n", f, i / 3, i % 3);
              die("nonfinite path radiance");
            }
          }
          fprintf(stderr, "  frame %u: %zu finite radiance values before postprocessing\n", f, 3 * npix);
        }
        if (linearDumps[@(f)]) {
          save_pfm((modeOidn ? bufOidnOut[postSlot] : bufOidnCol[postSlot]).contents, inW, inH,
                   linearDumps[@(f)].fileSystemRepresentation);
        }
      }
      // Retire the previous frame in encode order before its slot can be reused.
      if (pendingCB) {
        finish_frame(pendingCB, pendingRTCB, pendingTlasCB, pendingPost, pendingFrame, pendingPB, pendingCvTex,
                     writer, vInput, adaptor, fps, frameDumps ? frameDumps[@(pendingFrame)] : nil, &encWaitS);
        if (dynamicTlas && pendingFrame >= 0) tlasUpdateMs += hwrt_update_ms(&hwrt, pendingSlot, pendingTlasCB);
        if (streamPath && pendingFrame >= 0) skin_collect(&hwrt.skins, pendingSlot);
        if (useAdaptive && pendingFrame >= 0) {
          totalSamplesTraced += *(const uint32_t *)bufSumSpp[pendingSlot].contents;
          countedFrames++;
        }
      }
      pendingCB = finalCB;
      pendingRTCB = modeOidn ? cb1 : nil;
      pendingPost = postSubmitted;
      pendingPB = pb;
      pendingCvTex = cvTex;
      pendingFrame = isWarmup ? -1 : (int)f;
      pendingSlot = slot;
      pendingTlasCB = tlasCB;
      prevCam = curCam;
      stream.resetHistory = NO;
      if (!isWarmup) renderedFrames++;
    }

    if (stream.file && stream.file != stdin) fclose(stream.file);
    free(stream.line);
    free(stream.objects);
    frames = renderedFrames;
    if (pendingCB) {
      finish_frame(pendingCB, pendingRTCB, pendingTlasCB, pendingPost, pendingFrame, pendingPB, pendingCvTex,
                   writer, vInput, adaptor, fps, frameDumps ? frameDumps[@(pendingFrame)] : nil, &encWaitS);
      if (dynamicTlas && pendingFrame >= 0) tlasUpdateMs += hwrt_update_ms(&hwrt, pendingSlot, pendingTlasCB);
      if (streamPath && pendingFrame >= 0) skin_collect(&hwrt.skins, pendingSlot);
      if (useAdaptive && pendingFrame >= 0) {
        totalSamplesTraced += *(const uint32_t *)bufSumSpp[pendingSlot].contents;
        countedFrames++;
      }
    }
    if (modeOidn) {
      pOidnSyncDevice(oidnDev);
      oidn_check(oidnDev);
      for (int k = 0; k < postSlots; k++) pOidnReleaseFilter(oidnFlt[k]);
      pOidnReleaseDevice(oidnDev);
    }

    double tRenderEnd = now_s();
    [vInput markAsFinished];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(sem); }];
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    if (writer.status != AVAssetWriterStatusCompleted)
      die(writer.error.localizedDescription.UTF8String ?: "video finalize failed");
    const char *misplaced = film_close(&film, true);
    if (misplaced) die([NSString stringWithFormat:@"cannot write %s: %s", outPath, misplaced].UTF8String);
    CFRelease(texCache);
    double tAllEnd = now_s();

    double wallS = tAllEnd - tStart;
    double renderWallS = tRenderEnd - tSetupEnd;
    double avgSpp = (useAdaptive && countedFrames > 0)
      ? ((double)totalSamplesTraced / ((double)countedFrames * (double)npix))
      : (double)spp;
    fprintf(stderr,
      "cleverfx-rt: %ux%u -> %ux%u (rt=%s, denoiser=%s%s%s, grade=%s, profile=%s), %u spp (avg=%.1f, adapt=%.3f, RIS=%u), %u frames, codec=%s\n"
      "  setup: %.0f ms (hwrt_build: %.1f ms, tris=%llu) | enc_wait: %.0f ms | finalize: %.0f ms\n"
      "  RENDER: %.2f s (%.1f ms/frame, %.1f FPS) | TOTAL WALL: %.2f s (%.1f ms/frame)\n",
      inW, inH, outW, outH, useWavefront ? "wavefront HW-RT" : (useHwRt ? "HW-RT" : "SW-BVH"), denoiserName, modeOidn ? ":" : "", modeOidn ? oidnQName : "",
      useAgx || useGrade ? gradeName : "none", profile_name(profile),
      spp, avgSpp, useAdaptive ? adaptiveThresh : 0.0f, risM, frames, codecName,
      (tSetupEnd - tStart) * 1000.0, hwrtBuildMs, (unsigned long long)hwrt.totalTris, encWaitS * 1000.0, (tAllEnd - tRenderEnd) * 1000.0,
      renderWallS, (renderWallS * 1000.0) / (double)frames, (double)frames / renderWallS,
      wallS, (wallS * 1000.0) / (double)frames);
    if (lightTreeRebuilds) fprintf(stderr, "  light tree: %u animation rebuilds\n", lightTreeRebuilds);
    if (dynamicTlas) fprintf(stderr, "  tlas_update_ms: %.3f (GPU average per frame, %u TLAS instances)\n",
                             tlasUpdateMs / frames, (unsigned)hwrt.desc[0].instanceCount);
    if (volumes.count) {
      fprintf(stderr, "  volumes: %u (", volumes.count);
      for (uint32_t i = 0; i < volumes.count; ++i)
        fprintf(stderr, "%s%s %ux%ux%u", i ? ", " : "", volumes.items[i].puffs ? "dust puffs" : "cfxvol",
                volumes.items[i].dims[0], volumes.items[i].dims[1], volumes.items[i].dims[2]);
      fprintf(stderr, ") | frame blits: %llu | puff bakes: %llu\n", volumes.blits, volumes.bakes);
    }
    {
      uint32_t n = MIN(frames, (uint32_t)GPU_FRAME_CAP), k = 0;
      double first = 1e300, last = 0;
      for (uint32_t i = 0; i < n; ++i)
        if (gpuFrameSpan[2u * i + 1] > 0) {
          first = MIN(first, gpuFrameSpan[2u * i]);
          last = MAX(last, gpuFrameSpan[2u * i + 1]);
          ++k;
        }
      if (k > 1)
        fprintf(stderr, "  gpu_frame_ms: %.1f  (trace command buffers, first GPU start to last GPU end over %u frames)\n",
                (last - first) * 1000.0 / k, k);
    }
    if (takes.count) fprintf(stderr, "  takes: %u, %u bodies, %llu instanced triangles\n", takes.count, takes.bodies,
                             (unsigned long long)(hwrt.totalTris));
    if (modeOidn) fprintf(stderr, "  oidn_space: %s\n", oidnXyz ? "CIE XYZ (white-normalized)" : "linear Rec.709");
    if (overlay.pso) {
      // Time the composite pass alone: a scratch frame, the last layer, one command buffer each.
      id<MTLTexture> scratch = make_tex(dev, MTLPixelFormatBGRA8Unorm, outW, outH,
                                        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
      double gpu = 0;
      int runs = 0;
      for (int r = 0; r < 64 && !CGRectIsNull(overlay.current); ++r) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        overlay_encode(&overlay, cb, scratch, (int)((frames - 1u) & 1u));
        [cb commit];
        [cb waitUntilCompleted];
        if (r >= 4) { gpu += cb.GPUEndTime - cb.GPUStartTime; runs++; }
      }
      overlay.compositedFrames -= (uint32_t)MIN(64, overlay.compositedFrames);
      fprintf(stderr, "  overlay: %u frames composited | CoreText raster %.3f ms/frame CPU (%u rastered, %u reused) | "
                      "composite %.3f ms GPU\n",
              overlay.compositedFrames, overlay.rasterFrames ? overlay.rasterMs / overlay.rasterFrames : 0.0,
              overlay.rasterFrames, overlay.reusedFrames, runs ? gpu * 1000.0 / runs : 0.0);
    }
    canvas_report(&canvas);
    overlay_release(&overlay);
    free(gpuFrameSpan);
    if (hasMeshes) fprintf(stderr, "  meshes: %u instances, %u BLASes, %llu unique triangles, %lu textures\n",
                           hwrt.meshInstances, hwrt.meshBlases, (unsigned long long)hwrt.uniqueMeshTris,
                           (unsigned long)hwrt.mesh.textures.count);
    skin_report(&hwrt.skins);
    skin_dump(&hwrt.skins, hwrt.mesh.vertices);
  }
  return 0;
}

#include "session.h"
