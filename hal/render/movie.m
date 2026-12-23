/* Films on macOS: RGBA8 frames to HEVC or H.264 through the media engine, without ffmpeg. */
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#include "../common/film_file.h"
#include "movie.h"
struct Movie { void *writer, *input, *adaptor; uint32_t w, h, n; double fps; bool broken; FilmFile film; };

static Movie *open_writer(const char *path, uint32_t w, uint32_t h, double fps, bool hevc, double mbps) {
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:nil]; if (!writer) return NULL;
    writer.shouldOptimizeForNetworkUse = YES;
    NSDictionary *settings = @{AVVideoCodecKey: hevc ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264, AVVideoWidthKey: @(w), AVVideoHeightKey: @(h),
      AVVideoColorPropertiesKey: @{AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2, AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2, AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2},
      AVVideoCompressionPropertiesKey: @{AVVideoAverageBitRateKey: @(mbps * 1e6), AVVideoExpectedSourceFrameRateKey: @(fps)}};
    if (![writer canApplyOutputSettings:settings forMediaType:AVMediaTypeVideo]) return NULL;
    AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings]; input.expectsMediaDataInRealTime = NO;
    AVAssetWriterInputPixelBufferAdaptor *adaptor = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
      sourcePixelBufferAttributes:@{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h)}];
    [writer addInput:input]; if (![writer startWriting]) return NULL;
    [writer startSessionAtSourceTime:kCMTimeZero];
    Movie *m = calloc(1, sizeof *m); if (!m) return NULL;
    *m = (Movie){(void *)CFBridgingRetain(writer), (void *)CFBridgingRetain(input), (void *)CFBridgingRetain(adaptor), w, h, 0, fps}; return m;
  }
}
Movie *movie_open(const char *path, uint32_t w, uint32_t h, double fps, bool hevc, double mbps) {
  FilmFile film; if (film_open(&film, path)) return NULL;
  Movie *m = open_writer(film.file, w, h, fps, hevc, mbps);
  if (m) m->film = film; else film_close(&film, false);
  return m;
}
bool movie_add(Movie *m, const uint8_t *rgba) {
  @autoreleasepool {
    AVAssetWriter *writer = (__bridge AVAssetWriter *)m->writer; AVAssetWriterInput *input = (__bridge AVAssetWriterInput *)m->input; AVAssetWriterInputPixelBufferAdaptor *adaptor = (__bridge AVAssetWriterInputPixelBufferAdaptor *)m->adaptor;
    while (!input.readyForMoreMediaData) { if (writer.status != AVAssetWriterStatusWriting) return false; usleep(500); }
    CVPixelBufferRef pb = NULL; if (CVPixelBufferPoolCreatePixelBuffer(NULL, adaptor.pixelBufferPool, &pb)) return false;
    CVPixelBufferLockBaseAddress(pb, 0);
    vImage_Buffer from = {(void *)rgba, m->h, m->w, m->w * 4ul}, to = {CVPixelBufferGetBaseAddress(pb), m->h, m->w, CVPixelBufferGetBytesPerRow(pb)};
    const uint8_t swap[4] = {2, 1, 0, 3}; vImagePermuteChannels_ARGB8888(&from, &to, swap, 0);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    bool ok = [adaptor appendPixelBuffer:pb withPresentationTime:CMTimeMakeWithSeconds(m->n / m->fps, 90000)]; CVPixelBufferRelease(pb); m->n++; if (!ok) m->broken = true; return ok;
  }
}
bool movie_close(Movie *m) {
  FilmFile film = m->film; bool ok = false;
  @autoreleasepool {
    AVAssetWriter *writer = CFBridgingRelease(m->writer); AVAssetWriterInput *input = CFBridgingRelease(m->input); CFBridgingRelease(m->adaptor);
    if (writer.status == AVAssetWriterStatusWriting) { /* finishing a failed writer raises */
      [input markAsFinished]; [writer endSessionAtSourceTime:CMTimeMakeWithSeconds(m->n / m->fps, 90000)];
      dispatch_semaphore_t done = dispatch_semaphore_create(0); [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }]; dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
      ok = writer.status == AVAssetWriterStatusCompleted && !m->broken;
    }
    free(m);
  } /* the writer removes its scratch file when it goes: only then is the folder empty */
  return !film_close(&film, ok) && ok;
}
