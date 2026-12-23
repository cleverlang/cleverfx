/* Backend-neutral half of the HAL: errors, handle checks, Clever reflection, name binding,
 * buffer I/O, the OIDN loader and the ffmpeg pipe. Linked into both driver libraries. */
#include "hal_internal.h"
#include <dlfcn.h>
#include <json-c/json.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local char error_text[512];
static atomic_llong live_objects;


bool cfx_fail(const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  vsnprintf(error_text, sizeof error_text, fmt, a);
  va_end(a);
  return false;
}
uint64_t cfx_hal_last_error(uint8_t *out, uint64_t cap) {
  uint64_t n = strlen(error_text);
  if (out && cap) memcpy(out, error_text, n < cap ? n : cap);
  return n;
}
void *cfx_obj(uint64_t h, uint32_t kind) {
  static const char *names[] = {"device", "buffer", "texture", "BLAS", "TLAS", "pipeline",
                                "command buffer", "video"};
  Obj *o = (Obj *)(uintptr_t)h;
  if (o && o->kind == kind) return o;
  cfx_fail("expected a %s handle, got %s", names[kind - K_DEV], o ? "another kind" : "0");
  return NULL;
}
void cfx_track(int delta) { atomic_fetch_add(&live_objects, delta); }
void *cfx_new(size_t size, uint32_t kind) {
  Obj *o = calloc(1, size);
  if (o) o->kind = kind, cfx_track(1);
  return o;
}
void cfx_delete(void *obj) {
  ((Obj *)obj)->kind = 0;
  free(obj);
  cfx_track(-1);
}
uint64_t cfx_hal_info(cfx_dev dev, uint32_t key) {
  DevBase *d = cfx_obj(dev, K_DEV);
  return !d ? 0 : key == CFX_INFO_BACKEND ? d->backend : key == CFX_INFO_LAST_GPU_NS ? d->last_gpu_ns
       : key == CFX_INFO_LIVE_OBJECTS ? (uint64_t)atomic_load(&live_objects) : cfx_be_info(d, key);
}
uint64_t cfx_hal_describe(cfx_dev dev, uint8_t *out, uint64_t cap) {
  DevBase *d = cfx_obj(dev, K_DEV);
  char text[512];
  int n = d ? cfx_be_describe(d, text, sizeof text) : 0;
  n = n < 0 ? 0 : n >= (int)sizeof text ? (int)sizeof text - 1 : n;
  if (out) memcpy(out, text, (uint64_t)n < cap ? (size_t)n : cap);
  return (uint64_t)n;
}
uint32_t cfx_texel_bytes(uint32_t f) {
  return f == CFX_FMT_RGBA8 ? 4 : f == CFX_FMT_RGBA16F ? 8 : f == CFX_FMT_RGBA32F ? 16
       : f == CFX_FMT_R16F ? 2 : f == CFX_FMT_R32F ? 4 : 0;
}

/* ---- reflection ---- */
static json_object *get(json_object *o, const char *k) {
  json_object *v = NULL;
  return json_object_object_get_ex(o, k, &v) ? v : NULL;
}
static const char *str(json_object *o, const char *k) {
  json_object *v = get(o, k);
  return json_object_is_type(v, json_type_string) ? json_object_get_string(v) : "";
}
static int64_t num(json_object *o, const char *k) {
  json_object *v = get(o, k);
  return json_object_is_type(v, json_type_int) ? json_object_get_int64(v) : -1;
}
static uint32_t slot_kind(const char *k) {
  return !strcmp(k, "buffer") ? S_BUFFER : !strcmp(k, "texture") ? S_TEXTURE
       : !strcmp(k, "sampler") ? S_SAMPLER : !strcmp(k, "acceleration_structure") ? S_ACCEL : S_NONE;
}
static bool collect(json_object *ep, Reflect *r) {
  json_object *list = get(ep, "bindings");
  if (!json_object_is_type(list, json_type_array)) return cfx_fail("entry without bindings");
  for (size_t i = 0; i < json_object_array_length(list); i++) {
    json_object *b = json_object_array_get_idx(list, i);
    int64_t n = num(b, "binding");
    uint32_t kind = slot_kind(str(b, "kind"));
    const char *name = str(b, "name");
    if (n < 0 || n >= CFX_SLOTS || !kind || !*name || strlen(name) >= 64)
      return cfx_fail("unsupported binding '%s'", name);
    Slot *s = &r->slot[n];
    if (s->kind && (s->kind != kind || strcmp(s->name, name)))
      return cfx_fail("binding %d declared twice differently", (int)n);
    s->kind = kind;
    snprintf(s->name, sizeof s->name, "%s", name);
    /* An array's declared length is the kernel's index clamp, not a size the host must allocate
     * (engine/src/gpu/types.clvr); the kernels guard with the counts they receive. */
    int64_t min = num(b, "minBindingSize"), stride = num(b, "arrayStride");
    if (stride > 0 && min > stride) min = stride;
    if (min > (int64_t)s->min_bytes) s->min_bytes = (uint64_t)min;
  }
  return true;
}
static json_object *pick(json_object *eps, const char *stage, const char *source, int *count) {
  json_object *found = NULL;
  *count = 0;
  for (size_t i = 0; i < json_object_array_length(eps); i++) {
    json_object *e = json_object_array_get_idx(eps, i);
    if (strcmp(str(e, "stage"), stage) || (source && strcmp(str(e, "sourceName"), source)))
      continue;
    found = e;
    ++*count;
  }
  return found;
}
bool cfx_reflect(const uint8_t *json, uint64_t len, const char *target, const uint8_t *entry,
                 uint64_t entry_len, Reflect *r) {
  memset(r, 0, sizeof *r);
  char want[256] = {0}, *plus;
  if (entry_len >= sizeof want) return cfx_fail("entry name too long");
  if (entry_len) memcpy(want, entry, entry_len);
  json_tokener *tok = json_tokener_new();
  json_object *root = json_tokener_parse_ex(tok, (const char *)json, (int)len);
  json_tokener_free(tok);
  json_object *eps = get(root, "entryPoints"), *vs = NULL, *fs = NULL, *cs = NULL;
  bool ok = false;
  int n = 0, m = 0;
  if (!root || num(root, "version") != 1 || strcmp(str(root, "target"), target) ||
      !json_object_is_type(eps, json_type_array)) {
    cfx_fail("reflection is not Clever v1 JSON for target '%s'", target);
    goto done;
  }
  if ((plus = strchr(want, '+'))) {
    *plus = 0;
    vs = pick(eps, "vertex", want, &n);
    fs = pick(eps, "fragment", plus + 1, &m);
  } else if (*want) {
    cs = pick(eps, "compute", want, &n);
  } else if (!(cs = pick(eps, "compute", NULL, &n)) || n != 1) {
    cs = NULL;
    vs = pick(eps, "vertex", NULL, &n);
    fs = pick(eps, "fragment", NULL, &m);
  }
  if (cs ? n != 1 : (!vs || !fs || n != 1 || m != 1)) {
    cfx_fail("entry '%s' does not select one compute entry or vertex/fragment pair", want);
    goto done;
  }
  r->graphics = !cs;
  snprintf(r->entry, sizeof r->entry, "%s", str(cs ? cs : vs, "name"));
  if (fs) snprintf(r->fragment, sizeof r->fragment, "%s", str(fs, "name"));
  if (cs) {
    json_object *wg = get(cs, "workgroupSize");
    for (int i = 0; i < 3; i++) {
      json_object *v = json_object_array_get_idx(wg, (size_t)i);
      int64_t x = json_object_is_type(v, json_type_int) ? json_object_get_int64(v) : 0;
      if (x < 1 || x > 1024) {
        cfx_fail("invalid workgroupSize");
        goto done;
      }
      r->wg[i] = (uint32_t)x;
    }
    r->shared_bytes = (uint64_t)(num(cs, "workgroupStorageBytes") > 0 ? num(cs, "workgroupStorageBytes") : 0);
    ok = collect(cs, r);
  } else {
    ok = collect(vs, r) && collect(fs, r);
  }
  json_object *ext = get(root, "requiredExtensions");
  r->ray = json_object_is_type(get(root, "requiresRaytracing"), json_type_boolean) &&
           json_object_get_boolean(get(root, "requiresRaytracing"));
  for (size_t i = 0; json_object_is_type(ext, json_type_array) && i < json_object_array_length(ext); i++)
    r->ray |= !strcmp(json_object_get_string(json_object_array_get_idx(ext, i)), "VK_KHR_ray_query");
  for (int i = 0; i < CFX_SLOTS; i++) r->ray |= r->slot[i].kind == S_ACCEL;
done:
  json_object_put(root);
  return ok;
}

/* ---- argument checks shared by the drivers ---- */
bool cfx_blas_ok(const BufBase *v, const BufBase *ix, uint32_t vertex_count, uint32_t stride, uint32_t tris) {
  if (stride < 12 || !tris || !vertex_count || (uint64_t)vertex_count * stride > v->bytes ||
      (ix ? (uint64_t)tris * 12 > ix->bytes : (uint64_t)tris * 3 > vertex_count))
    return cfx_fail("BLAS geometry exceeds its buffers");
  return true;
}
cfx_instance *cfx_instances(const uint8_t *records, uint64_t bytes, uint64_t *n) {
  *n = bytes / CFX_INSTANCE_BYTES;
  if (!*n || bytes % CFX_INSTANCE_BYTES || *n > UINT32_MAX)
    return cfx_fail("instance bytes must be a positive multiple of 112"), NULL;
  cfx_instance *in = malloc(bytes);
  memcpy(in, records, bytes);
  for (uint64_t i = 0; i < *n; i++)
    if (!cfx_obj(in[i].blas, K_BLAS)) return free(in), cfx_fail("instance %llu has no BLAS", (unsigned long long)i), NULL;
  return in;
}
static bool tex_copy(cfx_tex tex, uint8_t *data, uint64_t len, bool upload) {
  TexBase *t = cfx_obj(tex, K_TEX);
  uint64_t need = t ? (uint64_t)t->w * t->h * t->d * cfx_texel_bytes(t->fmt) : 0;
  if (t && len != need) return cfx_fail("texture copy needs %llu bytes", (unsigned long long)need);
  return t && cfx_be_tex_copy(t, data, len, upload);
}
bool cfx_hal_tex_upload(cfx_tex t, const uint8_t *src, uint64_t len) { return tex_copy(t, (uint8_t *)src, len, true); }
bool cfx_hal_tex_download(cfx_tex t, uint8_t *dst, uint64_t len) { return tex_copy(t, dst, len, false); }
bool cfx_render_ok(PipeBase *p, const TexBase *t) {
  if (!p->r.graphics || !(t->usage & CFX_TEX_RENDER) || t->d > 1)
    return cfx_fail("render pass needs a graphics pipeline and a 2D CFX_TEX_RENDER texture");
  return cfx_bound(p);
}
void cfx_groups(const PipeBase *p, uint32_t x, uint32_t y, uint32_t z, uint32_t g[3]) {
  const uint32_t n[3] = {x, y, z};
  for (int i = 0; i < 3; i++) g[i] = n[i] / p->r.wg[i] + (n[i] % p->r.wg[i] != 0);
}

/* ---- binding ---- */
bool cfx_hal_bind(cfx_pipe pipe, const uint8_t *name, uint64_t len, uint64_t res, uint64_t off) {
  PipeBase *p = cfx_obj(pipe, K_PIPE);
  if (!p) return false;
  for (int i = 0; i < CFX_SLOTS; i++) {
    Slot *s = &p->r.slot[i];
    if (!s->kind || strlen(s->name) != len || memcmp(s->name, name, len)) continue;
    if (s->kind == S_SAMPLER) return cfx_fail("sampler '%s' is bound automatically", s->name);
    uint32_t want = s->kind == S_BUFFER ? K_BUF : s->kind == S_TEXTURE ? K_TEX : K_TLAS;
    Obj *o = cfx_obj(res, want);
    if (!o) return false;
    if (s->kind == S_BUFFER &&
        (off % 256 || off > ((BufBase *)o)->bytes || ((BufBase *)o)->bytes - off < s->min_bytes))
      return cfx_fail("buffer for '%s' is smaller than %llu bytes or misaligned", s->name,
                      (unsigned long long)s->min_bytes);
    p->res[i] = res;
    p->off[i] = s->kind == S_BUFFER ? off : 0;
    return true;
  }
  return cfx_fail("pipeline has no parameter '%.*s'", (int)len, (const char *)name);
}
bool cfx_bound(PipeBase *p) {
  for (int i = 0; i < CFX_SLOTS; i++)
    if (p->r.slot[i].kind && p->r.slot[i].kind != S_SAMPLER && !p->res[i])
      return cfx_fail("parameter '%s' is not bound", p->r.slot[i].name);
  return true;
}
uint32_t cfx_hal_workgroup(cfx_pipe pipe, uint32_t axis) {
  PipeBase *p = cfx_obj(pipe, K_PIPE);
  return p && axis < 3 && !p->r.graphics ? p->r.wg[axis] : 0;
}

/* ---- buffers ---- */
void *cfx_hal_buffer_map(cfx_buf b) {
  BufBase *o = cfx_obj(b, K_BUF);
  return o ? o->map : NULL;
}
static BufBase *range(cfx_buf b, uint64_t off, uint64_t len) {
  BufBase *o = cfx_obj(b, K_BUF);
  if (o && (off > o->bytes || len > o->bytes - off)) {
    cfx_fail("range %llu+%llu exceeds buffer", (unsigned long long)off, (unsigned long long)len);
    return NULL;
  }
  return o;
}
bool cfx_copy_ok(const BufBase *s, uint64_t so, const BufBase *d, uint64_t dof, uint64_t n) {
  if (!n || (so | dof | n) % 4 || so > s->bytes || n > s->bytes - so || dof > d->bytes || n > d->bytes - dof)
    return cfx_fail("copy range is empty, misaligned or outside its buffer");
  return true;
}
bool cfx_hal_buffer_write(cfx_buf b, uint64_t off, const uint8_t *src, uint64_t len) {
  BufBase *o = range(b, off, len);
  if (o && !o->map) return cfx_fail("a GPU-only buffer has no host pointer");
  if (o && len) memcpy((uint8_t *)o->map + off, src, len);
  return o != NULL;
}
bool cfx_hal_buffer_read(cfx_buf b, uint64_t off, uint8_t *dst, uint64_t len) {
  BufBase *o = range(b, off, len);
  if (o && !o->map) return cfx_fail("a GPU-only buffer has no host pointer");
  if (o && len) memcpy(dst, (uint8_t *)o->map + off, len);
  return o != NULL;
}
void cfx_hal_buffer_destroy(cfx_buf b) {
  if (cfx_obj(b, K_BUF)) cfx_hal_release(b);
}
void cfx_hal_tex_destroy(cfx_tex t) {
  if (cfx_obj(t, K_TEX)) cfx_hal_release(t);
}

/* ---- OIDN (dlopen; the library is optional at build and run time) ---- */
static const Oidn *oidn_api(void) {
  static Oidn api;
  static int state; /* 0 untried, 1 ok, -1 failed */
  if (state) return state > 0 ? &api : NULL;
  const char *paths[] = {getenv("OIDN_LIB"),
                         "/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib",
                         "/opt/homebrew/lib/libOpenImageDenoise.dylib", "libOpenImageDenoise.so.2",
                         "libOpenImageDenoise.so", "OpenImageDenoise.dll"};
  void *h = NULL;
  for (size_t i = 0; i < sizeof paths / sizeof *paths && !h; i++)
    if (paths[i]) h = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
  state = -1;
  if (!h) return cfx_fail("OpenImageDenoise not found (set OIDN_LIB)"), NULL;
#define SYM(f, s) if (!(*(void **)&api.f = dlsym(h, s))) return cfx_fail("OIDN lacks " s), NULL
  SYM(newDevice, "oidnNewDevice");
  SYM(commitDevice, "oidnCommitDevice");
  SYM(getDeviceError, "oidnGetDeviceError");
  SYM(newSharedBuffer, "oidnNewSharedBuffer");
  SYM(newBuffer, "oidnNewBuffer");
  SYM(writeBuffer, "oidnWriteBuffer");
  SYM(readBuffer, "oidnReadBuffer");
  SYM(newFilter, "oidnNewFilter");
  SYM(setFilterImage, "oidnSetFilterImage");
  SYM(setFilterBool, "oidnSetFilterBool");
  SYM(setFilterInt, "oidnSetFilterInt");
  SYM(commitFilter, "oidnCommitFilter");
  SYM(executeFilter, "oidnExecuteFilter");
  SYM(releaseBuffer, "oidnReleaseBuffer");
  SYM(releaseFilter, "oidnReleaseFilter");
  SYM(releaseDevice, "oidnReleaseDevice");
#undef SYM
  *(void **)&api.newMetalDevice = dlsym(h, "oidnNewMetalDevice");
  *(void **)&api.newSharedBufferFromMetal = dlsym(h, "oidnNewSharedBufferFromMetal");
  state = 1;
  return &api;
}
static bool oidn_ok(const Oidn *api, void *odev) {
  const char *m = NULL;
  return api->getDeviceError(odev, &m) ? cfx_fail("OIDN: %s", m ? m : "error") : true;
}
static void drop_filter(DevBase *dev, int k) {
  const Oidn *api = dev->denoise[k].filter ? oidn_api() : NULL;
  if (api) {
    for (int i = 0; i < 4; i++)
      if (dev->denoise[k].image[i]) api->releaseBuffer(dev->denoise[k].image[i]);
    api->releaseFilter(dev->denoise[k].filter);
  }
  memmove(&dev->denoise[k], &dev->denoise[k + 1], (3 - k) * sizeof *dev->denoise);
  memset(&dev->denoise[3], 0, sizeof *dev->denoise);
}
/* A destroyed buffer's handle may be reused, so the filters reading it must go first. */
void cfx_oidn_forget(BufBase *b) {
  for (int k = 4; b->dev && k--;)
    for (int i = 0; i < 4; i++)
      if (b->dev->denoise[k].filter && b->dev->denoise[k].buf[i] == H(b)) { drop_filter(b->dev, k); break; }
}
bool cfx_hal_oidn_denoise(cfx_dev d, cfx_buf color, cfx_buf albedo, cfx_buf normal, cfx_buf out,
                          uint32_t w, uint32_t h, uint32_t quality) {
  DevBase *dev = cfx_obj(d, K_DEV);
  const Oidn *api = dev ? oidn_api() : NULL;
  if (!api) return false;
  cfx_buf ids[4] = {color, albedo, normal, out};
  const char *names[4] = {"color", "albedo", "normal", "output"};
  BufBase *bufs[4] = {0};
  for (int i = 0; i < 4; i++) {
    if (!ids[i] && (i == 1 || i == 2)) continue;
    if (!(bufs[i] = cfx_obj(ids[i], K_BUF)) || bufs[i]->bytes < (uint64_t)w * h * 16)
      return cfx_fail("OIDN image '%s' must hold %ux%u float4 pixels", names[i], w, h);
  }
  if (!dev->oidn) {
    for (;;) { /* a GPU device that does not start leaves the CPU one */
      if ((dev->oidn = cfx_be_oidn_device(dev, api))) api->commitDevice(dev->oidn);
      if (dev->oidn && oidn_ok(api, dev->oidn)) break;
      if (dev->oidn) api->releaseDevice(dev->oidn);
      dev->oidn = NULL;
      if (!dev->oidn_copies) return cfx_fail("OIDN device unavailable");
      dev->oidn_copies = false, dev->oidn_cpu = true;
    }
  }
  struct Denoise *now = dev->denoise;
  int k = 0;
  while (k < 4 && (!now[k].filter || memcmp(now[k].buf, ids, sizeof ids) || now[k].w != w || now[k].h != h || now[k].quality != quality)) k++;
  if (k < 4) {
    struct Denoise hit = now[k];
    memmove(&now[1], &now[0], k * sizeof hit);
    now[0] = hit;
  } else {
    uint64_t pixels = (uint64_t)w * h; /* together they may hold one 4K picture */
    for (k = 0; k < 3 && now[k].filter && (pixels += (uint64_t)now[k].w * now[k].h) <= 3840 * 2160; k++) {}
    for (int i = 4; i-- > k;) drop_filter(dev, i);
    memmove(&now[1], &now[0], 3 * sizeof *now);
    memset(now, 0, sizeof *now);
    void *filter = now->filter = api->newFilter(dev->oidn, "RT");
    for (int i = 0; i < 4; i++)
      if (bufs[i]) {
        void *im = now->image[i] = dev->oidn_copies ? api->newBuffer(dev->oidn, (size_t)w * h * 16) : cfx_be_oidn_buffer(api, dev->oidn, bufs[i]);
        api->setFilterImage(filter, names[i], im, 3 /* FLOAT3 */, w, h, 0, 16, (size_t)w * 16);
      }
    static const int q[4] = {0, 4, 5, 6};
    api->setFilterBool(filter, "hdr", true);
    api->setFilterInt(filter, "quality", q[quality & 3]);
    api->commitFilter(filter);
    memcpy(now->buf, ids, sizeof ids);
    now->w = w, now->h = h, now->quality = quality;
  }
  size_t bytes = (size_t)w * h * 16;
  for (int i = 0; dev->oidn_copies && i < 3; i++)
    if (bufs[i]) api->writeBuffer(now->image[i], 0, bytes, bufs[i]->map);
  api->executeFilter(now->filter);
  if (dev->oidn_copies) api->readBuffer(now->image[3], 0, bytes, bufs[3]->map);
  if (oidn_ok(api, dev->oidn)) return true;
  drop_filter(dev, 0);
  return false;
}
void cfx_oidn_release(DevBase *dev) {
  const Oidn *api = dev->oidn ? oidn_api() : NULL;
  for (int k = 4; api && k--;) drop_filter(dev, k);
  if (api) api->releaseDevice(dev->oidn);
  dev->oidn = NULL;
}

/* ---- video: the driver's native encoder, else an ffmpeg pipe ---- */
static VideoBase *ffmpeg_open(const char *path, uint32_t w, uint32_t h, uint32_t fps, uint32_t flags) {
  if (strchr(path, '\''))
    return cfx_fail("video path contains a quote"), NULL;
  const char *ff = getenv("FFMPEG") ? getenv("FFMPEG") : "ffmpeg";
#ifdef __APPLE__
  const char *codec = flags & CFX_VIDEO_HEVC ? "hevc_videotoolbox -tag:v hvc1 -b:v 40M"
                                             : "h264_videotoolbox -b:v 30M";
#else
  const char *codec = flags & CFX_VIDEO_HEVC ? "libx265 -crf 18 -tag:v hvc1" : "libx264 -crf 16";
#endif
  char cmd[2048];
  if (snprintf(cmd, sizeof cmd,
               "'%s' -loglevel error -y -f rawvideo -pix_fmt rgba -s %ux%u -r %u -i - -c:v %s "
               "-pix_fmt yuv420p '%s'", ff, w, h, fps, codec, path) >= (int)sizeof cmd)
    return cfx_fail("video path is too long"), NULL;
  FILE *pipe = popen(cmd, "w");
  if (!pipe) return cfx_fail("cannot start %s", ff), NULL;
  VideoBase *v = cfx_new(sizeof *v, K_VIDEO);
  v->pipe = pipe, v->w = w, v->h = h;
  return v;
}
cfx_video cfx_hal_video_open(cfx_dev dev, const uint8_t *path, uint64_t len, uint32_t w, uint32_t h,
                             uint32_t fps, uint32_t flags) {
  DevBase *d = cfx_obj(dev, K_DEV);
  char file[1024];
  if (!d || !len || len >= sizeof file || !w || !h || w % 2 || h % 2 || !fps)
    return cfx_fail("video needs a path, an even size and a frame rate"), 0;
  memcpy(file, path, len), file[len] = 0;
  FilmFile film; /* the encoders never see the target, only a fresh name beside it */
  const char *why = film_open(&film, file);
  if (why) return cfx_fail("cannot write %s: %s", file, why), 0;
  VideoBase *v = flags & CFX_VIDEO_FFMPEG ? NULL : cfx_be_video_open(d, film.file, w, h, fps, flags);
  if (!v) v = ffmpeg_open(film.file, w, h, fps, flags);
  if (!v) return film_close(&film, false), 0;
  v->film = film;
  return H(v);
}
bool cfx_hal_video_write_frame(cfx_video video, cfx_buf rgba8) {
  VideoBase *v = cfx_obj(video, K_VIDEO);
  BufBase *b = v ? cfx_obj(rgba8, K_BUF) : NULL;
  size_t n = v ? (size_t)v->w * v->h * 4 : 0;
  if (!b || b->bytes < n) return b ? cfx_fail("frame buffer is smaller than w*h*4") : false;
  bool ok = !v->pipe ? cfx_be_video_write(v, b->map) : fwrite(b->map, 1, n, v->pipe) == n ? true : cfx_fail("ffmpeg pipe closed");
  if (!ok) v->broken = true;
  return ok;
}
bool cfx_hal_video_close(cfx_video video) {
  VideoBase *v = cfx_obj(video, K_VIDEO);
  if (!v) return false;
  FilmFile film = v->film;
  bool broken = v->broken, ok;
  if (v->pipe) {
    int rc = pclose(v->pipe);
    cfx_delete(v);
    ok = rc == 0 ? true : cfx_fail("ffmpeg exited with status %d", rc);
  } else
    ok = cfx_be_video_close(v);
  if (ok && broken) ok = cfx_fail("the film is missing a frame");
  const char *why = film_close(&film, ok);
  return why ? cfx_fail("cannot write %s: %s", film.target, why) : ok;
}
