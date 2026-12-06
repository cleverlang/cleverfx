# CleverFX v0.2.0 Solo Benchmark (Apple M5 Max, 1080p)

Uncontended solo measurements on Apple M5 Max (macOS 27.3, Metal HW-RT, Metal OIDN 2.5 High, VideoToolbox HEVC, CleverLang v0.2.1 + PR #29 + PR #32).

## Before (`v0.1.0`) vs After (`v0.2.0`)

`v0.2.0` merges:
- Stack-free RIS light sampling (`0fa6ae3` — removes 64B `lw[16]` thread-local stack array)
- Async Frame N+1 RT / Frame N OIDN + film grade pipelining (`5cfafbf`)
- Compact Metal Wavefront Path Tracing backend (`--wavefront`, `50f05ed`)

| 1080p Benchmark | Blender Cycles | `v0.1.0` Baseline | `v0.2.0` Default (Megakernel + Async) | `v0.2.0` `--wavefront` | Best Speedup vs `v0.1.0` | Best vs Blender Cycles |
|---|---:|---:|---:|---:|---:|---:|
| **Door 7 Raw 128 spp** (1f, no adapt/OIDN) | 6,630 ms/f | 1,301.7 ms/f | **1,160.5 ms/f** | 2,051.7 ms/f | **1.12×** | **5.7× faster** |
| **Door 7 Film 128 spp** (8f, adapt+OIDN+film) | 6,120 ms/f | 1,383.9 ms/f | **1,351.2 ms/f** | 1,785.9 ms/f | **1.02×** | **4.5× faster** |
| **Door 7 Film 32 spp** (8f, adapt+OIDN+film) | — | ~710 ms/f | **601.2 ms/f (1.7 FPS)** | 1,262.0 ms/f | **1.18×** | **10.2× faster** *(vs 128 spp)* |
| **Kinetic Vault Raw 128 spp** (1f, heavy glass) | — | 4,416.8 ms/f | 4,129.2 ms/f | **2,848.0 ms/f** | **1.55×** | — |
| **Kinetic Vault Film 48 spp** (12f, adapt+OIDN+film) | — | 2,071.4 ms/f | **1,741.6 ms/f** | 2,000.2 ms/f | **1.19×** | — |

## Image Parity (`v0.1.0` vs `v0.2.0`)

| Output (1920×1080 PPM) | PSNR | Mean Channel Delta |
|---|---:|---:|
| `door7_raw.ppm` (128 spp) | **∞ dB (byte-identical)** | `0.00000` |
| `vault_raw.ppm` (128 spp) | **111.30 dB** | `+0.00000` |
| `door7_film.ppm` (128 spp film) | **74.55 dB** | `+0.00002` |
| `vault_film48.ppm` (48 spp film) | **72.32 dB** | `-0.00010` |

## Why Megakernel stays Default & `--wavefront` is Opt-In

Thanks to CleverLang PR #29 (GPU register-lean `CopySplit`), the megakernel already compiles to 75.4 KB with 1024 max threads/threadgroup and runs entirely in registers + L1/constant cache. On typical adaptive film renders (`Door 7`, `Kinetic Vault 48 spp`), the megakernel + stack-free RIS + async OIDN beats wavefront because wavefront streams ~78 MiB of ray/hit/shadow queues through unified memory per wave. On raw, unadapted multi-wall glass scenes (`Kinetic Vault 128 spp raw`), SIMD divergence dominates and `--wavefront` is **1.55× faster**.
