/* Parallel PNG writer for the session's hot path.
 *
 * Rows use the PNG "Sub" filter. The image is split into horizontal strips that are deflated
 * concurrently (level 1) as raw streams ending in a sync flush, so their concatenation is one
 * valid zlib stream; the Adler-32 checksums are combined. ImageIO's PNG encoder takes about
 * 250 ms for a 1080p frame; this takes a few milliseconds.
 */
#pragma once
#include <zlib.h>
#include <dispatch/dispatch.h>

static void png_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static void png_chunk(NSMutableData *out, const char *type, const void *data, uint32_t len) {
  uint8_t head[8];
  png_be32(head, len);
  memcpy(head + 4, type, 4);
  [out appendBytes:head length:8];
  if (len) [out appendBytes:data length:len];
  uLong crc = crc32(0L, (const Bytef *)type, 4);
  if (len) crc = crc32(crc, data, len);
  uint8_t tail[4];
  png_be32(tail, (uint32_t)crc);
  [out appendBytes:tail length:4];
}

// bgra: 8-bit BGRA rows (the session's shared tonemap texture), written as 8-bit RGB.
static NSData *png_encode_bgra(const uint8_t *bgra, uint32_t w, uint32_t h, size_t bpr) {
  const size_t rowBytes = 1 + (size_t)w * 3;
  const uint32_t stripRows = 32;
  const uint32_t strips = (h + stripRows - 1) / stripRows;
  NSMutableArray<NSMutableData *> *parts = [NSMutableArray arrayWithCapacity:strips];
  uLong *adlers = calloc(strips, sizeof(uLong));
  for (uint32_t s = 0; s < strips; s++) [parts addObject:[NSMutableData data]];
  __block BOOL failed = NO;
  dispatch_apply(strips, DISPATCH_APPLY_AUTO, ^(size_t s) {
    uint32_t y0 = (uint32_t)s * stripRows, y1 = MIN(h, y0 + stripRows);
    size_t rawLen = (size_t)(y1 - y0) * rowBytes;
    uint8_t *raw = malloc(rawLen);
    for (uint32_t y = y0; y < y1; y++) {
      const uint8_t *src = bgra + (size_t)y * bpr;
      uint8_t *row = raw + (size_t)(y - y0) * rowBytes;
      row[0] = 1; // Sub filter
      uint8_t pr = 0, pg = 0, pb = 0;
      for (uint32_t x = 0; x < w; x++) {
        uint8_t r = src[x * 4 + 2], g = src[x * 4 + 1], b = src[x * 4 + 0];
        row[1 + x * 3] = (uint8_t)(r - pr);
        row[2 + x * 3] = (uint8_t)(g - pg);
        row[3 + x * 3] = (uint8_t)(b - pb);
        pr = r; pg = g; pb = b;
      }
    }
    adlers[s] = adler32(adler32(0L, Z_NULL, 0), raw, (uInt)rawLen);
    z_stream z = {0};
    if (deflateInit2(&z, 1, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) { failed = YES; free(raw); return; }
    NSMutableData *part = parts[s];
    part.length = deflateBound(&z, rawLen) + 16;
    z.next_in = raw;
    z.avail_in = (uInt)rawLen;
    z.next_out = part.mutableBytes;
    z.avail_out = (uInt)part.length;
    int rc = deflate(&z, s + 1 == strips ? Z_FINISH : Z_SYNC_FLUSH);
    if ((s + 1 == strips && rc != Z_STREAM_END) || (s + 1 != strips && rc != Z_OK)) failed = YES;
    part.length = z.total_out;
    deflateEnd(&z);
    free(raw);
  });
  if (failed) { free(adlers); return nil; }
  uLong adler = adlers[0];
  for (uint32_t s = 1; s < strips; s++) {
    uint32_t y0 = s * stripRows, y1 = MIN(h, y0 + stripRows);
    adler = adler32_combine(adler, adlers[s], (z_off_t)((y1 - y0) * rowBytes));
  }
  free(adlers);

  NSMutableData *idat = [NSMutableData dataWithCapacity:(NSUInteger)w * h];
  const uint8_t zhead[2] = { 0x78, 0x01 };
  [idat appendBytes:zhead length:2];
  for (NSData *part in parts) [idat appendData:part];
  uint8_t ad[4];
  png_be32(ad, (uint32_t)adler);
  [idat appendBytes:ad length:4];

  NSMutableData *out = [NSMutableData dataWithCapacity:idat.length + 64];
  const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
  [out appendBytes:sig length:8];
  uint8_t ihdr[13];
  png_be32(ihdr, w);
  png_be32(ihdr + 4, h);
  ihdr[8] = 8;  // bit depth
  ihdr[9] = 2;  // truecolor RGB
  ihdr[10] = ihdr[11] = ihdr[12] = 0;
  png_chunk(out, "IHDR", ihdr, 13);
  const uint8_t srgb = 0; // perceptual
  png_chunk(out, "sRGB", &srgb, 1);
  png_chunk(out, "IDAT", idat.bytes, (uint32_t)idat.length);
  png_chunk(out, "IEND", NULL, 0);
  return out;
}
