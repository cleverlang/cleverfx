/* cfxr: the portable CleverFX renderer. One warm process on Metal or Vulkan, driven by JSON lines.
 *
 *   cfxr SCENE.cfx OUT.png [--w W --h H --spp N --grade aces|agx|none --no-denoise --linear F.pfm ...]
 *   cfxr --serve                                   one JSON request a line, one JSON reply a line
 *
 *   {"op":"load","scene":"dir | scene.clvr | scene.cfx"}         compiles if needed; known geometry is reused
 *   {"op":"set","edits":[{"obj":3,"pos":[0,0,1],"rot":[0,0,1.5],"scale":[1,1,1],"visible":true,
 *                         "col":[1,0,0],"rough":0.2},{"material":"gold","rough":0.4}]}
 *   {"op":"render","out":"/abs/a.png","w":1280,"h":720,"spp":16,"denoise":true,"grade":"agx",
 *    "exposure":1 | "auto","see":12,"view":{"pos":[..],"target":[..],"lens":35,"fstop":2.8}}
 *        view may instead frame things: {"frame":["gold",3] | "all","az":30,"el":15,"fill":0.8}
 *        see: up to that many visible objects with pixel box and share of the picture
 *   {"op":"animate","out":"/abs/a.mp4","w":..,"h":..,"spp":16,"fps":24,"from":0,"to":47,"shutter":0.5}
 *        plays the scene's animation (or "stream"); an out with %04d writes PNG frames instead
 *   {"op":"vary","out":"/abs/sheet.png","w":480,"h":272,"cols":4,"spp":16,
 *    "variants":[{"edits":[..],"view":{..}},..]}                    one image; the scene is unchanged
 *   {"op":"objects"}  {"op":"reset"}  {"op":"stats"}  {"op":"quit"}
 *
 * pos is an offset from the object's place in the scene file, as in cleverfx streams. Kernels:
 * engine/src/gpu/{wavefront,present}.clvr ($CFXR_SHADERS); scene packer: cleverfx_core ($CFX_CORE_BIN). */
#define _GNU_SOURCE
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "geometry.h"
#include "light_tree.h"
#include "volume.h"
#include "take.h"
#include "overlay.h"
#include "movie.h"
#include "../../runtime/hdri_loader.h"

static uint32_t PATHS = 4194304, path_room, variant = 99; /* most in flight at once: a wave costs some thirty dispatches however few of its paths survive */
enum { MAX_INST = 65536, MAX_VT = 67108864, MAX_PIX = 8388608, MAX_MAT = 4096, MAX_LIGHT = 256, SCENE_WORDS = 65568 };
enum { F_FLIP = 1, F_NOCAM = 2, F_RIB = 4, F_NOREFL = 8, F_NOSHADOW = 16, F_CAUSTIC = 32, F_UNSHADOWED = 64, F_SOFT = 128 };
enum { M_SURFACE = 64, M_OPENPBR = 128 }; /* MaterialGpu.flags: the optics record is live */
enum { T_SPHERE, T_BOX, T_RBOX, T_CYL, T_TORUS, T_PLANE, T_RECT, T_GROUP, T_MESH };
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; }

/* An operation that cannot go on records why and returns false; a request then answers with it. */
static char err[1024];
#define FAIL(...) (snprintf(err, sizeof err, __VA_ARGS__), false)
static bool hal_fail(const char *what) { uint8_t e[512]; uint64_t n = cfx_hal_last_error(e, 511); e[n < 511 ? n : 511] = 0; return FAIL("%s: %s", what, (char *)e); }
#define HAL(x) do { if (!(x)) return hal_fail(#x); } while (0)

/* ---- device, kernels and frame buffers: live for the whole process ---- */
enum { BEGIN, FIRST, BOUNCE, ADVANCE, RESOLVE, GBUF, PHOTON, LAND, SPLAT, DEPOSIT, PACK, RGB, STABLE, GLARE, BLUR, GRADE, CANVAS, NK };
#define BOUNCE_PARAMS " frame sky paths queue control sortedQueue accel instances xforms tris materials lights blueNoise albedoAtlas normalAtlas ormAtlas hdri verts hdriCdf optics texels radiance volumes voxels ltNodes ltEmitters "
static const struct { const char *file, *entry, *params; } K[NK] = {
  {"wavefront", "wfBegin", " frame control adaptiveArgs "}, {"wavefront", "wfBounce", BOUNCE_PARAMS}, {"wavefront", "wfBounce", BOUNCE_PARAMS},
  {"wavefront", "wfAdvance", " control "}, {"wavefront", "wfGather", " frame radiance control accum "},
  {"wavefront", "wfPrimaryGbuf", " frame accel instances xforms tris materials albedoAtlas normalAtlas ormAtlas verts gbuf optics texels moved "},
  {"wavefront", "wfPhoton", " frame sky paths photons control sortedQueue accel instances xforms tris materials lights blueNoise verts optics "}, {"wavefront", "wfBounce", BOUNCE_PARAMS},
  {"wavefront", "wfSplat", " frame paths queue control radiance splat "}, {"wavefront", "wfDeposit", " frame accum splat "},
  {"present", "presentPack", " accum gbuf p color albedo normal "}, {"present", "presentRgb", " den p "}, {"present", "presentStable", " color past gbuf stable p "}, {"present", "presentGlare", " color dst p "}, {"present", "presentBlur", " src dst p "}, {"present", "presentGrade", " color p out bloom streak "}, {"present", "presentCanvas", " head items atlas out "}};
static cfx_dev dev; static cfx_pipe pipe_[2][NK]; static bool metal;
static bool bind_at(int k, int parity, const char *name, uint64_t res, uint64_t off) { return cfx_hal_bind(pipe_[parity][k], (const uint8_t *)name, strlen(name), res, off); }
static struct { char name[32]; uint64_t res; } bound[64]; static uint32_t nbound; /* replayed onto new kernel variants */
static bool bind(const char *name, uint64_t res) { /* everywhere a kernel declares it */
  uint32_t b = 0; while (b < nbound && strcmp(bound[b].name, name)) b++;
  if (b == nbound) snprintf(bound[nbound++].name, sizeof bound->name, "%s", name);
  bound[b].res = res;
  char want[64]; snprintf(want, sizeof want, " %s ", name);
  for (int k = 0; k < NK; k++) if (pipe_[0][k] && strstr(K[k].params, want)) for (int p = 0; p < 2; p++) if (!bind_at(k, p, name, res, 0)) return hal_fail(name);
  return true;
}
static cfx_buf frames, ctl, uni, color, albedo, normal, den, ldr, accum, gbuf; static uint32_t frames_cap, pix_cap; static uint8_t who[256];
static bool sized(cfx_buf *b, const char *name, uint64_t bytes, bool host) {
  if (*b) cfx_hal_buffer_destroy(*b);
  HAL(*b = host ? cfx_hal_buffer_create(dev, bytes) : cfx_hal_buffer_create_gpu(dev, bytes)); return !name || bind(name, *b);
}
static uint8_t *wf_bin, *wf_json; static uint64_t wf_nb, wf_nj; static cfx_buf qa, qb; static double variant_ms;
/* The kernels that shade, compiled for exactly these scene features (`feats` in wavefront.clvr). */
enum { FE_CAUSTIC = 1 << 28, FE_LAND = 1 << 29, FE_FIRST = 1 << 30 };
static bool specialize(uint32_t feats) {
  static const struct { int k, p; const char *entry; uint32_t drop, add; bool swap; } V[5] = { /* the first bounce fills the queue that parity 1 reads */
    {BOUNCE, 0, "wfBounce", 0, 0, false}, {BOUNCE, 1, "wfBounce", 0, 0, true}, {FIRST, 0, "wfBounce", 0, FE_FIRST, false},
    {PHOTON, 0, "wfPhoton", 0, 0, false}, {LAND, 0, "wfBounce", 1 | 2 | 8 | 16, FE_LAND, true}}; /* photons need no light sampling */
  static struct { uint32_t feats; cfx_pipe p[5]; } v[24]; static uint32_t nv; uint32_t i = 0; while (i < nv && v[i].feats != feats) i++;
  if (i == variant) return true;
  double t = now(); int np = feats & FE_CAUSTIC ? 5 : 3;
  if (i == nv) {
    if (nv == 24) { i = (variant + 1) % 24; for (int p = 0; p < 5; p++) if (v[i].p[p]) cfx_hal_release(v[i].p[p]); } else nv++;
    v[i].feats = feats; for (int p = 0; p < 5; p++) { uint32_t f = (feats & ~V[p].drop) | V[p].add; v[i].p[p] = 0; if (p < np) HAL(v[i].p[p] = cfx_hal_pipeline_specialize(dev, wf_bin, wf_nb, wf_json, wf_nj, (const uint8_t *)V[p].entry, 8, &f, 1)); }
  }
  variant = i;
  for (int q = 0; q < np; q++) {
    int k = V[q].k, p = V[q].p; pipe_[p][k] = v[i].p[q]; if (k != BOUNCE) pipe_[1][k] = v[i].p[q];
    if (strstr(K[k].params, " queue ")) HAL(bind_at(k, p, "queue", V[q].swap ? qb : qa, 0));
    HAL(bind_at(k, p, "sortedQueue", V[q].swap ? qa : qb, 0));
    for (uint32_t b = 0; b < nbound; b++) { char want[40]; snprintf(want, sizeof want, " %s ", bound[b].name); if (strstr(K[k].params, want)) HAL(bind_at(k, p, bound[b].name, bound[b].res, 0)); }
  }
  HAL(bind_at(SPLAT, 0, "queue", qb, 0)); variant_ms = now() - t; return true;
}
/* Room for a wave of n paths; a small render asks for little. */
static bool path_buffers(uint32_t n) {
  static cfx_buf paths, radiance; if (n <= path_room) return true;
  path_room = 0; if (!sized(&paths, "paths", n * 104ull, false) || !sized(&radiance, "radiance", n * 12ull, false) || !sized(&qa, NULL, n * 4ull, false) || !sized(&qb, NULL, n * 4ull, false)) return false;
  path_room = n; variant = 99; return true; /* the bounce kernel binds the queues when it is chosen */
}
static bool startup(void) {
  const char *dir = getenv("CFXR_SHADERS"); if (!dir) return FAIL("set CFXR_SHADERS to the directory with wavefront and present kernels");
  HAL(dev = cfx_hal_init(CFX_BACKEND_AUTO)); uint64_t n = cfx_hal_describe(dev, who, 255); who[n < 255 ? n : 255] = 0; metal = cfx_hal_info(dev, CFX_INFO_BACKEND) == CFX_BACKEND_METAL;
  uint8_t *bin = NULL, *js = NULL; uint64_t nb = 0, nj = 0;
  for (int k = 0; k < NK; k++) {
    if (!k || strcmp(K[k].file, K[k - 1].file)) {
      if (bin && bin != wf_bin) free(bin), free(js);
      char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s.%s", dir, K[k].file, metal ? "metallib" : "spv"); if (!(bin = slurp(p, &nb))) return FAIL("cannot read %s", p);
      snprintf(p, sizeof p, "%s/%s.%s.json", dir, K[k].file, metal ? "msl" : "spv"); if (!(js = slurp(p, &nj))) return FAIL("cannot read %s", p);
    }
    if (k == FIRST || k == PHOTON || k == LAND) continue;
    if (k == BOUNCE) { wf_bin = bin; wf_json = js; wf_nb = nb; wf_nj = nj; continue; }
    for (int p = 0; p < 2; p++) HAL(pipe_[p][k] = cfx_hal_pipeline_load(dev, bin, nb, js, nj, (const uint8_t *)K[k].entry, strlen(K[k].entry)));
  }
  free(bin); free(js);
  static cfx_buf aa, at; uint8_t white[4] = {255, 255, 255, 255}; cfx_tex one = cfx_hal_tex_create(dev, 1, 1, 1, CFX_FMT_RGBA8, CFX_TEX_SAMPLED); HAL(one && cfx_hal_tex_upload(one, white, 4));
  { const char *e = getenv("CFXR_PATHS"); long v = e ? atol(e) : 0; if (v >= 65536 && v <= 4194304) PATHS = (uint32_t)v / 32 * 32; }
  if (!sized(&ctl, "control", 256, false) ||
      !sized(&aa, "adaptiveArgs", 16, false) || !sized(&at, "adaptiveTiles", 16, false) || !sized(&uni, NULL, 8192, true) ||
      !bind("albedoAtlas", one) || !bind("normalAtlas", one) || !bind("ormAtlas", one)) return false;
  for (int p = 0; p < 2; p++) HAL(bind_at(PACK, p, "p", uni, 0) && bind_at(RGB, p, "p", uni, 256) && bind_at(GRADE, p, "p", uni, 256) && bind_at(STABLE, p, "p", uni, 512));
  return true;
}
/* A GPU table refreshed from the host: staged, then copied by the next command buffer. */
typedef struct { const char *name; cfx_buf gpu, stage; uint64_t cap, lo, bytes; bool dirty; } Table; /* bytes [lo, bytes) await the GPU */
static bool put(Table *t, const void *data, uint64_t bytes) {
  if (bytes > t->cap || !t->cap) {
    t->cap = bytes < 4096 ? 4096 : bytes + bytes / 2; t->cap = (t->cap + 255) & ~255ull;
    if (!sized(&t->gpu, t->name, t->cap, false) || !sized(&t->stage, NULL, t->cap, true)) return false;
  }
  if (bytes) memcpy(cfx_hal_buffer_map(t->stage), data, bytes);
  t->lo = 0; t->bytes = (bytes + 3) & ~3ull; t->dirty = bytes > 0; return true;
}
static void patch(Table *t, uint64_t at, const void *data, uint64_t bytes) { /* part of what `put` staged before */
  memcpy((uint8_t *)cfx_hal_buffer_map(t->stage) + at, data, bytes); if (!t->dirty) t->lo = at, t->bytes = at + bytes, t->dirty = true;
  if (at < t->lo) t->lo = at;
  if (at + bytes > t->bytes) t->bytes = at + bytes;
}

/* ---- scene ---- */
typedef struct { uint32_t v0, nv, t0, nt; cfx_blas blas; bool moves; cfx_buf pos; float ball[4]; } Mesh; /* pos: a moving mesh keeps the vertices its structure is refitted to */
typedef struct { uint32_t mesh; float col[3], rough, metal; Maps maps; } PartRef;
typedef struct { char *key; PartRef *part; uint32_t n; bool smooth; const char *lacks; Rig *rig; double fitted; bool fits; char audio[PATH_MAX]; } Shape; /* cached across scene loads */
typedef struct { float pos[3], rot[3], scale[3]; bool visible; } Pose;
typedef struct { uint32_t type, flags, mat, shape, light, line, reach; float smoothing, rib, local[9], origin[3]; Pose pose, pose0, was; Maps maps; uint32_t take, slot; bool smooth; } Obj; /* take: 1 + the take whose bodies of material `slot` wear this object */ /* was: the pose one frame earlier, for motion blur */
typedef struct { MaterialGpu g; OpticsGpu q; char name[64]; bool fx, triplanar; Maps maps; } Mat; /* fx: dispersive glass, which blocks shadow rays */
typedef struct { float pos[3], target[3], lens, lensR, focus, shift[2], aspect, roll; } View;
static Geo all; static Mesh *mesh; static uint32_t nmesh, cmesh; static Shape *shape; static uint32_t nshape, cshape;
static Obj *obj; static Mat *mat, *mat0; static uint32_t nobj, nmat, nmat0, nlight; static LightGpu light0[MAX_LIGHT]; static View view0; static SkyUniforms sky; static FrameUniforms base;
static char scene_path[PATH_MAX], asset_dir[PATH_MAX]; static char missing[512]; static uint64_t blas_built, tlas_built, renders;
static Table T_vert = {.name = "verts"}, T_tri = {.name = "tris"}, T_inst = {.name = "instances"}, T_xf = {.name = "xforms"}, T_was = {.name = "moved"}, T_mat = {.name = "materials"}, T_opt = {.name = "optics"}, T_ltn = {.name = "ltNodes"}, T_lte = {.name = "ltEmitters"}, T_light = {.name = "lights"}, T_sky = {.name = "sky"}, T_cdf = {.name = "hdriCdf"}, T_tex = {.name = "texels"}, T_vol = {.name = "volumes"}, T_vox = {.name = "voxels"}, T_pho = {.name = "photons"};
static Table *const tables[] = {&T_vert, &T_tri, &T_inst, &T_xf, &T_was, &T_mat, &T_opt, &T_ltn, &T_lte, &T_light, &T_sky, &T_cdf, &T_tex, &T_vol, &T_vox, &T_pho};
static Volume volume[VOL_MAX]; static uint32_t nvolume; static double voxel_time; static bool voxels_dirty = true;
static Take take_[TAKE_MAX]; static uint32_t ntake; static bool new_scene; static double frame_dt; /* film time since the previous frame */
static J *overlays; /* the scene's own; stream frames bring more */
static uint32_t *canvas; static uint64_t ncanvas, canvas_cap; /* words of the 2D layer */ static const cfx_instance *placed; static uint32_t nplaced; /* the traced instances */
static cfx_tlas tlas; static bool stale = true, geometry_dirty; static uint32_t glass_seen, feats; static bool use_tree;
static void note(const char *what) { if (!strstr(missing, what)) { size_t n = strlen(missing); snprintf(missing + n, sizeof missing - n, "%s%s", n ? ", " : "", what); } }

static bool add_mesh(Geo *g, uint32_t *id) {
  if ((uint64_t)all.nv + g->nv > MAX_VT || (uint64_t)all.nt + g->nt > MAX_VT) return FAIL("more than %d unique vertices or triangles", MAX_VT);
  mesh = grow(mesh, &cmesh, (uint64_t)nmesh + 1, sizeof *mesh); Mesh *m = &mesh[nmesh]; *m = (Mesh){all.nv, g->nv, all.nt, g->nt, 0};
  all.v = grow(all.v, &all.cv, (uint64_t)all.nv + g->nv, sizeof *all.v); all.t = grow(all.t, &all.ct, (uint64_t)all.nt + g->nt, sizeof *all.t);
  memcpy(all.v + all.nv, g->v, g->nv * sizeof *g->v); memcpy(all.t + all.nt, g->t, g->nt * sizeof *g->t); all.nv += g->nv; all.nt += g->nt;
  *id = nmesh++; geometry_dirty = true; return true;
}
static Shape *find_shape(const char *key) { for (uint32_t i = 0; i < nshape; i++) if (!strcmp(shape[i].key, key)) return &shape[i]; return NULL; }
static bool new_shape(const char *key, Asset *a, bool smooth, uint32_t *id) {
  shape = grow(shape, &cshape, (uint64_t)nshape + 1, sizeof *shape); Shape s = {strdup(key), calloc(a->n, sizeof(PartRef)), 0, smooth, a->lacks};
  for (uint32_t i = 0; i < a->n; i++) if (a->part[i].g.nt) {
    PartRef *p = &s.part[s.n++]; memcpy(p->col, a->part[i].col, 12); p->rough = a->part[i].rough; p->metal = a->part[i].metal; p->maps = a->part[i].maps; if (!add_mesh(&a->part[i].g, &p->mesh)) return false;
  }
  for (uint32_t i = 0; i < a->n; i++) free(a->part[i].g.v), free(a->part[i].g.t);
  free(a->part); *a = (Asset){0}; *id = nshape; shape[nshape++] = s; return true;
}
static bool prim_shape(uint32_t type, const float *p, bool flip, uint32_t *id) { /* p: the shape parameters it depends on; flip: inside out */
  char key[136]; Shape *s; if (flip) memcpy(key, "flip ", 5);
  static const float unit[4] = {1, 1, 1, 0}; char *k = key + (flip ? 5 : 0); if (type == T_BOX) type = T_RBOX, p = unit;
  if (type == T_RBOX) snprintf(k, 128, "rbox %a %a %a %a", p[0], p[1], p[2], p[3]);
  else if (type == T_TORUS) snprintf(k, 128, "torus %a %a", p[0], p[1]); else snprintf(k, 128, "%s", type == T_SPHERE ? "sphere" : type == T_CYL ? "cylinder" : "quad");
  if ((s = find_shape(key))) { *id = (uint32_t)(s - shape); return true; }
  Asset a = {0}; Geo *g = &asset_part(&a, "")->g;
  if (type == T_SPHERE) geo_sphere(g); else if (type == T_RBOX) geo_rbox(g, p, p[3]); else if (type == T_CYL) geo_cyl(g); else if (type == T_TORUS) geo_torus(g, p[0], p[1]); else geo_quad(g);
  if (flip) { for (uint32_t i = 0; i < g->nv; i++) for (int c = 0; c < 3; c++) g->v[i].n[c] = -g->v[i].n[c]; for (uint32_t i = 0; i < g->nt; i++) { uint32_t t = g->t[i].i[1]; g->t[i].i[1] = g->t[i].i[2]; g->t[i].i[2] = t; } }
  return new_shape(key, &a, type != T_PLANE && type != T_RECT, id);
}
static bool part_match(const char *name, const char *want) { /* leaf, !leaf, *-leaf, !*-leaf */
  bool inv = *want == '!'; if (inv) want++;
  bool tail = *want == '*'; if (tail) want++;
  char n[64], w[64]; size_t i; for (i = 0; name[i] && i < 63; i++) n[i] = (char)tolower((unsigned char)name[i]);
  n[i] = 0; for (i = 0; want[i] && i < 63; i++) w[i] = (char)tolower((unsigned char)want[i]);
  w[i] = 0; size_t ln = strlen(n), lw = strlen(w); bool hit = tail ? ln >= lw && !strcmp(n + ln - lw, w) : strstr(n, w) != NULL; return hit != inv;
}
static char work_dir[PATH_MAX]; /* where the launcher put the exported scene */
static bool jailed(const char *rel, char *out) { /* inside the asset directory, unless CFX_SANDBOX=0 */
  char p[PATH_MAX], root[PATH_MAX]; snprintf(p, sizeof p, "%s%s%s", *rel == '/' ? "" : asset_dir, *rel == '/' ? "" : "/", rel);
  if (!realpath(p, out)) return FAIL("no such asset: %s", p);
  const char *sb = getenv("CFX_SANDBOX"); if (sb && !strcmp(sb, "0")) return true;
  const char *open_to[4] = {asset_dir, work_dir, getenv("CFX_SANDBOX_SHARED"), getenv("CFX_SANDBOX_WORK")}; /* the scene's files, its export, CleverFX's own assets */
  for (int i = 0; i < 4; i++) if (open_to[i] && *open_to[i] && realpath(open_to[i], root)) { size_t n = strlen(root); if (!strncmp(out, root, n) && (out[n] == '/' || !out[n])) return true; }
  if (!realpath(asset_dir, root)) return FAIL("no asset directory %s", asset_dir);
  return FAIL("%s is outside the asset directory %s", out, root);
}
/* Geometry is known by its content, so a regenerated but identical file costs nothing. */
static bool content_hash(const char *path, uint64_t *sum, uint64_t *len) {
  static struct { char path[PATH_MAX]; struct timespec t; uint64_t ino, len, sum; } seen[256]; struct stat st; if (stat(path, &st)) return false;
#ifdef __APPLE__
  struct timespec mt = st.st_mtimespec;
#else
  struct timespec mt = st.st_mtim;
#endif
  uint32_t slot = 5381; for (const char *c = path; *c; c++) slot = slot * 33 + (uint8_t)*c;
  slot %= 256; if (!strcmp(seen[slot].path, path) && !memcmp(&seen[slot].t, &mt, sizeof mt) && seen[slot].ino == st.st_ino && seen[slot].len == (uint64_t)st.st_size) { *sum = seen[slot].sum; *len = seen[slot].len; return true; }
  uint8_t *b = slurp(path, len); if (!b) return false;
  uint64_t x = 0x9e3779b97f4a7c15ull ^ *len; for (uint64_t i = 0; i < *len; i += 8) { uint64_t w = 0; memcpy(&w, b + i, *len - i < 8 ? *len - i : 8); x = (x ^ w) * 0xff51afd7ed558ccdull; x ^= x >> 32; }
  free(b); snprintf(seen[slot].path, PATH_MAX, "%s", path); seen[slot].t = mt; seen[slot].ino = st.st_ino; seen[slot].len = *len; seen[slot].sum = *sum = x; return true;
}
static bool texture_file(const char *path, uint32_t kind, uint32_t *ref) {
  char real[PATH_MAX]; uint64_t n; if (!jailed(path, real)) return false;
  uint8_t *b = slurp(real, &n); *ref = b ? texture_load(b, n, kind) : 0; free(b); return *ref || FAIL("could not decode the texture %s (PNG or JPEG up to %d pixels a side)", real, TEX_SIDE);
}
static const char *setting(const char *query, const char *key, char *out, size_t n) { /* key=value&... */
  size_t k = strlen(key); *out = 0; for (const char *q = query; q && *q; q = strchr(q, '&'), q += q != NULL) if (!strncmp(q, key, k) && q[k] == '=') { snprintf(out, n, "%.*s", (int)strcspn(q + k + 1, "&"), q + k + 1); return out; }
  return NULL;
}
static bool character(const char *file, char *query, const char *real, const char *key, bool smooth, uint32_t *id) {
  char clip[256], v[PATH_MAX], json[PATH_MAX], voice[PATH_MAX] = ""; Rig *r = calloc(1, sizeof *r); r->speed = setting(query, "speed", v, sizeof v) ? strtof(v, NULL) : 1; r->offset = setting(query, "t", v, sizeof v) ? strtof(v, NULL) : 0; r->loop = !setting(query, "loop", v, sizeof v) || atoi(v);
  Asset a = {0}; const char *ext = strrchr(real, '.'); bool film = ext && !strcasecmp(ext, ".cfxdeform"), ok;
  if (film) {
    if ((ok = film_open(r, real))) {
      Geo *g = &asset_part(&a, "cloth")->g; g->nv = r->nv; g->nt = r->nt; g->v = calloc(g->nv, sizeof *g->v); g->t = calloc(g->nt, sizeof *g->t); film_pose(r, r->offset, g->v);
      for (uint32_t i = 0; i < g->nt; i++) memcpy(g->t[i].i, r->film + 64 + i * 12ull, 12);
      r->part = calloc(1, sizeof *r->part); r->npart = 1; r->part[0].n = r->nv;
    }
  } else { setting(query, "clip", clip, sizeof clip); ok = load_glb(real, &a, r, clip); }
  if (!ok) FAIL("could not load the character %s: %s", file, r->bad ? r->bad : "its rig is not valid"); else if (r->bad) a.lacks = r->bad;
  if (ok && setting(query, "audio", v, sizeof v) && !jailed(v, voice)) ok = false;
  if (ok && setting(query, "lipsync", v, sizeof v)) {
    if (!strcmp(v, "1") && *voice) { const char *dot = strrchr(voice, '.'); snprintf(json, sizeof json, "%.*s.curves.json", (int)(dot - voice), voice); if (dot && !access(json, R_OK)) snprintf(v, sizeof v, "%s", json); } /* voice.wav brings voice.curves.json */
    if (!strcmp(v, "1")) a.lacks = "lipsync from audio (run tools/lipsync.py voice.wav voice.curves.json)"; else if (strcmp(v, "0")) ok = jailed(v, json) && (rig_curves(r, json) || FAIL("%s is not a lipsync curve file", json)); }
  uint32_t kept = 0; for (uint32_t i = 0; ok && i < r->npart; i++) { RigPart *p = &r->part[i]; const Geo *g = &a.part[i].g; p->rest = malloc((g->nv + 1) * sizeof *p->rest); memcpy(p->rest, g->v, g->nv * sizeof *g->v); p->mesh = g->nt ? kept++ : UINT32_MAX; }
  if (!ok) { rig_free(r); for (uint32_t i = 0; i < a.n; i++) free(a.part[i].g.v), free(a.part[i].g.t); free(a.part); return false; }
  if (!new_shape(key, &a, smooth, id)) { rig_free(r); return false; }
  Shape *s = &shape[*id]; s->rig = r; snprintf(s->audio, sizeof s->audio, "%s", voice); for (uint32_t i = 0; i < s->n; i++) mesh[s->part[i].mesh].moves = true;
  return true;
}
static void pose_shape(Shape *s, double when) { /* its vertices in `all.v` at film time `when` */
  Rig *r = s->rig; if (!r || (r->ready && r->posed == when)) return;
  MeshVert **out = calloc(r->npart + 1, sizeof *out); for (uint32_t i = 0; i < r->npart; i++) if (r->part[i].mesh < s->n) out[i] = all.v + mesh[s->part[r->part[i].mesh].mesh].v0;
  rig_pose(r, when, out); free(out);
}
static bool file_shape(const char *path, bool smooth, uint32_t *id) {
  char file[PATH_MAX], real[PATH_MAX], key[PATH_MAX + 160]; snprintf(file, sizeof file, "%s", path); char *query = strchr(file, '?'); if (query) *query++ = 0;
  char *part = strrchr(file, '#'); if (part) *part++ = 0;
  if (!jailed(file, real)) return false;
  uint64_t len, sum = 0; if (!content_hash(real, &sum, &len)) return FAIL("cannot read %s", real);
  const char *type = strrchr(real, '.'); if (!query && type && !strcasecmp(type, ".cfxdeform")) query = file + strlen(file); /* always moves */
  if (query) { /* curves are read once, so their content counts too */
    char v[PATH_MAX], curves[PATH_MAX]; uint64_t cl, cs = 0; if (setting(query, "lipsync", v, sizeof v) && v[1] && jailed(v, curves) && !content_hash(curves, &cs, &cl)) return FAIL("cannot read %s", curves);
    snprintf(key, sizeof key, "rig %016llx %016llx %d %s", (unsigned long long)sum, (unsigned long long)cs, smooth, query); Shape *s = find_shape(key); if (s) { *id = (uint32_t)(s - shape); return true; }
    return character(file, query, real, key, smooth, id);
  }
  snprintf(key, sizeof key, "file %s %d %llu %016llx", part ? part : "", smooth, (unsigned long long)len, (unsigned long long)sum); Shape *s = find_shape(key); if (s) { *id = (uint32_t)(s - shape); return true; }
  Asset a = {0}; const char *dot = strrchr(real, '.'); bool glb = dot && !strcasecmp(dot, ".glb"); if (!(glb ? load_glb(real, &a, NULL, "") : dot && !strcasecmp(dot, ".obj") && load_obj(real, &a))) return FAIL("could not load mesh %s", real);
  if (part) for (uint32_t i = 0; i < a.n; i++) if (!part_match(a.part[i].name, part)) a.part[i].g.nt = 0;
  return new_shape(key, &a, smooth, id);
}

static bool take_geometry(const char *path, Take *t) { /* a .cgeo file, or boxes of each body's size */
  char real[PATH_MAX], key[80]; bool round = !strcmp(path, "domino_box"); t->boxes = round || !strcmp(path, "box");
  if (t->boxes) {
    float p[4] = {.024f, .008f, .048f, 0}; const float *h = t->body[0].half; if (h[0] > 0 && h[1] > 0 && h[2] > 0) memcpy(p, h, 12);
    memcpy(t->half, p, 12); if (round) p[3] = .14f * fminf(p[0], fminf(p[1], p[2]));
    return prim_shape(T_RBOX, p, false, &t->shape);
  }
  uint64_t n, len, sum; if (!jailed(path, real)) return false;
  if (!content_hash(real, &sum, &len)) return FAIL("cannot read %s", real);
  snprintf(key, sizeof key, "cgeo %llu %016llx", (unsigned long long)len, (unsigned long long)sum); Shape *s = find_shape(key); if (s) { t->shape = (uint32_t)(s - shape); return true; }
  Asset a = {0}; uint8_t *b = slurp(real, &n); const char *bad = b ? load_cgeo(b, n, &a) : "cannot be read"; free(b);
  if (bad) { for (uint32_t i = 0; i < a.n; i++) free(a.part[i].g.v), free(a.part[i].g.t); free(a.part); return FAIL("%s %s", real, bad); }
  return new_shape(key, &a, false, &t->shape);
}
static bool parse_take(char **t, int n) { /* take path F geometry G prim N [prims N,M] [start S] [speed K] [up y|z] [fallback F] [fallbackgeometry G] */
  if (ntake == TAKE_MAX) return FAIL("more than %d takes", TAKE_MAX);
  Take *k = &take_[ntake]; *k = (Take){.fd = -1, .speed = 1}; const char *file = NULL, *geometry = NULL, *spare = NULL, *spare_geometry = NULL, *prims = NULL, *bad; char real[PATH_MAX];
  for (int i = 1; i + 1 < n; i += 2) {
    const char *w = t[i], *v = t[i + 1];
    if (!strcmp(w, "path")) file = v; else if (!strcmp(w, "geometry")) geometry = v; else if (!strcmp(w, "fallback")) spare = v; else if (!strcmp(w, "fallbackgeometry")) spare_geometry = v; else if (!strcmp(w, "prims") || (!strcmp(w, "prim") && !prims)) prims = v;
    else if (!strcmp(w, "start")) k->start = strtof(v, NULL); else if (!strcmp(w, "speed")) k->speed = strtof(v, NULL); else if (!strcmp(w, "up")) k->y_up = *v == 'y'; else if (strcmp(w, "prim")) return FAIL("a take has no setting %s", w);
  }
  if (!file || !geometry || !prims || !(k->speed > 0)) return FAIL("a take needs path, geometry, prim and speed > 0");
  if (!jailed(file, real)) { if (!spare || !jailed(spare, real)) return false; if (spare_geometry) geometry = spare_geometry; }
  ntake++; if ((bad = take_open(real, k))) return FAIL("%s %s", real, bad);
  if (!take_geometry(geometry, k)) return false;
  for (uint32_t i = 0; i < k->h.bodies; i++) if (!k->boxes && k->body[i].part >= shape[k->shape].n) return FAIL("body %u of %s wants part %u of %u", i, real, k->body[i].part, shape[k->shape].n);
  for (const char *c = prims; *c && k->slots < TAKE_SLOTS;) {
    char *e; unsigned long id = strtoul(c, &e, 10); if (e == c || id >= nobj) return FAIL("a take names a missing object");
    Obj *o = &obj[id]; o->take = ntake; o->slot = k->slots++; o->shape = k->shape; c = *e == ',' ? e + 1 : e; if (c == e && *e) return FAIL("a take needs prims as N,M");
  }
  return true;
}
/* Body c of the take that object o dresses; false when it is hidden or wears another material. */
static bool body_at(const Obj *o, uint32_t c, const BodyPose **p, uint32_t *part, uint32_t *tint) {
  const Take *t = &take_[o->take - 1]; const TakeBody *b = &t->body[c]; if ((b->material < t->slots ? b->material : 0) != o->slot || !t->pose[c].visible) return false;
  *p = &t->pose[c]; *part = t->boxes ? 0 : b->part; *tint = b->color & 255 ? b->color : 0; return true;
}
static bool pose_takes(double when) { for (uint32_t i = 0; i < ntake; i++) if (!take_pose(&take_[i], when)) return FAIL("cannot read a frame of take %u", i); return true; }

/* The scene packer resolves the .cfx text; its words are documented in engine/src/scene/scene.clvr. */
static uint8_t *pack(const char *path, uint32_t w, uint32_t h, uint64_t *n) {
  char dir[PATH_MAX], file[PATH_MAX], ws[16], hs[16]; snprintf(dir, sizeof dir, "%s", path); snprintf(file, sizeof file, "%s", path); snprintf(ws, 16, "%u", w); snprintf(hs, 16, "%u", h);
  char *d = dirname(dir), *f = basename(file); const char *core = getenv("CFX_CORE_BIN"); if (!core) core = "out/cleverfx_core";
  char exe[PATH_MAX]; int fd[2]; if (!realpath(core, exe) || pipe(fd)) return FAIL("cannot run the scene packer %s", core), NULL;
  pid_t pid = fork();
  if (!pid) {
    dup2(fd[1], 1); close(fd[0]); close(fd[1]); if (chdir(d)) _exit(126);
    execl(exe, exe, "--scene", f, "--w", ws, "--h", hs, "--ris", "4", "--source-order", "--dump-gpu-scene", (char *)NULL); _exit(127);
  }
  close(fd[1]); size_t cap = SCENE_WORDS * 4 + 65536; uint8_t *b = malloc(cap); ssize_t r; *n = 0;
  while (pid > 0 && (r = read(fd[0], b + *n, cap - *n)) > 0) if ((*n += (uint64_t)r) == cap) b = realloc(b, cap *= 2);
  close(fd[0]); int status = 1; if (pid > 0) waitpid(pid, &status, 0);
  if (status || *n < SCENE_WORDS * 4 + 88) { free(b); return FAIL("the scene does not parse: %s", path), NULL; }
  return b;
}
/* Optics and names travel in the text beside the packed words. */
static int tokens(char *s, char **t, int max) {
  int n = 0;
  for (;;) {
    while (*s == ' ' || *s == '\t' || *s == '\r') s++;
    if (!*s || *s == '#' || n == max) return n;
    char *o = s; t[n++] = o;
    if (*s == '"') { for (s++; *s && *s != '"'; s++) *o++ = *s == '\\' && s[1] ? *++s : *s; if (*s) s++; }
    else { while (*s && !strchr(" \t\r#", *s)) *o++ = *s++; }
    bool end = !*s || *s == '#'; if (*s) s++;
    *o = 0; if (end) return n;
  }
}
static bool nums(char **t, int n, const char *key, float *out, int count) {
  for (int i = 1; i + count < n; i++) if (!strcmp(t[i], key)) { for (int k = 0; k < count; k++) out[k] = strtof(t[i + 1 + k], NULL); return true; }
  return false;
}
static bool has(char **t, int n, const char *key) { for (int i = 1; i < n; i++) if (!strcmp(t[i], key)) return true; return false; }
static cfx_tex hdri_tex; static char hdri_key[PATH_MAX + 64]; static float hdri_mean[3];
static bool load_hdri(const char *path) {
  char real[PATH_MAX], key[PATH_MAX + 64]; struct stat st; if (!jailed(path, real) || stat(real, &st)) return false;
  snprintf(key, sizeof key, "%s %lld %lld", real, (long long)st.st_size, (long long)st.st_mtime);
  if (strcmp(key, hdri_key)) {
    HdriImage im = {0}; FILE *f = fopen(real, "rb"); bool ok = f && hdri_read(f, &im); if (f) fclose(f);
    if (!ok) return FAIL("could not decode the HDRI %s", real);
    if (hdri_tex) cfx_hal_tex_destroy(hdri_tex);
    HAL(hdri_tex = cfx_hal_tex_create(dev, im.width, im.height, 1, CFX_FMT_RGBA32F, CFX_TEX_SAMPLED)); HAL(cfx_hal_tex_upload(hdri_tex, (uint8_t *)im.rgba, (uint64_t)im.width * im.height * 16));
    uint64_t a = im.height + 1, b = (uint64_t)im.height * (im.width + 1); float *cdf = malloc((a + b) * 4); memcpy(cdf, im.marginal, a * 4); memcpy(cdf + a, im.conditional, b * 4);
    ok = put(&T_cdf, cdf, (a + b) * 4); free(cdf); memcpy(hdri_mean, im.mean, 12); sky.hdriWidth = im.width; sky.hdriHeight = im.height; hdri_free(&im); if (!ok) return false;
    snprintf(hdri_key, sizeof hdri_key, "%s", key);
  }
  return true;
}
static const Puff PUFF = {.rise = .5f, .radius = 1.2f, .density = 1, .growth = 1.6f, .life = 3.5f};
static bool puff_table(const char *path, Volume *v) { /* a JSON list, or {"puffs" | "impacts": [..]}, of {pos, time, radius | impulse, density, growth, life, rise, drift} */
  char real[PATH_MAX]; const char *bad = NULL; if (!jailed(path, real)) return false;
  J *doc = json_object_from_file(real), *list = jget(doc, "puffs"); if (!list) list = jget(doc, "impacts"); if (!list) list = doc;
  if (!json_object_is_type(list, json_type_array)) bad = "it is not a list of puffs";
  for (int64_t i = 0; !bad && jat(list, i); i++) {
    J *e = jat(list, i); Puff f = PUFF; if (!jvec(e, "pos", f.pos, 3) && !jvec(e, "position", f.pos, 3) && !jvec(e, "world_pos", f.pos, 3)) continue;
    double hit = jnum(e, "impulse", jnum(e, "impulse_magnitude", -1)); f.time = (float)jnum(e, "time", jnum(e, "t", 0)); f.radius = fmaxf((float)jnum(e, "radius", hit > 0 ? .7 + .45 * log10(1 + hit / 400) : f.radius), .05f);
    f.density = (float)jnum(e, "density", f.density); f.growth = (float)jnum(e, "growth", f.growth); f.life = (float)jnum(e, "life", f.life); f.rise = (float)jnum(e, "rise", f.rise); jvec(e, "drift", f.drift, 2); bad = puff_add(v, f);
  }
  if (doc) json_object_put(doc);
  return !bad || FAIL("%s: %s", real, bad);
}
/* Pictures of the layer: premultiplied texels after the font atlas in one buffer, known by file and time. */
static uint32_t *ink; static uint64_t nink, natlas; static uint32_t font_head[4]; static bool ink_dirty; enum { INK_MAX = 16777216, PICTURES = 256 };
static struct Picture { char path[PATH_MAX]; struct timespec t; uint64_t at; uint32_t w, h; } picture[PICTURES]; static uint32_t npicture, named[PICTURES], nnamed;
static bool canvas_hex(const char *h); static bool picture_named(const char *path);
static bool parse_text(const char *path) {
  Volume *dust = NULL; float dust_res = 128; char *table = NULL;
  uint64_t len; char *text = (char *)slurp(path, &len), *t[512], hdr[PATH_MAX] = ""; if (!text) return FAIL("cannot read %s", path);
  uint32_t m = 0, o = 0, line = 0, hw = sky.hdriWidth, hh = sky.hdriHeight; bool ok = true; sky = (SkyUniforms){.hdriWidth = hw, .hdriHeight = hh, .hazeLimit = 450, .sunCos = 1};
  for (char *s = text, *end; ok && s; s = end) {
    if ((end = strchr(s, '\n'))) *end++ = 0;
    line++; if (!strncmp(s, "#@canvas2d ", 11)) { ok = canvas_hex(s + 11); continue; }
    if (!strncmp(s, "#@picture ", 10)) { ok = picture_named(s + 10); continue; }
    int n = tokens(s, t, 512); if (!n) continue;
    const char *k = t[0]; float v[3];
    static const char *const prims[] = {"sphere", "box", "rbox", "cyl", "torus", "rect", "plane", "arealight", "mesh"};
    for (int i = 0; i < 9; i++) if (!strcmp(k, prims[i]) && o < nobj) { float reach = -1; if (nums(t, n, "reach", &reach, 1) && reach >= 0) obj[o].reach = (uint32_t)reach + 1; nums(t, n, "smooth", &obj[o].smoothing, 1); obj[o++].line = line; }
    if (!strcmp(k, "arealight") || (!strcmp(k, "mesh") && !has(t, n, "mat"))) m++;
    else if (!strcmp(k, "material") && n > 2 && m < nmat) {
      Mat *q = &mat[m++]; snprintf(q->name, sizeof q->name, "%s", t[1]);
      nums(t, n, "filmnm", &q->g.filmNm, 1); nums(t, n, "filmior", &q->g.filmIor, 1); nums(t, n, "filmvar", &q->g.filmVar, 1); nums(t, n, "abbe", &q->g.abbe, 1); q->fx = q->g.abbe > 0;
      OpticsGpu *x = &q->q; *x = (OpticsGpu){.scale = 1, .axis = {0, 0, 1}, .sheenRough = .5f, .sheenCol = {1, 1, 1}, .mfp = {1, 1, 1}}; float ss = 1;
      if (nums(t, n, "pattern", v, 1)) x->pattern = (uint32_t)v[0];
      if (q->g.kind == 3) nums(t, n, "coatfacing", &q->g.aux[0], 1);
      if (q->g.kind == 2) nums(t, n, "clear", &q->g.strength, 1);
      if (q->g.kind == 4) for (int i = 3; i < n; i++) if (!strcmp(t[i], "oneside")) q->g.strength = 1;
      nums(t, n, "patscale", &x->scale, 1); float edge = 1; if ((q->g.kind == 1 || q->g.kind == 3) && nums(t, n, "edge", &edge, 1)) q->g.bumpScale = 1 - fminf(fmaxf(edge, 0), 1); x->hasCol2 = nums(t, n, "patcol2", x->col2, 3); nums(t, n, "wetness", &x->wetness, 1); nums(t, n, "aniso", &x->aniso, 1); if (has(t, n, "beckmann")) x->aniso = -1; nums(t, n, "anisorot", &x->anisoRot, 1); nums(t, n, "anisoaxis", x->axis, 3); norm3(x->axis);
      for (int i = 1; i + 1 < n; i++) if (!strcmp(t[i], "anisomode")) x->anisoCircular = !strcmp(t[i + 1], "circular");
      nums(t, n, "sheen", &x->sheen, 1); nums(t, n, "sheencol", x->sheenCol, 3); nums(t, n, "sheenrough", &x->sheenRough, 1); nums(t, n, "subsurface", &x->sss, 1); nums(t, n, "sssradius", x->mfp, 3); nums(t, n, "sssscale", &ss, 1); nums(t, n, "sssaniso", &x->sssAniso, 1); for (int i = 0; i < 3; i++) x->mfp[i] *= ss;
      if (x->pattern || x->wetness > 0) q->g.flags |= M_SURFACE;
      if (x->aniso != 0 || x->sheen > 0 || x->sss > 0) q->g.flags |= M_OPENPBR;
      for (int i = 3; ok && i + 1 < n; i++) {
        if (!strcmp(t[i], "albedomap")) ok = texture_file(t[++i], TEX_COLOR, &q->maps.color); else if (!strcmp(t[i], "normalmap")) ok = texture_file(t[++i], TEX_DATA, &q->maps.normal);
        else if (!strcmp(t[i], "roughmap")) ok = texture_file(t[++i], TEX_ROUGH_RED, &q->maps.rough);
      }
      float tri = 0; nums(t, n, "texscale", &q->g.texScale, 1); nums(t, n, "triplanar", &tri, 1); q->triplanar = tri != 0; if (!(q->g.texScale > 0)) ok = FAIL("texscale must be positive");
    } else if (!strcmp(k, "bounces")) { nums(t, n, "direct", &base.clampDirect, 1);
    } else if (!strcmp(k, "sunsky")) {
      float d[3] = {-0.45f, 0.62f, 0.64f}, r = 0.015f, c[3] = {1, 0.98f, 0.94f}; sky.solarExposure = 1; sky.turbidity = 2.5f; sky.clouds = 0.35f;
      nums(t, n, "sundir", d, 3); nums(t, n, "suncolor", c, 3); nums(t, n, "sunradius", &r, 1); nums(t, n, "turbidity", &sky.turbidity, 1); nums(t, n, "clouds", &sky.clouds, 1); nums(t, n, "exposure", &sky.solarExposure, 1);
      norm3(d); memcpy(sky.sun, d, 12); memcpy(sky.solar, c, 12); sky.sunCos = cosf(r); if (sky.solarExposure > 0) sky.flags |= 1;
    } else if (!strcmp(k, "haze")) {
      sky.haze[0] = sky.haze[1] = sky.haze[2] = 1; sky.hazeDensity = 0.004f; sky.hazeFalloff = 0.08f; sky.sunScatter = 0.6f; sky.hazeTintOn = nums(t, n, "color", sky.haze, 3);
      nums(t, n, "density", &sky.hazeDensity, 1); nums(t, n, "heightfalloff", &sky.hazeFalloff, 1); nums(t, n, "sunscatter", &sky.sunScatter, 1); if (sky.hazeDensity > 0) sky.flags |= 4;
    } else if (!strcmp(k, "hdri")) {
      sky.hdriStrength = 1; sky.hdriRot = 0; nums(t, n, "rot", &sky.hdriRot, 1); nums(t, n, "strength", &sky.hdriStrength, 1); for (int i = 1; i + 1 < n; i++) if (!strcmp(t[i], "path")) snprintf(hdr, sizeof hdr, "%s", t[i + 1]);
    } else if (!strcmp(k, "volume")) {
      if (nvolume == VOL_MAX) { ok = FAIL("more than %d volumes", VOL_MAX); break; }
      Volume *v = &volume[nvolume]; *v = (Volume){.fd = -1, .density = 1, .albedo = {.78f, .7f, .6f}, .g = .55f, .speed = 1}; const char *file = NULL, *spare = NULL, *up = NULL, *bad = NULL; char real[PATH_MAX];
      for (int i = 1; i + 1 < n; i++) if (!strcmp(t[i], "path")) file = t[++i]; else if (!strcmp(t[i], "fallback")) spare = t[++i]; else if (!strcmp(t[i], "up")) up = t[++i];
      nums(t, n, "density", &v->density, 1); nums(t, n, "albedo", v->albedo, 3); nums(t, n, "g", &v->g, 1); nums(t, n, "pos", v->pos, 3); nums(t, n, "start", &v->start, 1); nums(t, n, "speed", &v->speed, 1);
      if (!file || v->density < 0 || !(fabsf(v->g) < .99f) || !(v->speed > 0)) { ok = FAIL("a volume needs path, density >= 0, g in (-0.99, 0.99) and speed > 0"); break; }
      if (!jailed(file, real) && !(spare && jailed(spare, real))) { ok = false; break; }
      if ((bad = volume_open(real, v))) { ok = FAIL("%s %s", real, bad); break; }
      v->z_up = up ? *up == 'z' : (v->h.flags & 4) != 0; nvolume++; voxels_dirty = true;
    } else if (!strcmp(k, "dustpuffs") || !strcmp(k, "dustpuff")) { /* one field: its settings, or a puff of it */
      if (!dust) { if (nvolume == VOL_MAX) { ok = FAIL("more than %d volumes", VOL_MAX); break; } dust = &volume[nvolume++]; *dust = (Volume){.fd = -1, .density = 1, .albedo = {.78f, .7f, .6f}, .g = .55f, .freq = 1.1f}; voxels_dirty = true; }
      const char *bad = NULL;
      if (!strcmp(k, "dustpuffs")) {
        nums(t, n, "density", &dust->density, 1); nums(t, n, "albedo", dust->albedo, 3); nums(t, n, "g", &dust->g, 1); nums(t, n, "freq", &dust->freq, 1); nums(t, n, "res", &dust_res, 1);
        for (int i = 1; ok && i + 1 < n; i++) if (!strcmp(t[i], "path")) table = strdup(t[i + 1]);
        if (dust->density < 0 || !(fabsf(dust->g) < .99f) || !(dust_res >= 16 && dust_res <= 256)) bad = "dustpuffs needs density >= 0, g in (-0.99, 0.99) and res 16 to 256";
      } else {
        Puff f = PUFF; nums(t, n, "time", &f.time, 1); nums(t, n, "radius", &f.radius, 1); nums(t, n, "density", &f.density, 1); nums(t, n, "growth", &f.growth, 1); nums(t, n, "life", &f.life, 1); nums(t, n, "rise", &f.rise, 1); nums(t, n, "drift", f.drift, 2);
        bad = nums(t, n, "pos", f.pos, 3) ? puff_add(dust, f) : "a dust puff needs pos";
      }
      if (bad) { ok = FAIL("%s", bad); break; }
    }
    if (!strcmp(k, "take")) ok = parse_take(t, n); else if (!strcmp(k, "overlay")) { J *o = overlay_item(t, n); if (o) json_object_array_add(overlays, o); else ok = FAIL("overlay needs text, badge, bar or panel"); }
  }
  if (*hdr && sky.hdriStrength > 0 && (ok = load_hdri(hdr))) { sky.flags |= 2; for (int i = 0; i < 3; i++) sky.env[i] = hdri_mean[i] * sky.hdriStrength; }
  if (ok && table) ok = puff_table(table, dust);
  if (ok && dust) { if (dust->npuff) puff_grid(dust, (uint32_t)dust_res); else ok = FAIL("dustpuffs has no puffs"); }
  free(table); free(text); return ok;
}
static void ortho(const float *w, float *u, float *v) { float t[3] = {0, 0, 1}; if (fabsf(w[2]) >= 0.9f) t[0] = 1, t[2] = 0; cross(u, t, w); norm3(u); cross(v, w, u); }
static void columns(float *l, const float *a, const float *b, const float *c) { memcpy(l, a, 12); memcpy(l + 3, b, 12); memcpy(l + 6, c, 12); }

/* Runs `cleverfx export SCENE`, which prints the directory holding scene.cfx and stream.jsonl. */
static bool export_scene(const char *scene, char *out) {
  const char *cli = getenv("CFX_LAUNCHER"); if (!cli) return FAIL("CleverLang scenes need the cleverfx command (cleverfx live)");
  int fd[2]; char text[4096]; size_t n = 0; ssize_t r; int status = 1; if (pipe(fd)) return FAIL("cannot start %s", cli);
  pid_t pid = fork(); if (!pid) { dup2(fd[1], 1); dup2(fd[1], 2); close(fd[0]); close(fd[1]); execl(cli, cli, "export", scene, (char *)NULL); _exit(127); }
  close(fd[1]); while ((r = read(fd[0], text + n, sizeof text - 1 - n)) > 0) n += (size_t)r;
  char sink[512]; while (read(fd[0], sink, sizeof sink) > 0) {}
  close(fd[0]); if (pid > 0) waitpid(pid, &status, 0);
  text[n] = 0; while (n && text[n - 1] == '\n') text[--n] = 0;
  if (status) return FAIL("%.900s", n ? text : "could not compile the scene");
  char *last = strrchr(text, '\n'); snprintf(out, PATH_MAX, "%s", last ? last + 1 : text); return true;
}
static char stream_path[PATH_MAX]; static bool animated; static double film; /* seconds, 0 when the scene does not move */
static double stream_length(const char *path) { /* the time of its last record, one frame on */
  FILE *f = fopen(path, "r"); char *line = NULL; size_t cap = 0; double a = 0, b = 0; uint32_t n = 0; if (!f) return 0;
  while (getline(&line, &cap, f) > 0) { const char *t = strstr(line, "\"time\":"); a = b; b = t ? atof(t + 7) : b + 1 / 24.; n++; }
  free(line); fclose(f); return n > 1 ? 2 * b - a : 0;
}
static bool load_scene(const char *path, const char *assets) {
  char real[PATH_MAX], dir[PATH_MAX], source[PATH_MAX], home[PATH_MAX] = ""; work_dir[0] = 0; if (!realpath(path, real)) return FAIL("no such scene: %s", path);
  struct stat st; const char *dot = strrchr(real, '.'); snprintf(source, sizeof source, "%s", real);
  if (!stat(real, &st) && (S_ISDIR(st.st_mode) || (dot && !strcmp(dot, ".clvr")))) {
    if (S_ISDIR(st.st_mode)) snprintf(home, sizeof home, "%s", real);
    else { char t[PATH_MAX]; snprintf(t, sizeof t, "%s", real); snprintf(home, sizeof home, "%s", dirname(t)); char *b = strrchr(home, '/'); if (b && !strcmp(b, "/src")) *b = 0; }
    if (!export_scene(real, dir)) return false;
    snprintf(work_dir, sizeof work_dir, "%s", dir); if (snprintf(real, sizeof real, "%s/scene.cfx", dir) >= PATH_MAX) return FAIL("path too long");
    if (!assets || !*assets) assets = home;
  }
  uint64_t n; uint8_t *b = pack(real, 1920, 1080, &n); if (!b) return false;
  const uint32_t *sc = (uint32_t *)b; const float *fw = (float *)b; const char *paths = (char *)b + SCENE_WORDS * 4 + 88, *stop = (char *)b + n;
  char **asset = NULL; uint32_t nasset = 0, casset = 0;
  for (const char *s = paths; s < stop;) for (int i = 0; i < 4 && s < stop; i++) { if (!i) asset = grow(asset, &casset, (uint64_t)nasset + 1, sizeof *asset), asset[nasset++] = (char *)s; s += strnlen(s, (size_t)(stop - s)) + 1; }
  snprintf(scene_path, sizeof scene_path, "%s", source); snprintf(dir, sizeof dir, "%s", real); snprintf(asset_dir, sizeof asset_dir, "%s", assets && *assets ? assets : dirname(dir));
  snprintf(dir, sizeof dir, "%s", real); if (snprintf(stream_path, sizeof stream_path, "%s/stream.jsonl", dirname(dir)) >= PATH_MAX) stream_path[0] = 0; struct stat ss; animated = !stat(stream_path, &ss) && ss.st_size > 0; film = animated ? stream_length(stream_path) : 0; if (overlays) json_object_put(overlays); overlays = json_object_new_array();
  for (uint32_t i = 0; i < nvolume; i++) { if (volume[i].fd >= 0) close(volume[i].fd); free(volume[i].puff); volume[i].puff = NULL; }
  for (uint32_t i = 0; i < ntake; i++) take_close(&take_[i]);
  nvolume = ntake = 0; ncanvas = 0; nnamed = 0; if (nink > INK_MAX / 2) nink = natlas, npicture = 0; voxels_dirty = true; new_scene = true; missing[0] = 0; nobj = sc[0]; nlight = sc[1]; nmat = sc[2]; bool ok = true;
  if (nmat > MAX_MAT / 2 || nlight > MAX_LIGHT) { free(asset); free(b); return FAIL("%u materials and %u lights exceed %d and %d", nmat, nlight, MAX_MAT / 2, MAX_LIGHT); }
  free(obj); free(mat); free(mat0); obj = calloc(nobj + 1, sizeof *obj); mat = calloc(MAX_MAT, sizeof *mat); mat0 = calloc(MAX_MAT, sizeof *mat0);
  for (uint32_t i = 0; i < nmat; i++) {
    const uint32_t *w = sc + sc[5] + i * 12; const float *f = (const float *)w; MaterialGpu g = {.kind = w[0], .rough = f[4], .ior = f[8], .strength = f[9], .metallic = 0, .texScale = 1, .normalScale = 1, .emitScale = 1};
    memcpy(g.col, f + 1, 12); memcpy(g.aux, f + 5, 12);
    if (g.kind == 2) { g.strength = 0; g.waveAmp = f[9]; g.waveScale = f[10]; g.flowSpeed = f[11]; } else if (g.kind == 6 || g.kind == 8 || g.kind == 11) { g.bumpAmp = f[10]; g.bumpScale = f[11]; } else g.coatRough = f[10];
    mat[i].g = g;
  }
  for (uint32_t i = 0; ok && i < nobj; i++) {
    const uint32_t *w = sc + 64 + i * 20; const float *p = (const float *)w + 4; Obj *o = &obj[i]; bool flip = w[2] & F_FLIP; static const float X[3] = {1, 0, 0}, Y[3] = {0, 1, 0}, Z[3] = {0, 0, 1};
    *o = (Obj){.type = w[0], .mat = w[1], .flags = w[2], .light = w[3] < nlight ? w[3] : 0xffffff, .local = {1, 0, 0, 0, 1, 0, 0, 0, 1}, .pose = {.scale = {1, 1, 1}, .visible = true}}; memcpy(o->origin, p, 12);
    if (o->flags & F_RIB) o->rib = p[7];
    if (o->type == T_SPHERE) { o->local[0] = o->local[4] = o->local[8] = p[3]; ok = prim_shape(T_SPHERE, NULL, flip, &o->shape); }
    else if (o->type == T_BOX) { for (int k = 0; k < 3; k++) o->origin[k] = (p[k] + p[3 + k]) * .5f, o->local[k * 4] = fmaxf((p[3 + k] - p[k]) * .5f, 1e-6f); ok = prim_shape(T_BOX, NULL, flip, &o->shape); }
    else if (o->type == T_RBOX) ok = prim_shape(T_RBOX, p + 3, flip, &o->shape);
    else if (o->type == T_CYL) {
      float a[3], u[3], v[3]; for (int k = 0; k < 3; k++) a[k] = p[3 + k] - p[k], o->origin[k] = (p[k] + p[3 + k]) * .5f;
      float l = norm3(a); ortho(l > 0 ? a : Z, u, v); for (int k = 0; k < 3; k++) u[k] *= p[6], v[k] *= p[6], a[k] = (l > 0 ? a[k] : Z[k]) * fmaxf(l, 1e-6f);
      columns(o->local, u, v, a); ok = prim_shape(T_CYL, NULL, flip, &o->shape);
    } else if (o->type == T_TORUS) { if (w[7] == 0) columns(o->local, Y, Z, X); else if (w[7] == 1) columns(o->local, Z, X, Y); ok = prim_shape(T_TORUS, p + 4, flip, &o->shape); }
    else if (o->type == T_PLANE || o->type == T_RECT) {
      float a[3], u[3], v[3]; if (o->type == T_PLANE) { memcpy(a, p, 12); norm3(a); for (int k = 0; k < 3; k++) o->origin[k] = -a[k] * p[3]; ortho(a, u, v); for (int k = 0; k < 3; k++) u[k] *= 500, v[k] *= 500; }
      else { memcpy(u, p + 3, 12); memcpy(v, p + 6, 12); cross(a, u, v); if (norm3(a) == 0) memcpy(a, Z, 12); }
      columns(o->local, u, v, a); ok = prim_shape(o->type, NULL, flip, &o->shape);
    } else if (o->type == T_MESH) {
      uint32_t a = (uint32_t)p[9]; memcpy(o->pose.rot, p + 3, 12); memcpy(o->pose.scale, p + 6, 12);
      o->smooth = p[10] != 0; const char *g = a < nasset ? asset[a] : "", *dot = strrchr(g, '.'); bool body = !strcmp(g, "box") || !strcmp(g, "domino_box") || (dot && !strcasecmp(dot, ".cgeo")); /* a take brings its shape */
      if (a >= nasset) ok = FAIL("missing mesh asset"); else if (body) o->take = UINT32_MAX, ok = prim_shape(T_BOX, NULL, false, &o->shape); else ok = file_shape(g, o->smooth, &o->shape);
      if (ok && shape[o->shape].lacks) note(shape[o->shape].lacks);
      const char *f[4]; f[0] = ok ? asset[a] : ""; for (int k = 1; ok && k < 4; k++) { f[k] = f[k - 1] + strnlen(f[k - 1], (size_t)(stop - f[k - 1])) + 1; if (f[k] >= stop) ok = FAIL("missing texture path"); }
      ok = ok && (!*f[1] || texture_file(f[1], TEX_COLOR, &o->maps.color)) && (!*f[2] || texture_file(f[2], TEX_DATA, &o->maps.normal)) && (!*f[3] || texture_file(f[3], TEX_ROUGH_RED, &o->maps.rough));
    } else ok = FAIL("unknown primitive type %u", o->type);
    o->pose0 = o->was = o->pose;
  }
  for (uint32_t i = 0; ok && i < nlight; i++) {
    const uint32_t *w = sc + sc[4] + i * 20; const float *f = (const float *)w; LightGpu *l = &light0[i]; *l = (LightGpu){.kind = w[0], .primitive = w[1]}; memcpy(l->rad, f + 2, 12); if (!l->kind && f[13] > 0) memcpy(l->n, f + 9, 12), l->u[0] = f[12], l->u[1] = f[13]; /* a spot */
  }
  const float *c = fw + SCENE_WORDS; view0 = (View){.lens = c[6], .shift = {fw[57], fw[58]}, .aspect = fw[59], .roll = fw[62], .lensR = fw[20], .focus = fw[21]}; memcpy(view0.pos, c, 12); memcpy(view0.target, c + 3, 12);
  base = (FrameUniforms){.seed = 0, .maxDepth = sc[33], .rrDepth = sc[35], .lightCount = nlight, .maxDiffuse = sc[30], .maxGlossy = sc[31], .maxTransmit = sc[32], .risCandidates = sc[56], .clampLimit = fw[34], .rayOffset = 1e-4f, .exposure = 1};
  static cfx_tex bn; if (ok && !bn) {
    uint8_t px[32 * 32 * 4]; for (int i = 0; i < 1024; i++) { uint32_t q = sc[63488 + i / 2] >> ((i & 1) * 16); px[i * 4] = (uint8_t)q; px[i * 4 + 1] = (uint8_t)(q >> 8); px[i * 4 + 2] = 0; px[i * 4 + 3] = 255; }
    if (!(bn = cfx_hal_tex_create(dev, 32, 32, 1, CFX_FMT_RGBA8, CFX_TEX_SAMPLED)) || !cfx_hal_tex_upload(bn, px, sizeof px)) ok = hal_fail("blue noise"); else ok = bind("blueNoise", bn);
  }
  ok = ok && parse_text(real); for (uint32_t i = 0; ok && i < nobj; i++) if (obj[i].take == UINT32_MAX) ok = FAIL("object %u has simulation geometry but no take", i);
  memcpy(sky.zenith, fw + 24, 12); memcpy(sky.nadir, fw + 27, 12);
  if (ok && !hdri_tex) { float z[4] = {0}; if (!(hdri_tex = cfx_hal_tex_create(dev, 1, 1, 1, CFX_FMT_RGBA32F, CFX_TEX_SAMPLED)) || !cfx_hal_tex_upload(hdri_tex, (uint8_t *)z, 16)) ok = hal_fail("sky texture"); else ok = put(&T_cdf, z, 16); }
  ok = ok && bind("hdri", hdri_tex) && put(&T_sky, &sky, sizeof sky);
  free(asset); free(b); memcpy(mat0, mat, MAX_MAT * sizeof *mat); nmat0 = nmat; stale = true; if (!ok) nobj = 0;
  return ok;
}

/* ---- instances ---- */
static void rotation(const float *e, float r[3][3]) { /* columns of Rz Ry Rx */
  float a = sinf(e[0]), A = cosf(e[0]), b = sinf(e[1]), B = cosf(e[1]), c = sinf(e[2]), C = cosf(e[2]);
  float m[3][3] = {{B * C, B * c, -b}, {a * b * C - A * c, a * b * c + A * C, a * B}, {A * b * C + a * c, A * b * c - a * C, A * B}}; memcpy(r, m, 36);
}
static void place(const Obj *o, const Pose *p, float M[3][3], float *t) { /* unit shape to world */
  float R[3][3]; rotation(p->rot, R);
  for (int a = 0; a < 3; a++) { t[a] = o->origin[a] + p->pos[a]; for (int q = 0; q < 3; q++) { M[q][a] = 0; for (int z = 0; z < 3; z++) M[q][a] += R[z][a] * p->scale[z] * o->local[q * 3 + z]; } }
}
static float shutter_time = 1; /* 0 the previous pose, 1 the current one */
/* Direct sampling pays off for small emissive objects; a dense emitter is found by its own rays anyway. */
enum { TREE_OBJ_TRIS = 4096, TREE_MAX = 524288 };
/* What photons need to find the glass: the emitters flagged `caustics` by power, and spheres around the
   glass by the solid angle those emitters see. Scenes it cannot cover leave caustics to the camera paths. */
static bool caustics(const InstanceShade *is, const cfx_instance *ins, uint32_t n, const MaterialGpu *gm, const LightGpu *L) {
  enum { LIGHTS = 8, BALLS = 16 }; static struct { float x, y, z, a, cdf; uint32_t n, m, pad; } q[1 + LIGHTS + BALLS]; memset(q, 0, sizeof q); q[0].a = .1f;
  float power[LIGHTS], sum = 0, best[BALLS]; const char *off = getenv("CFXR_CAUSTIC"); /* 0: leave them to the camera paths, for checks */ bool can = !(off && *off == '0') && !nvolume && !(feats & 262144) && (feats & 16), any = false;
  for (uint32_t i = 0; i < nobj; i++) {
    const Obj *o = &obj[i]; if (!(o->flags & F_CAUSTIC) || !o->pose.visible) continue;
    any = true; const LightGpu *l = o->light < nlight ? &L[o->light] : NULL; if (!l || !(l->power > 0) || q[0].n == LIGHTS) { can = false; continue; }
    power[q[0].n] = l->power * (l->kind == 0 ? 4 : l->kind == 1 ? 2 : 1); sum += power[q[0].n]; q[1 + q[0].n++].n = o->light;
  }
  if (any && !can && (feats & 16)) note("light-traced caustics here (camera paths find them, slowly)");
  if (!any || !can) return put(&T_pho, q, sizeof q);
  float at = 0; for (uint32_t i = 0; i < q[0].n; i++) at += power[i] / sum, q[1 + i].cdf = at;
  q[q[0].n].cdf = 1;
  for (uint32_t i = 0; i < n; i++) {
    if (gm[is[i].materialId].kind != 2 || ins[i].key0[11] == -1e6f) continue;
    Mesh *m = NULL; for (uint32_t k = 0; k < nmesh && !m; k++) if (mesh[k].blas == ins[i].blas) m = &mesh[k];
    if (!m || !m->nv) continue;
    if (m->moves || !(m->ball[3] > 0)) { /* around the bounding box of its vertices */
      float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY}, far = 0;
      for (uint32_t k = 0; k < m->nv; k++) for (int a = 0; a < 3; a++) { float v = all.v[m->v0 + k].p[a]; lo[a] = fminf(lo[a], v); hi[a] = fmaxf(hi[a], v); }
      for (int a = 0; a < 3; a++) m->ball[a] = (lo[a] + hi[a]) / 2;
      for (uint32_t k = 0; k < m->nv; k++) { float d = 0; for (int a = 0; a < 3; a++) { float x = all.v[m->v0 + k].p[a] - m->ball[a]; d += x * x; } far = fmaxf(far, d); }
      m->ball[3] = sqrtf(far);
    }
    const float *T = ins[i].key0; float c[3], size = 0, w = 0; for (int a = 0; a < 3; a++) { c[a] = dot3(T + a * 4, m->ball) + T[a * 4 + 3]; size += T[a] * T[a] + T[a + 4] * T[a + 4] + T[a + 8] * T[a + 8]; }
    float even = 0; for (int a = 0; a < 3; a++) even = fmaxf(even, T[a] * T[a] + T[a + 4] * T[a + 4] + T[a + 8] * T[a + 8]);
    float radius = m->ball[3] * sqrtf(size > 2.999f * even ? even : size) * 1.001f + 1e-4f; /* an uneven scale is bounded by its norm */
    for (uint32_t k = 0; k < q[0].n; k++) { const float *p = L[q[1 + k].n].c; float d2 = 0; for (int a = 0; a < 3; a++) d2 += (c[a] - p[a]) * (c[a] - p[a]); w += power[k] / sum * (1 - (d2 > radius * radius ? sqrtf(1 - radius * radius / d2) : -1)); }
    uint32_t k = q[0].m < BALLS ? q[0].m++ : BALLS; if (k == BALLS) { if (w <= best[BALLS - 1]) continue; k--; }
    for (; k && best[k - 1] < w; k--) best[k] = best[k - 1], q[9 + k] = q[8 + k];
    best[k] = w; q[9 + k].x = c[0]; q[9 + k].y = c[1]; q[9 + k].z = c[2]; q[9 + k].a = radius;
  }
  if (!q[0].m) return put(&T_pho, q, sizeof q);
  sum = at = 0; for (uint32_t i = 0; i < q[0].m; i++) sum += best[i];
  for (uint32_t i = 0; i < q[0].m; i++) at += best[i] / sum, q[9 + i].cdf = at;
  q[8 + q[0].m].cdf = 1; feats |= FE_CAUSTIC; return put(&T_pho, q, sizeof q);
}
static bool refresh(cfx_cmd c, cfx_tlas *old) { /* tables and TLAS from objects, materials and lights */
  static uint32_t cap; static InstanceShade *is; static HwRtInstance *xf; static cfx_instance *ins; uint32_t n = 0, extra = nmat; LightGpu L[MAX_LIGHT] = {0}; static MaterialGpu gm[MAX_MAT]; static OpticsGpu gq[MAX_MAT];
  uint64_t need = 1 + nvolume; for (uint32_t i = 0; i < nobj; i++) need += obj[i].take ? (obj[i].slot ? 0 : take_[obj[i].take - 1].h.bodies) : shape[obj[i].shape].n;
  if (need > MAX_INST) return FAIL("%llu instances exceed %d", (unsigned long long)need, MAX_INST);
  if (need > cap) { cap = (uint32_t)need * 2; is = realloc(is, cap * sizeof *is); xf = realloc(xf, cap * sizeof *xf); ins = realloc(ins, cap * sizeof *ins); }
  for (uint32_t i = 0; i < nmat; i++) gm[i] = mat[i].g, gq[i] = mat[i].q;
  double when = base.animTime - frame_dt * (1 - shutter_time); if (!pose_takes(when)) return false;
  for (uint32_t i = 0; i < nobj; i++) { /* characters: new vertices, and structures refitted to them */
    Shape *s = &shape[obj[i].shape]; if (!s->rig || (s->fits && s->fitted == when)) continue;
    pose_shape(s, when); s->fitted = when; s->fits = true;
    for (uint32_t p = 0; p < s->n; p++) {
      const Mesh *m = &mesh[s->part[p].mesh]; float *x = cfx_hal_buffer_map(m->pos); for (uint32_t k = 0; k < m->nv; k++) memcpy(x + k * 3, all.v[m->v0 + k].p, 12);
      patch(&T_vert, (uint64_t)m->v0 * sizeof *all.v, all.v + m->v0, (uint64_t)m->nv * sizeof *all.v); HAL(cfx_hal_blas_refit(c, m->blas));
    }
  }
  glass_seen = 0; static LightTree lt; if (new_scene) lt.built = 0, new_scene = false; lt.n = 0; use_tree = nlight > 16; for (uint32_t i = 0; i < nlight; i++) lt_light(&lt, &L[i], i); /* rewritten below, once the lights are placed */
  for (uint32_t i = 0; i < nobj; i++) {
    const Obj *o = &obj[i]; const Shape *s = &shape[o->shape]; float M[3][3], t[3], k[3][3]; place(o, &o->pose, M, t);
   for (uint32_t c = 0, copies = o->take ? take_[o->take - 1].h.bodies : 1; c < copies; c++) {
    uint32_t part = 0, tint = 0; const BodyPose *body = NULL; if (o->take) { if (!body_at(o, c, &body, &part, &tint)) continue; memcpy(M, body->M, 36); memcpy(t, body->t, 12); }
    if (!body && shutter_time < 1 && o->was.visible && memcmp(&o->was, &o->pose, sizeof o->was)) { /* matrices blend linearly, as hardware motion does */
      float W[3][3], w[3]; place(o, &o->was, W, w); for (int a = 0; a < 3; a++) { t[a] = w[a] + (t[a] - w[a]) * shutter_time; for (int q = 0; q < 3; q++) M[q][a] = W[q][a] + (M[q][a] - W[q][a]) * shutter_time; }
    }
    cross(k[0], M[1], M[2]); cross(k[1], M[2], M[0]); cross(k[2], M[0], M[1]); float det = dot3(M[0], k[0]); bool shown = o->pose.visible && fabsf(det) > 1e-30f; if (!shown) det = 1;
    if (o->light < nlight) {
      LightGpu l = light0[o->light]; float lum = .2126f * l.rad[0] + .7152f * l.rad[1] + .0722f * l.rad[2]; memcpy(l.c, t, 12); l.primitive = i; l.flags = (o->flags & F_CAUSTIC ? 1 : 0) | (o->flags & F_NOCAM ? 2 : 0) | (o->flags & F_UNSHADOWED ? 4 : 0) | (o->flags & F_SOFT ? 8 : 0); l.reach = o->reach; l.smooth = o->smoothing;
      if (l.kind == 0) { l.radius = l.boundR = sqrtf(dot3(M[0], M[0])); l.power = lum * l.radius * l.radius * 3.14159265f; if (l.u[1] > 0) { float a[3]; for (int z = 0; z < 3; z++) a[z] = (M[0][z] * l.n[0] + M[1][z] * l.n[1] + M[2][z] * l.n[2]) / o->local[0]; memcpy(l.n, a, 12); norm3(l.n); l.power *= .5f - .5f * l.u[0]; } }
      else { memcpy(l.u, M[0], 12); memcpy(l.v, M[1], 12); cross(l.n, l.u, l.v); float area = 4 * norm3(l.n); l.invArea = area > 0 ? 1 / area : 0; l.power = lum * area; l.boundR = sqrtf(dot3(l.u, l.u)) + sqrtf(dot3(l.v, l.v)); }
      float s0 = dot3(M[0], M[0]), s1 = dot3(M[1], M[1]), s2 = dot3(M[2], M[2]);
      if (!shown || (l.kind == 0 && fmaxf(fabsf(s0 - s1), fabsf(s0 - s2)) > 1e-3f * s0)) l.power = 0; /* an ellipsoid is only found by its own rays */
      L[o->light] = l;
    }
    for (uint32_t p = part; p < (body ? part + 1 : s->n); p++, n++) {
      const PartRef *q = &s->part[p]; const Mesh *m = &mesh[q->mesh]; uint32_t mi = o->mat < nmat ? o->mat : 0; MaterialGpu g = gm[mi]; OpticsGpu x4 = gq[mi]; if (o->rib > 0) x4.rib = o->rib, g.flags |= M_SURFACE;
      g.flags |= o->flags & (F_NOREFL | F_CAUSTIC);
      for (int z = 0; z < 3; z++) g.col[z] *= q->col[z];
      g.rough = fminf(fmaxf(g.rough * q->rough, 0), 1); if (q->metal >= 0 && (g.kind == 0 || g.kind == 1 || g.kind == 3)) { /* plastic that stays plastic keeps its other lobes */
        const Maps *w = &q->maps; if (g.kind != 3) g.strength = 0, g.ior = 1.5f;
        if (g.kind != 3 || q->metal > 0 || w->alpha || w->opacity < 1 || w->glow[0] + w->glow[1] + w->glow[2] > 0) g.kind = 7, g.metallic = q->metal;
      }
      { /* maps: the mesh statement's, else the material's, and the asset's own where neither has one */
        const Mat *own = &mat[mi]; const Maps *top = o->maps.color || o->maps.normal || o->maps.rough ? &o->maps : &own->maps; bool red = top->rough != 0;
        x4.texColor = top->color ? top->color : q->maps.color; x4.texNormal = top->normal ? top->normal : q->maps.normal; x4.texRough = top->rough ? top->rough : q->maps.rough;
        if (x4.texColor || x4.texNormal || x4.texRough) {
          g.texMode = 1u | (red ? 8 : 0) | (own->triplanar || o->type != T_MESH || body ? 16 : 0); /* primitives have no useful UVs */
          if (!top->normal && q->maps.normal) g.normalScale = q->maps.normalScale;
        }
      }
      if (g.kind == 7 && q->metal >= 0) { /* glTF coverage and emission */
        const Maps *w = &q->maps; x4.alpha = w->opacity; x4.texAlpha = w->alpha; x4.texEmit = w->emit; memcpy(x4.emit, w->glow, 12);
        g.texMode |= (w->alpha || w->opacity < 1 ? 64 : 0) | (w->glow[0] + w->glow[1] + w->glow[2] > 0 ? 32 : 0);
      }
      if (memcmp(&g, &gm[mi], sizeof g) || memcmp(&x4, &gq[mi], sizeof x4)) { /* this object needs its own entry */
        uint32_t e = nmat; while (e < extra && (memcmp(&gm[e], &g, sizeof g) || memcmp(&gq[e], &x4, sizeof x4))) e++;
        if (e == extra) { if (extra == MAX_MAT) return FAIL("more than %d distinct materials", MAX_MAT); gq[extra] = x4; gm[extra++] = g; }
        mi = e;
      }
      bool glass = g.kind == 2 && !mat[o->mat < nmat ? o->mat : 0].fx; uint32_t mask = !shown ? 0 : o->flags & F_NOCAM ? 4 : o->flags & F_NOSHADOW ? 8 : glass ? 2 : g.texMode & 64 ? 16 : 1; if (mask == 2) glass_seen = 1;
      is[n] = (InstanceShade){m->t0, m->v0, mi, 1u | ((body ? o->smooth : s->smooth) ? 2u : 0), tint, i, o->light, 0}; uint32_t slot = n; HwRtInstance *x = &xf[n]; cfx_instance *d = &ins[n]; memset(x, 0, sizeof *x); memset(d, 0, sizeof *d);
      for (int a = 0; a < 3; a++) for (int z = 0; z < 3; z++) x->nrm[a][z] = k[a][z] / det, x->inv[z][a] = k[a][z] / det, x->prev[a][z] = o->local[a * 3 + z], d->key0[z * 4 + a] = M[a][z];
      for (int a = 0; a < 3; a++) x->inv[3][a] = -dot3(k[a], t) / det, x->prev[3][a] = o->origin[a], x->origin[a] = t[a], d->key0[a * 4 + 3] = t[a];
      memcpy(d->key1, d->key0, 48); d->blas = m->blas; d->user_id = n; d->mask = mask;
      if (body) for (int a = 0; a < 3; a++) { for (int z = 0; z < 3; z++) x->prev[a][z] = a == z ? body->scale[a] : 0; x->prev[3][a] = 0; } /* patterns ride on the body */
      if (g.kind == 4 && shown && o->light >= nlight && m->nt <= TREE_OBJ_TRIS && lt.n + m->nt <= TREE_MAX && lt_lum(g.aux) > 0) {
        is[slot].lightIndex = lt.n; is[slot].flags |= 16; use_tree = true;
        for (uint32_t j = 0; j < m->nt; j++) {
          float w[3][3]; for (int e = 0; e < 3; e++) { const float *v = all.v[m->v0 + all.t[m->t0 + j].i[e]].p; for (int a = 0; a < 3; a++) w[e][a] = M[0][a] * v[0] + M[1][a] * v[1] + M[2][a] * v[2] + t[a]; }
          if (det < 0) for (int a = 0; a < 3; a++) { float s = w[1][a]; w[1][a] = w[2][a]; w[2][a] = s; } /* a mirrored copy keeps its front */
          lt_triangle(&lt, w, g.aux, g.strength > 0);
        }
      }
      if (!mask) { memset(d->key0, 0, 48); d->key0[0] = d->key0[5] = d->key0[10] = 1e-9f; d->key0[11] = -1e6f; memcpy(d->key1, d->key0, 48); d->mask = 4; } /* the HAL reads mask 0 as all */
    }
   }
  }
  if (!n) return FAIL("the scene has no geometry");
  static const uint32_t kinds[12] = {65536, 32768, 16, 16384, 0, 0, 4096, 8192, 512, 131072 | 8192, 0, 1 << 20};
  feats = (sky.flags & 3) | (sky.flags & 4 ? 1024 : 0) | (use_tree ? 8 : 0); /* sun, HDRI, haze */
  for (uint32_t i = 0; i < n; i++) {
    const MaterialGpu *g = &gm[is[i].materialId]; feats |= (g->kind < 12 ? kinds[g->kind] : 0) | (g->flags & (M_SURFACE | M_OPENPBR)) | (g->filmNm > 0 || g->abbe > 0 ? 32 : 0) | (g->waveAmp > 0 ? 2048 : 0) | (g->texMode ? 256 : 0) | (g->texMode & 64 ? 262144 : 0);
    if (g->flags & M_OPENPBR) feats |= 65536; /* a random walk leaves through a Lambertian */
  }
  if (!caustics(is, ins, n, gm, L)) return false;
  if (use_tree) { LightTree head = lt; head.n = 0; for (uint32_t i = 0; i < nlight; i++) lt_light(&head, &L[i], i);  lt_build(&lt); }
  if (!put(&T_ltn, lt.nodes, use_tree ? lt.count * sizeof *lt.nodes : 0) || !put(&T_lte, lt.e, use_tree ? lt.n * sizeof *lt.e : 0)) return false;
  { /* smoke: its grids at this instant, and a shading record each behind the traced instances */
    static uint32_t *heap; static uint64_t cap_heap; static VolumeGrid g[VOL_MAX]; uint64_t used = 0; double t = base.animTime; if (nvolume) feats |= 524288;
    if (extra + nvolume > MAX_MAT) return FAIL("more than %d distinct materials", MAX_MAT);
    if (voxels_dirty || (nvolume && t != voxel_time)) {
      if (!nvolume) memset(g, 0, sizeof g);
      for (uint32_t i = 0; i < nvolume; i++) if (!volume_bake(&volume[i], t, &g[i], &heap, &used, &cap_heap)) return FAIL("cannot load a frame of volume %u", i);
      if (!put(&T_vox, heap, used * 4)) return false;
      voxel_time = t; voxels_dirty = false;
    }
    for (uint32_t i = 0; i < nvolume; i++) {
      const Volume *v = &volume[i]; MaterialGpu m = {.kind = 10, .rough = 1, .ior = 1, .metallic = v->g, .emitScale = 1}; memcpy(m.col, v->albedo, 12); gm[extra] = m; memset(&gq[extra], 0, sizeof *gq);
      g[i].instance = n; g[i].count = nvolume; is[n] = (InstanceShade){.materialId = extra++, .lightIndex = 0xffffff};
      HwRtInstance *x = &xf[n++]; memset(x, 0, sizeof *x); for (int a = 0; a < 3; a++) x->inv[a][a] = x->nrm[a][a] = x->prev[a][a] = 1;
    }
    if (!put(&T_vol, g, sizeof g)) return false;
  }
  if (!put(&T_inst, is, n * sizeof *is) || !put(&T_xf, xf, n * sizeof *xf) || !put(&T_mat, gm, extra * sizeof *gm) || !put(&T_opt, gq, extra * sizeof *gq) || !put(&T_light, L, (nlight ? nlight : 1) * sizeof *L)) return false;
  placed = ins; nplaced = n - nvolume; *old = tlas; HAL(tlas = cfx_hal_tlas_build(c, (uint8_t *)ins, (uint64_t)(n - nvolume) * sizeof *ins, 0)); tlas_built++; stale = false; return bind("accel", tlas);
}
static bool upload_geometry(void) {
  if (texels_dirty) { static uint32_t none[TEX_HEAD]; if (!put(&T_tex, ntexel ? texels : none, ntexel ? ntexel * 4 : sizeof none)) return false; texels_dirty = false; }
  if (!geometry_dirty) return true;
  if (!put(&T_vert, all.v, (uint64_t)all.nv * sizeof *all.v) || !put(&T_tri, all.t, (uint64_t)all.nt * sizeof *all.t)) return false;
  cfx_cmd c; HAL(c = cfx_hal_cmd_begin(dev)); cfx_buf tmp[512]; uint32_t k = 0; bool ok = true;
  for (uint32_t i = 0; ok && i < nmesh; i++) if (!mesh[i].blas) {
    Mesh *m = &mesh[i]; cfx_buf p = cfx_hal_buffer_create(dev, (uint64_t)m->nv * 12), x = cfx_hal_buffer_create(dev, (uint64_t)m->nt * 12); if (!p || !x) return hal_fail("mesh buffers");
    float *fp = cfx_hal_buffer_map(p); uint32_t *ix = cfx_hal_buffer_map(x); for (uint32_t j = 0; j < m->nv; j++) memcpy(fp + j * 3, all.v[m->v0 + j].p, 12);
    for (uint32_t j = 0; j < m->nt; j++) memcpy(ix + j * 3, all.t[m->t0 + j].i, 12);
    ok = (m->blas = cfx_hal_blas_build(c, p, m->nv, 12, x, m->nt, m->moves ? CFX_BLAS_REFIT : 0)) != 0; blas_built++; if (m->moves) m->pos = p; else tmp[k++] = p, tmp[k++] = x; /* a refittable structure needs both */
    if (k >= 510) { ok = ok && cfx_hal_submit_wait(c); while (k) cfx_hal_buffer_destroy(tmp[--k]); if (ok) ok = (c = cfx_hal_cmd_begin(dev)) != 0; }
  }
  if (!ok || !cfx_hal_submit_wait(c)) return hal_fail("BLAS build");
  while (k) cfx_hal_buffer_destroy(tmp[--k]);
  geometry_dirty = false; return true;
}

/* ---- rendering ---- */
typedef struct { uint32_t w, h, spp; bool denoise, film; int grade; float exposure; View view, was; float shutter, keep; uint32_t seed, see; } Shot; /* grade 0 ACES, 1 AgX; film: glare, vignette and grain; keep: the weight of the last frame */
/* The last frame of a film: its camera, where every instance was, and its picture in stable[past]. */
typedef struct { uint64_t blas; uint32_t obj; float m[12]; } Was;
static struct { uint32_t w, h, n; int past; bool ok; float cam[19]; Was *at; } last;
static cfx_buf stable[2], glare[3]; static uint32_t stable_px, glare_px;
static bool moves(FrameUniforms *f, const cfx_instance *in, uint32_t n) { /* what the G-buffer needs to find each point a frame ago */
  static Was *now_; static float (*d)[12]; static uint32_t cap; bool same = last.ok && last.n == n;
  if (n > cap) { cap = n + 256; now_ = realloc(now_, cap * sizeof *now_); d = realloc(d, cap * sizeof *d); last.at = realloc(last.at, cap * sizeof *last.at); if (!now_ || !d || !last.at) return FAIL("out of memory"); }
  float cam[19]; memcpy(cam, f->pos, sizeof cam); if (last.ok) memcpy(f->pPos, last.cam, sizeof cam);
  for (uint32_t i = 0; i < n; i++) {
    const float *m = in[i].key0; now_[i].blas = in[i].blas; now_[i].obj = in[i].mask; memcpy(now_[i].m, m, 48); float *o = d[i]; memset(o, 0, 48); o[0] = o[4] = o[8] = 1;
    if (!same || last.at[i].blas != in[i].blas || last.at[i].obj != in[i].mask || !memcmp(m, last.at[i].m, 48)) continue;
    const float *w = last.at[i].m; float a[3] = {m[0], m[4], m[8]}, b[3] = {m[1], m[5], m[9]}, c[3] = {m[2], m[6], m[10]}, r[3][3]; cross(r[0], b, c); cross(r[1], c, a); cross(r[2], a, b); float det = dot3(a, r[0]); if (fabsf(det) < 1e-30f) continue;
    for (int col = 0; col < 3; col++) for (int row = 0; row < 3; row++) o[col * 3 + row] = (w[row * 4] * r[0][col] + w[row * 4 + 1] * r[1][col] + w[row * 4 + 2] * r[2][col]) / det;
    for (int row = 0; row < 3; row++) o[9 + row] = w[row * 4 + 3] - (o[row] * m[3] + o[3 + row] * m[7] + o[6 + row] * m[11]);
  }
  Was *t = last.at; last.at = now_; now_ = t; last.n = n; memcpy(last.cam, cam, sizeof cam); if (same) f->flags |= 32;
  return put(&T_was, d, n * 48ull);
}
typedef struct { double trace, gpu, denoise, total, compile; float exposure; } Times;
static void camera(const View *v, uint32_t w, uint32_t h, FrameUniforms *f) {
  float up[3] = {0, 0, 1}, r[3], u[3]; memcpy(f->pos, v->pos, 12); for (int i = 0; i < 3; i++) f->fwd[i] = v->target[i] - v->pos[i];
  norm3(f->fwd); if (fabsf(f->fwd[2]) > 0.99999f) up[1] = 1, up[2] = 0;
  cross(r, f->fwd, up); norm3(r); cross(u, r, f->fwd); float c = cosf(v->roll), s = sinf(v->roll);
  for (int i = 0; i < 3; i++) f->right[i] = r[i] * c - u[i] * s, f->up[i] = u[i] * c + r[i] * s;
  f->tanX = 18 / v->lens; f->tanY = f->tanX * h / w; f->lensRadius = v->lensR; f->focus = v->focus; f->shiftX = v->shift[0]; f->shiftY = v->shift[1]; f->aspect = v->aspect; memcpy(f->pPos, f->pos, 76);
}
/* Paths run in tiles of 8 by 4 pixels. A picture of another size is the upper left of a larger one:
 * the view reaches further to the right and down, and presentPack leaves the rest out. */
static void tiled_camera(const View *v, uint32_t w, uint32_t h, FrameUniforms *f) {
  camera(v, w, h, f); float x = (float)w / f->width, y = (float)h / f->height;
  if (f->width != w) f->tanX /= x, f->shiftX = 1 - (1 - f->shiftX) * x;
  if (f->height != h) f->tanY /= y, f->shiftY = (1 + f->shiftY) * y - 1;
  memcpy(f->pPos, f->pos, 76);
}
static bool render(const Shot *q, Times *tm) { /* leaves RGBA8 in `ldr` and linear Float4 in `den` or `color` */
  double t0 = now(); if (!nobj) return FAIL("load a scene first");
  uint32_t W = (q->w + 7) & ~7u, H = (q->h + 3) & ~3u; if (!q->w || !q->h || q->w > MAX_PIX || q->h > MAX_PIX || (uint64_t)W * H > MAX_PIX || !q->spp || q->spp > 65536) return FAIL("a picture has at most %d pixels, and spp 1 to 65536", MAX_PIX);
  uint32_t px = W * H, tiles = px / 32, per = PATHS / 32 / tiles; if (per < 1) per = 1;
  if (per > q->spp) per = q->spp;
  if (q->shutter > 0 && per > (q->spp + 15) / 16) per = (q->spp + 15) / 16; /* a wave sees one instant */
  uint32_t tpw = PATHS / 32 / per; if (tpw > tiles) tpw = tiles;
  uint32_t slices = (tiles + tpw - 1) / tpw, rounds = (q->spp + per - 1) / per, waves = slices * rounds, bounces = base.maxDepth + 2; if (bounces > 32) bounces = 32;
  bool glows = false; for (uint32_t i = 0; i < nobj; i++) if (obj[i].flags & F_CAUSTIC) glows = true; /* photons: one a pixel and sample */
  uint32_t shots = !glows ? 0 : (uint64_t)px * q->spp < PATHS ? px * q->spp : PATHS; uint32_t instants = q->shutter > 0 ? (rounds < 16 ? rounds : 16) : 1;
  if (!path_buffers(per * tpw * 32 > shots ? per * tpw * 32 : shots)) return false;
  static uint32_t splat_px; bool wipe = false; if (glows && px > splat_px) { static cfx_buf splat; splat_px = 0; if (!sized(&splat, "splat", px * 12ull, false)) return false; splat_px = px; wipe = true; }
  uint32_t volleys = shots ? (uint32_t)(((uint64_t)px * q->spp + shots - 1) / shots) + instants + 1 : 0;
  if (px > pix_cap) {
    pix_cap = px; if (!sized(&accum, "accum", px * 12ull, false) || !sized(&gbuf, "gbuf", px * 64ull, false) || !sized(&color, "color", px * 16ull, true) || !sized(&albedo, "albedo", px * 16ull, true) ||
                      !sized(&normal, "normal", px * 16ull, true) || !sized(&den, "den", px * 16ull, true) || !sized(&ldr, "out", px * 4ull, true)) return false;
  }
  /* Motion: each slice of rounds sees the scene at its own instant of the shutter. */
  if (waves + volleys + 1 > frames_cap) { frames_cap = waves + volleys + 1; if (!sized(&frames, "frame", frames_cap * 256ull, true)) return false; }
  FrameUniforms f = base; f.width = W; f.height = H; f.seed = q->seed; f.tilesPerWave = tpw; f.tilesX = W / 8; tiled_camera(&q->view, q->w, q->h, &f);
  if (!upload_geometry()) return false;
  cfx_cmd c = 0; double gpu = 0; variant_ms = 0; uint32_t volley = 0; uint8_t *fm = cfx_hal_buffer_map(frames);
#define SUBMIT() do { HAL(cfx_hal_submit_wait(c)); gpu += cfx_hal_info(dev, CFX_INFO_LAST_GPU_NS) * 1e-6; HAL(c = cfx_hal_cmd_begin(dev)); } while (0)
#define STEP(k, p, at) do { HAL(at ? cfx_hal_dispatch_indirect(c, pipe_[p][k], ctl, at) : cfx_hal_dispatch(c, pipe_[p][k], 1, 1, 1)); cfx_hal_barrier(c); } while (0)
  HAL(c = cfx_hal_cmd_begin(dev));
  for (uint32_t m = 0; m < instants; m++) {
    float at = instants > 1 ? 1 - q->shutter * (1 - (m + .5f) / instants) : 1; cfx_tlas old = 0;
    if (instants > 1) { stale = true; View v = q->view; if (at < 1) for (float *x = (float *)&v, *w = (float *)&q->was; x < (float *)(&v + 1); x++, w++) *x = *w + (*x - *w) * at; tiled_camera(&v, q->w, q->h, &f); }
    shutter_time = at; bool ok = !stale || refresh(c, &old); shutter_time = 1; if (!ok) { cfx_hal_release(c); return false; }
    bool guides = (q->denoise || q->see) && m == instants / 2; uint64_t gu = (waves + volleys) * 256ull; if (guides) { FrameUniforms g = f; g.flags = 0; if (q->keep > 0 || !T_was.gpu ? !moves(&g, placed, nplaced) : false) { cfx_hal_release(c); return false; } memcpy(fm + gu, &g, sizeof g); }
    for (size_t i = 0; i < sizeof tables / sizeof *tables; i++) if (tables[i]->dirty) { HAL(cfx_hal_copy(c, tables[i]->stage, tables[i]->lo, tables[i]->gpu, tables[i]->lo, tables[i]->bytes - tables[i]->lo)); tables[i]->dirty = false; }
    if (!specialize(feats)) return false;
    uint32_t r0 = rounds * m / instants, r1 = rounds * (m + 1) / instants; cfx_hal_barrier(c);
    for (uint32_t r = r0, w = r0 * slices; r < r1; r++) for (uint32_t s = 0; s < slices; s++, w++) { f.first = r * per; f.samples = q->spp - f.first < per ? q->spp - f.first : per; f.firstTile = s * tpw; f.flags = (r ? 0 : 2) | (glass_seen ? 4 : 0) | (use_tree ? 8 : 0); memcpy(fm + w * 256, &f, sizeof f); }
    if (guides) { HAL(bind_at(GBUF, 0, "frame", frames, gu) && cfx_hal_dispatch(c, pipe_[0][GBUF], W, H, 1)); }
    for (uint32_t w = r0 * slices, e = r1 * slices; w < e; w++) {
      uint64_t o = w * 256ull; HAL(bind_at(BEGIN, 0, "frame", frames, o) && bind_at(FIRST, 0, "frame", frames, o) && bind_at(RESOLVE, 0, "frame", frames, o) && bind_at(BOUNCE, 0, "frame", frames, o) && bind_at(BOUNCE, 1, "frame", frames, o));
      STEP(BEGIN, 0, 0); STEP(FIRST, 0, 16); STEP(ADVANCE, 0, 0); for (uint32_t b = 1; b < bounces; b++) { STEP(BOUNCE, b & 1, 16); STEP(ADVANCE, 0, 0); }
      STEP(RESOLVE, 0, 48);
      if (w + 1 < e && (w + 1) % 16 == 0) SUBMIT();
    }
    if (wipe && feats & FE_CAUSTIC) { /* a new buffer holds anything */
      uint64_t o = (waves + volley++) * 256ull; f.flags = 16; memcpy(fm + o, &f, sizeof f); HAL(bind_at(DEPOSIT, 0, "frame", frames, o) && cfx_hal_dispatch(c, pipe_[0][DEPOSIT], px, 1, 1)); cfx_hal_barrier(c); wipe = false;
    }
    if (feats & FE_CAUSTIC) for (uint64_t k = (uint64_t)px * (r0 * per), end = (uint64_t)px * (r1 * per < q->spp ? r1 * per : q->spp); k < end; volley++) {
      f.first = 0; f.samples = 1; f.firstTile = (uint32_t)k; f.tilesPerWave = end - k < shots ? (uint32_t)(end - k) : shots; f.flags = 0; k += f.tilesPerWave;
      uint64_t o = (waves + volley) * 256ull; memcpy(fm + o, &f, sizeof f); f.tilesPerWave = tpw; HAL(bind_at(PHOTON, 0, "frame", frames, o) && bind_at(LAND, 0, "frame", frames, o) && bind_at(SPLAT, 0, "frame", frames, o) && bind_at(DEPOSIT, 0, "frame", frames, o));
      HAL(cfx_hal_dispatch(c, pipe_[0][PHOTON], ((FrameUniforms *)(fm + o))->tilesPerWave, 1, 1)); cfx_hal_barrier(c); STEP(ADVANCE, 0, 0); STEP(LAND, 0, 16); STEP(SPLAT, 0, 16);
      HAL(cfx_hal_dispatch(c, pipe_[0][DEPOSIT], px, 1, 1)); cfx_hal_barrier(c); if (volley % 8 == 7) SUBMIT();
    }
    if (m + 1 < instants) SUBMIT(); /* the next instant rewrites the staged tables */
    if (old && instants > 1) cfx_hal_release(old); else if (old) { static cfx_tlas last; if (last) cfx_hal_release(last); last = old; }
  }
  if (instants > 1) stale = true;
  struct { uint32_t w, h; float invSpp, near, exposure; uint32_t tiled, xyz, pad; } pp = {q->w, q->h, 1.f / q->spp, .05f, 1, 1, q->denoise && feats & 32, 0};
  struct { uint32_t w, h, w4, h4; float exposure; uint32_t radius, horizontal, seed, tonemap; float bloom, streak, vignette, saturation, grain, pad[2]; } gp = {q->w, q->h, q->w < 4 ? 1 : q->w / 4, q->h < 4 ? 1 : q->h / 4, q->exposure, 0, 0, q->seed * 33 + 7, (uint32_t)q->grade, 0, 0, 0, 1, 0, {0}};
  if (q->film) gp.bloom = .22f, gp.streak = .14f, gp.vignette = .42f, gp.saturation = 1.06f, gp.grain = .022f;
  uint8_t *um = cfx_hal_buffer_map(uni); memcpy(um, &pp, sizeof pp); memcpy(um + 256, &gp, sizeof gp); HAL(cfx_hal_dispatch(c, pipe_[0][PACK], q->w, q->h, 1)); cfx_hal_barrier(c); double t1 = now(), t2 = t1, lum = 1;
  if (q->denoise || q->exposure <= 0) SUBMIT();
  if (q->denoise) { t1 = now(); HAL(cfx_hal_oidn_denoise(dev, color, albedo, normal, den, q->w, q->h, 3)); t2 = now(); }
  if (q->exposure <= 0) { /* log-average luminance to middle grey */
    const float *p = cfx_hal_buffer_map(q->denoise ? den : color); double sum = 0; uint32_t n = 0; for (uint32_t i = 0; i < q->w * q->h; i += 7, n++) sum += log(fmaxf(pp.xyz ? p[i * 4 + 1] : .2126f * p[i * 4] + .7152f * p[i * 4 + 1] + .0722f * p[i * 4 + 2], 1e-4f));
    lum = exp(sum / n); gp.exposure = (float)fmin(fmax(.18 / lum, .01), 100); memcpy(um + 256, &gp, sizeof gp);
  }
  cfx_buf from = q->denoise ? den : color; if (pp.xyz) { HAL(cfx_hal_dispatch(c, pipe_[0][RGB], q->w, q->h, 1)); cfx_hal_barrier(c); }
  if (q->keep > 0 && q->denoise) {
    if (px > stable_px) { stable_px = 0; if (!sized(&stable[0], NULL, px * 16ull, false) || !sized(&stable[1], NULL, px * 16ull, false)) return false; stable_px = px; last.ok = false; }
    int k = !last.past; __typeof__(gp) sp = gp; sp.bloom = last.ok && last.w == q->w && last.h == q->h ? q->keep : 0; memcpy(um + 512, &sp, sizeof sp);
    HAL(bind_at(STABLE, 0, "color", den, 0) && bind_at(STABLE, 0, "past", stable[!k], 0) && bind_at(STABLE, 0, "stable", stable[k], 0) && cfx_hal_dispatch(c, pipe_[0][STABLE], q->w, q->h, 1)); cfx_hal_barrier(c);
    from = stable[k]; last.past = k; last.w = q->w; last.h = q->h; last.ok = true;
  } else last.ok = false;
  uint32_t qpx = gp.w4 * gp.h4; if (qpx > glare_px) { glare_px = 0; for (int k = 0; k < 3; k++) if (!sized(&glare[k], NULL, qpx * 16ull, false)) return false; glare_px = qpx; HAL(bind_at(GRADE, 0, "bloom", glare[0], 0) && bind_at(GRADE, 0, "streak", glare[1], 0)); }
  if (q->film) { /* streak: wide along x, softened along y; bloom: four box blurs each way */
    uint32_t R = (uint32_t)lround(gp.w4 / 60.), at = 768; if (R < 2) R = 2;
#define PASS(k, input, output, rad, across) do { __typeof__(gp) z = gp; z.radius = rad; z.horizontal = across; memcpy(um + at, &z, sizeof z); HAL(bind_at(k, 0, k == GLARE ? "color" : "src", input, 0) && bind_at(k, 0, "dst", output, 0) && bind_at(k, 0, "p", uni, at) && cfx_hal_dispatch(c, pipe_[0][k], gp.w4, gp.h4, 1)); cfx_hal_barrier(c); at += 256; } while (0)
    cfx_buf a = glare[0], b = glare[1], t = glare[2]; PASS(GLARE, from, a, 0, 0); PASS(BLUR, a, t, 9 * R, 1); PASS(BLUR, t, b, 5 * R, 1); PASS(BLUR, b, t, 2, 0); PASS(BLUR, t, b, 2, 0);
    for (int k = 0; k < 4; k++) { uint32_t r = k == 1 ? 2 * R : R; PASS(BLUR, a, t, r, 1); PASS(BLUR, t, a, r, 0); }
#undef PASS
  }
  HAL(bind_at(GRADE, 0, "color", from, 0) && cfx_hal_dispatch(c, pipe_[0][GRADE], q->w, q->h, 1)); HAL(cfx_hal_submit_wait(c)); gpu += cfx_hal_info(dev, CFX_INFO_LAST_GPU_NS) * 1e-6;
  renders++; double t3 = now(); *tm = (Times){q->denoise ? t1 - t0 : t3 - t0, gpu, t2 - t1, t3 - t0, variant_ms, gp.exposure}; return true;
}

/* The canvas2d layer: 16-word items from the scene (`#@canvas2d HEX`, every frame) and the stream (this frame). */
static bool font_atlas(void) {
  if (natlas) return true;
  char p[PATH_MAX]; snprintf(p, sizeof p, "%s/canvas2d_atlas.bin", getenv("CFXR_SHADERS")); uint64_t len; uint8_t *b = slurp(p, &len); if (!b) return FAIL("cannot read %s", p);
  if (len >= 16) memcpy(font_head, b, 12); /* width, height, range */
  uint64_t n = (uint64_t)font_head[0] * font_head[1]; if (len < 16 || !n || n > INK_MAX / 2 || len != 16 + n * 4) { free(b); return FAIL("%s is not a font atlas", p); }
  if (!(ink = malloc(n * 4))) { free(b); return FAIL("out of memory"); } memcpy(ink, b + 16, n * 4); free(b); nink = natlas = n; ink_dirty = true; return true;
}
static bool picture_named(const char *rel) { /* the next picture that this canvas's items count */
  char p[PATH_MAX]; struct stat st; if (nnamed == PICTURES) return FAIL("a canvas2d block has more than %d pictures", PICTURES); if (!font_atlas() || !jailed(rel, p)) return false; if (stat(p, &st)) return FAIL("cannot read %s", p);
#ifdef __APPLE__
  struct timespec t = st.st_mtimespec;
#else
  struct timespec t = st.st_mtim;
#endif
  for (uint32_t i = 0; i < npicture; i++) if (!strcmp(picture[i].path, p) && !memcmp(&picture[i].t, &t, sizeof t)) { named[nnamed++] = i; return true; }
  if (npicture == PICTURES) return FAIL("more than %d pictures on the canvas2d layer", PICTURES);
  uint64_t len; uint8_t *b = slurp(p, &len); uint32_t w, h; uint8_t *px = b ? image_decode(b, len, &w, &h) : NULL; free(b); if (!px) return FAIL("%s is not a PNG or JPEG picture", p);
  for (size_t i = 0; i < (size_t)w * h; i++) { uint8_t *q = px + i * 4; for (int k = 0; k < 3; k++) q[k] = (uint8_t)((q[k] * q[3] + 127) / 255); }
  while (w > 3840 || h > 2160) { uint32_t W = w > 1 ? w / 2 : 1, H = h > 1 ? h / 2 : 1; for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) for (int k = 0; k < 4; k++) { uint32_t s = 0; for (int j = 0; j < 4; j++) { uint32_t sx = x * 2 + (j & 1), sy = y * 2 + (j >> 1); s += px[((size_t)(sy < h ? sy : h - 1) * w + (sx < w ? sx : w - 1)) * 4 + k]; } px[((size_t)y * W + x) * 4 + k] = (uint8_t)((s + 2) / 4); } w = W; h = H; }
  uint64_t n = nink + (uint64_t)w * h; if (n > INK_MAX) { free(px); return FAIL("the pictures on the canvas2d layer have more than 16 million pixels in all"); }
  uint32_t *more = realloc(ink, n * 4); if (!more) { free(px); return FAIL("out of memory"); } ink = more; for (uint64_t i = 0; i < (uint64_t)w * h; i++) { const uint8_t *q = px + i * 4; ink[nink + i] = (uint32_t)q[3] << 24 | (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2]; } free(px);
  struct Picture *q = &picture[npicture]; snprintf(q->path, sizeof q->path, "%s", p); q->t = t; q->at = nink; q->w = w; q->h = h; nink = n; ink_dirty = true; named[nnamed++] = npicture++; return true;
}
static float wordf(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static uint32_t fword(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }
static bool canvas_hex(const char *h) { uint64_t first = ncanvas;
  for (size_t n = strlen(h); n >= 8; n -= 8, h += 8) {
    uint32_t w = 0; for (int k = 0; k < 8; k++) { int c = h[k], d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; if (d < 0) return true; w = w << 4 | (uint32_t)d; }
    if (ncanvas == canvas_cap) { canvas_cap = canvas_cap ? canvas_cap * 2 : 4096; canvas = realloc(canvas, canvas_cap * 4); if (!canvas) return false; }
    canvas[ncanvas++] = w;
  }
  for (uint64_t i = first; i + 16 <= ncanvas; i += 16) if (canvas[i] == 6 && !(wordf(canvas[i + 11]) >= 1)) { /* a `picture`: its place, its size, and a height that follows its shape */
    uint32_t *c = canvas + i, k = (uint32_t)wordf(c[10]); if (k >= nnamed) return FAIL("a canvas2d picture has no file"); struct Picture *q = &picture[named[k]];
    if (!(wordf(c[8]) > 0)) { c[8] = fword(wordf(c[7]) * q->h / q->w); c[4] = fword(wordf(c[2]) + wordf(c[8])); }
    c[10] = fword((float)q->at); c[11] = fword((float)q->w); c[12] = fword((float)q->h);
  }
  nnamed = 0; return true;
}
static bool canvas_draw(uint32_t w, uint32_t h, J *extra) { /* over the picture in `ldr` */
  static cfx_buf head, items, font; static uint64_t room, inks; uint64_t scene = ncanvas; bool ok = true;
  for (int64_t i = 0; extra && json_object_is_type(extra, json_type_array) && jat(extra, i); i++) { const char *k = jstr(jat(extra, i), "k"), *hex = jstr(jat(extra, i), "words"); if (k && hex && !strcmp(k, "canvas")) { J *l = jget(jat(extra, i), "pictures"), *p; for (int64_t j = 0; ok && (p = jat(l, j)); j++) ok = picture_named(json_object_get_string(p)); ok = ok && canvas_hex(hex); } }
  uint64_t n = ncanvas / 16; ncanvas = scene; if (!ok) return false; if (n > 65536) return FAIL("the canvas2d layer has too many items"); if (!n) return true;
  if (!font_atlas()) return false; if (!head) HAL(head = cfx_hal_buffer_create(dev, 256));
  if (nink > inks) { if (font) cfx_hal_buffer_destroy(font); inks = 0; HAL(font = cfx_hal_buffer_create(dev, nink * 4)); inks = nink; ink_dirty = true; }
  if (ink_dirty) { memcpy(cfx_hal_buffer_map(font), ink, nink * 4); ink_dirty = false; }
  if (n > room) { if (items) cfx_hal_buffer_destroy(items); room = 0; HAL(items = cfx_hal_buffer_create(dev, (n + 256) * 64)); room = n + 256; }
  uint32_t u[8] = {(uint32_t)n, w, h, font_head[0], font_head[1], font_head[2]}; memcpy(cfx_hal_buffer_map(head), u, sizeof u); memcpy(cfx_hal_buffer_map(items), canvas, n * 64);
  cfx_cmd c; HAL(c = cfx_hal_cmd_begin(dev)); HAL(bind_at(CANVAS, 0, "head", head, 0) && bind_at(CANVAS, 0, "items", items, 0) && bind_at(CANVAS, 0, "atlas", font, 0) && bind_at(CANVAS, 0, "out", ldr, 0) && cfx_hal_dispatch(c, pipe_[0][CANVAS], w, h, 1));
  HAL(cfx_hal_submit_wait(c)); return true;
}

/* ---- files out ---- */
typedef struct { const uint8_t *rgba; uint32_t w, y0, y1; bool last; uint8_t *z; uLong n, raw, adler; } Strip;
static void *deflate_strip(void *a) {
  Strip *s = a; size_t row = 1 + (size_t)s->w * 3; uint8_t *raw = malloc(row * (s->y1 - s->y0)), *o = raw;
  for (uint32_t y = s->y0; y < s->y1; y++) { const uint8_t *p = s->rgba + (size_t)y * s->w * 4; uint8_t l[3] = {0}; *o++ = 1; for (uint32_t x = 0; x < s->w; x++, p += 4) for (int k = 0; k < 3; k++) *o++ = p[k] - l[k], l[k] = p[k]; }
  z_stream z = {0}; deflateInit2(&z, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY); s->raw = (uLong)(o - raw); uLong cap = deflateBound(&z, s->raw) + 16; s->z = malloc(cap);
  z.next_in = raw; z.avail_in = (uInt)s->raw; z.next_out = s->z; z.avail_out = (uInt)cap; deflate(&z, s->last ? Z_FINISH : Z_SYNC_FLUSH); s->n = cap - z.avail_out; deflateEnd(&z); s->adler = adler32(adler32(0, NULL, 0), raw, (uInt)s->raw); free(raw); return NULL;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n) { uint8_t h[8]; be32(h, n); memcpy(h + 4, type, 4); fwrite(h, 1, 8, f); if (n) fwrite(d, 1, n, f); uLong c = crc32(0, h + 4, 4); if (n) c = crc32(c, d, n); be32(h, (uint32_t)c); fwrite(h, 1, 4, f); }
static bool write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) { /* strips deflate in parallel */
  enum { N = 8 }; Strip s[N]; pthread_t th[N]; for (uint32_t i = 0; i < N; i++) { s[i] = (Strip){rgba, w, h * i / N, h * (i + 1) / N, i == N - 1, NULL, 0, 0, 0}; pthread_create(&th[i], NULL, deflate_strip, &s[i]); }
  uLong n = 6, ad = adler32(0, NULL, 0); for (int i = 0; i < N; i++) { pthread_join(th[i], NULL); n += s[i].n; ad = adler32_combine(ad, s[i].adler, (z_off_t)s[i].raw); }
  uint8_t *z = malloc(n), *o = z + 2; z[0] = 0x78; z[1] = 1; for (int i = 0; i < N; i++) memcpy(o, s[i].z, s[i].n), o += s[i].n, free(s[i].z);
  be32(o, (uint32_t)ad); char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid()); FILE *f = fopen(tmp, "wb"); if (!f) { free(z); return FAIL("cannot write %s", path); }
  uint8_t hd[13] = {0}; be32(hd, w); be32(hd + 4, h); hd[8] = 8; hd[9] = 2; fwrite("\x89PNG\r\n\x1a\n", 1, 8, f); chunk(f, "IHDR", hd, 13); chunk(f, "IDAT", z, (uint32_t)n); chunk(f, "IEND", NULL, 0); free(z);
  bool ok = !ferror(f); ok = !fclose(f) && ok; return (ok && !rename(tmp, path)) || FAIL("cannot write %s", path);
}
static bool write_pfm(const char *path, const float *p, uint32_t w, uint32_t h) {
  FILE *f = fopen(path, "wb"); if (!f) return FAIL("cannot write %s", path);
  fprintf(f, "PF\n%u %u\n-1.0\n", w, h); for (uint32_t y = h; y-- > 0;) for (uint32_t x = 0; x < w; x++) fwrite(p + ((size_t)y * w + x) * 4, 4, 3, f);
  return !fclose(f) || FAIL("cannot write %s", path);
}

/* ---- requests ---- */
static bool apply(J *list) {
  if (list && !json_object_is_type(list, json_type_array)) return FAIL("edits must be a list");
  for (int64_t i = 0; jat(list, i); i++) {
    J *e = jat(list, i); const char *name = jstr(e, "material"); MaterialGpu *g = NULL; float v[3];
    if (name) { for (uint32_t m = 0; m < nmat; m++) if (!strcmp(mat[m].name, name)) g = &mat[m].g; if (!g) return FAIL("no material named %s", name); }
    else {
      double id = jnum(e, "obj", jnum(e, "i", -1)); if (id < 0 || id >= nobj || id != floor(id)) return FAIL("edit %lld needs a material name or an obj from 0 to %u", (long long)i, nobj ? nobj - 1 : 0);
      Obj *o = &obj[(uint32_t)id]; jvec(e, "pos", o->pose.pos, 3); jvec(e, "rot", o->pose.rot, 3); if (jvec(e, "scale", v, 3)) { if (!(v[0] * v[1] * v[2] != 0)) return FAIL("scale must be nonzero"); memcpy(o->pose.scale, v, 12); }
      J *vis = jget(e, "visible"); if (!vis) vis = jget(e, "vis");
      if (vis) o->pose.visible = json_object_get_boolean(vis);
      if (jget(e, "col") || jget(e, "rough") || jget(e, "em") || jget(e, "aux") || jget(e, "use")) { /* this object alone */
        const char *use = jstr(e, "use"); uint32_t src = o->mat; if (use) { for (src = 0; src < nmat && strcmp(mat[src].name, use);) src++; if (src == nmat) return FAIL("no material named %s", use); }
        if (o->mat < nmat0 || use) { if (nmat >= MAX_MAT / 2) return FAIL("too many material edits; send reset"); mat[nmat] = mat[src]; mat[nmat].name[0] = 0; o->mat = nmat++; }
        g = &mat[o->mat].g;
      }
    }
    if (g) {
      jvec(e, "col", g->col, 3); g->rough = (float)jnum(e, "rough", g->rough); g->ior = (float)jnum(e, "ior", g->ior); g->filmNm = (float)jnum(e, "filmnm", g->filmNm);
      if (jvec(e, "em", v, 3) || jvec(e, "aux", v, 3)) { memcpy(g->aux, v, 12); for (uint32_t k = 0; k < nobj; k++) if (obj[k].light < nlight && &mat[obj[k].mat].g == g) memcpy(light0[obj[k].light].rad, v, 12); }
    }
    stale = true;
  }
  return true;
}
static bool shot(J *r, uint32_t w, uint32_t h, uint32_t spp, Shot *q) {
  const char *ex = jstr(r, "exposure"); *q = (Shot){.w = w, .h = h, .spp = (uint32_t)jnum(r, "spp", spp), .denoise = true, .exposure = ex && !strcmp(ex, "auto") ? 0 : (float)jnum(r, "exposure", 1), .view = view0, .was = view0, .seed = (uint32_t)jnum(r, "seed", 0), .see = (uint32_t)jnum(r, "see", 0)};
  const char *g = jstr(r, "grade"); q->grade = g && strstr(g, "agx"); q->film = g && !strncmp(g, "film", 4); if (g && strcmp(g, "agx") && strcmp(g, "aces") && strcmp(g, "none") && strcmp(g, "film") && strcmp(g, "film-agx")) return FAIL("grade is none, agx, film or film-agx");
  J *d = jget(r, "denoise"); if (d) q->denoise = json_object_get_boolean(d);
  float at = (float)jnum(r, "time", 0); if (at != base.animTime) base.animTime = at, stale = true; /* smoke, water and clouds */
  return true;
}
static void bounds(const Obj *o, float *lo, float *hi) {
  float M[3][3], t[3]; place(o, &o->pose, M, t); pose_shape(&shape[o->shape], base.animTime); for (int k = 0; k < 3; k++) lo[k] = INFINITY, hi[k] = -INFINITY;
  if (o->take && !pose_takes(base.animTime)) return;
  for (uint32_t c = 0; o->take && c < take_[o->take - 1].h.bodies; c++) { /* bodies: the corners of their part */
    const BodyPose *b; uint32_t part, tint; if (!body_at(o, c, &b, &part, &tint)) continue;
    const Mesh *m = &mesh[shape[o->shape].part[part].mesh]; float a[3] = {INFINITY, INFINITY, INFINITY}, z[3] = {-INFINITY, -INFINITY, -INFINITY};
    for (uint32_t i = 0; i < m->nv; i++) for (int k = 0; k < 3; k++) { float x = all.v[m->v0 + i].p[k]; a[k] = fminf(a[k], x); z[k] = fmaxf(z[k], x); }
    for (int k = 0; k < 3; k++) { float mid = b->t[k], reach = 0; for (int e = 0; e < 3; e++) mid += b->M[e][k] * (a[e] + z[e]) * .5f, reach += fabsf(b->M[e][k]) * (z[e] - a[e]) * .5f; lo[k] = fminf(lo[k], mid - reach); hi[k] = fmaxf(hi[k], mid + reach); }
  }
  for (uint32_t p = 0; !o->take && p < shape[o->shape].n; p++) { const Mesh *m = &mesh[shape[o->shape].part[p].mesh];
    for (uint32_t i = 0; i < m->nv; i++) { const float *v = all.v[m->v0 + i].p; for (int k = 0; k < 3; k++) { float x = M[0][k] * v[0] + M[1][k] * v[1] + M[2][k] * v[2] + t[k]; lo[k] = fminf(lo[k], x); hi[k] = fmaxf(hi[k], x); } } }
}
/* Fit objects (indices or material names; "all" skips planes and lights) into the picture from az/el degrees. */
static bool frame_objects(J *v, J *want, View *o, float aspect) {
  float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY}, dir[3]; const char *word = json_object_is_type(want, json_type_string) ? json_object_get_string(want) : NULL; bool everything = word && !strcmp(word, "all");
  for (uint32_t i = 0; i < nobj; i++) {
    bool hit = everything && obj[i].pose.visible && obj[i].light >= nlight && obj[i].type != T_PLANE;
    if (word && !everything) hit = obj[i].mat < nmat && !strcmp(mat[obj[i].mat].name, word);
    for (int64_t k = 0; !word && jat(want, k); k++) { J *w = jat(want, k); hit |= json_object_is_type(w, json_type_string) ? obj[i].mat < nmat && !strcmp(mat[obj[i].mat].name, json_object_get_string(w)) : json_object_get_double(w) == i; }
    if (!hit) continue;
    float a[3], b[3]; bounds(&obj[i], a, b); if (everything && !obj[i].take && fmaxf(b[0] - a[0], b[1] - a[1]) > 40) continue; /* grounds and backdrops */
    for (int k = 0; k < 3; k++) lo[k] = fminf(lo[k], a[k]), hi[k] = fmaxf(hi[k], b[k]);
  }
  if (!(lo[0] <= hi[0])) return FAIL("view.frame matches no object");
  for (int k = 0; k < 3; k++) dir[k] = o->pos[k] - o->target[k];
  norm3(dir); float az = (float)jnum(v, "az", NAN), el = (float)jnum(v, "el", NAN), deg = 3.14159265f / 180; if (isnan(az)) az = atan2f(dir[0], -dir[1]) / deg; /* az 0 looks along +y, as the scenes do */
  if (isnan(el)) el = asinf(dir[2]) / deg;
  dir[0] = sinf(az * deg) * cosf(el * deg); dir[1] = -cosf(az * deg) * cosf(el * deg); dir[2] = sinf(el * deg);
  float fw[3] = {-dir[0], -dir[1], -dir[2]}, up[3] = {0, 0, 1}, r[3], u[3], fill = (float)jnum(v, "fill", .8), d = 0; if (fabsf(fw[2]) > .9999f) up[1] = 1, up[2] = 0;
  if (!(fill > .01f)) return FAIL("view.fill must be positive");
  cross(r, fw, up); norm3(r); cross(u, r, fw); float tx = 18 / o->lens * fill, ty = tx / aspect;
  for (int c = 0; c < 8; c++) { float q[3]; for (int k = 0; k < 3; k++) q[k] = (c >> k & 1 ? hi[k] - lo[k] : lo[k] - hi[k]) * .5f; float z = dot3(q, fw); d = fmaxf(d, fmaxf(fabsf(dot3(q, r)) / tx, fabsf(dot3(q, u)) / ty) - z); }
  if (d < 1e-4f) d = 1;
  for (int k = 0; k < 3; k++) o->target[k] = (lo[k] + hi[k]) * .5f, o->pos[k] = o->target[k] + dir[k] * d;
  o->focus = d; o->shift[0] = o->shift[1] = 0; return true;
}
static bool look(J *v, View *o, float aspect) {
  if (!v) return true;
  J *want = jget(v, "frame"); if (want) { o->lens = (float)jnum(v, "lens", o->lens); if (!(o->lens > 0)) return FAIL("lens must be positive"); if (!frame_objects(v, want, o, aspect)) return false; }
  bool moved = jvec(v, "pos", o->pos, 3); moved |= jvec(v, "target", o->target, 3); o->lens = (float)jnum(v, "lens", o->lens); o->roll = (float)jnum(v, "roll", o->roll); jvec(v, "shift", o->shift, 2); float d[3], a[3]; for (int i = 0; i < 3; i++) d[i] = o->target[i] - o->pos[i];
  if (!(dot3(d, d) > 0) || !(o->lens > 0)) return FAIL("view needs distinct pos and target and a positive lens");
  if (moved) o->focus = sqrtf(dot3(d, d));
  double fs = jnum(v, "fstop", -1); if (fs >= 0) o->lensR = fs > 0 ? o->lens * .001f / (2 * (float)fs) : 0;
  if (jvec(v, "focus", a, 3)) { for (int i = 0; i < 3; i++) a[i] -= o->pos[i]; norm3(d); o->focus = dot3(a, d); }
  return true;
}
static void add_times(J *a, const Times *t) { json_object_object_add(a, "trace_ms", json_object_new_double(t->trace)); json_object_object_add(a, "denoise_ms", json_object_new_double(t->denoise)); json_object_object_add(a, "gpu_ms", json_object_new_double(t->gpu)); if (t->compile > 1) json_object_object_add(a, "kernel_ms", json_object_new_double(t->compile)); }
static J *vec(const float *v) { J *a = json_object_new_array(); for (int i = 0; i < 3; i++) json_object_array_add(a, json_object_new_double(v[i])); return a; }
static const char *const type_name[] = {"sphere", "box", "rbox", "cyl", "torus", "plane", "rect", "group", "mesh"};
typedef struct { uint32_t n, id; int x0, y0, x1, y1; } Seen;
static int more_seen(const void *a, const void *b) { const Seen *x = a, *y = b; return x->n < y->n ? 1 : x->n > y->n ? -1 : 0; }
/* What the picture holds, so an agent can check a frame without looking at it. */
static void describe(J *a, const Shot *q) {
  uint32_t px = q->w * q->h, hist[256] = {0}, clip = 0; const uint8_t *c = cfx_hal_buffer_map(ldr); for (uint32_t i = 0; i < px; i++, c += 4) { hist[(c[0] * 54 + c[1] * 183 + c[2] * 19) >> 8]++; clip += c[0] == 255 && c[1] == 255 && c[2] == 255; }
  J *l = json_object_new_array(); const float at[3] = {.05f, .5f, .95f}; for (int k = 0; k < 3; k++) { uint32_t sum = 0, v = 0; while (v < 255 && (sum += hist[v]) < at[k] * px) v++; json_object_array_add(l, json_object_new_int((int)v)); }
  json_object_object_add(a, "luma", l); json_object_object_add(a, "clipped", json_object_new_double((double)clip / px)); if (!q->see) return;
  Seen *s = calloc(nobj, sizeof *s); const float *n = cfx_hal_buffer_map(normal); for (uint32_t i = 0; i < nobj; i++) s[i] = (Seen){0, i, (int)q->w, (int)q->h, -1, -1};
  for (uint32_t y = 0; y < q->h; y++) for (uint32_t x = 0; x < q->w; x++) { uint32_t id = (uint32_t)n[((size_t)y * q->w + x) * 4 + 3]; if (!id || id > nobj) continue; Seen *o = &s[id - 1]; o->n++; if ((int)x < o->x0) o->x0 = (int)x; if ((int)x > o->x1) o->x1 = (int)x; if ((int)y < o->y0) o->y0 = (int)y; o->y1 = (int)y; }
  qsort(s, nobj, sizeof *s, more_seen); J *list = json_object_new_array();
  for (uint32_t i = 0; i < nobj && i < q->see && s[i].n; i++) {
    J *o = json_object_new_object(), *b = json_object_new_array(); const Obj *w = &obj[s[i].id]; json_object_object_add(o, "obj", json_object_new_int64(s[i].id)); json_object_object_add(o, "type", json_object_new_string(type_name[w->type])); if (w->mat < nmat && mat[w->mat].name[0]) json_object_object_add(o, "material", json_object_new_string(mat[w->mat].name));
    json_object_array_add(b, json_object_new_int(s[i].x0)); json_object_array_add(b, json_object_new_int(s[i].y0)); json_object_array_add(b, json_object_new_int(s[i].x1)); json_object_array_add(b, json_object_new_int(s[i].y1)); json_object_object_add(o, "px", b); json_object_object_add(o, "share", json_object_new_double((double)s[i].n / px)); json_object_array_add(list, o);
  }
  free(s); json_object_object_add(a, "visible", list);
}
static bool op_vary(J *r, J *a) {
  J *list = jget(r, "variants"); size_t n = list && json_object_is_type(list, json_type_array) ? json_object_array_length(list) : 0; float cell[2] = {480, 272}; const char *out = jstr(r, "out"); if (!n || n > 1024 || !out) return FAIL("vary needs out and 1 to 1024 variants");
  jvec(r, "cell", cell, 2); uint32_t w = (uint32_t)jnum(r, "w", cell[0]), h = (uint32_t)jnum(r, "h", cell[1]), cols = (uint32_t)jnum(r, "cols", ceil(sqrt((double)n))), rows; if (!cols) cols = 1;
  if (cols > n) cols = (uint32_t)n;
  rows = (uint32_t)((n + cols - 1) / cols); if (!w || !h || (uint64_t)w * h > MAX_PIX || (uint64_t)w * cols * h * rows > 268435456) return FAIL("the sheet is too large");
  Obj *so = malloc((nobj + 1) * sizeof *so); Mat *sm = malloc(MAX_MAT * sizeof *sm); LightGpu sl[MAX_LIGHT]; uint32_t nm = nmat; memcpy(so, obj, nobj * sizeof *so); memcpy(sm, mat, MAX_MAT * sizeof *sm); memcpy(sl, light0, sizeof sl);
  uint8_t *sheet = calloc((size_t)w * cols * h * rows, 4); bool ok = sheet != NULL; Times sum = {0};
  for (size_t i = 0; ok && i < n; i++) {
    J *v = jat(list, (int64_t)i); Shot q; Times t; memcpy(obj, so, nobj * sizeof *so); memcpy(mat, sm, MAX_MAT * sizeof *sm); memcpy(light0, sl, sizeof sl); nmat = nm; stale = true;
    ok = shot(r, w, h, 16, &q) && look(jget(r, "view"), &q.view, (float)w / h) && apply(jget(v, "edits")) && look(jget(v, "view"), &q.view, (float)w / h) && render(&q, &t); if (!ok) { char why[900]; snprintf(why, sizeof why, "%s", err); snprintf(err, sizeof err, "variant %zu: %s", i, why); break; }
    sum.trace += t.trace; sum.denoise += t.denoise; sum.gpu += t.gpu; const uint8_t *p = cfx_hal_buffer_map(ldr); for (uint32_t y = 0; y < h; y++) memcpy(sheet + ((i / cols * h + y) * (size_t)w * cols + i % cols * w) * 4, p + (size_t)y * w * 4, w * 4ul);
  }
  memcpy(obj, so, nobj * sizeof *so); memcpy(mat, sm, MAX_MAT * sizeof *sm); memcpy(light0, sl, sizeof sl); nmat = nm; stale = true; ok = ok && write_png(out, sheet, w * cols, h * rows); free(so); free(sm); free(sheet);
  if (ok) { json_object_object_add(a, "variants", json_object_new_int64((int64_t)n)); json_object_object_add(a, "w", json_object_new_int64(w * cols)); json_object_object_add(a, "h", json_object_new_int64(h * rows)); json_object_object_add(a, "cols", json_object_new_int64(cols)); add_times(a, &sum); }
  return ok;
}
/* ffmpeg reads raw frames from a pipe. */
static bool write_ppm(const char *path, const uint8_t *p, uint32_t w, uint32_t h) {
  FILE *f = fopen(path, "wb"); if (!f) return FAIL("cannot write %s", path); fprintf(f, "P6\n%u %u\n255\n", w, h);
  for (uint64_t i = 0; i < (uint64_t)w * h; i++) fwrite(p + i * 4, 3, 1, f);
  bool ok = !ferror(f); return (!fclose(f) && ok) || FAIL("cannot write %s", path);
}
static const char *voice_file(void) { for (uint32_t i = 0; i < nobj; i++) if (*shape[obj[i].shape].audio) return shape[obj[i].shape].audio; return NULL; }
static pid_t encoder(const char *out, uint32_t w, uint32_t h, double fps, double start, const char *codec, double mbps, int *to) { /* a character's voice becomes the sound */
  char size[32], rate[32]; int fd[2]; snprintf(size, 32, "%ux%u", w, h); snprintf(rate, 32, "%g", fps); if (pipe(fd)) return -1;
  char skip[32]; const char *voice = voice_file(); snprintf(skip, 32, "%.6f", start);
  pid_t pid = fork();
  if (!pid) {
    dup2(fd[0], 0); close(fd[0]); close(fd[1]); const char *v[48] = {"ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgba", "-s", size, "-r", rate, "-i", "-"}; int n = 14;
    static const char *const code[] = {"-c:v", "libx264", "-preset", "veryfast", "-crf", "15", "-pix_fmt", "yuv420p", "-movflags", "+faststart"}, *const sound[] = {"-map", "0:v", "-map", "1:a", "-c:a", "aac", "-b:a", "192k", "-shortest"};
    if (voice) { v[n++] = "-ss"; v[n++] = skip; v[n++] = "-i"; v[n++] = voice; for (size_t i = 0; i < sizeof sound / sizeof *sound; i++) v[n++] = sound[i]; }
    char rate_[32]; snprintf(rate_, sizeof rate_, "%gM", mbps > 0 ? mbps : 24); bool hevc = codec && !strcmp(codec, "hevc");
#ifdef __APPLE__ /* the media engine encodes beside the GPU */
    if (codec) { const char *const x[] = {"-c:v", hevc ? "hevc_videotoolbox" : "h264_videotoolbox", "-b:v", rate_, "-pix_fmt", "yuv420p", "-tag:v", hevc ? "hvc1" : "avc1", "-movflags", "+faststart"}; for (size_t i = 0; i < sizeof x / sizeof *x; i++) v[n++] = x[i]; } else
#endif
    { for (size_t i = 0; i < sizeof code / sizeof *code; i++) v[n++] = code[i]; if (hevc) v[n - 9] = "libx265", v[n++] = "-x265-params", v[n++] = "log-level=error"; if (mbps > 0) v[n - (hevc ? 8 : 6)] = "-b:v", v[n - (hevc ? 7 : 5)] = rate_; }
    v[n++] = out; execvp("ffmpeg", (char *const *)v); _exit(127);
  }
  close(fd[0]); *to = fd[1]; return pid;
}
static bool look_stream(J *c, View *v) { /* fields the stream leaves out keep their value */
  if (!c) return true;
  float focus[3]; bool aim = jvec(c, "focus", focus, 3); if (!look(c, v, 1)) return false;
  J *b = jget(c, "bokeh"); if (b) v->aspect = (float)json_object_get_double(b); (void)aim; return true;
}
static bool op_animate(J *r, J *a) {
  const char *out = jstr(r, "out"), *path = jstr(r, "stream"); if (!path) path = animated ? stream_path : NULL;
  J *stills = jget(r, "stills"); if (!out && !stills) return FAIL("animate needs out"); /* stills: [{"frame":0,"out":PNG or PPM,"linear":PFM}] beside the film */
  if (!path && !jget(r, "to")) return FAIL("the scene has no stream, so animate needs to (the last frame) or stream"); /* what moves by itself still does */
  FILE *f = path ? fopen(path, "r") : NULL; if (path && !f) return FAIL("cannot read %s", path);
  uint32_t from = (uint32_t)jnum(r, "from", 0), to = (uint32_t)jnum(r, "to", 4e9), n = 0, done = 0; double fps = jnum(r, "fps", 24), dflt = jnum(r, "shutter", -1); bool pngs = out && strchr(out, '%') != NULL, ok = true; int fd = -1, status = 0; pid_t pid = 0; Shot q; Times t, sum = {0};
  const char *pc = out ? strchr(out, '%') : NULL; if (pc) { const char *e = pc + 1 + strspn(pc + 1, "0123456789"); if (*e != 'd' || strchr(e, '%') || e - pc > 3) { if (f) fclose(f); return FAIL("out takes one %%04d"); } }
  Movie *film_ = NULL; char *line = NULL; size_t cap = 0; ok = shot(r, (uint32_t)jnum(r, "w", 1280), (uint32_t)jnum(r, "h", 720), 16, &q); q.keep = (float)jnum(r, "temporal", 0); last.ok = false; View v = view0; float expo = 1, shutter = 0; bool authored = false; double length = path ? stream_length(path) : to / fps; J *drawn = jget(r, "overlay"); bool draws = !drawn || json_object_get_boolean(drawn);
  for (uint32_t i = 0; i < nobj; i++) obj[i].pose = obj[i].was = obj[i].pose0;
  while (ok && n <= to && (!f || getline(&line, &cap, f) > 0)) {
    J *e = json_tokener_parse(f ? line : "{}"); if (!e) { if (strspn(line, " \t\r\n") == strlen(line)) continue; ok = FAIL("stream line %u is not JSON", n + 1); break; }
    q.was = v; for (uint32_t i = 0; i < nobj; i++) obj[i].was = obj[i].pose;
    J *c = jget(e, "cam"), *sh = jget(c, "shutter"); if (sh) shutter = (float)json_object_get_double(sh), authored = true;
    expo = (float)jnum(e, "exposure", expo); { float t = (float)jnum(e, "time", n / fps); frame_dt = n ? t - base.animTime : 0; base.animTime = t; } J *over = json_object_get(jget(e, "overlay"));
    ok = look_stream(c, &v) && apply(jget(e, "objs")); json_object_put(e); stale = true;
    if (ok && n >= from) {
      q.view = v; if (!n) q.was = v; q.exposure = expo * (float)jnum(r, "exposure", 1); q.seed = n; q.shutter = n ? (dflt >= 0 ? (float)dflt : authored ? shutter : 0) : 0; ok = render(&q, &t); if (ok && draws) overlay_draw(cfx_hal_buffer_map(ldr), q.w, q.h, overlays, over, base.animTime, length), ok = canvas_draw(q.w, q.h, over);
      if (ok && pngs) { char name[PATH_MAX]; snprintf(name, sizeof name, out, (int)n); ok = write_png(name, cfx_hal_buffer_map(ldr), q.w, q.h); }
      for (int64_t i = 0; ok && stills && jat(stills, i); i++) if ((uint32_t)jnum(jat(stills, i), "frame", 0) == n) {
        const char *o = jstr(jat(stills, i), "out"), *l = jstr(jat(stills, i), "linear"); size_t z = o ? strlen(o) : 0;
        ok = (!o || (z > 4 && !strcmp(o + z - 4, ".ppm") ? write_ppm : write_png)(o, cfx_hal_buffer_map(ldr), q.w, q.h)) && (!l || write_pfm(l, cfx_hal_buffer_map(q.denoise ? den : color), q.w, q.h));
      }
      if (ok && out && !pngs) {
        if (!done && !voice_file() && strlen(out) > 4 && (!strcmp(out + strlen(out) - 4, ".mp4") || !strcmp(out + strlen(out) - 4, ".m4v"))) { const char *codec = jstr(r, "codec"); double mbps = jnum(r, "bitrate", 0); film_ = movie_open(out, q.w, q.h, fps, codec && !strcmp(codec, "hevc"), mbps > 0 ? mbps : 24); }
        if (film_) { if (!movie_add(film_, cfx_hal_buffer_map(ldr))) ok = FAIL("cannot encode %s", out); }
        else if (!pid && (pid = encoder(out, q.w, q.h, fps, n / fps, jstr(r, "codec"), jnum(r, "bitrate", 0), &fd)) < 0) ok = FAIL("cannot start ffmpeg");
        const uint8_t *p = cfx_hal_buffer_map(ldr); size_t left = film_ ? 0 : (size_t)q.w * q.h * 4; while (ok && left) { ssize_t k = write(fd, p, left); if (k <= 0) ok = FAIL("ffmpeg stopped; is it installed?"); else p += k, left -= (size_t)k; }
      }
      if (ok) sum.trace += t.trace, sum.gpu += t.gpu, sum.denoise += t.denoise, done++;
    }
    if (over) json_object_put(over);
    n++;
  }
  free(line); if (f) fclose(f);
  if (film_ && !movie_close(film_) && ok) ok = FAIL("cannot write %s", out);
  if (pid > 0) { close(fd); waitpid(pid, &status, 0); if (ok && status) ok = FAIL("ffmpeg could not write %s", out); }
  for (uint32_t i = 0; i < nobj; i++) obj[i].pose = obj[i].was = obj[i].pose0;
  base.animTime = 0; frame_dt = 0; stale = true; if (ok && !done) ok = FAIL("no frames in that range");
  if (ok) { json_object_object_add(a, "frames", json_object_new_int64(done)); add_times(a, &sum); if (*missing) json_object_object_add(a, "not_rendered", json_object_new_string(missing)); }
  return ok;
}
/* The loaded scene as OUT.json and OUT.bin (vertices, then triangles) for other renderers: tools/race_cycles.py. */
static bool op_dump(J *r, J *a) {
  const char *out = jstr(r, "out"); char path[PATH_MAX]; FrameUniforms f = base; if (!nobj || !out) return FAIL("dump needs a loaded scene and out"); camera(&view0, 1600, 900, &f); float at = (float)jnum(r, "time", base.animTime); if (at != base.animTime) base.animTime = at, stale = true;
  J *root = json_object_new_object(), *cam = json_object_new_object(), *ms = json_object_new_array(), *is = json_object_new_array(), *ls = json_object_new_array(), *sk = json_object_new_object(); (void)a;
#define NUM(o, k, x) json_object_object_add(o, k, (double)(x) == (int64_t)(x) ? json_object_new_int64((int64_t)(x)) : json_object_new_double(x)) /* counts keep every digit */
  json_object_object_add(cam, "pos", vec(f.pos)); json_object_object_add(cam, "right", vec(f.right)); json_object_object_add(cam, "up", vec(f.up)); json_object_object_add(cam, "fwd", vec(f.fwd)); NUM(cam, "tan_x", f.tanX); NUM(cam, "lens_radius", f.lensRadius); NUM(cam, "focus", f.focus); NUM(cam, "shift_x", f.shiftX); NUM(cam, "shift_y", f.shiftY);
  NUM(root, "max_depth", f.maxDepth); NUM(root, "diffuse", f.maxDiffuse); NUM(root, "glossy", f.maxGlossy); NUM(root, "transmission", f.maxTransmit); NUM(root, "clamp", f.clampLimit); NUM(root, "vertices", all.nv); NUM(root, "triangles", all.nt);
  for (uint32_t i = 0; i < nmat; i++) { const MaterialGpu *g = &mat[i].g; J *o = json_object_new_object(); NUM(o, "kind", g->kind); json_object_object_add(o, "col", vec(g->col)); json_object_object_add(o, "aux", vec(g->aux)); NUM(o, "rough", g->rough); NUM(o, "ior", g->ior); NUM(o, "metallic", g->metallic); NUM(o, "coat", g->strength); NUM(o, "bump", g->bumpAmp); json_object_array_add(ms, o); }
  if (!pose_takes(base.animTime)) return false;
  for (uint32_t i = 0; i < nobj; i++) pose_shape(&shape[obj[i].shape], base.animTime);
  for (uint32_t i = 0; i < nobj; i++) for (uint32_t e = 0, some = obj[i].take ? take_[obj[i].take - 1].h.bodies : shape[obj[i].shape].n; e < some; e++) {
    const Obj *q = &obj[i]; const BodyPose *body = NULL; uint32_t p = e, tint = 0; float M[3][3], t[3], col[3]; if (!q->pose.visible || (q->take && !body_at(q, e, &body, &p, &tint))) continue;
    const PartRef *w = &shape[q->shape].part[p]; const Mesh *m = &mesh[w->mesh]; place(q, &q->pose, M, t); if (body) memcpy(M, body->M, 36), memcpy(t, body->t, 12);
    for (int k = 0; k < 3; k++) { float x = (tint >> (24 - 8 * k) & 255) / 255.f; col[k] = w->col[k] * (tint ? x <= .04045f ? x / 12.92f : powf((x + .055f) / 1.055f, 2.4f) : 1); } J *o = json_object_new_object(); NUM(o, "v0", m->v0); NUM(o, "nv", m->nv); NUM(o, "t0", m->t0); NUM(o, "nt", m->nt); NUM(o, "mat", q->mat); NUM(o, "light", q->light < nlight ? (int)q->light : -1); NUM(o, "smooth", body ? q->smooth : shape[q->shape].smooth); NUM(o, "flags", q->flags); json_object_object_add(o, "col", vec(col));
    json_object_object_add(o, "x", vec(M[0])); json_object_object_add(o, "y", vec(M[1])); json_object_object_add(o, "z", vec(M[2])); json_object_object_add(o, "t", vec(t)); json_object_array_add(is, o);
  }
  for (uint32_t i = 0; i < nlight; i++) { J *o = json_object_new_object(); NUM(o, "kind", light0[i].kind); json_object_object_add(o, "rad", vec(light0[i].rad)); json_object_array_add(ls, o); }
  NUM(sk, "flags", sky.flags); NUM(sk, "hdri_rot", sky.hdriRot); NUM(sk, "hdri_strength", sky.hdriStrength); json_object_object_add(sk, "sun", vec(sky.sun)); json_object_object_add(sk, "solar", vec(sky.solar)); NUM(sk, "sun_cos", sky.sunCos); NUM(sk, "exposure", sky.solarExposure); NUM(sk, "turbidity", sky.turbidity); json_object_object_add(sk, "zenith", vec(sky.zenith)); json_object_object_add(sk, "nadir", vec(sky.nadir));
#undef NUM
  json_object_object_add(root, "camera", cam); json_object_object_add(root, "materials", ms); json_object_object_add(root, "instances", is); json_object_object_add(root, "lights", ls); json_object_object_add(root, "sky", sk);
  snprintf(path, sizeof path, "%s.json", out); bool ok = json_object_to_file(path, root) == 0; json_object_put(root); snprintf(path, sizeof path, "%s.bin", out); FILE *b = fopen(path, "wb");
  ok = ok && b && fwrite(all.v, sizeof *all.v, all.nv, b) == all.nv && fwrite(all.t, sizeof *all.t, all.nt, b) == all.nt; if (b && fclose(b)) ok = false;
  return ok || FAIL("cannot write %s", path);
}
static void op_reset(void) { for (uint32_t i = 0; i < nobj; i++) obj[i].pose = obj[i].pose0; }
static bool request(J *r, J *a) {
  const char *op = jstr(r, "op"); if (!op) return FAIL("op is missing");
  if (!strcmp(op, "load")) {
    const char *s = jstr(r, "scene"); uint64_t b = blas_built; if (!s) return FAIL("load needs scene");
    if (!load_scene(s, jstr(r, "asset_dir")) || !upload_geometry()) return false;
    uint64_t tris = 0; uint64_t bodies = 0;
    for (uint32_t i = 0; i < nobj; i++) for (uint32_t p = 0; !obj[i].take && p < shape[obj[i].shape].n; p++) tris += mesh[shape[obj[i].shape].part[p].mesh].nt;
    for (uint32_t i = 0; i < ntake; i++) { const Take *t = &take_[i]; bodies += t->h.bodies; for (uint32_t b = 0; b < t->h.bodies; b++) tris += mesh[shape[t->shape].part[t->boxes ? 0 : t->body[b].part].mesh].nt; }
    if (bodies) json_object_object_add(a, "bodies", json_object_new_int64((int64_t)bodies));
    json_object_object_add(a, "objects", json_object_new_int64(nobj)); json_object_object_add(a, "materials", json_object_new_int64(nmat)); json_object_object_add(a, "lights", json_object_new_int64(nlight)); json_object_object_add(a, "triangles", json_object_new_int64((int64_t)tris));
    json_object_object_add(a, "blas_built", json_object_new_int64((int64_t)(blas_built - b))); if (*missing) json_object_object_add(a, "not_rendered", json_object_new_string(missing));
    return true;
  }
  if (!strcmp(op, "stats")) { json_object_object_add(a, "device", json_object_new_string((char *)who)); json_object_object_add(a, "renders", json_object_new_int64((int64_t)renders)); json_object_object_add(a, "blas_built", json_object_new_int64((int64_t)blas_built)); json_object_object_add(a, "tlas_built", json_object_new_int64((int64_t)tlas_built)); return true; }
  if (!nobj) return FAIL("load a scene first");
  if (!strcmp(op, "set")) return apply(jget(r, "edits"));
  if (!strcmp(op, "reset")) { op_reset(); return load_scene(scene_path, asset_dir); }
  if (!strcmp(op, "vary")) return op_vary(r, a);
  if (!strcmp(op, "animate")) return op_animate(r, a);
  if (!strcmp(op, "dump")) return op_dump(r, a);
  if (!strcmp(op, "objects")) {
    J *l = json_object_new_array();
    for (uint32_t i = 0; i < nobj; i++) { J *o = json_object_new_object(); float lo[3], hi[3]; bounds(&obj[i], lo, hi); json_object_object_add(o, "obj", json_object_new_int64(i)); json_object_object_add(o, "type", json_object_new_string(type_name[obj[i].type])); json_object_object_add(o, "line", json_object_new_int64(obj[i].line));
      if (obj[i].mat < nmat) json_object_object_add(o, "material", json_object_new_string(mat[obj[i].mat].name)); if (obj[i].light < nlight) json_object_object_add(o, "light", json_object_new_boolean(true)); json_object_object_add(o, "lo", vec(lo)); json_object_object_add(o, "hi", vec(hi)); json_object_array_add(l, o); }
    json_object_object_add(a, "objects", l); return true;
  }
  if (!strcmp(op, "render")) {
    Shot q; Times t; const char *out = jstr(r, "out"), *lin = jstr(r, "linear"); if (!out && !lin) return FAIL("render needs out");
    if (!shot(r, (uint32_t)jnum(r, "w", 1280), (uint32_t)jnum(r, "h", 720), 16, &q) || !apply(jget(r, "edits")) || !look(jget(r, "view"), &q.view, (float)q.w / q.h) || !render(&q, &t)) return false;
    J *over = jget(r, "overlay"); if (!over || json_object_get_boolean(over)) { overlay_draw(cfx_hal_buffer_map(ldr), q.w, q.h, overlays, NULL, base.animTime, film); if (!canvas_draw(q.w, q.h, NULL)) return false; }
    double s = now(); if ((out && !write_png(out, cfx_hal_buffer_map(ldr), q.w, q.h)) || (lin && !write_pfm(lin, cfx_hal_buffer_map(q.denoise ? den : color), q.w, q.h))) return false;
    add_times(a, &t); json_object_object_add(a, "write_ms", json_object_new_double(now() - s)); if (q.exposure <= 0) json_object_object_add(a, "exposure", json_object_new_double(t.exposure));
    describe(a, &q); if (jget(jget(r, "view"), "frame")) { J *v = json_object_new_object(); json_object_object_add(v, "pos", vec(q.view.pos)); json_object_object_add(v, "target", vec(q.view.target)); json_object_object_add(v, "lens", json_object_new_double(q.view.lens)); json_object_object_add(a, "view", v); }
    return true;
  }
  return FAIL("unknown op %s", op);
}
static bool answer(J *r, FILE *to) {
  double t0 = now(); J *a = json_object_new_object(), *id = jget(r, "id"); err[0] = 0; if (id) json_object_object_add(a, "id", json_object_get(id));
  bool ok = json_object_is_type(r, json_type_object) ? request(r, a) : FAIL("invalid JSON request"); json_object_object_add(a, "ok", json_object_new_boolean(ok)); if (!ok) json_object_object_add(a, "error", json_object_new_string(err));
  char ms[32]; snprintf(ms, sizeof ms, "%.2f", now() - t0); json_object_object_add(a, "ms", json_object_new_double_s(now() - t0, ms)); fprintf(to, "%s\n", json_object_to_json_string_ext(a, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE)); fflush(to); json_object_put(a); return ok;
}
int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN); bool serve = argc == 2 && !strcmp(argv[1], "--serve");
  if (!serve && argc < 3) { fprintf(stderr, "usage: cfxr SCENE.cfx OUT.png [--w W --h H --spp N --grade aces|agx --exposure F --no-denoise --linear F.pfm --asset-dir D]\n       cfxr --serve\n"); return 2; }
  json_c_set_serialization_double_format("%.6g", JSON_C_OPTION_GLOBAL); if (!startup()) { fprintf(stderr, "cfxr: %s\n", err); return 1; }
  if (serve) {
    char *line = NULL; size_t cap = 0;
    while (getline(&line, &cap, stdin) > 0) { J *r = json_tokener_parse(line); const char *op = jstr(r, "op"); bool quit = op && !strcmp(op, "quit"); if (!quit) answer(r, stdout); if (r) json_object_put(r); if (quit) break; }
    free(line);
  } else {
    J *l = json_object_new_object(), *r = json_object_new_object(); json_object_object_add(l, "op", json_object_new_string("load")); json_object_object_add(l, "scene", json_object_new_string(argv[1])); json_object_object_add(r, "op", json_object_new_string("render")); json_object_object_add(r, "out", json_object_new_string(argv[2]));
    for (int i = 3; i < argc; i++) {
      const char *k = argv[i]; if (!strcmp(k, "--no-denoise")) { json_object_object_add(r, "denoise", json_object_new_boolean(false)); continue; }
      if (strncmp(k, "--", 2) || i + 1 == argc) { fprintf(stderr, "cfxr: bad option %s\n", k); return 2; }
      const char *v = argv[++i]; if (!strcmp(k, "--asset-dir")) json_object_object_add(l, "asset_dir", json_object_new_string(v)); else if (!strcmp(k, "--grade") || !strcmp(k, "--linear")) json_object_object_add(r, k + 2, json_object_new_string(v)); else json_object_object_add(r, k + 2, json_object_new_double(atof(v)));
    }
    if (!answer(l, stderr) || !answer(r, stderr)) return 1;
  }
  return 0; /* the OS reclaims the device */
}
