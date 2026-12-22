/* What moves by itself: simulated cloth and soft bodies (`mesh path "silk.cfxdeform?deform=1"`, played
 * from a file of baked positions; see runtime/deform_cache.h) and rigged glTF characters: `mesh path "rig.glb?clip=walk&speed=1&t=0&loop=1&lipsync=curves.json"`.
 *
 * Each frame samples the clip, poses the skeleton and deforms the rest vertices: morph targets, then
 * four-bone linear blending with cofactor normals. The acceleration structure is then refitted. It
 * runs on the CPU in threads, so every GPU backend shares it. Included by geometry.h's glTF loader. */
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { uint32_t joint[4]; float weight[4]; uint32_t morph, nmorph; } SkinVert; /* joints index the palette */
typedef struct { uint32_t slot; float p[3], n[3]; } MorphDelta;
typedef struct { int32_t parent; bool fixed; float m[16], t[3], q[4], s[3]; uint32_t weight, nweight; char *name; } RigNode;
typedef struct { uint32_t node, path, step, keys, width; float *time, *value; } Track; /* path: 0 move, 1 turn, 2 scale, 3 weights; step: 0 linear, 1 step, 2 cubic */
typedef struct { int32_t node; uint32_t slot; float *value; } Curve; /* a morph weight, or a bone's extra pitch, yaw or roll */
typedef struct { MeshVert *rest; SkinVert *skin; uint32_t n, cskin, mesh; } RigPart; /* one for each part of the asset */
typedef struct Rig {
  RigNode *node; uint32_t nnode; RigPart *part; uint32_t npart, cpart;
  uint32_t *bone; float (*bind)[16]; uint32_t nbone, cbone, cbind; int64_t *skin_base; uint32_t nskin; uint32_t *own; /* own: 1 + the palette entry of the node itself */
  MorphDelta *delta; uint32_t ndelta, cdelta; float *weight0; char **weight_name; uint32_t nweight, cweight, cname;
  Track *track; uint32_t ntrack; float duration, speed, offset; bool loop, ready; double posed; Curve *curve; uint32_t ncurve; float curve_fps; uint32_t curve_frames;
  uint32_t *weld; /* the first cache vertex at the same place: seams of the texture map do not show in the normals */
  const uint8_t *film; uint64_t film_len; uint32_t frames, nv, nt; float fps; /* a deform cache instead of a skeleton */
  const char *bad;
} Rig;

static void trs(float *m, const float *t, const float *q0, const float *s) {
  float q[4], l = sqrtf(q0[0] * q0[0] + q0[1] * q0[1] + q0[2] * q0[2] + q0[3] * q0[3]); for (int k = 0; k < 4; k++) q[k] = l > 0 ? q0[k] / l : k == 3;
  float x = q[0], y = q[1], z = q[2], w = q[3], r[9] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w), 2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w), 2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)};
  memset(m, 0, 64); for (int c = 0; c < 3; c++) for (int i = 0; i < 3; i++) m[c * 4 + i] = r[c * 3 + i] * s[c];
  memcpy(m + 12, t, 12); m[15] = 1;
}
static float *read_all(J *root, const uint8_t *bin, uint64_t nbin, J *id, uint32_t comps, uint32_t *count) { /* an accessor as floats */
  Acc a; if (!accessor(root, bin, nbin, id, &a) || a.comps != comps) return NULL;
  float *f = malloc((size_t)a.count * comps * 4); if (!f) return NULL;
  for (uint32_t i = 0; i < a.count; i++) for (uint32_t c = 0; c < comps; c++) f[(size_t)i * comps + c] = comp(&a, i, c);
  *count = a.count; return f;
}
static uint32_t add_bone(Rig *r, uint32_t node, const float *bind) {
  static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  r->bone = grow(r->bone, &r->cbone, (uint64_t)r->nbone + 1, 4); r->bind = grow(r->bind, &r->cbind, (uint64_t)r->nbone + 1, 64); r->bone[r->nbone] = node; memcpy(r->bind[r->nbone], bind ? bind : I, 64); return r->nbone++;
}
static bool rig_nodes(Rig *r, J *root) {
  J *list = jget(root, "nodes"), *skins = jget(root, "skins"); r->nnode = list ? (uint32_t)json_object_array_length(list) : 0; r->node = calloc(r->nnode + 1, sizeof *r->node); r->own = calloc(r->nnode + 1, 4);
  r->nskin = skins ? (uint32_t)json_object_array_length(skins) : 0; r->skin_base = calloc(r->nskin + 1, 8); for (uint32_t i = 0; i < r->nnode; i++) r->node[i].parent = -1;
  for (uint32_t i = 0; i < r->nnode; i++) {
    RigNode *n = &r->node[i]; J *o = jat(list, i), *kids = jget(o, "children"); n->q[3] = n->s[0] = n->s[1] = n->s[2] = 1; n->fixed = jvec(o, "matrix", n->m, 16);
    jvec(o, "translation", n->t, 3); jvec(o, "rotation", n->q, 4); jvec(o, "scale", n->s, 3); n->name = strdup(jstr(o, "name") ? jstr(o, "name") : "");
    for (int64_t k = 0; jat(kids, k); k++) { int64_t c = json_object_get_int64(jat(kids, k)); if (c < 0 || c >= r->nnode || r->node[c].parent >= 0) return false; r->node[c].parent = (int32_t)i; }
  }
  for (uint32_t i = 0; i < r->nnode; i++) { uint32_t k = 0; for (int32_t p = r->node[i].parent; p >= 0; p = r->node[p].parent) if (++k > r->nnode) return false; }
  return true;
}
/* The skin and morph targets of the `count` vertices that a primitive just appended to part `pi`. */
static bool rig_primitive(Rig *r, J *root, const uint8_t *bin, uint64_t nbin, uint32_t id, J *node, J *prim, uint32_t pi, uint32_t v0, uint32_t count) {
  while (r->npart <= pi) { r->part = grow(r->part, &r->cpart, (uint64_t)r->npart + 1, sizeof *r->part); r->part[r->npart++] = (RigPart){0}; }
  RigPart *p = &r->part[pi]; p->skin = grow(p->skin, &p->cskin, (uint64_t)v0 + count, sizeof *p->skin); p->n = v0 + count;
  J *at = jget(prim, "attributes"), *mesh = jat(jget(root, "meshes"), (int64_t)jnum(node, "mesh", -1)), *targets = jget(prim, "targets"), *skin = NULL; int64_t si = (int64_t)jnum(node, "skin", -1); Acc jo, we; uint32_t base = 0, joints = 0;
  if (jget(at, "JOINTS_0") && jget(at, "WEIGHTS_0") && (skin = jat(jget(root, "skins"), si))) {
    J *list = jget(skin, "joints"); joints = list ? (uint32_t)json_object_array_length(list) : 0; if (jget(at, "JOINTS_1")) r->bad = "more than four bones a vertex";
    if (!joints || !accessor(root, bin, nbin, jget(at, "JOINTS_0"), &jo) || !accessor(root, bin, nbin, jget(at, "WEIGHTS_0"), &we) || jo.comps != 4 || we.comps != 4 || jo.count != count || we.count != count) return false;
    if (!r->skin_base[si]) {
      uint32_t n = 0; float *inv = jget(skin, "inverseBindMatrices") ? read_all(root, bin, nbin, jget(skin, "inverseBindMatrices"), 16, &n) : NULL; if (jget(skin, "inverseBindMatrices") && (!inv || n < joints)) { free(inv); return false; }
      r->skin_base[si] = 1 + (int64_t)r->nbone; for (uint32_t k = 0; k < joints; k++) { int64_t b = json_object_get_int64(jat(list, k)); if (b < 0 || b >= r->nnode) { free(inv); return false; } add_bone(r, (uint32_t)b, inv ? inv + k * 16 : NULL); }
      free(inv);
    }
    base = (uint32_t)(r->skin_base[si] - 1);
  }
  if (!r->own[id]) r->own[id] = 1 + add_bone(r, id, NULL);
  uint32_t nt = targets && json_object_is_type(targets, json_type_array) ? (uint32_t)json_object_array_length(targets) : 0; RigNode *rn = &r->node[id];
  if (nt && !rn->nweight) {
    J *names = jget(jget(mesh, "extras"), "targetNames"), *w = jget(node, "weights"); if (!w) w = jget(mesh, "weights");
    rn->weight = r->nweight; rn->nweight = nt; r->weight0 = grow(r->weight0, &r->cweight, (uint64_t)r->nweight + nt, 4); r->weight_name = grow(r->weight_name, &r->cname, (uint64_t)r->nweight + nt, sizeof(char *));
    for (uint32_t k = 0; k < nt; k++) { J *x = jat(names, k); r->weight0[r->nweight] = (float)json_object_get_double(jat(w, k)); r->weight_name[r->nweight++] = strdup(x ? json_object_get_string(x) : ""); }
  }
  if (nt > rn->nweight) return false;
  Acc *dp = calloc(nt + 1, sizeof *dp), *dn = calloc(nt + 1, sizeof *dn); bool ok = true;
  for (uint32_t k = 0; ok && k < nt; k++) { J *t = jat(targets, k); ok = (!jget(t, "POSITION") || (accessor(root, bin, nbin, jget(t, "POSITION"), &dp[k]) && dp[k].count == count && dp[k].comps == 3)) && (!jget(t, "NORMAL") || (accessor(root, bin, nbin, jget(t, "NORMAL"), &dn[k]) && dn[k].count == count && dn[k].comps == 3)); }
  for (uint32_t i = 0; ok && i < count; i++) {
    SkinVert *v = &p->skin[v0 + i]; *v = (SkinVert){.morph = r->ndelta}; float sum = 0;
    for (uint32_t c = 0; joints && c < 4; c++) { float w = comp(&we, i, c); uint32_t j = (uint32_t)comp(&jo, i, c); if (!(w > 0)) continue; if (j >= joints) { ok = false; break; } v->joint[c] = base + j; v->weight[c] = w; sum += w; }
    if (sum > 0) for (int c = 0; c < 4; c++) v->weight[c] /= sum; else v->joint[0] = r->own[id] - 1, v->weight[0] = 1; /* it follows its node */
    for (uint32_t k = 0; k < nt; k++) {
      MorphDelta d = {.slot = rn->weight + k}; float a[3] = {0}, b[3] = {0}; for (uint32_t c = 0; c < 3; c++) { if (dp[k].p) a[c] = comp(&dp[k], i, c); if (dn[k].p) b[c] = comp(&dn[k], i, c); }
      if (dot3(a, a) < 1e-14f && dot3(b, b) < 1e-10f) continue;
      d.p[0] = a[0]; d.p[1] = -a[2]; d.p[2] = a[1]; d.n[0] = b[0]; d.n[1] = -b[2]; d.n[2] = b[1];
      r->delta = grow(r->delta, &r->cdelta, (uint64_t)r->ndelta + 1, sizeof d); r->delta[r->ndelta++] = d; v->nmorph++;
    }
  }
  free(dp); free(dn); return ok;
}
static bool rig_clip(Rig *r, J *root, const uint8_t *bin, uint64_t nbin, const char *want) {
  J *list = jget(root, "animations"), *clip = NULL; if (!list || !jat(list, 0)) return !*want;
  for (int64_t i = 0; *want && jat(list, i); i++) { const char *n = jstr(jat(list, i), "name"); if (n && !strcmp(n, want)) clip = jat(list, i); }
  if (!clip && (!*want || strspn(want, "0123456789") == strlen(want))) clip = jat(list, atoll(want));
  J *ch = jget(clip, "channels"), *sm = jget(clip, "samplers"); if (!clip || !ch) return false;
  r->track = calloc(json_object_array_length(ch) + 1, sizeof *r->track);
  for (int64_t i = 0; jat(ch, i); i++) {
    J *c = jat(ch, i), *to = jget(c, "target"), *s = jat(sm, (int64_t)jnum(c, "sampler", -1)); const char *path = jstr(to, "path"), *how = jstr(s, "interpolation"); int64_t node = (int64_t)jnum(to, "node", -1); if (!path || node < 0) continue;
    if (!s || node >= r->nnode) return false;
    static const char *const names[4] = {"translation", "rotation", "scale", "weights"}; Track t = {.node = (uint32_t)node, .step = !how || !strcmp(how, "LINEAR") ? 0 : !strcmp(how, "STEP") ? 1 : 2}; while (t.path < 4 && strcmp(path, names[t.path])) t.path++;
    t.width = t.path == 3 ? r->node[node].nweight : t.path == 1 ? 4 : 3; if (t.path == 4 || !t.width) continue;
    uint32_t values = 0, per = t.path == 3 ? 1 : t.width; t.time = read_all(root, bin, nbin, jget(s, "input"), 1, &t.keys); t.value = read_all(root, bin, nbin, jget(s, "output"), per, &values); r->track[r->ntrack++] = t;
    if (!t.time || !t.value || (uint64_t)values * per != (uint64_t)t.keys * t.width * (t.step == 2 ? 3 : 1)) return false;
    r->duration = fmaxf(r->duration, t.time[t.keys - 1]);
  }
  return true;
}
static bool rig_curves(Rig *r, const char *path) { /* tools/lipsync.py output */
  J *doc = json_object_from_file(path), *morph = jget(doc, "morph"), *bones = jget(doc, "bones"); r->curve_fps = (float)jnum(doc, "fps", 0); double frames = jnum(doc, "frames", 0); bool ok = r->curve_fps > 0 && frames >= 1 && frames < 1e7; uint32_t cap = 0; r->curve_frames = ok ? (uint32_t)frames : 0;
#define CURVE(list, n, s) do { J *l_ = list; if (!l_ || !json_object_is_type(l_, json_type_array) || json_object_array_length(l_) != r->curve_frames) { ok = false; break; } Curve c_ = {n, s, malloc(r->curve_frames * 4ul)}; for (uint32_t q_ = 0; q_ < r->curve_frames; q_++) c_.value[q_] = (float)json_object_get_double(jat(l_, q_)); r->curve = grow(r->curve, &cap, (uint64_t)r->ncurve + 1, sizeof c_); r->curve[r->ncurve++] = c_; } while (0)
  if (ok && json_object_is_type(morph, json_type_object)) { json_object_object_foreach(morph, k, v) for (uint32_t i = 0; i < r->nweight; i++) if (!strcasecmp(k, r->weight_name[i])) CURVE(v, -1, i); }
  if (ok && json_object_is_type(bones, json_type_object)) { json_object_object_foreach(bones, b, axes) {
    static const char *const turn[3] = {"pitch", "yaw", "roll"}; size_t lb = strlen(b); int32_t hit = -1;
    for (uint32_t i = 0; i < r->nnode && hit < 0; i++) { const char *n = r->node[i].name; size_t ln = strlen(n); if (ln >= lb && !strcasecmp(n + ln - lb, b) && (ln == lb || strchr(":_.", n[ln - lb - 1]))) hit = (int32_t)i; } /* mixamorig:Head */
    for (uint32_t a = 0; hit >= 0 && a < 3; a++) if (jget(axes, turn[a])) CURVE(jget(axes, turn[a]), hit, a);
  } }
#undef CURVE
  if (doc) json_object_put(doc);
  return ok;
}
static void rig_free(Rig *r) {
  if (!r) return;
  if (r->film) munmap((void *)r->film, r->film_len);
  free(r->weld);
  for (uint32_t i = 0; i < r->nnode; i++) free(r->node[i].name);
  for (uint32_t i = 0; i < r->npart; i++) free(r->part[i].rest), free(r->part[i].skin);
  for (uint32_t i = 0; i < r->ntrack; i++) free(r->track[i].time), free(r->track[i].value);
  for (uint32_t i = 0; i < r->ncurve; i++) free(r->curve[i].value);
  for (uint32_t i = 0; i < r->nweight; i++) free(r->weight_name[i]);
  free(r->node); free(r->part); free(r->bone); free(r->bind); free(r->skin_base); free(r->own); free(r->delta); free(r->weight0); free(r->weight_name); free(r->track); free(r->curve); free(r);
}

/* ---- each frame ---- */
static void track_at(const Track *c, float t, float *out) {
  uint32_t w = c->width, stride = c->step == 2 ? 3 * w : w, mid = c->step == 2 ? w : 0, lo = 0, hi = c->keys - 1;
  if (!hi || t <= c->time[0]) { memcpy(out, c->value + mid, w * 4ul); return; }
  if (t >= c->time[hi]) { memcpy(out, c->value + (size_t)hi * stride + mid, w * 4ul); return; }
  while (hi - lo > 1) { uint32_t m = (lo + hi) / 2; if (c->time[m] <= t) lo = m; else hi = m; }
  float dt = c->time[hi] - c->time[lo], u = dt > 0 ? (t - c->time[lo]) / dt : 0; const float *a = c->value + (size_t)lo * stride, *b = c->value + (size_t)hi * stride;
  if (c->step == 1) { memcpy(out, a, w * 4ul); return; }
  if (c->step == 2) { float v = u * u, x = v * u; for (uint32_t i = 0; i < w; i++) out[i] = (2 * x - 3 * v + 1) * a[w + i] + (x - 2 * v + u) * dt * a[2 * w + i] + (3 * v - 2 * x) * b[w + i] + (x - v) * dt * b[i]; return; }
  float ka = 1 - u, kb = u;
  if (c->path == 1) { float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3], s = d < 0 ? -1 : 1; d = fminf(d * s, 1); if (d < .9995f) { float th = acosf(d), k = 1 / sinf(th); ka = sinf(ka * th) * k; kb = sinf(kb * th) * k; } kb *= s; }
  for (uint32_t i = 0; i < w; i++) out[i] = a[i] * ka + b[i] * kb;
}
typedef struct { const Rig *r; const float (*pal)[16]; const float *weight; MeshVert **out; uint32_t k, of; } SkinJob;
static void *skin_some(void *p) {
  const SkinJob *j = p; const Rig *r = j->r;
  for (uint32_t q = 0; q < r->npart; q++) {
    const RigPart *part = &r->part[q]; if (!j->out[q]) continue;
    for (uint32_t i = (uint32_t)((uint64_t)part->n * j->k / j->of), e = (uint32_t)((uint64_t)part->n * (j->k + 1) / j->of); i < e; i++) {
      const SkinVert *s = &part->skin[i]; const MeshVert *v = &part->rest[i]; MeshVert *o = &j->out[q][i]; float x[3], n[3], M[16] = {0}, k[3][3], N[3], T[3]; memcpy(x, v->p, 12); memcpy(n, v->n, 12);
      for (uint32_t d = s->morph; d < s->morph + s->nmorph; d++) { const MorphDelta *m = &r->delta[d]; float w = j->weight[m->slot]; if (w != 0) for (int a = 0; a < 3; a++) x[a] += w * m->p[a], n[a] += w * m->n[a]; }
      for (int c = 0; c < 4; c++) if (s->weight[c] > 0) { const float *P = j->pal[s->joint[c]]; for (int a = 0; a < 16; a++) M[a] += s->weight[c] * P[a]; }
      cross(k[0], M + 4, M + 8); cross(k[1], M + 8, M); cross(k[2], M, M + 4); float side = dot3(M, k[0]) < 0 ? -1 : 1;
      for (int a = 0; a < 3; a++) { o->p[a] = M[a] * x[0] + M[4 + a] * x[1] + M[8 + a] * x[2] + M[12 + a]; N[a] = side * (k[0][a] * n[0] + k[1][a] * n[1] + k[2][a] * n[2]); T[a] = M[a] * v->t[0] + M[4 + a] * v->t[1] + M[8 + a] * v->t[2]; }
      if (norm3(N) > 0) memcpy(o->n, N, 12);
      if (v->t[3] != 0) { float d = dot3(N, T); for (int a = 0; a < 3; a++) T[a] -= N[a] * d; if (norm3(T) > 0) memcpy(o->t, T, 12), o->t[3] = v->t[3] * side; }
    }
  }
  return NULL;
}
/* A CFXD0001 file: 64 bytes of header, triangles, UVs, then every frame's positions (+Z up, metres). */
static const float *weld_at; /* qsort has no context */
static int weld_order(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; const float *p = weld_at + x * 3ull, *q = weld_at + y * 3ull;
  for (int k = 0; k < 3; k++) if (p[k] != q[k]) return p[k] < q[k] ? -1 : 1;
  return x < y ? -1 : x > y;
}
static bool film_open(Rig *r, const char *path) {
  uint32_t h[7]; struct stat st; int fd = open(path, O_RDONLY); if (fd < 0) return false;
  r->bad = "not a CFXD0001 deform cache"; void *p = fstat(fd, &st) || st.st_size < 64 ? MAP_FAILED : mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0); close(fd); if (p == MAP_FAILED) return false;
  r->film = p; r->film_len = (uint64_t)st.st_size; if (memcmp(p, "CFXD0001", 8)) return false;
  memcpy(h, r->film + 8, sizeof h); r->nv = h[2]; r->nt = h[3]; r->frames = h[4]; r->bad = "its deform cache has another version, or +Y up"; if (h[0] != 1 || !(h[1] & 1)) return false;
  r->bad = "its deform cache does not match its own header"; if (!r->nv || !r->nt || !r->frames || !h[5] || !h[6] || r->nv > 1u << 26 || r->nt > 1u << 26) return false;
  if (r->film_len != 64 + (uint64_t)r->nt * 12 + (uint64_t)r->nv * 8 + (uint64_t)r->frames * r->nv * 12) return false;
  const uint32_t *t = (const uint32_t *)(r->film + 64); for (uint64_t i = 0; i < r->nt * 3ull; i++) if (t[i] >= r->nv) return false;
  weld_at = (const float *)(t + r->nt * 3ull) + r->nv * 2ull; uint32_t *o = malloc(r->nv * 4ull); r->weld = malloc(r->nv * 4ull); if (!o || !r->weld) abort();
  for (uint32_t i = 0; i < r->nv; i++) o[i] = i;
  qsort(o, r->nv, 4, weld_order); for (uint32_t i = 0, first = 0; i < r->nv; i++) { if (i && memcmp(weld_at + o[i] * 3ull, weld_at + o[first] * 3ull, 12)) first = i; r->weld[o[i]] = o[first]; }
  free(o); r->fps = (float)h[5] / (float)h[6]; r->bad = NULL; return true;
}
static void film_pose(const Rig *r, float t, MeshVert *v) { /* between two frames, with fresh normals and tangents */
  const uint32_t *tri = (const uint32_t *)(r->film + 64); const float *uv = (const float *)(tri + r->nt * 3ull), *pos = uv + r->nv * 2ull;
  float x = fminf(fmaxf(t * r->fps, 0), (float)(r->frames - 1)); uint32_t f = (uint32_t)x, g = f + 1 < r->frames ? f + 1 : f; const float *a = pos + (uint64_t)f * r->nv * 3, *b = pos + (uint64_t)g * r->nv * 3; x -= (float)f;
  for (uint32_t i = 0; i < r->nv; i++) { memset(&v[i], 0, sizeof *v); for (int k = 0; k < 3; k++) v[i].p[k] = a[i * 3 + k] + (b[i * 3 + k] - a[i * 3 + k]) * x; memcpy(v[i].uv, uv + i * 2, 8); }
  for (uint32_t i = 0; i < r->nt; i++, tri += 3) {
    float e[3], q[3], n[3], d[4], w[3] = {0}; for (int k = 0; k < 3; k++) e[k] = v[tri[1]].p[k] - v[tri[0]].p[k], q[k] = v[tri[2]].p[k] - v[tri[0]].p[k];
    n[0] = e[1] * q[2] - e[2] * q[1]; n[1] = e[2] * q[0] - e[0] * q[2]; n[2] = e[0] * q[1] - e[1] * q[0]; /* its length weighs by area */
    for (int k = 0; k < 2; k++) d[k] = v[tri[1]].uv[k] - v[tri[0]].uv[k], d[2 + k] = v[tri[2]].uv[k] - v[tri[0]].uv[k];
    float det = d[0] * d[3] - d[2] * d[1]; if (fabsf(det) > 1e-20f) { float s = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]) / det; for (int k = 0; k < 3; k++) w[k] = (e[k] * d[3] - q[k] * d[1]) * s; }
    for (int c = 0; c < 3; c++) for (int k = 0; k < 3; k++) v[tri[c]].n[k] += n[k], v[tri[c]].t[k] += w[k];
  }
  for (uint32_t i = 0; i < r->nv; i++) if (r->weld[i] != i) for (int k = 0; k < 3; k++) v[r->weld[i]].n[k] += v[i].n[k];
  for (uint32_t i = 0; i < r->nv; i++) if (r->weld[i] != i) memcpy(v[i].n, v[r->weld[i]].n, 12);
  for (uint32_t i = 0; i < r->nv; i++) {
    float *n = v[i].n, *w = v[i].t, l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]); if (l > 1e-30f) for (int k = 0; k < 3; k++) n[k] /= l; else n[0] = n[1] = 0, n[2] = 1;
    float s = n[0] * w[0] + n[1] * w[1] + n[2] * w[2]; for (int k = 0; k < 3; k++) w[k] -= n[k] * s;
    l = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]); if (!(l > 1e-30f)) { if (fabsf(n[0]) < .9f) w[0] = 0, w[1] = n[2], w[2] = -n[1]; else w[0] = -n[2], w[1] = 0, w[2] = n[0]; l = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]); }
    for (int k = 0; k < 3; k++) w[k] /= l;
    w[3] = 1;
  }
}
static void rig_pose(Rig *r, double when, MeshVert **out) { /* the deformed vertices of each part at film time `when` */
  if (r->film) { if (out[0]) film_pose(r, (float)when * r->speed + r->offset, out[0]); r->posed = when; r->ready = true; return; }
  float t = (float)when * r->speed + r->offset; if (r->duration > 0) { if (r->loop) { t = fmodf(t, r->duration); if (t < 0) t += r->duration; } else t = fminf(fmaxf(t, 0), r->duration); }
  uint32_t n = r->nnode; float (*T)[10] = malloc((n + 1) * sizeof *T), (*turn)[3] = calloc(n + 1, 12), (*G)[16] = malloc((n + 1) * 64ul), (*pal)[16] = malloc((r->nbone + 1) * 64ul), *w = malloc((r->nweight + 1) * 4ul); uint32_t *stack = malloc((n + 1) * 4ul); bool *done = calloc(n + 1, 1);
  for (uint32_t i = 0; i < n; i++) memcpy(T[i], r->node[i].t, 12), memcpy(T[i] + 3, r->node[i].q, 16), memcpy(T[i] + 7, r->node[i].s, 12);
  if (r->nweight) memcpy(w, r->weight0, r->nweight * 4ul);
  for (uint32_t i = 0; i < r->ntrack; i++) { const Track *c = &r->track[i]; track_at(c, t, c->path == 3 ? w + r->node[c->node].weight : T[c->node] + (c->path == 0 ? 0 : c->path == 1 ? 3 : 7)); }
  for (uint32_t i = 0; i < r->ncurve; i++) { /* these follow the film, as the voice does */
    const Curve *c = &r->curve[i]; float x = fminf(fmaxf((float)when * r->curve_fps, 0), (float)(r->curve_frames - 1)); uint32_t f = (uint32_t)x, g = f + 1 < r->curve_frames ? f + 1 : f; float v = c->value[f] + (c->value[g] - c->value[f]) * (x - f);
    if (c->node >= 0) turn[c->node][c->slot] += v; else w[c->slot] = v;
  }
  for (uint32_t i = 0; i < n; i++) {
    uint32_t top = 0; for (int32_t k = (int32_t)i; k >= 0 && !done[k]; k = r->node[k].parent) stack[top++] = (uint32_t)k;
    while (top) {
      uint32_t k = stack[--top]; const RigNode *q = &r->node[k]; float m[16]; if (q->fixed) memcpy(m, q->m, 64); else trs(m, T[k], T[k] + 3, T[k] + 7);
      if (q->parent >= 0) mul44(m, G[q->parent], m);
      const float *a = turn[k]; if (a[0] != 0 || a[1] != 0 || a[2] != 0) { /* about the joint in model axes: roll, then pitch, then yaw */
        float o[3], sx = sinf(a[0]), cx = cosf(a[0]), sy = sinf(a[1]), cy = cosf(a[1]), sz = sinf(a[2]), cz = cosf(a[2]), X[16] = {1, 0, 0, 0, 0, cx, sx, 0, 0, -sx, cx, 0, 0, 0, 0, 1}, Y[16] = {cy, 0, -sy, 0, 0, 1, 0, 0, sy, 0, cy, 0, 0, 0, 0, 1}, Z[16] = {cz, sz, 0, 0, -sz, cz, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(o, m + 12, 12); m[12] = m[13] = m[14] = 0; mul44(m, Z, m); mul44(m, X, m); mul44(m, Y, m); memcpy(m + 12, o, 12);
      }
      memcpy(G[k], m, 64); done[k] = true;
    }
  }
  static const float up[16] = {1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1}, down[16] = {1, 0, 0, 0, 0, 0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1}; /* glTF +Y up to +Z up, and back */
  for (uint32_t b = 0; b < r->nbone; b++) { mul44(pal[b], G[r->bone[b]], r->bind[b]); mul44(pal[b], up, pal[b]); mul44(pal[b], pal[b], down); }
  enum { N = 8 }; SkinJob job[N]; pthread_t th[N]; uint32_t total = 0; for (uint32_t i = 0; i < r->npart; i++) total += r->part[i].n;
  uint32_t of = total < 4096 ? 1 : N; for (uint32_t i = 0; i < of; i++) { job[i] = (SkinJob){r, (const float (*)[16])pal, w, out, i, of}; if (i) pthread_create(&th[i], NULL, skin_some, &job[i]); }
  skin_some(&job[0]); for (uint32_t i = 1; i < of; i++) pthread_join(th[i], NULL);
  free(T); free(turn); free(G); free(pal); free(w); free(stack); free(done); r->posed = when; r->ready = true;
}
