/* Smoke, dust and fog: CFXV0001 (.cfxvol) density grids, and procedural puffs baked into one each frame.
 *
 * File: a 64-byte header, then frames of nx*ny*nz f16 extinction coefficients (1/m), x fastest.
 * On the GPU all grids share one heap of u32: voxels as unorm16 pairs of each grid's peak, then
 * the majorants, one u32 for each cell of VOL_CELL^3 voxels: the largest voxel that a trilinear
 * lookup inside the cell can reach. The bounce kernel tracks rays through it (wavefront.clvr). */
#pragma once
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { VOL_MAX = 4, VOL_CELL = 8 };
typedef struct { float row[3][4]; uint32_t dims[3], cells[3], voxels, majorants; float scale; uint32_t instance, count, pad; } VolumeGrid; /* types.clvr */
_Static_assert(sizeof(VolumeGrid) == 96, "VolumeGrid");
typedef struct { char magic[8]; uint32_t version, flags, dims[3], frames, fps[2]; float lo[3], hi[3]; } VolHeader;
_Static_assert(sizeof(VolHeader) == 64, "VolHeader");
typedef struct { float pos[3], time, drift[2], rise, radius, density, growth, life, seed[3]; } Puff; /* dust kicked up at pos */
enum { PUFF_MAX = 512 };
typedef struct { int fd; VolHeader h; float density, albedo[3], g, pos[3], start, speed; bool z_up; uint64_t frame_bytes; Puff *puff; uint32_t npuff; float freq, step; } Volume;

static const char *volume_open(const char *path, Volume *v) { /* NULL, or what is wrong */
  v->fd = open(path, O_RDONLY | O_CLOEXEC); if (v->fd < 0) return "cannot be read";
  VolHeader *h = &v->h; const char *bad = NULL; uint64_t n = 1; off_t size = lseek(v->fd, 0, SEEK_END);
  if (pread(v->fd, h, 64, 0) != 64 || memcmp(h->magic, "CFXV0001", 8) || h->version != 1 || (h->flags & ~7u) || !(h->flags & 1)) bad = "is not a CFXV0001 volume";
  else if (!h->frames || !h->fps[0] || !h->fps[1]) bad = "has no frames";
  for (int k = 0; !bad && k < 3; k++) { if (!h->dims[k] || h->dims[k] > 2048 || !(h->hi[k] > h->lo[k])) bad = "has an unusable grid"; n *= h->dims[k]; }
  if (!bad && n > 1u << 28) bad = "has more than 268435456 voxels";
  v->frame_bytes = n * (h->flags & 2 ? 4 : 2); if (!bad && (uint64_t)size < 64 + v->frame_bytes * h->frames) bad = "is truncated";
  if (bad) close(v->fd), v->fd = -1;
  return bad;
}
static float half_value(uint16_t x) { /* extinction: negative and non-finite values are empty */
  uint32_t e = x >> 10 & 31, m = x & 1023; if (x >> 15 || e == 31) return 0;
  return e ? ldexpf((float)(m | 1024), (int)e - 25) : ldexpf((float)m, -24);
}
typedef struct { const uint16_t *a, *b; uint32_t step; float mix; const float *half; float *out; uint64_t from, to; float peak; } VolBlend;
static void *vol_blend(void *p) {
  VolBlend *j = p; float peak = 0;
  for (uint64_t i = j->from; i < j->to; i++) { float x = j->half[j->a[i * j->step]]; if (j->b) x += (j->half[j->b[i * j->step]] - x) * j->mix; j->out[i] = x; if (x > peak) peak = x; }
  j->peak = peak; return NULL;
}
/* ---- puffs: born at `time`, they blast outward, rise, drift and thin until they settle (runtime/volume.metal) ---- */
static float puff_hash(int32_t x, int32_t y, int32_t z) {
  uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ (uint32_t)z * 0xcb1ab31fu; h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16; return (float)(h >> 8) * 0x1p-24f;
}
static float puff_noise(const float *p) {
  int32_t c[3]; float u[3], n[2][2]; for (int k = 0; k < 3; k++) { float i = floorf(p[k]), f = p[k] - i; c[k] = (int32_t)i; u[k] = f * f * (3 - 2 * f); }
  for (int z = 0; z < 2; z++) for (int y = 0; y < 2; y++) { float a = puff_hash(c[0], c[1] + y, c[2] + z), b = puff_hash(c[0] + 1, c[1] + y, c[2] + z); n[z][y] = a + (b - a) * u[0]; }
  float a = n[0][0] + (n[0][1] - n[0][0]) * u[1], b = n[1][0] + (n[1][1] - n[1][0]) * u[1]; return a + (b - a) * u[2];
}
static float puff_radius(const Puff *f, float age) { return f->radius * (.3f + .7f * (1 - expf(-age * 4))) * (1 + f->growth * fminf(age / f->life, 3)); }
static void puff_centre(const Puff *f, float age, float *c) { c[0] = f->pos[0] + f->drift[0] * age; c[1] = f->pos[1] + f->drift[1] * age; c[2] = f->pos[2] + f->rise * f->life * (1 - expf(-age / f->life)) + .45f * puff_radius(f, age); }
static float puff_density(const Puff *f, const float *x, float age, float freq, float r, const float *c) {
  float q[3] = {(x[0] - c[0]) / r, (x[1] - c[1]) / r, (x[2] - c[2]) / r * 1.35f}, d = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]); if (d > 1.6f) return 0;
  float k = freq / fmaxf(f->radius, .05f), n[3] = {x[0] * k + f->seed[0], x[1] * k + f->seed[1], x[2] * k + f->seed[2] - .35f * age}, sum = 0, amp = .5f; static const float shift[3] = {17.1f, -9.3f, 5.7f};
  for (int o = 0; o < 4; o++, amp *= .5f) { sum += amp * (1 - fabsf(2 * puff_noise(n) - 1)); for (int a = 0; a < 3; a++) n[a] = n[a] * 2.03f + shift[a]; }
  float billow = sum / .9375f, e = (d + .75f * (.55f - billow) - .35f) / .65f; e = e < 0 ? 0 : e > 1 ? 1 : e; float body = 1 - e * e * (3 - 2 * e); if (body <= 0) return 0;
  return f->density * (1 - expf(-age * 9)) * expf(-age / f->life) * powf(f->radius / r, 1.5f) * body * (.35f + .9f * billow);
}
static const char *puff_add(Volume *v, Puff f) { /* NULL, or what is wrong */
  if (v->npuff == PUFF_MAX) return "more than 512 dust puffs"; if (!(f.radius > 0) || !(f.density >= 0) || !(f.life > 0)) return "a dust puff needs radius > 0, density >= 0 and life > 0";
  if (!v->puff) v->puff = malloc(PUFF_MAX * sizeof f);
  if (f.life < .05f) f.life = .05f;
  uint32_t h = (v->npuff + 1) * 0x9e3779b9u; for (int k = 0; k < 3; k++) { h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12; f.seed[k] = (float)(h & 0xffff) / 65536 * 97; } /* neighbours never billow alike */
  v->puff[v->npuff++] = f; return NULL;
}
static void puff_grid(Volume *v, uint32_t res) { /* one grid over every puff's visible life, which is four times its decay time */
  float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY}, ground = INFINITY, longest = 0;
  for (uint32_t i = 0; i < v->npuff; i++) for (int s = 0; s <= 8; s++) {
    const Puff *f = &v->puff[i]; float age = f->life * s * .5f, c[3], reach = 1.6f * 1.15f * puff_radius(f, age); puff_centre(f, age, c); ground = fminf(ground, f->pos[2]);
    for (int k = 0; k < 3; k++) lo[k] = fminf(lo[k], c[k] - reach), hi[k] = fmaxf(hi[k], c[k] + reach);
  }
  lo[2] = fmaxf(lo[2], ground - .5f); for (int k = 0; k < 3; k++) longest = fmaxf(longest, hi[k] - lo[k]);
  v->step = longest / (float)res; v->z_up = true;
  for (int k = 0; k < 3; k++) { uint32_t n = (uint32_t)ceilf((hi[k] - lo[k]) / v->step); v->h.dims[k] = n < 8 ? 8 : n > 256 ? 256 : n; v->h.lo[k] = lo[k]; v->h.hi[k] = lo[k] + (float)v->h.dims[k] * v->step; }
}
typedef struct { const Volume *v; float t, *out; uint32_t k, of; float peak; } PuffJob;
static void *puff_slices(void *p) {
  PuffJob *j = p; const Volume *v = j->v; const uint32_t *d = v->h.dims; float peak = 0;
  for (uint32_t z = j->k; z < d[2]; z += j->of) memset(j->out + (uint64_t)z * d[1] * d[0], 0, (uint64_t)d[1] * d[0] * 4);
  for (uint32_t i = 0; i < v->npuff; i++) {
    const Puff *f = &v->puff[i]; float age = j->t - f->time, c[3], r; if (!(age > 0) || age > 5 * f->life) continue;
    r = puff_radius(f, age); puff_centre(f, age, c); uint32_t a[3], b[3];
    for (int k = 0; k < 3; k++) { float R = 1.6f * r / (k == 2 ? 1.35f : 1), x = floorf((c[k] - R - v->h.lo[k]) / v->step), y = ceilf((c[k] + R - v->h.lo[k]) / v->step); a[k] = x < 0 ? 0 : (uint32_t)x; b[k] = y < 0 ? 0 : y > (float)d[k] ? d[k] : (uint32_t)y; }
    for (uint32_t z = a[2]; z < b[2]; z++) if (z % j->of == j->k) for (uint32_t y = a[1]; y < b[1]; y++) for (uint32_t x = a[0]; x < b[0]; x++) {
      float w[3] = {v->h.lo[0] + ((float)x + .5f) * v->step, v->h.lo[1] + ((float)y + .5f) * v->step, v->h.lo[2] + ((float)z + .5f) * v->step}, *o = &j->out[((uint64_t)z * d[1] + y) * d[0] + x]; *o += puff_density(f, w, age, v->freq, r, c); if (*o > peak) peak = *o;
    }
  }
  j->peak = peak; return NULL;
}
/* The grid at film time t, appended to the heap. */
static bool volume_bake(const Volume *v, double t, VolumeGrid *g, uint32_t **heap, uint64_t *used, uint64_t *cap) {
  static float *half; if (!half) { half = malloc(65536 * 4); for (int i = 0; i < 65536; i++) half[i] = half_value((uint16_t)i); }
  const VolHeader *h = &v->h; const uint32_t *d = h->dims; uint64_t n = (uint64_t)d[0] * d[1] * d[2];
  double x = v->puff ? 0 : (t - v->start) * v->speed * h->fps[0] / h->fps[1], last = v->puff ? 0 : h->frames - 1.0; x = x < 0 ? 0 : x > last ? last : x;
  uint64_t f = (uint64_t)x; float mix = (float)(x - (double)f); bool two = mix > 0 && f + 1 < h->frames, ok = true;
  uint16_t *raw = malloc(v->frame_bytes * (two ? 2 : 1) + 1); float *val = malloc(n * 4); if (!raw || !val) { free(raw); free(val); return false; }
  for (uint64_t at = 0, want = v->puff ? 0 : v->frame_bytes * (two ? 2 : 1); ok && at < want;) { ssize_t k = pread(v->fd, (char *)raw + at, want - at, (off_t)(64 + f * v->frame_bytes + at)); if (k <= 0) ok = false; else at += (uint64_t)k; }
  enum { N = 8 }; VolBlend job[N]; pthread_t th[N]; float peak = 0;
  if (v->puff) {
    PuffJob pj[N]; for (uint32_t i = 0; i < N; i++) { pj[i] = (PuffJob){v, (float)t, val, i, N, 0}; pthread_create(&th[i], NULL, puff_slices, &pj[i]); }
    for (int i = 0; i < N; i++) { pthread_join(th[i], NULL); if (pj[i].peak > peak) peak = pj[i].peak; }
  } else if (ok) {
    for (int i = 0; i < N; i++) { job[i] = (VolBlend){raw, two ? raw + v->frame_bytes / 2 : NULL, h->flags & 2 ? 2 : 1, mix, half, val, n * i / N, n * (i + 1) / N, 0}; pthread_create(&th[i], NULL, vol_blend, &job[i]); }
    for (int i = 0; i < N; i++) { pthread_join(th[i], NULL); if (job[i].peak > peak) peak = job[i].peak; }
  }
  uint32_t c[3]; for (int k = 0; k < 3; k++) c[k] = (d[k] + VOL_CELL - 1) / VOL_CELL;
  uint64_t cells = (uint64_t)c[0] * c[1] * c[2], words = (n + 1) / 2, need = *used + words + cells; if (need > UINT32_MAX) ok = false;
  if (ok && need > *cap) { uint32_t *p = realloc(*heap, need * 4); if (p) *heap = p, *cap = need; else ok = false; }
  if (ok) {
    uint16_t *q = (uint16_t *)(*heap + *used); uint32_t *m = *heap + *used + words; float k = peak > 0 ? 65535 / peak : 0; q[words * 2 - 1] = 0; memset(m, 0, cells * 4);
    for (uint64_t i = 0; i < n; i++) q[i] = (uint16_t)fminf(val[i] * k + .5f, 65535);
    for (uint32_t z = 0; z < d[2]; z++) for (uint32_t y = 0; y < d[1]; y++) { /* a voxel reaches the cells within one voxel of it */
      const uint16_t *row = q + ((uint64_t)z * d[1] + y) * d[0]; uint32_t z0 = (z ? z - 1 : 0) / VOL_CELL, z1 = (z + 1 < d[2] ? z + 1 : z) / VOL_CELL, y0 = (y ? y - 1 : 0) / VOL_CELL, y1 = (y + 1 < d[1] ? y + 1 : y) / VOL_CELL;
      for (uint32_t cx = 0; cx < c[0]; cx++) {
        uint32_t a = cx * VOL_CELL, b = a + VOL_CELL + 1, top = 0; a = a ? a - 1 : 0; if (b > d[0]) b = d[0];
        for (uint32_t i = a; i < b; i++) if (row[i] > top) top = row[i];
        if (top) for (uint32_t cz = z0; cz <= z1; cz++) for (uint32_t cy = y0; cy <= y1; cy++) { uint32_t *o = &m[cx + (uint64_t)c[0] * (cy + (uint64_t)c[1] * cz)]; if (top > *o) *o = top; }
      }
    }
    *g = (VolumeGrid){.dims = {d[0], d[1], d[2]}, .cells = {c[0], c[1], c[2]}, .voxels = (uint32_t)*used, .majorants = (uint32_t)(*used + words), .scale = peak * v->density / 65535};
    /* world (Z up) to voxels; a Y-up file keeps (x, -z, y) */
    static const float z_up[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, y_up[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
    for (int a = 0; a < 3; a++) {
      const float *r = v->z_up ? z_up[a] : y_up[a]; float s = d[a] / (h->hi[a] - h->lo[a]), o = -h->lo[a];
      for (int b = 0; b < 3; b++) g->row[a][b] = r[b] * s, o -= r[b] * v->pos[b];
      g->row[a][3] = o * s;
    }
    *used = need;
  }
  free(raw); free(val); return ok;
}
