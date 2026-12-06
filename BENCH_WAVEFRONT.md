# CleverFX wavefront benchmarks

## Setup

Apple M5 Max, 48 GB unified memory, macOS 27.3, Apple Metal compiler 32023.921, and the CleverLang
compiler at `worktrees/gpu-reg-lean/.lake/build/bin/clever`. Film runs used Blender's Metal
Open Image Denoise 2.5.0, quality high. Both backends ran at 1920 × 1080 with RIS=4, HEVC output,
and the default smooth-glass Fresnel splitting.

Timings are the renderer's `RENDER` milliseconds per frame. They include output packing and
submission to VideoToolbox, including OIDN and film grading where enabled. They exclude scene
compilation, GPU setup, and video finalization. Each row uses three interleaved megakernel/wavefront
pairs, reversing the order for the second pair. Standalone scenes and raw comparisons rendered
frame zero. Each Kinetic Vault film run rendered the first three streamed frames, including TLAS
updates. The machine was on battery and shared with other Metal workloads during measurement.

## Performance

Raw medians improved by **2.03×** on Door 7 and **3.07×** on Kinetic Vault. Film medians improved
by **1.54×–2.05×**. Run-to-run variation was substantial. In the second Door 7 raw pair, the
megakernel took 2,033.3 ms and wavefront took 2,979.7 ms.

| Scene | Mode | Rendered spp | Megakernel median (ms/f) | Wavefront median (ms/f) | Speedup |
| --- | --- | ---: | ---: | ---: | ---: |
| Door 7 | Raw 128 spp | 128.0 | 6,061.0 | 2,979.7 | 2.03× |
| Kinetic Vault | Raw 128 spp | 128.0 | 14,619.3 | 4,754.4 | 3.07× |
| Door 7 | Film 128 spp | 77.9 | 3,940.1 | 2,562.7 | 1.54× |
| Kinetic Vault | Film 128 spp | 113.7 | 12,058.0 | 6,027.0 | 2.00× |
| Kinetic Vault | Film 48 spp | 42.5 | 6,161.8 | 3,001.1 | 2.05× |

Film used the 0.020 adaptive threshold. Average rendered spp matched at the reported precision
in all three pairs for each row. Speedup divides the megakernel median by the wavefront median.

| Scene and mode | Megakernel runs (ms/f) | Wavefront runs (ms/f) |
| --- | ---: | ---: |
| Door 7 raw 128 | 6061.0 / 2033.3 / 6071.1 | 4681.8 / 2979.7 / 2844.0 |
| Kinetic Vault raw 128 | 19238.6 / 12776.6 / 14619.3 | 12142.3 / 2863.3 / 4754.4 |
| Door 7 film 128 | 7968.5 / 3940.1 / 1860.3 | 3892.6 / 2562.7 / 2369.0 |
| Kinetic Vault film 128 | 13781.4 / 12058.0 / 4894.5 | 6672.2 / 6027.0 / 4679.2 |
| Kinetic Vault film 48 | 8577.7 / 6161.8 / 2445.3 | 3001.1 / 3846.5 / 2886.9 |

## Image parity at 128 spp

PSNR compares the RGB bytes of frame zero from each renderer's `--dump-frame` PPM, before video
compression, with the denoiser, adaptive sampler, and film grade disabled. The PSNR peak is 255.
The last column reports the maximum absolute difference among the three channel means in 8-bit
units.

| Scene | Megakernel mean RGB | Wavefront mean RGB | PSNR | Max mean delta |
| --- | --- | --- | ---: | ---: |
| Door 7 | (63.804189, 34.466645, 21.733758) | (63.804189, 34.466645, 21.733758) | ∞ (byte-identical) | 0 |
| Kinetic Vault | (57.291570, 58.559329, 63.787418) | (57.291570, 58.559328, 63.787417) | 106.53 dB | 0.00000145 |

Kinetic Vault differed by one code value in nine of 6,220,800 channel values. Both scenes met
the 40 dB PSNR and 0.3 mean-delta thresholds.

A 322 × 182 Door 7 render at 35 spp in seven-sample passes was byte-identical in both glass split
modes. This exercised the untiled path and a pass crossing the 32-sample Fresnel boundary. An
adaptive smoke test also completed with every tile stopping after the 16-sample initialization.

## Backend

`--wavefront` shares the packed scene and STBN table, the hardware acceleration structures and
per-instance transforms, and the adaptive and finishing pipeline. It reuses CleverLang's generated
Metal material, normal, lighting, and traversal helpers. The wavefront sampler uses the same
CleverLang scramble functions and scene table. Camera and continuation math use the same
fast-float operations as the megakernel.

The shader uses 8×4 tiles with Morton order inside each tile. After primary generation, the GPU
compacts intersections into emission, glass, and opaque queues. Glass and opaque shading fill
the continuation queue. Opaque shading emits shadow work for a separate hardware traversal pass.
Each nonempty queue takes one atomic reservation per 128-thread group. The encoder puts all
bounces and sample waves into the frame's Metal command buffer and the GPU writes indirect
dispatch counts.

The wave holds up to 524,288 path slots, with about 78 MiB of scratch allocation shared across
waves and frames. The first 32 samples reserve four potential first-order reflection probes and
two second-order probes per first-order probe. Probes enter the same material queues as the main
paths. Each slot owns its radiance, and the resolve pass gathers a sample's probes and then
reduces samples per pixel. Pixel identity is stored once per primary ray, sample index follows
from the slot, and the sampler shares one seed per frame. Each shadow entry carries its owning
path index. This avoids per-ray global atomics for accumulation. GPU cache residency is unverified.

## Reproduce

```bash
export CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever
export OIDN_LIB=/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib
./cleverfx build

# Repeat each command with --wavefront and distinct output names.
./cleverfx render benchmarks/door7_shot.cfx --w 1920 --h 1080 --frames 1 --spp 128 \
  --adaptive 0 --denoiser none --grade none --dump-frame 0 out/door7-raw.ppm --out out/door7-raw.mp4
./cleverfx render examples/kinetic_vault --w 1920 --h 1080 --frames 1 --spp 128 \
  --adaptive 0 --denoiser none --grade none --dump-frame 0 out/vault-raw.ppm --out out/vault-raw.mp4
./cleverfx render benchmarks/door7_shot.cfx --w 1920 --h 1080 --frames 1 --spp 128 \
  --adaptive 0.020 --denoiser oidn --oidn-q high --grade film --out out/door7-film.mp4
./cleverfx render examples/kinetic_vault --w 1920 --h 1080 --frames 3 --spp 128 \
  --adaptive 0.020 --denoiser oidn --oidn-q high --grade film --out out/vault-film128.mp4
./cleverfx render examples/kinetic_vault --w 1920 --h 1080 --frames 3 --spp 48 \
  --adaptive 0.020 --denoiser oidn --oidn-q high --grade film --out out/vault-film48.mp4
```
