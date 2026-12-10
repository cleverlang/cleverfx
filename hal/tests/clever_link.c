/* clever_link.c: runs src/hal/gpu_hal.clvr compiled by `clever c --caps=host` against a
 * HAL archive, so the CleverLang externs are proven to bind the real cfx_hal_* symbols.
 * Usage: clever_link [metal|vulkan]  -> exit 0 when gpuHalSmoke returns 0. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
uint32_t gpuHalSmoke(uint32_t backend);
int main(int argc, char **argv) {
  uint32_t backend = argc > 1 && !strcmp(argv[1], "vulkan") ? 2 : argc > 1 && !strcmp(argv[1], "metal") ? 1 : 0;
  uint32_t r = gpuHalSmoke(backend);
  printf("gpuHalSmoke(backend=%u) = %u%s\n", backend, r, r ? " (failed step)" : " (ok)");
  return (int)r;
}
