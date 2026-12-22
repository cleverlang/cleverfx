/* Rigid-body simulation takes: a CFXT0001 .cfxtake moves the parts of a CGEO0001 .cgeo, or boxes.
 *
 * Take: a 64-byte header, 32 bytes of metadata for each body, then a block of poses for each frame.
 * Bodies are instances of a part, so ten thousand dominoes are one acceleration structure. Only the
 * two frames around the wanted instant are read. */
#pragma once
#include <fcntl.h>
#include <unistd.h>
#include "geometry.h"

enum { TAKE_MAX = 16, TAKE_SLOTS = 16, TAKE_BODIES = 65536 };
typedef struct { char magic[8]; uint32_t version, flags, bodies, frames, fps[2], stride, meshes; uint64_t index; uint8_t pad[16]; } TakeHeader;
typedef struct { uint32_t id, part, material, flags; float half[3]; uint32_t color; } TakeBody; /* color: 0xRRGGBBAA, alpha 0 for none */
typedef struct { float M[3][3], t[3], scale[3]; bool visible; } BodyPose; /* M: columns of rotation times scale */
typedef struct {
  int fd; TakeHeader h; TakeBody *body; uint64_t *frame; BodyPose *pose; char *raw; double posed;
  uint32_t shape, slots; float start, speed, half[3]; bool y_up, boxes, ready;
} Take;
_Static_assert(sizeof(TakeHeader) == 64 && sizeof(TakeBody) == 32, "CFXT0001");

static bool read_at(int fd, void *to, uint64_t n, uint64_t at) {
  for (uint64_t k = 0; k < n;) { ssize_t r = pread(fd, (char *)to + k, n - k, (off_t)(at + k)); if (r <= 0) return false; k += (uint64_t)r; }
  return true;
}
static void take_close(Take *t) { if (t->fd >= 0) close(t->fd); free(t->body); free(t->frame); free(t->pose); free(t->raw); *t = (Take){.fd = -1}; }
static const char *take_open(const char *path, Take *t) { /* NULL, or what is wrong */
  TakeHeader *h = &t->h; if ((t->fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) return "cannot be read";
  uint64_t size = (uint64_t)lseek(t->fd, 0, SEEK_END);
  if (!read_at(t->fd, h, 64, 0) || memcmp(h->magic, "CFXT0001", 8) || h->version != 1) return "is not a CFXT0001 take";
  if (h->flags & 4) return "holds delta frames, which must be decoded first";
  if (h->stride != (h->flags & 1 ? 48u : 32u)) return "has an unknown pose size";
  if (!h->bodies || h->bodies > TAKE_BODIES || !h->frames || h->frames > 1u << 24 || !h->fps[0] || !h->fps[1]) return "has no frames, or too many bodies";
  uint64_t block = (uint64_t)h->bodies * h->stride, first = 64 + (uint64_t)h->bodies * 32;
  t->body = malloc((size_t)h->bodies * 32); t->frame = malloc((size_t)h->frames * 8); t->pose = calloc(h->bodies, sizeof *t->pose); t->raw = malloc(block * 2);
  if (!t->body || !t->frame || !t->pose || !t->raw) return "does not fit in memory";
  if (!read_at(t->fd, t->body, (uint64_t)h->bodies * 32, 64)) return "is truncated";
  if (h->index && !read_at(t->fd, t->frame, (uint64_t)h->frames * 8, h->index)) return "is truncated";
  for (uint32_t f = 0; f < h->frames; f++) { if (!h->index) t->frame[f] = first + f * block; if (t->frame[f] < 64 || size < block || t->frame[f] > size - block) return "is truncated"; }
  return NULL;
}
static void body_pose(const char *raw, uint32_t stride, float *p, float *q, float *scale, uint32_t *flags) { /* position, quaternion xyzw, [velocity, scale,] flags */
  float f[12]; memcpy(f, raw, stride); memcpy(p, f, 12); memcpy(q, f + 3, 16); *scale = stride == 48 ? f[10] : 1; memcpy(flags, stride == 48 ? &f[11] : &f[7], 4);
}
static bool take_pose(Take *t, double when) { /* every body at film time `when` */
  if (t->ready && t->posed == when) return true;
  const TakeHeader *h = &t->h; double x = (when - t->start) * t->speed * h->fps[0] / h->fps[1], last = h->frames - 1.0; x = x < 0 ? 0 : x > last ? last : x;
  uint32_t f = (uint32_t)x; float mix = (float)(x - f); uint64_t block = (uint64_t)h->bodies * h->stride; if (f + 1 == h->frames) mix = 0;
  if (!read_at(t->fd, t->raw, block, t->frame[f]) || (mix > 0 && !read_at(t->fd, t->raw + block, block, t->frame[f + 1]))) return false;
  for (uint32_t i = 0; i < h->bodies; i++) {
    float p[3], q[4], s; uint32_t flags; body_pose(t->raw + (uint64_t)i * h->stride, h->stride, p, q, &s, &flags);
    if (mix > 0) {
      float P[3], Q[4], S; uint32_t F; body_pose(t->raw + block + (uint64_t)i * h->stride, h->stride, P, Q, &S, &F); float sign = q[0] * Q[0] + q[1] * Q[1] + q[2] * Q[2] + q[3] * Q[3] < 0 ? -1 : 1;
      for (int k = 0; k < 3; k++) p[k] += (P[k] - p[k]) * mix;
      for (int k = 0; k < 4; k++) q[k] += (Q[k] * sign - q[k]) * mix;
      s += (S - s) * mix; if (mix >= .5f) flags = F;
    }
    float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]; if (n > 1e-20f) { n = 1 / sqrtf(n); for (int k = 0; k < 4; k++) q[k] *= n; } else q[0] = q[1] = q[2] = 0, q[3] = 1;
    float a = q[0], b = q[1], c = q[2], w = q[3], m[4][3] = {{1 - 2 * (b * b + c * c), 2 * (a * b + c * w), 2 * (a * c - b * w)}, {2 * (a * b - c * w), 1 - 2 * (a * a + c * c), 2 * (b * c + a * w)}, {2 * (a * c + b * w), 2 * (b * c - a * w), 1 - 2 * (a * a + b * b)}, {p[0], p[1], p[2]}};
    if (t->y_up) for (int k = 0; k < 4; k++) { float y = m[k][1]; m[k][1] = -m[k][2]; m[k][2] = y; }
    BodyPose *o = &t->pose[i]; const float *half = t->body[i].half; bool sized = t->boxes && half[0] > 0 && half[1] > 0 && half[2] > 0; memcpy(o->t, m[3], 12);
    for (int k = 0; k < 3; k++) { o->scale[k] = s * (sized ? half[k] / t->half[k] : 1); for (int e = 0; e < 3; e++) o->M[k][e] = m[k][e] * o->scale[k]; }
    o->visible = flags & 1 && s != 0 && isfinite(p[0] + p[1] + p[2] + s);
  }
  t->posed = when; t->ready = true; return true;
}

/* CGEO0001: vertices, triangles and meshlets, then parts, each 16-byte aligned. A part turns about its centre of mass. */
static const char *load_cgeo(const uint8_t *b, uint64_t n, Asset *out) {
  uint32_t h[8]; float box[6]; typedef struct { uint32_t v0, nv, t0, nt; float com[3], mass[5], lo[3]; uint32_t material; } Piece; _Static_assert(sizeof(Piece) == 64, "CgeoPart");
  if (n < 64 || memcmp(b, "CGEO0001", 8)) return "is not a CGEO0001 file";
  memcpy(h, b + 8, 32); memcpy(box, b + 40, 24); if (h[0] != 1 || !h[2] || !h[3]) return "is empty or a newer version";
#define AFTER(at, count, size) (((at) + (uint64_t)(count) * (size) + 15) & ~15ull)
  uint64_t verts = 64, tris = AFTER(verts, h[2], 32), lets = AFTER(tris, h[3], 12), parts = AFTER(lets, h[4], 48), end = parts + (uint64_t)h[5] * 64;
#undef AFTER
  if (tris > n || lets > n + 15 || (h[5] && end > n) || tris + (uint64_t)h[3] * 12 > n) return "is truncated";
  uint32_t count = h[5] ? h[5] : 1; bool global = true, local = true;
  for (int pass = 0; pass < 2; pass++) for (uint32_t i = 0; i < count; i++) {
    Piece p = {0, h[2], 0, h[3], {(box[0] + box[3]) / 2, (box[1] + box[4]) / 2, (box[2] + box[5]) / 2}, {0}, {0}, 0}; if (h[5]) memcpy(&p, b + parts + (uint64_t)i * 64, 64);
    if (!p.nt || (uint64_t)p.v0 + p.nv > h[2] || (uint64_t)p.t0 + p.nt > h[3]) return "has a part outside its mesh";
    Geo *g = NULL; char name[24];
    if (pass) {
      snprintf(name, sizeof name, "%u", i); g = &asset_part(out, name)->g;
      for (uint32_t k = 0; k < p.nv; k++) { float v[8]; memcpy(v, b + verts + (uint64_t)(p.v0 + k) * 32, 32); vert(g, v[0] - p.com[0], v[1] - p.com[1], v[2] - p.com[2], v[3], v[4], v[5], v[6], v[7]); }
    }
    for (uint32_t k = 0; k < p.nt; k++) {
      uint32_t t[3]; memcpy(t, b + tris + (uint64_t)(p.t0 + k) * 12, 12); /* indices count from the mesh, or in some files from the part */
      if (!pass) { for (int e = 0; e < 3; e++) { if (t[e] < p.v0 || t[e] - p.v0 >= p.nv) global = false; if (t[e] >= p.nv) local = false; } }
      else { uint32_t o = global ? p.v0 : 0; tri(g, t[0] - o, t[1] - o, t[2] - o); }
    }
    if (pass && !g->nt) return "has a part without area";
    if (!pass && i + 1 == count && !global && !local) return "has triangles outside their part";
  }
  return NULL;
}
