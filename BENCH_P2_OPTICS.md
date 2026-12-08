# P2 optics

CleverFX’s hardware-RT megakernel and wavefront renderer both support the optical extensions through `./cleverfx render`. The renderer parses the optics fields from the same scene IR as the geometry and uploads a separate set of resources. Scenes with all extensions off use the original rendering pipelines.

## DSL and scene IR

| DSL | Scene IR | Behavior |
| --- | --- | --- |
| `scene.sunSky(SunSky(sunDir, sunColor, sunRadius, turbidity, clouds, exposure))` | `sunsky [sundir X Y Z] [suncolor R G B] [sunradius RAD] [turbidity T] [clouds C] [exposure E]` | World Z is up. The sun direction points toward the sun. The spherical atmosphere uses Rayleigh and aerosol density scale heights, sampled single scattering, and a separate solid-angle sun-disc sampler. Clouds use animated FBM driven by scene time. `clouds 0` clears the sky. |
| `scene.hdri(Hdri(path, rot, strength))` | `hdri path FILE [rot RAD] [strength S]` | Linear Radiance RGBE, with modern scanline RLE, legacy RLE, and raw scanlines. Positive rotation turns the panorama about +Z. Quote paths with spaces. Relative paths resolve from the scene IR directory or the original CleverLang package root. SunSky and HDRI radiance add when both are active. |
| `scene.haze(Haze(density, color, heightFalloff, sunScatter))` | `haze [density D] [color R G B] [heightfalloff F] [sunscatter S]` | Density and falloff use inverse metres. Optical depth integrates across the ray segment with constant density below Z=0 and exponential falloff above it. Environment rays cap at 450 m. The default tint takes its ambient haze color from the sky and HDRI. The sun adds forward in-scattering. |
| `Cam(shutter = 0.5f32)` | `camera … shutter 0.5`, `animate … shutter 0.5`, or `"cam":{"shutter":0.5}` in an NDJSON frame | The shutter fraction is in [0, 1]. A progressive, blue-noise-shifted time selects a point between the previous and current poses. Half shutter exposes the last half of that interval, so the blur ends at the frame's pose, where the denoising guides are. Frame zero uses the first pose. `--motion-blur` supplies a half shutter when the scene leaves it unspecified. |
| `Plastic`, `Metal`, `Clay` with `pattern`, `patScale`, and `patCol2` | `material … [pattern N] [patscale S] [patcol2 R G B]` | `0` keeps the base material. `PAT_TILE=1`, `PAT_CONCRETE=2`, `PAT_WOOD=3`, `PAT_CHECKER=4`, and `PAT_STRIPE=5`. Scale is in repeats per metre. Patterns use rest-space coordinates and suppress detail below the projected pixel footprint. |
| `wetness` and `filmNm` on the same materials | `[wetness W] [filmnm NM]` | Wetness darkens the surface and lowers roughness. Concrete uses FBM to modulate puddle coverage. `filmNm` adds an angle-dependent RGB interference approximation. Both default to zero. |

HDRI importance sampling uses the marginal row CDF and conditional column CDF, weighted by luminance times texel solid angle. Each texel is sampled uniformly in solid angle. Sun and HDRI direct-light samples use power-heuristic MIS against the BSDF, with matching weights on BSDF misses.

For streamed motion, the renderer builds Metal motion instances with the previous and current transforms. Primary, bounce, and shadow rays use the same time, and surface coordinates follow the interpolated transform. The current-pose TLAS still supplies the denoising guides. Moving emissive geometry is sampled by BSDF hits during the shutter interval. The optical pipelines sample one smooth-glass Fresnel branch per hit. [Apple Metal motion instance descriptor](https://developer.apple.com/documentation/metal/mtlaccelerationstructuremotioninstancedescriptor)

## Metal bindings

| Binding | Resource |
| --- | --- |
| `buffer(14)` | 208-byte `OpticsUniforms` with feature flags, environment, haze, shutter, and previous camera basis and lens data |
| `buffer(15)` | 32-byte `OpticsSurface` per packed primitive. Streamed material overrides retain the associated pattern. |
| `buffer(16)` | HDRI CDFs as floats, the `height + 1` marginal entries followed by `height` conditional rows of `width + 1` entries |
| `buffer(17)` | Native motion instance TLAS for streamed shutter exposure |
| `texture(4)` | RGBA32Float panorama, with bilinear filtering and horizontal wrap in the shader |

The pre-existing bindings and packed scene layout are preserved.

## Verification and timings

Apple M5 Max, macOS 27.3, hardware RT, 1920 × 1080. Build and DSL checks passed with the specified Clever compiler and Blender OIDN library. These are individual renderer-reported timings with adaptive sampling disabled. Render time includes postprocessing and encoding.

| Scene | Backend | spp, frames | Setup (ms) | Render (ms/frame) | Total (ms/frame) |
| --- | --- | ---: | ---: | ---: | ---: |
| Door 7 at `95a2b98` | Megakernel | 128, 1 | 207 | 1144.8 | 1384.8 |
| Door 7 on P2 | Megakernel | 128, 1 | 205 | 1398.9 | 1642.0 |
| Door 7 at `95a2b98` | Wavefront | 128, 1 | 217 | 1797.0 | 2045.8 |
| Door 7 on P2 | Wavefront | 128, 1 | 200 | 2004.6 | 2237.1 |
| Courtyard with OIDN High | Megakernel | 48, 2 | 1035 | 1007.7 | 1528.8 |
| Courtyard with OIDN High | Wavefront | 48, 2 | 787 | 516.4 | 913.2 |
| Studio HDRI, raw | Megakernel | 48, 1 | 194 | 327.3 | 553.1 |
| Studio HDRI, raw | Wavefront | 48, 1 | 188 | 247.4 | 467.1 |
| Sun shadow, raw | Megakernel | 32, 1 | 186 | 154.1 | 371.0 |
| Sunset HDRI, raw | Wavefront | 48, 1 | 192 | 370.4 | 594.4 |

### Regression against main `95a2b98`

The linear comparison reads RGB float32 from the renderer’s unpack buffer after GPU completion. The PPM comparison uses the corresponding denoiser-free display output. Both legacy megakernel and guide metallibs matched byte for byte. The preprocessed legacy wavefront source and the DSL scene and stream exports for both animated examples also matched byte for byte.

| Scene | Compared frame | Megakernel | Wavefront |
| --- | --- | --- | --- |
| `benchmarks/door7_shot.cfx` | Frame 0, 128 spp | Byte-identical linear RGB and PPM | Byte-identical linear RGB and PPM |
| `examples/kinetic_vault` | Frame 1, 32 spp | Byte-identical to a matching main run | Byte-identical to a matching main run |
| `examples/waterpark_pov` | Frame 1, 32 spp | Byte-identical linear RGB and PPM | Byte-identical linear RGB and PPM |

Repeated renders of the untouched Kinetic Vault baseline varied by up to five pixels in the megakernel and one pixel in wavefront across the recorded main controls. Exact hashes were observed for both backends across matching main and P2 captures. Single-run hashes can vary on that scene.

Door 7 linear SHA-256 values:

- Megakernel `a702995be765352a773b5aa3b2b8054094415172d77c797ebdc447ebffbf35e1`
- Wavefront `1c48a2dc1b09e63b0fd1be4777f53082bd3bb7ceada19910106338aadeab560d`

### Visual inspection

I inspected the 1080p courtyard and raw studio stills from both backends, plus the sunset HDRI and a 32-spp sun-only control. The courtyard shows shaded clouds, distinct near and far islands, sharp grout lines, wet concrete reflections, and visible blur on the gimbal and water droplets. The sun control showed a sharp contact shadow and a smooth sphere terminator. Softbox reflections held their rectangular shape in both studio renders. The raw HDRI stills retain fine sampling grain. The studio and sunset floors had zero isolated near-clipped pixels in rows 800–1078 using a peak-channel threshold of 250/255 and an eight-neighbor threshold below 235/255.

A denoiser-free 640 × 360 moving-emitter control at 48 spp measured 43 pixels of horizontal coverage with the shutter closed and 156 pixels with `--motion-blur`, using an 8-bit red-channel threshold above 24. Both optical backends produced the same control image. Adaptive 32-spp smoke tests completed on both backends. The RGBE decoder passed address- and undefined-behavior-sanitized checks for modern and legacy RLE, raw orientation, malformed packets, and monotonic CDFs.

To reproduce the main stills and regenerate the bundled HDRIs:

```sh
mkdir -p out/optics-proof
./cleverfx render examples/optics_showcase --spp 48 --frames 2 --adaptive 0 \
  --denoiser oidn --temporal 0 --dump-frame 1 out/optics-proof/courtyard.png \
  --out out/optics-proof/courtyard.mp4
./cleverfx render examples/optics_showcase/studio.cfx --spp 48 --frames 1 --adaptive 0 \
  --denoiser none --dump-frame 0 out/optics-proof/studio.png \
  --out out/optics-proof/studio.mp4
python3 tools/gen_studio_hdri.py
```

Add `--wavefront` to render either scene with the wavefront scheduler.
