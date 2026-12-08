# DONE: CleverFX v2.0 Pillar B (spectral optics and the 2D overlay)

Branch `feat/cfx-optics-2d`, from `v1.1.0` (`73dfdc6`). Measurements and methodology are in [BENCH_OPTICS_2D.md](../../BENCH_OPTICS_2D.md). All code is clean-room. It was written from the published formulas cited in the sources and from Apple's CoreText, CoreGraphics and Metal APIs.

## What shipped

### 1. Deferred hero-wavelength dispersion

- **DSL.** `Glass(abbe = …)` sets the Abbe number V_d (0 = non-dispersive). The IR key is `abbe`.
- **Transport** (`runtime/optics_shading.h` and `runtime/optics_spectral.h`, after Wilkie et al. 2014). Paths stay RGB until they are transmitted through a glass with `abbe > 0`. At that point the path draws a hero wavelength from a sech² pdf over 360–830 nm and refracts with the Cauchy n(λ) through n_d and V_d. From then on it carries that wavelength's Rec.709 weight, CIE weight divided by the pdf, normalized so the expectation is white. Secondary wavelengths have zero density through a specular dispersive event, so the estimator collapses to the hero wavelength.
- **Shared wavelength.** The wavelength is a fixed sampler dimension of the path, so the prism's exit face reuses it without extra per-path state. One spare flag bit (`SPECTRAL`, bit 31) marks paths that already carry the weight. This works in both the megakernel and the wavefront pipeline.
- **Reflection stays RGB.** Reflections off dispersive glass do not commit the path to a wavelength.
- **Shadows through dispersive glass.** Dispersive glass is opaque to shadow rays, through a host-only primitive flag that is mapped to the opaque instance mask. Straight-line tinted transmission would have drawn a fake undeviated beam. Light through a prism arrives along path-traced caustic paths.

### 2. Belcour-Barla Airy thin film and XYZ-space OIDN

- **Film model.** The Airy reflectance is expanded as C0 + Σ C_m · 2cos(m(δ+φ)) per polarization and integrated against the observer term by term. The CIE curves are fit as Gaussians over wavenumber, whose cosine transform is analytic. The model handles s and p polarization, phase flips from the amplitude signs, total internal reflection at the film or the base (with the Goos-Hänchen phase), and four interference orders. It was verified against brute-force spectral integration (table in the bench doc).
- **Glass coatings.** `Glass(filmNm, filmIor, filmVar)` adds soap bubbles (`ior = 1.0`, water film) and dichroic or coated glass. Reflect and transmit are chosen by the channel-mean Airy R, and the weights are R/p and (1−R)/(1−p) per channel. `filmVar` drives thickness swirls.
- **Opaque surfaces.** The existing `filmNm` on metal, plastic and clay now uses the same Airy model: over the conductor for metals, over n = 1.5 for dielectrics. `filmIor` and `filmVar` are accepted there too.
- **OIDN in XYZ** (`fx_bridge.metal`). `cleverfx_unpack_oidn_xyz` hands OIDN white-normalized CIE XYZ colour and albedo. `cleverfx_xyz_to_rec709` converts the result back in place, unclamped. The only RGB positive clamp is the tonemapper's at output. Input is guarded with an XYZ ≥ 0 and NaN clamp, which leaves every physical spectrum unchanged. The default `--oidn-space auto` selects XYZ when the scene has dispersive or film glass. `rgb` and `xyz` force either space.

### 3. Native CoreText and Metal motion-graphics overlay

- **DSL.** `overlay { title(…) subtitle(…) label(…) badge(…) bar(…) panel(…) }` is a receiver-lambda block. Bare literals work, so the mission's exact example syntax type-checks. A block outside `animate` applies to every frame. One inside `animate` applies to that frame only, for example `bar(progress = t)` or a timecode label. Timing uses `start`, `end`, `fadeIn` and `fadeOut` (smoothstep), `slide` (ease-out cubic) and `typeOn` (per composed character). Text supports weights from thin to black, tracking, alignment and drop shadows. Badges are rounded pills.
- **Renderer** (`runtime/overlay2d.h`). A `CGBitmapContext` draws into a shared `MTLBuffer`, and the same bytes back a BGRA8 `MTLTexture`. One blended render pass composites the premultiplied layer, scissored to the drawn area, over the tonemapped or graded frame. This happens before VideoToolbox HEVC/H.264 encoding and in every denoiser mode. The layer is double-buffered by frame parity, and dirty rects are cleared instead of the full frame. A frame whose items are all unchanged reuses its raster, which never happened in the reel because the per-frame bar and timecode change every frame. `--no-overlay` disables it.

### Also added

- **`stripLight(StripLight(...))`.** A collimated beam: a narrow emitter at the back of a black channel, about ±atan(width/length). It is marked `caustics` so paths through glass count.
- **`rectLight(...)`** and a `Softbox(caustics = …)` option.
- **`examples/spectral_prism_studio.clvr`** and **`examples/motion_graphics_showcase.clvr`**. These are single-file scenes. `tools/scene_input.py` now wraps a `.clvr` file as its own package when its `package` name differs from the enclosing `clever.toml`.
- **Tooling.** `tools/gen_spectral.py` reproduces every spectral constant, `tools/ab_bench.sh` runs alternating baseline/branch timing, and `lint.py` and the engine IR parser accept `overlay` and the new keys. SPEC.md documents the DSL.

## Results

- **Spectral prism.** `out/v2_spectral_prism.png` is 1920 × 1080 at 3072 spp, rendered in 95.2 s. I inspected it visually. It shows a real dispersed spectrum in the prism, a rainbow streak on the slate, and a saturated violet-to-red band on the card, with the red-to-violet order consistent with a 2D ray trace of the same model. It also shows iridescent swirled bubbles.
- **Motion reel.** `out/v2_motion_reel.mp4` is 1920 × 1080 at 60 fps, 180 frames, 3.000 s, HEVC. It rendered in 494.7 s (2.75 s per frame at 64 spp on a shared GPU). Keyframes are `out/v2_reel_f{020,075,120,179}.png`. I inspected frame 20 of the final render, frame 150 decoded from the final MP4, and frames 75 and 120 of an identical earlier render that differed only by one caption's text fix. Titles, badges, the lower third, the progress bar and the timecode all animate as authored, and the text is crisp.
- **Zero overhead.** Non-optics trace libraries are byte-identical to v1.1.0. `cleverfx_studio` (optics path, glass) and `kinetic_vault` produce byte-identical raw frames. `optics_showcase` changes only on its thin-film spheres, which is the intended Airy upgrade (49.8 dB).
- **Overlay cost.** 4.7 ms per frame CPU raster in the reel (1.3–1.8 ms in lighter runs) and 0.065 ms GPU composite. The overlay was verified with OIDN, `--denoiser none` and `--denoiser metalfx`.
- **Wavefront.** Dispersion was verified with `--wavefront` as well as the default megakernel.

## Open items and caveats

- **The <2% timing bound was not confirmed by wall clock.** The machine was shared, with another `cleverfx-rt` render, compilers and a fuzz runner active, and same-build runs varied ±50%. The branch medians were at or below baseline in two sessions, `optics_showcase` included (−1.5% median, median pair ratio 1.03), but the evidence for zero overhead is the byte-identical libraries and pixels. Re-run `tools/ab_bench.sh` on an idle machine.
- **Remotion was not benchmarked.** No Remotion comparison was run (Node is installed, Remotion is not), so the "destroys Remotion" claim is unmeasured.
- **Overlay raster is not sub-millisecond.** CoreText/CoreGraphics raster takes 1.3–4.7 ms per 1080p frame on the CPU. It overlaps GPU tracing, and only the GPU composite (0.065 ms) is sub-millisecond.
- **Caustics and the firefly clamp.** Spectral caustics are found by unidirectional path tracing only, with no light tracing or photon pass. `Bounces(clamp)` darkens them strongly, so the still disables the clamp and uses 3072 spp. The reel keeps `clamp = 60` at 64 spp, so its card rainbow is dimmer and slightly blotchy, while the in-prism spectrum is clean.
- **Pre-existing bug, not fixed.** In v1.1.0 the one-sided `softbox` emits along u×v, which works out to −(aim − pos), so it faces away from `aim`. Fixing it would change every existing scene, so it is left as is. `stripLight` and `rectLight` orient correctly.
- **Approximations.**
  - The metal-under-film case approximates the conductor as R = F0 per channel with a π phase.
  - Films use a constant index across the spectrum.
  - Reflection probability at dispersive glass uses n(λ) but does not commit the path's colour, which adds a small bias.
- **Dichroic spheres.** They read as a subtle pink and blue tint rather than strong dichroic colour. A single film layer is weaker than real multilayer dichroic stacks.
- **Renders are not committed.** They are gitignored (`out/`, `*.png`, `*.mp4`) by repo convention.

## Sources

- Wilkie, Nawaz, Droske, Weidlich and Hanika, *Hero Wavelength Spectral Sampling*, EGSR 2014.
- Belcour and Barla, *A Practical Extension to Microfacet Theory for the Modeling of Varying Iridescence*, SIGGRAPH 2017.
- Wyman, Sloan and Shirley, *Simple Analytic Approximations to the CIE XYZ Color Matching Functions*, JCGT 2013.
- The Cauchy dispersion equation and the Abbe number V_d = (n_d − 1)/(n_F − n_C).
- Apple CoreText, CoreGraphics, Metal and CoreVideo documentation.
