/* `overlay` statements and the "overlay" lists of stream frames: text, badges, bars and panels drawn over
 * the graded frame. Both are JSON objects with the statement's keys: k (text | badge | bar | panel), text, x, y,
 * w, h, size, weight, color, bg, alpha, align, tracking, shadow, radius, track, progress, start, end, fadein,
 * fadeout, slide, typeon. x and y are fractions of the frame, y up; sizes are pixels at 1080p.
 * CoreText draws straight into the frame's memory on macOS, type.h elsewhere (and with CLEVERFX_TEXT=portable). */
#pragma once
#include "type.h"

static J *overlay_item(char **t, int n) { /* the words of an overlay statement; NULL when it is malformed */
  if (n < 2 || !strstr("text badge bar panel", t[1])) return NULL;
  J *o = json_object_new_object(); json_object_object_add(o, "k", json_object_new_string(t[1]));
  for (int i = 2; i + 1 < n; i++) {
    const char *key = t[i];
    if (!strcmp(key, "text") || !strcmp(key, "weight") || !strcmp(key, "align")) json_object_object_add(o, key, json_object_new_string(t[++i]));
    else if ((!strcmp(key, "color") || !strcmp(key, "bg")) && i + 3 < n) { J *c = json_object_new_array(); for (int k = 0; k < 3; k++) json_object_array_add(c, json_object_new_double(atof(t[++i]))); json_object_object_add(o, key, c); }
    else json_object_object_add(o, key, json_object_new_double(atof(t[++i])));
  }
  return o;
}
#ifdef __APPLE__
#define normal mac_normal /* MacTypes.h takes the name */
#include <CoreText/CoreText.h>
#undef normal
static double ramp(double x) { x = fmin(fmax(x, 0), 1); return x * x * (3 - 2 * x); }
static CGColorRef paint(CGColorSpaceRef sp, J *o, const char *key, float r, float g, float b, double alpha) {
  float c[3] = {r, g, b}; jvec(o, key, c, 3); CGFloat v[4] = {fminf(fmaxf(c[0], 0), 1), fminf(fmaxf(c[1], 0), 1), fminf(fmaxf(c[2], 0), 1), alpha}; return CGColorCreate(sp, v);
}
static void pill(CGContextRef g, CGRect r, double radius, CGColorRef c) {
  CGPathRef p = CGPathCreateWithRoundedRect(r, fmin(radius, r.size.width / 2), fmin(radius, r.size.height / 2), NULL); CGContextSetFillColorWithColor(g, c); CGContextAddPath(g, p); CGContextFillPath(g); CGPathRelease(p); CGColorRelease(c);
}
static void shade(CGContextRef g, CGColorSpaceRef sp, double strength, double scale) {
  if (!(strength > 0)) { CGContextSetShadowWithColor(g, CGSizeZero, 0, NULL); return; }
  CGFloat v[4] = {0, 0, 0, fmin(strength, 1)}; CGColorRef c = CGColorCreate(sp, v); CGContextSetShadowWithColor(g, CGSizeMake(0, -3 * scale), 10 * scale, c); CGColorRelease(c);
}
static CTFontRef typeface(double px, const char *weight) {
  static struct { char weight[12]; double px; CTFontRef font; } kept[32]; static uint32_t next; if (!weight) weight = "regular";
  for (int i = 0; i < 32; i++) if (kept[i].font && kept[i].px == px && !strncmp(kept[i].weight, weight, 11)) return kept[i].font;
  static const struct { const char *name; double w; } W[] = {{"thin", -.6}, {"light", -.4}, {"medium", .23}, {"semibold", .3}, {"bold", .4}, {"heavy", .56}, {"black", .62}}; double w = 0; for (size_t i = 0; i < sizeof W / sizeof *W; i++) if (!strcasecmp(W[i].name, weight)) w = W[i].w;
  CTFontRef sys = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, px, NULL); CTFontDescriptorRef base = CTFontCopyFontDescriptor(sys); CFNumberRef num = CFNumberCreate(NULL, kCFNumberDoubleType, &w);
  CFDictionaryRef traits = CFDictionaryCreate(NULL, (const void *[]){kCTFontWeightTrait}, (const void *[]){num}, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks), attrs = CFDictionaryCreate(NULL, (const void *[]){kCTFontTraitsAttribute}, (const void *[]){traits}, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CTFontDescriptorRef d = CTFontDescriptorCreateCopyWithAttributes(base, attrs); CTFontRef f = CTFontCreateWithFontDescriptor(d, px, NULL); CFRelease(d); CFRelease(attrs); CFRelease(traits); CFRelease(num); CFRelease(base); CFRelease(sys);
  uint32_t i = next++ % 32; if (kept[i].font) CFRelease(kept[i].font);
  snprintf(kept[i].weight, sizeof kept[i].weight, "%s", weight); kept[i].px = px; return kept[i].font = f;
}
static void overlay_one(CGContextRef g, CGColorSpaceRef sp, J *o, double W, double H, double t, double length) {
  const char *k = jstr(o, "k"), *text = jstr(o, "text"), *align = jstr(o, "align"); double S = H / 1080, start = jnum(o, "start", 0), end = jnum(o, "end", 0), in = jnum(o, "fadein", 0), out = jnum(o, "fadeout", 0), local = t - start, stop = end > 0 ? end : length, slide = jnum(o, "slide", 0);
  if (!k || local < 0 || (end > 0 && t > end)) return;
  double a = (in > 0 ? ramp(local / in) : 1) * (out > 0 && stop > 0 ? ramp((stop - t) / out) : 1) * fmin(fmax(jnum(o, "alpha", 1), 0), 1); if (a <= .002) return;
  double rest = 1 - fmin(fmax(local / fmax(in, .45), 0), 1), x = (jnum(o, "x", 0) + slide * rest * rest * rest) * W, y = jnum(o, "y", 0) * H; CGContextSaveGState(g);
  if (!strcmp(k, "panel")) pill(g, CGRectMake(x, y, jnum(o, "w", .36) * W, jnum(o, "h", .12) * H), jnum(o, "radius", 14) * S, paint(sp, o, "color", .04f, .045f, .06f, a));
  else if (!strcmp(k, "bar")) {
    double w = jnum(o, "w", .3) * W, h = fmax(jnum(o, "h", .012) * H, 1), p = jnum(o, "progress", -1); if (p < 0) p = length > 0 ? t / length : 0;
    p = fmin(fmax(p, 0), 1); pill(g, CGRectMake(x, y, w, h), h / 2, paint(sp, NULL, "", 1, 1, 1, jnum(o, "track", .22) * a));
    if (p * w >= .5) { shade(g, sp, .35 * a, S); pill(g, CGRectMake(x, y, fmax(p * w, h), h), h / 2, paint(sp, o, "color", 1, 1, 1, a)); }
  } else if (text) {
    double px = jnum(o, "size", 32) * S, on = jnum(o, "typeon", 0), kern = jnum(o, "tracking", 0) * S; CFStringRef s = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8); if (!s) { CGContextRestoreGState(g); return; }
    if (on > 0) { CFIndex n = CFStringGetLength(s), want = (CFIndex)ceil(fmin(local / on, 1) * (double)n), at = 0; while (at < want) { CFRange r = CFStringGetRangeOfComposedCharactersAtIndex(s, at); at = r.location + r.length; } CFStringRef part = CFStringCreateWithSubstring(NULL, s, CFRangeMake(0, at)); CFRelease(s); s = part; }
    CGColorRef ink = paint(sp, o, "color", 1, 1, 1, a); CFNumberRef track = CFNumberCreate(NULL, kCFNumberDoubleType, &kern);
    CFDictionaryRef at = CFDictionaryCreate(NULL, (const void *[]){kCTFontAttributeName, kCTForegroundColorAttributeName, kCTKernAttributeName}, (const void *[]){typeface(px, jstr(o, "weight")), ink, track}, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, s, at); CTLineRef line = CTLineCreateWithAttributedString(as); CGFloat up = 0, down = 0; double w = CTLineGetTypographicBounds(line, &up, &down, NULL);
    if (!strcmp(k, "badge")) { double pad = px * .62, h = px * 1.72; shade(g, sp, .45 * a, S); pill(g, CGRectMake(x, y - h / 2, w + 2 * pad, h), h / 2, paint(sp, o, "bg", .95f, .35f, .15f, a)); shade(g, sp, 0, S); x += pad; y -= (up - down) / 2; }
    else { if (align && !strcmp(align, "center")) x -= w / 2; else if (align && !strcmp(align, "right")) x -= w; shade(g, sp, jnum(o, "shadow", .55) * a, S); }
    CGContextSetTextPosition(g, x, y); CTLineDraw(line, g); CFRelease(line); CFRelease(as); CFRelease(at); CFRelease(track); CGColorRelease(ink); CFRelease(s);
  }
  CGContextRestoreGState(g);
}
/* Both lists over an RGBA8 frame, top row first, at film time t of a film `length` seconds long (0: unknown). */
static void overlay_draw(uint8_t *rgba, uint32_t w, uint32_t h, J *scene, J *frame, double t, double length) {
  if (!jat(scene, 0) && !jat(frame, 0)) return;
  const char *how = getenv("CLEVERFX_TEXT"); if (how && !strcmp(how, "portable")) { type_draw(rgba, w, h, scene, frame, t, length); return; }
  static CGColorSpaceRef sp; if (!sp) sp = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef g = CGBitmapContextCreate(rgba, w, h, 8, w * 4ul, sp, kCGImageAlphaNoneSkipLast); if (!g) return;
  CGContextSetAllowsFontSmoothing(g, false); CGContextSetShouldSubpixelPositionFonts(g, true);
  for (int64_t i = 0; jat(scene, i); i++) overlay_one(g, sp, jat(scene, i), w, h, t, length);
  for (int64_t i = 0; jat(frame, i); i++) overlay_one(g, sp, jat(frame, i), w, h, t, length);
  CGContextRelease(g);
}
#else
static void overlay_draw(uint8_t *rgba, uint32_t w, uint32_t h, J *scene, J *frame, double t, double length) { type_draw(rgba, w, h, scene, frame, t, length); }
#endif
