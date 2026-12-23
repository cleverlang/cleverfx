/* Drives the C film writers without the CleverLang code that shields them, for test_films.py.
 *   film_driver hal|ffmpeg|movie TARGET FRAMES [FULL|-] [halt]
 * FULL: bytes after which every write to a file fails, as on a full disk. halt: after the last frame print a line
 * and wait to be killed. Exits 0 for a finished film, 1 for a refused or failed one. */
#include "../../hal/include/cfx_hal.h"
#include "../../hal/render/movie.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
enum { W = 320, H = 240 };

static void noise(uint8_t *to) { for (int i = 0; i < W * H * 4; i++) to[i] = (uint8_t)rand(); }
static void halt(void) { puts("halfway"), fflush(stdout); for (;;) pause(); }
static int why(void) {
  uint8_t text[512] = {0};
  cfx_hal_last_error(text, sizeof text - 1);
  return fprintf(stderr, "film_driver: %s\n", text), 1;
}
int main(int n, char **a) {
  if (n < 4) return 2;
  const char *path = a[2];
  int frames = atoi(a[3]), stop = n > 5;
  long full = n > 4 ? atol(a[4]) : 0;
  signal(SIGPIPE, SIG_IGN);
  if (full) signal(SIGXFSZ, SIG_IGN), setrlimit(RLIMIT_FSIZE, &(struct rlimit){(rlim_t)full, (rlim_t)full});
  if (!strcmp(a[1], "movie")) {
    static uint8_t rgba[W * H * 4];
    Movie *m = movie_open(path, W, H, 24, false, 40);
    if (!m) return 1;
    bool ok = true;
    for (int k = 0; k < frames && ok; k++) noise(rgba), ok = movie_add(m, rgba);
    if (stop) halt();
    return movie_close(m) && ok ? 0 : 1;
  }
  cfx_dev dev = cfx_hal_init(0);
  cfx_buf frame = cfx_hal_buffer_create(dev, W * H * 4);
  cfx_video v = cfx_hal_video_open(dev, (const uint8_t *)path, strlen(path), W, H, 24, strcmp(a[1], "hal") ? CFX_VIDEO_FFMPEG : 0);
  if (!v) return why();
  bool ok = true;
  for (int k = 0; k < frames && ok; k++) noise(cfx_hal_buffer_map(frame)), ok = cfx_hal_video_write_frame(v, frame);
  if (stop) halt();
  return cfx_hal_video_close(v) && ok ? 0 : why();
}
