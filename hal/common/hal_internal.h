/* Shared between the two drivers. Each backend object starts with one of these headers, so
 * handle checks, binding, buffer I/O, OIDN and the ffmpeg pipe are written once. */
#ifndef CFX_HAL_INTERNAL_H
#define CFX_HAL_INTERNAL_H
#include "cfx_hal.h"
#include "film_file.h"
#include <stddef.h>
#include <stdio.h>

enum { K_DEV = 0x7cf0001, K_BUF, K_TEX, K_BLAS, K_TLAS, K_PIPE, K_CMD, K_VIDEO };
enum { S_NONE, S_BUFFER, S_TEXTURE, S_SAMPLER, S_ACCEL };
enum { CFX_SLOTS = 31, CFX_INSTANCE_BYTES = 112 };
_Static_assert(sizeof(cfx_instance) == CFX_INSTANCE_BYTES, "cfx_instance is 112 bytes");

typedef struct { uint32_t kind; } Obj;
typedef struct {
  Obj o;
  uint32_t backend;
  void *oidn;              /* OIDN device, created on first denoise */
  bool oidn_copies, oidn_cpu; /* its images are copies of the mapped buffers; only its CPU device works here */
  struct Denoise {         /* recent filters, latest first: creating one costs far more than running it */
    void *filter, *image[4];
    cfx_buf buf[4];
    uint32_t w, h, quality;
  } denoise[4];
  uint64_t last_gpu_ns;
} DevBase;
typedef struct {
  Obj o;
  DevBase *dev;
  uint64_t bytes;
  void *map;
} BufBase;
typedef struct {
  Obj o;
  DevBase *dev;
  uint32_t w, h, d, fmt, usage;
} TexBase;
typedef struct {
  char name[64];
  uint32_t kind;
  uint64_t min_bytes;
} Slot; /* the array index is the binding number */
typedef struct {
  char entry[128], fragment[128]; /* emitted entry names; fragment empty for compute */
  bool graphics, ray;
  uint32_t wg[3];
  uint64_t shared_bytes;
  Slot slot[CFX_SLOTS];
} Reflect;
typedef struct {
  Obj o;
  DevBase *dev;
  Reflect r;
  uint64_t res[CFX_SLOTS], off[CFX_SLOTS];
} PipeBase;
typedef struct {
  Obj o;
  FILE *pipe;
  uint32_t w, h;
  bool broken; /* a frame is missing */
  FilmFile film;
} VideoBase;

#define H(p) ((uint64_t)(uintptr_t)(p))
/* Records the thread's error message; always returns false (and 0 when used as a handle). */
bool cfx_fail(const char *fmt, ...);
void *cfx_obj(uint64_t handle, uint32_t kind); /* NULL with an error when the kind differs */
void *cfx_new(size_t size, uint32_t kind);      /* zeroed, counted as a live handle */
void cfx_delete(void *obj);
void cfx_track(int delta);
uint32_t cfx_texel_bytes(uint32_t fmt);

/* Argument checks and decoding shared by both drivers. */
bool cfx_blas_ok(const BufBase *v, const BufBase *ix, uint32_t vertex_count, uint32_t stride,
                 uint32_t triangles);
cfx_instance *cfx_instances(const uint8_t *records, uint64_t bytes, uint64_t *n); /* free() it */
bool cfx_copy_ok(const BufBase *s, uint64_t so, const BufBase *d, uint64_t dof, uint64_t n);
bool cfx_render_ok(PipeBase *p, const TexBase *t); /* graphics pipeline, 2D render target */
void cfx_groups(const PipeBase *p, uint32_t x, uint32_t y, uint32_t z, uint32_t g[3]);
/* Parses Clever reflection for target "msl" or "spirv" and selects the entry. */
bool cfx_reflect(const uint8_t *json, uint64_t len, const char *target, const uint8_t *entry,
                 uint64_t entry_len, Reflect *out);
bool cfx_bound(PipeBase *p); /* every reflected non-sampler slot has a resource */

/* Hooks the drivers implement for cfx_hal_info/describe (backend-specific keys only). */
uint64_t cfx_be_info(DevBase *dev, uint32_t key);
int cfx_be_describe(DevBase *dev, char *out, size_t cap);
/* Native video encoder, or NULL to use the ffmpeg pipe. */
VideoBase *cfx_be_video_open(DevBase *dev, const char *path, uint32_t w, uint32_t h, uint32_t fps,
                             uint32_t flags);
bool cfx_be_video_write(VideoBase *v, const void *rgba);
bool cfx_be_video_close(VideoBase *v);
/* Whole-texture copy; the length is already checked. */
bool cfx_be_tex_copy(TexBase *t, uint8_t *data, uint64_t len, bool upload);

/* Hooks the drivers implement for the shared OIDN path. */
typedef struct {
  void *(*newDevice)(int type);
  void *(*newMetalDevice)(const void *const *queues, int count);
  void (*commitDevice)(void *);
  int (*getDeviceError)(void *, const char **);
  void *(*newSharedBuffer)(void *, void *, size_t);
  void *(*newSharedBufferFromMetal)(void *, void *);
  void *(*newBuffer)(void *, size_t);
  void (*writeBuffer)(void *, size_t, size_t, const void *);
  void (*readBuffer)(void *, size_t, size_t, void *);
  void *(*newFilter)(void *, const char *);
  void (*setFilterImage)(void *, const char *, void *, int, size_t, size_t, size_t, size_t, size_t);
  void (*setFilterBool)(void *, const char *, bool);
  void (*setFilterInt)(void *, const char *, int);
  void (*commitFilter)(void *);
  void (*executeFilter)(void *);
  void (*releaseBuffer)(void *);
  void (*releaseFilter)(void *);
  void (*releaseDevice)(void *);
} Oidn;
void *cfx_be_oidn_device(DevBase *dev, const Oidn *api);
void *cfx_be_oidn_buffer(const Oidn *api, void *odev, BufBase *buf);
void cfx_oidn_release(DevBase *dev);
void cfx_oidn_forget(BufBase *b); /* call before a buffer goes away */

#endif
