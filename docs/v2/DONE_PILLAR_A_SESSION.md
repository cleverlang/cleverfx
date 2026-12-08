# DONE: CleverFX v2.0 Pillar A (warm session, render profiles, ask)

Branch `feat/cfx-session-final`, built from v1.1.0. All code is original. Measurements are in [BENCH_SESSION_FINAL.md](../../BENCH_SESSION_FINAL.md).

## Deviations from the brief (read first)

1. **`final` does not ship the hybrid as specified.** The 1-bounce cap plus the à-trous exchange before OIDN scored *lower* than the plain path tracer at equal spp:

   | Scene, 4 spp | Change in PSNR vs plain path tracer |
   | --- | ---: |
   | studio | −4.8 dB |
   | kinetic_vault | −4.0 dB |
   | optics_showcase | −0.2 dB (within noise) |

   Both stages hurt on their own:
   - The cap removes energy OIDN cannot restore (luma ratio 0.957 on vault).
   - Any spatial exchange before OIDN correlates the noise, and OIDN keeps correlated noise as texture.

   I measured four exchange designs and a placement after OIDN. None beat OIDN alone; see §4 of the bench.

   What ships:
   - `final` = 4 spp (8 recommended for stills) of the full path tracer, the scene's own bounce budget, and high-quality OIDN. It is a preset, so `final` at N spp is the same estimator as `path` at N spp.
   - The specified stages are implemented, tested and opt-in: `--profile final --bounce-cap 1,2 --atrous N`, or `bounce_cap` / `atrous` in session requests.
   - The exchange is symmetric and exactly energy-conserving. Its audit gives 1e-8 to 1e-11 relative error. It is gated by object ID, roughness (with a ramp for near-mirror surfaces), dot(n, n_tap)^32, plane distance and albedo. In its final form it moves only the *firefly excess* above a local bound.

2. **Timing targets were measured on a GPU that other jobs kept at 99–100% utilization throughout.** Every table records `ioreg` Device Utilization.

   | Target | Measured | Status |
   | --- | --- | --- |
   | Warm camera tweak < 120 ms | median 92 / 139 / 168 ms (optics / vault / studio); minimums 58 / 98 / 110 ms; 63.6 ms on the four-primitive test scene (also at 100% load) | met by optics and all minimums; missed by loaded vault and studio medians |
   | `fast` < 50 ms | 97–171 ms; trace alone 26–54 ms | **missed**: fixed costs (fast OIDN ~17–28 ms plus PNG ~20 ms) already reach ~40–50 ms |
   | `final` < 180 ms | 255–317 ms medians, 203–275 ms minimums under load; 120–175 ms in development runs on studio (load not recorded) | missed under load |
   | TLAS rebuild < 2 ms | 0.70 ms GPU | met |

3. **The `tools/list` schema bound in `tools/test_mcp.py` was raised from 900 to 1,800 bytes.** Seven tools now report 1,672 bytes.

4. **The stills are not committed.** `out/` and `*.png` are gitignored. Regenerate them with the commands below.

## What was built

- **`./cleverfx session`** (`runtime/session.h`, `tools/session.py`) is a persistent JSON-lines daemon.
  - It keeps the Metal device, PSOs, OIDN filters (per quality level), the HDRI cache and a BLAS cache warm. The cache uses pivot-relative shape keys, so moved objects reuse their BLAS.
  - Each reply reports a tier: `reused`, `updated`, `rebuilt_tlas` or `reloaded`, plus per-stage ms.
  - Requests support a request-local `view`, progressive `continue_from`, `supersedes` cancellation (both queued and in-flight), and a u16 hardware-RT `pick(x, y)` with the object's bbox and coverage.
  - The front end adds a scene cache (fingerprint, then compiled IR), respawns a dead daemon, and drops queued work when a newer request supersedes it.
- **`--profile fast|final|path`** (`runtime/profile.h`) applies spp, OIDN quality and adaptive defaults, plus `--bounce-cap`, `--atrous N` and `--energy-audit`. On studio, `path` output is byte-identical to v1.1.0. That is the only scene checked.
- **`./cleverfx ask`** (`tools/ask.py`) is a pure-Python geometry oracle over the scene IR.
  - Shapes: spheres, boxes, rounded boxes, cylinders, tori, rects and OBJ/GLB meshes.
  - Queries:
    - `bounds`;
    - `screen`: bbox, coverage %, fill, `inside_fraction`, cropped;
    - `ray`;
    - `contact`: signed gap, touching / floating / penetrating;
    - `auto_frame`, which returns a view and a CleverLang snippet.
- **MCP tools** (`tools/cleverfx_mcp.py`, v2.0.0): `render_view`, `pick` and `ask` against the warm session.
- **`runtime/fastpng.h`** is a parallel PNG writer. It cut the 1080p encode from about 250 ms (ImageIO) to about 16 ms.
- **Bench tooling:** `tools/bench/bench_session_final.py`, `report_session_final.py`, `metrics.py` (PSNR/SSIM via FFmpeg) and `imgstats.py`.
- **Docs:** README and SKILL.md sections.

## Gates

1. **Tests pass after a full `./cleverfx build`.** These are every test the repository has.
   - `./cleverfx check` is clean.
   - The geometry suites from `BENCH_P1_MODELING.md` pass: `out/geo-unit` ("Geometry unit tests passed"), and `out/geo-selftest` plus `verify.py`, which accepted all 6 OBJs.
   - The two README examples (`./cleverfx session` and `./cleverfx ask`) were run and work.
   - `python3 tools/test_mcp.py` passes, including the three new tools.
   - `python3 tools/test_session.py` passes. It covers:
     - 18 ask-oracle tests;
     - all four session tiers, with TLAS rebuilt in 1.2 ms;
     - `view` and `continue_from`, including rejection when the view changed;
     - `supersedes` cancelling a 4096-spp render;
     - `pick` vs `ask screen`, which agree to 0.3 px;
     - the energy audit at 1.5e-11;
     - respawn, bad-profile handling, and the profile CLI.
2. **`BENCH_SESSION_FINAL.md`** covers cold vs warm camera tweaks, the tiers, and fast / final 4 and 8 / path 32 against a 128-spp reference with PSNR, SSIM, luma ratio and fireflies on three scenes. As-specified and per-stage ablation rows are included.
3. **Stills** of the studio scene at 1080p:

   | File | Mean luma | Fireflies | vs `path` 64 spp |
   | --- | ---: | ---: | --- |
   | `out/v2_final_4spp.png` | 0.6318 | 0 | 36.0 dB / 0.972 SSIM |
   | `out/v2_final_8spp.png` | 0.6328 | 0 | 38.2 dB / 0.980 |
   | `out/v2_path_64spp.png` | 0.6328 | 0 | — |

   I inspected them visually:
   - Energy and exposure match across the three.
   - Gold letters reflect the green clay and plinth correctly.
   - Amber glass refraction and the glass ribbon's highlights are crisp.
   - At 4 spp, OIDN slightly softens the fabric wall texture and the amber rim. 8 spp is close to the 64-spp frame.

   To regenerate:

   ```bash
   ./cleverfx render examples/cleverfx_studio --profile final --spp 4 --adaptive 0 --frames 1 --out out/v2_final_4spp.mp4 --dump-frame 0 out/v2_final_4spp.png
   ./cleverfx render examples/cleverfx_studio --profile final --spp 8 --adaptive 0 --frames 1 --out out/v2_final_8spp.mp4 --dump-frame 0 out/v2_final_8spp.png
   ./cleverfx render examples/cleverfx_studio --profile path  --spp 64 --adaptive 0 --frames 1 --out out/v2_path_64spp.mp4 --dump-frame 0 out/v2_path_64spp.png
   ```

4. **Committed on `feat/cfx-session-final`.**

## Known limitations

- `optics_showcase` is not bit-deterministic at the raw-trace level, and this predates the branch. Two identical runs differ in 64–288 bytes (51.8 dB) with both v1.1.0 and the new binary. Repeated runs spread 37.84–38.20 dB, so differences under about 0.4 dB on that scene are noise.
- An `updated` or `rebuilt_tlas` edit spends about 85–117 ms re-exporting the IR on the CPU. Incremental export would bring edit tiers close to camera-tweak latency.
- `tools/relink.sh` is a fast-iteration helper. Release builds should still use `./cleverfx build`.
