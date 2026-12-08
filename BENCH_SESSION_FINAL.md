# CleverFX v2: warm session and render profiles (1080p, M5 Max)

Measured 2026-12-09 02:53 on Apple M5 Max at 1920x1080, with `tools/bench/bench_session_final.py`. Regenerate this file with `tools/bench/report_session_final.py`.

**Read the timings as upper bounds.** Other jobs shared the GPU throughout, so each row records the `Device Utilization %` that `ioreg` reported just before the block. Every block read 99–100%. Times are medians, with the minimum alongside. Image quality does not depend on load.

## 1. Cold process vs warm session

Studio scene, 1080p. *Cold* is a fresh `./cleverfx render --frames 1` process: it compiles CleverLang, exports, builds the BVH and BLASes, creates the PSOs and initializes OIDN. *Warm* is a `render` request to the session daemon, timed from request to PNG on disk.

| Path | Profile | Wall (median) | Min | GPU busy |
| --- | --- | ---: | ---: | ---: |
| cold CLI process | fast1 | 4,785.3 ms | 3,783.8 ms | 100% |
| cold CLI process | final4 | 4,655.8 ms | 4,297.1 ms | 99% |
| session, first request (daemon start + load) | fast1 | 2,066.2 ms | | |
| session camera tweak, cleverfx_studio | fast1 | **168.4 ms** | 109.5 ms | 100% |
| session camera tweak, cleverfx_studio | final4 | **384.3 ms** | 277.7 ms | 100% |
| session camera tweak, kinetic_vault | fast1 | **139.1 ms** | 98.3 ms | 100% |
| session camera tweak, kinetic_vault | final4 | **371.1 ms** | 316.3 ms | 100% |
| session camera tweak, optics_showcase | fast1 | **91.9 ms** | 58.2 ms | 100% |
| session camera tweak, optics_showcase | final4 | **263.1 ms** | 175.6 ms | 99% |

A camera tweak is a request-local `view` that differs on every request, so tier is `reused` and the pipeline re-traces, denoises, tonemaps and writes the PNG. The mission target is under 120 ms; the `fast` rows are the ones that apply.

## 2. Session tiers

These are edits to a copy of the studio IR, with a fast profile and a median over the listed runs. *Scene* is the IR re-read, re-export and diff. *TLAS GPU* is the measured acceleration-structure build time on the GPU.

| Tier | Edit | Wall | Daemon | Scene | TLAS GPU | BLAS built | GPU busy |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `reused` | camera only (request `view`) | 120.5 ms | 118.9 ms | 0.1 ms | 0.00 ms | 0 | 99% |
| `updated` | material colour | 194.9 ms | 192.7 ms | 84.3 ms | 0.00 ms | 0 | 99% |
| `rebuilt_tlas` | move an object | 271.5 ms | 269.5 ms | 117.1 ms | 0.70 ms | 0 | 99% |
| `reloaded` | change a shape's radius | 193.0 ms | 189.9 ms | 93.0 ms | 0.90 ms | 1 | 99% |

## 3. Profiles: wall time and quality vs a 128-spp path reference

Every row renders the same view through the warm session, with the same seed. PSNR and SSIM come from FFmpeg on the tonemapped 8-bit PNG against `path` at 128 spp plus OIDN. *Luma ratio* is the mean luma divided by the reference's, so values below 1 mean lost energy. *Fireflies* counts isolated bright pixels.

Shipped rows use the defaults. *as-specified* rows add the mission's 1/2 bounce cap and the 2-level à-trous exchange. Two more rows isolate each stage.

### cleverfx_studio

| Profile | spp | Variant | Wall | Min | Trace | OIDN | PSNR dB | SSIM | Luma ratio | Fireflies | GPU busy |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| fast | 1 | shipped | 126.9 ms | 88.7 ms | 53.5 | 16.5 | 27.61 | 0.9250 | 0.982 | 0 | 99% |
| final | 4 | shipped | 255.5 ms | 202.7 ms | 132.4 | 62.2 | 35.79 | 0.9707 | 0.998 | 0 | 99% |
| final | 8 | shipped | 671.8 ms | 393.1 ms | 517.9 | 98.7 | 37.62 | 0.9775 | 1.000 | 0 | 99% |
| path | 32 | shipped | 2,063.7 ms | 1,741.1 ms | 1,861.6 | 106.9 | 42.11 | 0.9899 | 0.999 | 0 | 99% |
| path | 128 | reference | 6,662.8 ms | 5,144.9 ms | 6,022.9 | 504.6 | ref | ref | 1.000 | 0 | 100% |
| final | 4 | as-specified | 387.7 ms | 255.7 ms | 205.0 | 103.0 | 30.97 | 0.9517 | 0.993 | 0 | 100% |
| final | 8 | as-specified | 545.9 ms | 365.5 ms | 400.8 | 89.8 | 31.91 | 0.9727 | 0.995 | 0 | 100% |
| final | 4 | cap only | 315.0 ms | 236.7 ms | 167.6 | 100.8 | 31.36 | 0.9670 | 0.993 | 0 | 100% |
| final | 4 | exchange only | 344.3 ms | 303.8 ms | 209.5 | 88.8 | 34.87 | 0.9546 | 0.997 | 0 | 100% |

### kinetic_vault

| Profile | spp | Variant | Wall | Min | Trace | OIDN | PSNR dB | SSIM | Luma ratio | Fireflies | GPU busy |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| fast | 1 | shipped | 171.1 ms | 124.6 ms | 37.5 | 27.6 | 17.27 | 0.7810 | 0.832 | 0 | 100% |
| final | 4 | shipped | 317.4 ms | 269.9 ms | 141.5 | 91.0 | 25.96 | 0.9247 | 0.971 | 4 | 100% |
| final | 8 | shipped | 448.0 ms | 356.9 ms | 256.0 | 97.6 | 27.36 | 0.9420 | 0.978 | 0 | 100% |
| path | 32 | shipped | 1,818.5 ms | 1,772.6 ms | 1,441.1 | 226.8 | 29.79 | 0.9676 | 0.982 | 0 | 100% |
| path | 128 | reference | 4,414.0 ms | 4,079.1 ms | 3,370.6 | 838.2 | ref | ref | 1.000 | 0 | 99% |
| final | 4 | as-specified | 309.6 ms | 212.2 ms | 126.5 | 92.8 | 22.00 | 0.8508 | 0.939 | 5 | 100% |
| final | 8 | as-specified | 476.6 ms | 399.8 ms | 288.5 | 96.1 | 23.96 | 0.8657 | 0.952 | 0 | 100% |
| final | 4 | cap only | 302.1 ms | 267.1 ms | 123.8 | 83.7 | 25.14 | 0.9149 | 0.957 | 2 | 100% |
| final | 4 | exchange only | 370.7 ms | 286.0 ms | 152.8 | 126.8 | 22.41 | 0.8595 | 0.952 | 6 | 99% |

### optics_showcase

| Profile | spp | Variant | Wall | Min | Trace | OIDN | PSNR dB | SSIM | Luma ratio | Fireflies | GPU busy |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| fast | 1 | shipped | 96.6 ms | 74.7 ms | 26.3 | 27.9 | 32.65 | 0.9455 | 0.997 | 0 | 100% |
| final | 4 | shipped | 314.5 ms | 274.9 ms | 143.7 | 152.2 | 38.09 | 0.9739 | 1.001 | 0 | 100% |
| final | 8 | shipped | 323.2 ms | 283.0 ms | 188.2 | 81.3 | 40.25 | 0.9797 | 1.000 | 0 | 100% |
| path | 32 | shipped | 904.8 ms | 810.1 ms | 683.7 | 124.7 | 44.09 | 0.9883 | 1.000 | 0 | 100% |
| path | 128 | reference | 4,697.9 ms | 4,684.1 ms | 3,261.1 | 1,267.0 | ref | ref | 1.000 | 0 | 100% |
| final | 4 | as-specified | 190.7 ms | 161.7 ms | 74.7 | 79.1 | 37.87 | 0.9738 | 0.999 | 0 | 99% |
| final | 8 | as-specified | 317.4 ms | 217.2 ms | 192.6 | 89.1 | 39.10 | 0.9792 | 0.998 | 0 | 99% |
| final | 4 | cap only | 245.6 ms | 126.6 ms | 99.8 | 94.3 | 37.82 | 0.9738 | 0.999 | 0 | 100% |
| final | 4 | exchange only | 229.7 ms | 184.7 ms | 100.8 | 86.2 | 37.92 | 0.9738 | 1.001 | 0 | 99% |

## 4. Findings

All numbers below come from the tables above. In every block the GPU read 99–100% busy from other
jobs, so treat wall times as upper bounds. PSNR and SSIM are unaffected by load.

- **Warm session vs cold process.** A cold CLI frame takes 3.8–4.8 s. Once the daemon is warm, a `fast`
  camera tweak has a median of 92 ms on optics, 139 ms on vault and 168 ms on studio. The minimums are
  58, 98 and 110 ms. The cold figure is a whole CLI process that also encodes an mp4. The fairer
  comparison is the session's own first request, at 2.07 s, which makes warm tweaks about 12–22× faster.
  The 120 ms target is met on optics, and by every minimum, but not by the loaded studio or vault
  medians. `tools/test_session.py` measured a 63.6 ms median on its four-primitive test scene, also at
  100% utilization; that scene is faster because it is small, not because the GPU was quieter.
- **Tiers behave as designed.** A material edit rebuilds 0 BLASes and no TLAS. A move rebuilds the TLAS
  only, at **0.70 ms GPU**, against the 2 ms target. A new shape builds exactly 1 BLAS. In the edit
  tiers, about 85–117 ms of *Scene* time is the IR re-export and diff on the CPU.
- **`fast` misses "<50 ms at 1080p".** Median wall time is 97–171 ms. The trace alone is 26–54 ms at
  1 spp, fast OIDN is 17–28 ms, and the PNG write takes about 20 ms on a quiet GPU and up to 40 ms
  under load. Even unloaded, the fixed denoise and encode costs leave no room inside 50 ms.
- **`final` at 4 spp misses "<180 ms/frame".** Medians are 255–317 ms under load, with minimums of
  203–275 ms. Development runs on studio measured 120–175 ms, but their GPU load was not recorded.
- **The hybrid as specified loses to plain path tracing at equal spp.** This is the 1/2 bounce cap
  plus a 2-level à-trous exchange before OIDN, at 4 spp. Each difference is measured against
  shipped `final` at 4 spp:

  | Variant | studio | kinetic_vault | optics_showcase |
  | --- | ---: | ---: | ---: |
  | As specified | −4.8 dB (30.97 vs 35.79) | −4.0 dB (22.00 vs 25.96) | −0.2 dB (within noise) |
  | Cap only | −4.4 dB | −0.8 dB | −0.3 dB |
  | Exchange only | −0.9 dB | −3.6 dB | about 0 |

  - *The bounce cap* removes energy that OIDN cannot restore. The luma ratio falls to 0.993 on studio
    and 0.957 on vault.
  - *A spatial exchange before OIDN* is a correlated pre-filter. The OIDN networks expect independent
    per-pixel Monte Carlo noise, so they keep correlated noise as texture. During development, studio
    at 4 spp was 35.73 dB unfiltered, and four exchange designs scored:
    - a full-value exchange: 27.5–30.0 dB;
    - a firefly-flagged pair exchange: 32.6 dB;
    - an excess-only exchange, which moves only luminance above 4× the second-brightest neighbour,
      as shipped: 34.8 dB;
    - with stricter thresholds, the score converged *to* the unfiltered value, never above it.
  - The exchange itself is exact. Its energy audit holds the image total to 1e-8–1e-11 relative, and
    `tools/test_session.py` checks this.
  - *The same exchange after OIDN* (luminance-stopped, 1–2 levels) was within ±0.03 dB on vault and
    studio and lost 0.4–0.8 dB on optics, so it was dropped.
- **Shipped defaults.** `final` uses the scene's full bounce budget, high OIDN and no exchange. At N spp
  it is therefore the same estimator as `path` at N spp (bit-identical on studio during
  development). It is a preset, not a new estimator. The specified stages stay available as
  opt-ins: `--profile final --bounce-cap 1,2 --atrous 2`, or `bounce_cap` / `atrous` in a session
  request.
- **Quality ladder (studio / vault / optics):**
  - `final` at 8 spp is +1.8 / +1.4 / +2.2 dB over `final` at 4 spp.
  - `path` at 32 spp adds +4.5 / +2.4 / +3.8 dB over `final` at 8 spp, at 2.8–4.1× the wall time.
  - `fast` at 1 spp is fine for blocking on studio and optics (27.6 / 32.7 dB). On vault (17.3 dB,
    luma ratio 0.83) the cap visibly darkens the glass-heavy set.


## Method

- Session timings are measured in the Python client around `Session.call`. The daemon's own `ms.total` is in the JSON.
- Each profile configuration gets one untimed warm-up first. Switching OIDN quality creates its filter once, then caches it.
- The reference and every test frame share a view and seed 1, so differences come from sampling and filtering, not framing.
- `optics_showcase` is not bit-deterministic at the raw-trace level: two identical runs differ in 64–288 bytes, at 51.8 dB PSNR. The v1.1.0 binary does the same, so this predates the branch. Repeated session runs spread from 37.84 to 38.20 dB, so treat its differences under about 0.4 dB as noise.
- Raw data: `out/bench/v2.json` (not committed; `out/` is ignored).
