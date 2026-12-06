/* Radiance RGBE decoder and solid-angle-weighted distribution. C99, no dependencies. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned width, height;
  float *rgba, *marginal, *conditional;
  float mean[3];
} HdriImage;

static void hdri_free(HdriImage *im) {
  free(im->rgba);
  free(im->marginal);
  free(im->conditional);
  *im = (HdriImage){0};
}

static int hdri_scanline(FILE *f, uint8_t *row, unsigned n) {
  uint8_t first[4];
  if (fread(first, 1, 4, f) != 4) return 0;
  if (n >= 8 && n <= 32767 && first[0] == 2 && first[1] == 2 && !(first[2] & 128)) {
    if ((unsigned)(first[2] * 256 + first[3]) != n) return 0;
    for (unsigned channel = 0; channel < 4; ++channel) {
      for (unsigned x = 0; x < n;) {
        int code = fgetc(f);
        if (code <= 0) return 0;
        unsigned count = code > 128 ? code - 128 : code;
        if (count > n - x) return 0;
        int value = code > 128 ? fgetc(f) : 0;
        if (value == EOF) return 0;
        while (count--) {
          if (code <= 128) value = fgetc(f);
          if (value == EOF) return 0;
          row[x++ * 4 + channel] = (uint8_t)value;
        }
      }
    }
    return 1;
  }

  // Old Radiance files use interleaved pixels and may contain legacy run packets.
  unsigned x = 0, shift = 0;
  while (1) {
    if (first[0] == 1 && first[1] == 1 && first[2] == 1) {
      if (!x || shift >= 32) return 0;
      uint64_t count = (uint64_t)first[3] << shift;
      if (count > n - x) return 0;
      while (count--) {
        memcpy(row + 4 * x, row + 4 * (x - 1), 4);
        ++x;
      }
      shift += 8;
    } else {
      memcpy(row + 4 * x++, first, 4);
      shift = 0;
    }
    if (x == n) return 1;
    if (fread(first, 1, 4, f) != 4) return 0;
  }
}

static int hdri_read(FILE *f, HdriImage *im) {
  char line[1024], a[3], b[3], extra;
  unsigned major, minor;
  int format = 0;
  if (!fgets(line, sizeof(line), f) ||
      (strncmp(line, "#?RADIANCE", 10) && strncmp(line, "#?RGBE", 6))) return 0;
  while (fgets(line, sizeof(line), f)) {
    if (line[0] == '\n' || (line[0] == '\r' && line[1] == '\n')) break;
    if (strncmp(line, "FORMAT=32-bit_rle_rgbe", 22) == 0 &&
        (line[22] == '\r' || line[22] == '\n')) format = 1;
  }
  if (!format || !fgets(line, sizeof(line), f) ||
      sscanf(line, "%2s %u %2s %u %c", a, &major, b, &minor, &extra) != 4 ||
      (a[0] != '+' && a[0] != '-') || (b[0] != '+' && b[0] != '-') ||
      (a[1] != 'X' && a[1] != 'Y') || (b[1] != 'X' && b[1] != 'Y') ||
      a[1] == b[1] || !major || !minor || major > 16384 || minor > 16384 ||
      (uint64_t)major * minor > 32u * 1024u * 1024u) return 0;

  unsigned w = a[1] == 'X' ? major : minor, h = a[1] == 'Y' ? major : minor;
  *im = (HdriImage){ .width = w, .height = h,
    .rgba = malloc((size_t)w * h * 4 * sizeof(float)),
    .marginal = malloc((h + 1) * sizeof(float)),
    .conditional = malloc((size_t)(w + 1) * h * sizeof(float))
  };
  uint8_t *row = malloc(minor * 4);
  if (!im->rgba || !im->marginal || !im->conditional || !row) goto failed;
  for (unsigned i = 0; i < major; ++i) {
    if (!hdri_scanline(f, row, minor)) goto failed;
    for (unsigned j = 0; j < minor; ++j) {
      unsigned ix = a[1] == 'X' ? i : j, iy = a[1] == 'Y' ? i : j;
      unsigned x = (a[1] == 'X' ? a[0] : b[0]) == '+' ? ix : w - 1 - ix;
      unsigned y = (a[1] == 'Y' ? a[0] : b[0]) == '-' ? iy : h - 1 - iy;
      const uint8_t *rgbe = row + j * 4;
      float *dest = im->rgba + ((size_t)y * w + x) * 4;
      float scale = rgbe[3] ? ldexpf(1.0f, (int)rgbe[3] - 136) : 0.0f;
      for (unsigned c = 0; c < 3; ++c) dest[c] = rgbe[c] * scale;
      dest[3] = 1.0f;
    }
  }
  free(row);

  const double pi = 3.14159265358979323846;
  double *rows = calloc(h + 1, sizeof(double));
  if (!rows) { hdri_free(im); return 0; }
  double integral[3] = {0};
  for (unsigned y = 0; y < h; ++y) {
    float *cdf = im->conditional + (size_t)y * (w + 1);
    const float *rgb = im->rgba + (size_t)y * w * 4;
    double sum = 0, channels[3] = {0};
    for (unsigned x = 0; x < w; ++x) {
      for (unsigned c = 0; c < 3; ++c) channels[c] += rgb[x * 4 + c];
    }
    sum = channels[0] * 0.2126 + channels[1] * 0.7152 + channels[2] * 0.0722;
    double area = cos(pi * y / h) - cos(pi * (y + 1) / h);
    for (unsigned c = 0; c < 3; ++c) integral[c] += channels[c] * area;
    rows[y + 1] = rows[y] + sum * area;
    double partial = 0;
    cdf[0] = 0;
    for (unsigned x = 0; x < w; ++x) {
      partial += rgb[x * 4] * 0.2126 + rgb[x * 4 + 1] * 0.7152 + rgb[x * 4 + 2] * 0.0722;
      cdf[x + 1] = sum > 0 ? (float)(partial / sum) : (float)(x + 1) / w;
    }
    cdf[w] = 1;
  }
  for (unsigned y = 0; y <= h; ++y)
    im->marginal[y] = rows[h] > 0 ? (float)(rows[y] / rows[h]) : (float)((1 - cos(pi * y / h)) * 0.5);
  for (unsigned c = 0; c < 3; ++c) im->mean[c] = (float)(integral[c] / (2.0 * w));
  free(rows);
  return 1;

failed:
  free(row);
  hdri_free(im);
  return 0;
}
