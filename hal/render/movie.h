/* The operating system's own film encoder, where there is one (macOS: movie.m). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct Movie Movie;
#ifdef __APPLE__
Movie *movie_open(const char *path, uint32_t w, uint32_t h, double fps, bool hevc, double mbps); /* NULL: use ffmpeg */
bool movie_add(Movie *m, const uint8_t *rgba);
bool movie_close(Movie *m);
#else
static inline Movie *movie_open(const char *path, uint32_t w, uint32_t h, double fps, bool hevc, double mbps) { (void)path; (void)w; (void)h; (void)fps; (void)hevc; (void)mbps; return 0; }
static inline bool movie_add(Movie *m, const uint8_t *rgba) { (void)m; (void)rgba; return false; }
static inline bool movie_close(Movie *m) { (void)m; return false; }
#endif
