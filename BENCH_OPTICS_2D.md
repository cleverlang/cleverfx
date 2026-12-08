# CleverFX v2.0 Pillar B: spectral optics and the 2D overlay

Measured on an Apple M5 Max on AC power, on branch `feat/cfx-optics-2d` against `v1.1.0` (`73dfdc6`). The machine was shared during every run. Another worktree's `cleverfx-rt` render, CleverLang compilers and a fuzzing stress runner were active at the same time. Wall-clock figures below are therefore upper bounds, and same-build repeats varied by up to ±50%.

## Deliverables

| Output | Command | Result |
| --- | --- | --- |
| `out/v2_spectral_prism.png` | `./cleverfx render examples/spectral_prism_studio.clvr --w 1920 --h 1080 --frames 1 --spp 3072 --adaptive 0 --denoiser oidn --oidn-q high --exposure 1.25 --dump-frame 0 out/v2_spectral_prism.png --out out/v2_spectral_prism.mp4` | 95.2 s render, 95.4 s wall, OIDN in CIE XYZ |
| `out/v2_motion_reel.mp4` | `./cleverfx render examples/motion_graphics_showcase.clvr --w 1920 --h 1080 --fps 60 --frames 180 --spp 64 --adaptive 0 --denoiser oidn --exposure 1.25 --temporal 0.34 --bitrate 40 --dump-frame 20 out/v2_reel_f020.png --dump-frame 75 out/v2_reel_f075.png --dump-frame 120 out/v2_reel_f120.png --dump-frame 179 out/v2_reel_f179.png --out out/v2_motion_reel.mp4` | 494.7 s render for 180 frames (2,748 ms/frame), 495.8 s wall; setup 1.1 s, encoder wait 21 ms, finalize 3 ms |

`ffprobe` on the reel reports `hevc`, 1920 × 1080, `r_frame_rate=60/1`, `nb_frames=180` and a duration of 3.000000 s.

## Visual inspection

**Spectral prism (1080p still, path clamp disabled in the scene).** A collimated white strip beam grazes the slate floor and enters the dense flint prism (n_d 1.72, V_d 20) near minimum deviation. The prism's exit face shows a continuous red-to-violet spectrum. The fan leaves the prism as a rainbow streak across the slate and lands on the matte card as a saturated violet-to-red band, with red on the less-deviated side, which is consistent with a 2D ray trace of the same Cauchy model (57.4° at 680 nm to 64.8° at 420 nm); the angles were not measured on the image. The soap bubbles show thin-film colour in draining swirls and coloured rims. The dichroic spheres show a weak pink and blue coating tint.

**Motion reel.** The images inspected were the frame-20 dump of the final render, frame 150 decoded from the final MP4 with ffmpeg, and the frame-75 and frame-120 dumps of the first full render, which was identical except for one caption's `n_e`→`n_d` text fix. In frame 20 the title is in and the subtitle is typing ("Spectr"), with the bar at 0.33 s. By frame 75 (1.25 s) the three pill badges have landed in sequence and the lower-third caption is fading in. Frame 120 (2.00 s) shows the full lower third, the second caption line still typing on, the progress bar at about two-thirds and the timecode reading 2.00. The MP4 frame 150 (2.50 s) shows the finished caption and the `n_d 1.72` label after HEVC encoding. The text is crisp at 1080p, and the drop shadows and rounded pills render correctly.

## Overlay compositor cost (reel, 180 frames)

| Stage | Cost |
| --- | --- |
| CoreText/CoreGraphics raster into shared `MTLBuffer` memory (CPU, per frame) | 4.71 ms (180 rastered, 0 reused) |
| Metal premultiplied composite, scissored to the drawn area (GPU, timed alone over 60 command buffers) | 0.065 ms |
| Copies between the CPU raster and the GPU composite | none: the `CGBitmapContext` draws into the bytes that back the `MTLTexture` |

The CPU raster is **not** sub-millisecond: 4.7 ms per 1080p frame here, on a CPU shared with a fuzzing stress runner (1.3–1.8 ms in 100-frame runs with `--denoiser none` and `metalfx`). It runs on the render thread while the GPU traces the frame, so in this pipeline it overlaps ray tracing instead of adding to it. The GPU composite is sub-millisecond. No frame reused its raster, because the reel's per-frame bar and timecode change every frame.

The overlay was checked in all three post paths: OIDN (the reel), `--denoiser none` and `--denoiser metalfx` (100 frames each, frame 95 inspected).

**Remotion was not benchmarked.** No Remotion project was set up or run (Node is present, Remotion is not installed), so any "faster than Remotion" claim is unmeasured. The comparable figure here is the overlay's own cost: a few milliseconds of CPU plus well under a millisecond of GPU per 1080p frame, inside a renderer that already owns the frame and the hardware encoder.

## Zero overhead on scenes without spectral materials

**By construction.** Every trace library used by scenes without scene optics is byte-identical to v1.1.0: `cleverfx_rt`, `_hwrt`, `_plain`, `_mesh`, the gbuf variants, `cleverfx_wavefront` and `cleverfx_wavefront_mesh`. Only `cleverfx_optics{,_mesh}` (the spectral code) and `cleverfx_fx_bridge` (new kernels added, existing kernels unchanged in source) differ. In the optics megakernel, the new glass path sits behind one uniform test of `OPT_GLASSFX`, which is set only when a glass material has `abbe` or `filmNm`. Opaque surfaces are untouched apart from the film model below.

**Pixel parity.** Raw frame 0 was rendered at 1280 × 720 and 32 spp with adaptive sampling, the denoiser and grading off, and the PPM dumps were compared with `cmp`.

| Scene | Pipeline | Result |
| --- | --- | --- |
| `cleverfx_studio` | optics megakernel (HDRI, glass, softboxes) | byte-identical |
| `kinetic_vault` | legacy CleverLang kernel | byte-identical |
| `optics_showcase` | optics megakernel with a `filmNm` metal | differs by design: 2.0% of pixels change, 0.55% by more than 8 codes, 49.8 dB PSNR. The blue film metal now uses the Airy model instead of the old three-cosine tint. |

**Wall clock.** Six alternating old/new pairs were run at 1920 × 1080, 32 spp, 3 frames, raw, with RENDER in ms per frame.

| Scene | v1.1.0 median | branch median | Spread within one build |
| --- | ---: | ---: | --- |
| `cleverfx_studio` | 1,811 | 1,617 | 1,008 – 2,435 |
| `kinetic_vault` | 2,727 | 2,635 | 1,788 – 3,391 |

A second session ran later under lighter load (the other `cleverfx-rt` had exited, a compiler was still running), and it included `optics_showcase`, the only existing scene whose shading cost changed.

| Scene | v1.1.0 median | branch median | Median of pair ratios | Pair ratio range |
| --- | ---: | ---: | ---: | --- |
| `cleverfx_studio` | 2,666 | 2,650 (−0.6%) | 1.02 | 0.90 – 1.29 |
| `optics_showcase` (Airy film metal) | 1,210 | 1,192 (−1.5%) | 1.03 | 0.93 – 1.09 |

In both sessions the branch medians are at or below baseline, but the run-to-run noise (±9% to ±30% per pair) is far larger than 2%. These runs therefore cannot confirm or refute a 2% bound. The bound rests on the byte-identical libraries and pixels above. To re-measure on an idle machine, build v1.1.0 in a second checkout and run `BASE=/path/to/v1.1.0 tools/ab_bench.sh examples/cleverfx_studio 6 --w 1920 --h 1080 --frames 3 --spp 32 --adaptive 0 --denoiser none`.

## Spectral model accuracy

`tools/gen_spectral.py` (run with `uv run --with numpy --with scipy`) derives every constant.

- **Dispersion weights.** The Wyman-Sloan-Shirley 2013 CIE fit is mapped to Rec.709 and divided by the sech² wavelength pdf. The equal-energy expectation is (1, 1, 1) exactly.
- **Airy sensitivity.** The CMFs are refit as Gaussians over wavenumber, with maximum relative fit errors of 1.3% (X), 2.8% (Y) and 4.5% (Z). The truncated Fourier series of the Airy reflectance matches a direct complex-amplitude sum to five decimals. Full analytic film reflectance matches brute-force spectral integration over 20,001 wavelengths within 0.004 absolute.

| Film (incidence cosine, n1, n_film, n3, thickness) | Analytic RGB | Brute-force RGB |
| --- | --- | --- |
| soap 1.0, 1, 1.33, 1, 300 nm | 0.0449 0.0794 0.0302 | 0.0446 0.0786 0.0314 |
| soap 0.7, 1, 1.33, 1, 500 nm | 0.0304 0.0072 0.1023 | 0.0293 0.0093 0.1011 |
| TiO2 on crown 1.0, 1, 2.3, 1.5, 450 nm | 0.3108 0.1518 0.2357 | 0.3137 0.1555 0.2335 |
| MgF2 on crown 0.5, 1, 1.38, 1.5, 700 nm | 0.0444 0.0755 0.0637 | 0.0435 0.0752 0.0642 |

## Path clamp and spectral caustics

The scenes' `Bounces(clamp = …)` firefly clamp applies at depth ≥ 2, which includes every floor/card → prism → emitter caustic path. At `clamp = 60` the projected rainbow was strongly darkened. Disabling the clamp (`clamp = 100000`) on the same 960 × 540, 1024 spp test made the card band and the floor streak several times brighter and fully saturated, with no new fireflies after OIDN. The final still uses the disabled clamp. The reel keeps `clamp = 60` to bound noise at 64 spp, so its card rainbow is dimmer than the still's.

## Wavefront backend

`--wavefront` with the prism scene (960 × 540, 512 spp, OIDN) shows the same in-prism spectrum and card rainbow as the megakernel. The shared wavelength comes from a fixed sampler dimension, and the `SPECTRAL` flag lives in `paths.flags` bit 31.
