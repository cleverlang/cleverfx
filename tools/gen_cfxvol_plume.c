// Writes a CFXV0001 (.cfxvol) test take: a rising, billowing impact dust plume.
//
//   clang -O3 -o out/gen_cfxvol_plume tools/gen_cfxvol_plume.c -lm
//   out/gen_cfxvol_plume OUT.cfxvol [nx ny nz frames fps] [--zup]
//
// Layout (CLEVERFX_V3_CONTRACT.md 1.B): 64-byte header, then `frames` blocks of nx*ny*nz f16
// extinction coefficients (m^-1), x fastest. By default the grid is +Y up (flags bit 2 unset),
// as clever-sim-fluid writes it: the plume rises along +Y and drifts along +X. The AABB
// spans x [-7, 9], y [-0.2, 11.8], z [-16, 0] m, so in CleverFX's Z-up world (x, -z, y) the
// source sits at (1, 8, 0) and the plume fills x [-7, 9], y [0, 16], z [-0.2, 11.8].
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t f16(float f) {
  uint32_t x;
  memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000u;
  int32_t e = (int32_t)((x >> 23) & 0xff) - 127 + 15;
  uint32_t m = x & 0x7fffffu;
  if (e <= 0) return (uint16_t)sign;                       // flush tiny values to zero
  if (e >= 31) return (uint16_t)(sign | 0x7bffu);          // clamp to the largest finite half
  uint32_t h = sign | ((uint32_t)e << 10) | (m >> 13);
  if ((m >> 12) & 1u) h++;                                 // round half up
  return (uint16_t)h;
}

static float hash3(int x, int y, int z) {
  uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ (uint32_t)z * 0xcb1ab31fu;
  h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
  return (float)(h >> 8) * (1.0f / 16777216.0f);
}

static float noise3(float x, float y, float z) {
  float fx = floorf(x), fy = floorf(y), fz = floorf(z);
  int ix = (int)fx, iy = (int)fy, iz = (int)fz;
  float u = x - fx, v = y - fy, w = z - fz;
  u = u * u * (3 - 2 * u); v = v * v * (3 - 2 * v); w = w * w * (3 - 2 * w);
  float a = hash3(ix, iy, iz), b = hash3(ix + 1, iy, iz), c = hash3(ix, iy + 1, iz), d = hash3(ix + 1, iy + 1, iz);
  float e = hash3(ix, iy, iz + 1), f = hash3(ix + 1, iy, iz + 1), g = hash3(ix, iy + 1, iz + 1), h = hash3(ix + 1, iy + 1, iz + 1);
  float x0 = a + (b - a) * u, x1 = c + (d - c) * u, x2 = e + (f - e) * u, x3 = g + (h - g) * u;
  float y0 = x0 + (x1 - x0) * v, y1 = x2 + (x3 - x2) * v;
  return y0 + (y1 - y0) * w;
}

static float billow(float x, float y, float z) {
  float sum = 0, amp = 0.5f, norm = 0;
  for (int o = 0; o < 5; ++o) {
    sum += amp * (1.0f - fabsf(2.0f * noise3(x, y, z) - 1.0f));
    norm += amp;
    x = x * 2.03f + 17.1f; y = y * 2.03f - 9.3f; z = z * 2.03f + 5.7f;
    amp *= 0.5f;
  }
  return sum / norm;
}

typedef struct { float born, x, z, vx, vz, vy, r0, dens, swirl; } Blob;

static float frand(void) { return (float)((double)rand() / RAND_MAX); }

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s OUT.cfxvol [nx ny nz frames fps] [--zup] [--t0 S]\n", argv[0]); return 2; }
  int nx = 128, ny = 128, nz = 128, frames = 32, fps = 24, zup = 0;
  float t0 = 0.35f;
  int pos = 0;
  for (int i = 2; i < argc; ++i) {
    if (!strcmp(argv[i], "--zup")) { zup = 1; continue; }
    if (!strcmp(argv[i], "--t0") && i + 1 < argc) { t0 = (float)atof(argv[++i]); continue; }
    int v = atoi(argv[i]);
    if (pos == 0) nx = v; else if (pos == 1) ny = v; else if (pos == 2) nz = v;
    else if (pos == 3) frames = v; else if (pos == 4) fps = v;
    ++pos;
  }
  // File-frame AABB (+Y up). With --zup the same plume is written in Z-up axes instead.
  float lo[3] = {-7.0f, -0.2f, -16.0f}, hi[3] = {9.0f, 11.8f, 0.0f};
  float src[3] = {1.0f, 0.0f, -8.0f};
  if (zup) { // (x, y, z)_yup -> (x, -z, y)_zup
    float l[3] = {lo[0], -hi[2], lo[1]}, h[3] = {hi[0], -lo[2], hi[1]};
    memcpy(lo, l, sizeof l); memcpy(hi, h, sizeof h);
  }
  FILE *f = fopen(argv[1], "wb");
  if (!f) { perror(argv[1]); return 1; }
  uint32_t flags = 1u | (zup ? 4u : 0u);
  uint32_t head[8] = {1, flags, (uint32_t)nx, (uint32_t)ny, (uint32_t)nz, (uint32_t)frames, (uint32_t)fps, 1};
  fwrite("CFXV0001", 1, 8, f);
  fwrite(head, 4, 8, f);
  fwrite(lo, 4, 3, f);
  fwrite(hi, 4, 3, f);

  // A rising column puffed out of the impact over its first second, plus a skirt of dust that
  // rolls outward along the ground and lifts slowly.
  enum { NCOL = 40, NSKIRT = 28, NB = NCOL + NSKIRT };
  Blob blobs[NB];
  srand(7);
  for (int b = 0; b < NB; ++b) {
    float a = 6.2831853f * frand();
    if (b < NCOL) {
      float rr = 1.1f * sqrtf(frand());
      blobs[b] = (Blob){.born = -0.2f + 1.0f * frand() * frand(), .x = src[0] + rr * cosf(a), .z = src[2] + rr * sinf(a),
                        .vx = 0.35f * cosf(a), .vz = 0.35f * sinf(a), .vy = 1.6f + 2.6f * frand(),
                        .r0 = 0.7f + 0.8f * frand(), .dens = 0.8f + 0.6f * frand(), .swirl = 6.2831853f * frand()};
    } else {
      float sp = 1.6f + 2.2f * frand();
      blobs[b] = (Blob){.born = -0.1f + 0.5f * frand(), .x = src[0] + 0.6f * cosf(a), .z = src[2] + 0.6f * sinf(a),
                        .vx = sp * cosf(a), .vz = sp * sinf(a), .vy = 0.25f + 0.45f * frand(),
                        .r0 = 0.55f + 0.45f * frand(), .dens = 0.9f + 0.5f * frand(), .swirl = 6.2831853f * frand()};
    }
  }
  size_t count = (size_t)nx * ny * nz;
  float *grid = malloc(count * sizeof(float));
  uint16_t *out = malloc(count * sizeof(uint16_t));
  float step[3] = {(hi[0] - lo[0]) / nx, (hi[1] - lo[1]) / ny, (hi[2] - lo[2]) / nz};
  double total = 0, peak = 0;
  for (int fr = 0; fr < frames; ++fr) {
    float t = (float)fr / fps + t0;
    memset(grid, 0, count * sizeof(float));
    for (int b = 0; b < NB; ++b) {
      float age = t - blobs[b].born;
      if (age <= 0) continue;
      // Momentum decays as each puff entrains air; the breeze (+X) grows with height.
      float carry = 1.2f * (1.0f - expf(-age / 1.2f));
      float rise = blobs[b].vy * carry;
      float r = blobs[b].r0 * (0.45f + 0.55f * (1.0f - expf(-age * 3.0f))) * (1.0f + 0.5f * age);
      float c[3] = {blobs[b].x + blobs[b].vx * carry + 0.18f * age * age + 0.25f * sinf(blobs[b].swirl + age),
                    0.55f * r + rise,
                    blobs[b].z + blobs[b].vz * carry + 0.25f * cosf(blobs[b].swirl + 1.3f * age)};
      float amp = blobs[b].dens * (1.0f - expf(-age * 7.0f)) * powf(blobs[b].r0 / r, 1.2f);
      float cc[3] = {c[0], c[1], c[2]};
      if (zup) { cc[0] = c[0]; cc[1] = -c[2]; cc[2] = c[1]; }
      float reach = 1.3f * r;
      int i0[3], i1[3];
      for (int k = 0; k < 3; ++k) {
        i0[k] = (int)floorf((cc[k] - reach - lo[k]) / step[k]);
        i1[k] = (int)ceilf((cc[k] + reach - lo[k]) / step[k]);
        int n = k == 0 ? nx : k == 1 ? ny : nz;
        if (i0[k] < 0) i0[k] = 0;
        if (i1[k] > n - 1) i1[k] = n - 1;
      }
      for (int z = i0[2]; z <= i1[2]; ++z)
        for (int y = i0[1]; y <= i1[1]; ++y)
          for (int x = i0[0]; x <= i1[0]; ++x) {
            float p[3] = {lo[0] + (x + 0.5f) * step[0], lo[1] + (y + 0.5f) * step[1], lo[2] + (z + 0.5f) * step[2]};
            float dx = (p[0] - cc[0]) / r, dy = (p[1] - cc[1]) / r, dz = (p[2] - cc[2]) / r;
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > 1.69f) continue;
            float k = 1.0f - sqrtf(d2) / 1.3f;
            grid[(size_t)x + (size_t)nx * ((size_t)y + (size_t)ny * z)] += amp * k * k * (3 - 2 * k);
          }
    }
    // Cloud-style erosion: the summed puff shape is carved by folded FBM rolling upward, so the
    // silhouette breaks into cauliflower billows and the interior keeps wisps and pockets.
    for (int z = 0; z < nz; ++z)
      for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
          size_t i = (size_t)x + (size_t)nx * ((size_t)y + (size_t)ny * z);
          float shape = grid[i];
          if (shape <= 1e-4f) { out[i] = 0; continue; }
          float p[3] = {lo[0] + (x + 0.5f) * step[0], lo[1] + (y + 0.5f) * step[1], lo[2] + (z + 0.5f) * step[2]};
          float up = zup ? p[2] : p[1], across = zup ? p[1] : p[2];
          float n = billow(p[0] * 1.05f, (up - 0.5f * t) * 1.05f, across * 1.05f);
          float detail = noise3(p[0] * 3.1f + 3.3f, (up - 0.8f * t) * 3.1f, across * 3.1f);
          float e = n * 0.85f + detail * 0.15f;
          float s = shape > 1.6f ? 1.6f : shape;
          float v = (s - (1.0f - e) * 1.05f) * 4.0f;
          v = v > 0 ? v : 0;
          v = 1.6f * v * v / (1.0f + v);
          if (v > 3.0f) v = 3.0f;
          total += v;
          if (v > peak) peak = v;
          out[i] = f16(v);
        }
    fwrite(out, 2, count, f);
  }
  fclose(f);
  printf("wrote %s: CFXV0001 %dx%dx%d, %d frames @ %d fps, %s-up, mean %.4f peak %.3f m^-1\n", argv[1], nx, ny, nz,
         frames, fps, zup ? "Z" : "Y", total / ((double)count * frames), peak);
  free(grid);
  free(out);
  return 0;
}
