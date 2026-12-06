#ifndef PEN_DECAL_ATLAS_H
#define PEN_DECAL_ATLAS_H

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

// Edge coordinates in the same top-left UV space as PenMesh and Metal textures.
typedef struct {
    float u0, v0, u1, v1;
} PenDecalUV;

static inline PenDecalUV pen_decal_uv_from_pixels(size_t x, size_t y, size_t w, size_t h,
                                                  size_t atlasWidth, size_t atlasHeight) {
    return (PenDecalUV){
        (float)((double)x / atlasWidth), (float)((double)y / atlasHeight),
        (float)(((double)x + w) / atlasWidth), (float)(((double)y + h) / atlasHeight)
    };
}

static inline void pen_decal_map_uv(PenDecalUV rect, float u, float v, float out[2]) {
    out[0] = rect.u0 + u * (rect.u1 - rect.u0);
    out[1] = rect.v0 + v * (rect.v1 - rect.v0);
}

// Read a label entry from a parsed make_label_atlas.py manifest.
static inline BOOL pen_decal_find_uv(NSDictionary *manifest, NSString *label, PenDecalUV *out) {
    if (![manifest isKindOfClass:[NSDictionary class]] || !label || !out) return NO;
    NSDictionary *labels = manifest[@"labels"];
    if (![labels isKindOfClass:[NSDictionary class]]) return NO;
    NSDictionary *entry = labels[label];
    if (![entry isKindOfClass:[NSDictionary class]]) return NO;
    NSArray *uv = entry[@"uv"];
    if (![uv isKindOfClass:[NSArray class]] || uv.count != 4) return NO;

    float edges[4];
    for (NSUInteger i = 0; i < 4; ++i) {
        if (![uv[i] isKindOfClass:[NSNumber class]]) return NO;
        edges[i] = [uv[i] floatValue];
        if (!isfinite(edges[i]) || edges[i] < 0 || edges[i] > 1) return NO;
    }
    if (edges[0] >= edges[2] || edges[1] >= edges[3]) return NO;
    *out = (PenDecalUV){edges[0], edges[1], edges[2], edges[3]};
    return YES;
}

/*
 * Decode into straight-alpha, sRGB RGBA8. The bitmap's first row is uploaded
 * as Metal row zero. Caller uses alpha to composite in linear space after
 * sampling the sRGB texture. Consumes the image source and returns nil if
 * decoding fails. Use a linear Metal format for numeric data maps.
 */
static inline id<MTLTexture> pen_load_texture_source(id<MTLDevice> dev, CGImageSourceRef source,
                                                    BOOL srgb, BOOL pngOnly) {
    if (!source) return nil;
    CFStringRef type = CGImageSourceGetType(source);
    CGImageRef image = type && (!pngOnly || CFEqual(type, CFSTR("public.png")))
        ? CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
    CFRelease(source);
    if (!image) return nil;

    size_t width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    // All macOS Metal devices support at least 16K 2D textures.
    if (!width || !height || width > 16384 || height > 16384 || width > SIZE_MAX / 4 / height) {
        CGImageRelease(image);
        return nil;
    }
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm
        width:width height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [dev newTextureWithDescriptor:descriptor];
    if (!texture) {
        CGImageRelease(image);
        return nil;
    }

    size_t bytesPerRow = width * 4;
    uint8_t *pixels = calloc(height, bytesPerRow);
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGColorSpaceRef sourceColor = CGImageGetColorSpace(image);
    if (!srgb && color && sourceColor && CGColorSpaceGetModel(sourceColor) == kCGColorSpaceModelRGB) {
        // Treat RGB data maps as numbers, regardless of their embedded ICC profile.
        CGImageRef reinterpreted = CGImageCreateCopyWithColorSpace(image, color);
        if (reinterpreted) {
            CGImageRelease(image);
            image = reinterpreted;
        }
    }
    CGContextRef bitmap = pixels && color ? CGBitmapContextCreate(pixels, width, height, 8, bytesPerRow,
        color, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big) : NULL;
    if (color) CGColorSpaceRelease(color);
    if (!bitmap) {
        CGImageRelease(image);
        free(pixels);
        return nil;
    }
    CGContextSetBlendMode(bitmap, kCGBlendModeCopy);
    CGContextDrawImage(bitmap, CGRectMake(0, 0, width, height), image);
    CGContextRelease(bitmap);
    CGImageRelease(image);

    // A straight-alpha sample can be blended as mix(base, rgb, alpha).
    for (size_t i = 0; i < width * height * 4; i += 4) {
        unsigned alpha = pixels[i + 3];
        if (alpha == 0 || alpha == 255) continue;
        for (size_t c = 0; c < 3; ++c) {
            unsigned straight = (255u * pixels[i + c] + alpha / 2) / alpha;
            pixels[i + c] = (uint8_t)(straight > 255 ? 255 : straight);
        }
    }
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                 withBytes:pixels bytesPerRow:bytesPerRow];
    free(pixels);
    return texture;
}

static inline id<MTLTexture> pen_load_texture_png(id<MTLDevice> dev, const char *path) {
    if (!dev || !path) return nil;
    NSString *file = [NSString stringWithUTF8String:path];
    if (!file) return nil;
    NSURL *url = [NSURL fileURLWithPath:file];
    return pen_load_texture_source(dev, CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL), YES, YES);
}

#endif // PEN_DECAL_ATLAS_H
