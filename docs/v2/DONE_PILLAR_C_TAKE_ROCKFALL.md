# DONE: CleverFX v2.0 Pillar C, take playback on HW-RT (`feat/cfx-take-rockfall`)

## What shipped

- **Byte-exact CGEO0001 / CFXT0001 (BodyPose48) loading** (`runtime/cfxtake_rt.h`, `runtime/cfxtake_shared.h`). The structs are `_Static_assert`ed against clever-world SPEC.md and against Metal's instance descriptor layouts. Every section and frame offset is bounds-checked. Takes are mmapped and bound to the GPU with no copy.
- **Static BLASes:** one per `.cgeo` part, with vertices recentred on the part's centre of mass. The procedural `domino_box` / `box` is a single BLAS shared by every body and scaled per instance by `half_extents`. 10,000 dominoes use 1 BLAS.
- **Dynamic TLAS from take frames** (`runtime/cfxtake.metal`, `runtime/hwrt_accel.h`). A per-frame GPU kernel writes the UserID instance descriptors, the shading transforms and the two-key motion instances. Poses between take frames are interpolated with lerp and nlerp. Each body's packed `0xRRGGBBAA` colour sets a per-instance albedo. Shading uses `user_instance_id` for the material and `instance_id` for the body, consistently across the megakernel, gbuf guides, shadows and optics.
- **Per-instance shutter motion blur** from the take's own poses, with `p − v·dt` from `BodyPose48` velocities for bodies that appear mid-take.
- **DSL:** `take(path, geometry = "x.cgeo" | "domino_box", material, start, speed, upAxis, smooth, fallback, fallbackGeometry)` in `src/scene/scene.clvr`, documented in SPEC.md. Standalone `examples/*.clvr` files now compile as their own packages (`tools/scene_input.py`).
- **Benchmark:** `./cleverfx render SCENE --bench-tlas N` (`runtime/cfxtake_bench.h`).
- **`tools/gen_test_takes.py`:** spec-exact stand-in takes, a 1,000-rock fractured take and a 10K-domino take, written to `out/takes/`. The rockfall and domino scenes fall back to them when clever-sim's takes are absent.
- **Scenes:** both play clever-sim's real takes from `clever-world/packages/clever-sim/takes/`.
  - `examples/rockfall_avalanche.clvr`: 14 fractured boulders (756 shards) on clever-sim's own scene-1 collider. The cliff above is stepped into strata. Golden-hour Nishita sun at 16°, dusty haze, basalt clay material, half-shutter blur, and a camera push-in.
  - `examples/domino_sunrise_10k.clvr`: warm concrete studio floor with gobo shadows from a slatted window wall. 10,000 dominoes: a spiral, a block on an oak ramp built exactly on clever-sim's −0.055x incline, and an 80×100 pixel-art sunrise.

## Gate numbers (Apple M5 Max, 40-core GPU) — full detail in BENCH_TAKE_HWRT.md

| | 10,000 dominoes | 1,000 fractured rocks |
| --- | --- | --- |
| TLAS rebuild, steady state (mean) | **0.469 ms** | **0.473 ms** |
| TLAS refit (for comparison) | 0.066 ms | 0.113 ms |
| Full update: pose kernel + TLAS + motion TLAS | **0.680 ms** | **0.759 ms** |
| 1080p, 16 spp, RT only | 134.3 ms/frame | 213.9 ms/frame |
| 1080p, 16 spp, RT + OIDN fast | 263.0 ms/frame | 267.4 ms/frame |
| 1080p, 16 spp, RT + OIDN high | 484.1 ms/frame | 715.7 ms/frame |

The isolated update meets the < 2 ms target by about 3×. Measured inside a film render, `tlas_update_ms` rises with the denoiser: for 10K dominoes it reads 0.74 ms with none, 1.88 ms with OIDN fast and 5.58 ms with OIDN high, for the same work. It is timed while the GPU also runs the denoise. See the benchmark doc.

## Outputs (gitignored, under `out/`)

- `/Users/betterclever/projects/clever/worktrees/cfx-take-rockfall/out/v2_rockfall_avalanche.mp4` (1080p, 168 frames, 24 spp)
- `/Users/betterclever/projects/clever/worktrees/cfx-take-rockfall/out/v2_rockfall_impact.png` (frame 64), `out/v2_rockfall_settle.png` (frame 167)
- `/Users/betterclever/projects/clever/worktrees/cfx-take-rockfall/out/v2_domino_10k.mp4` (1080p, 192 frames, 24 spp)
- `/Users/betterclever/projects/clever/worktrees/cfx-take-rockfall/out/v2_domino_mid.png` (frame 72), `out/v2_domino_reveal.png` (frame 191)
- All candidate keyframes are in `out/kf/`.

To reproduce:

```sh
./cleverfx build
python3 tools/gen_test_takes.py          # needed by examples/take_bench_rocks1000.clvr
./cleverfx render examples/rockfall_avalanche.clvr --spp 24 --out out/v2_rockfall_avalanche.mp4
./cleverfx render examples/domino_sunrise_10k.clvr --spp 24 --out out/v2_domino_10k.mp4
./cleverfx render examples/take_bench_domino10k.clvr --bench-tlas 200 --out /tmp/x.mp4
```

## Verification

- Every keyframe was viewed in full. Grounding was also checked numerically against the colliders.
  - Domino lowest corners sit within 1.5 mm of the floor or the incline at frames 0 and 299.
  - Settled rock centres of mass sit 5.5 cm or more above the terrain profile.
- Regression renders were checked visually: `mesh_showcase`, `kinetic_vault --motion-blur`, `optics_showcase` and `kinetic_vault --wavefront`. `./cleverfx check` and `tools/test_mcp.py` pass.

## Notes and deviations

- **Blur interval.** The brief says f → f+1; this blurs f−1 → f. The shutter samples (1 − s, 1], so the blur ends at the frame's own pose, which is where the OIDN guides and the gbuf are. This applies to all shutter renders, including the streamed ones, and BENCH_P2_OPTICS.md is updated to match.
- **TLAS strategy.** The TLAS is rebuilt every frame with PreferFastBuild rather than refitted. Refit is cheaper but degrades as debris scatters, and a rebuild already fits the budget comfortably.
- **Domino colours.** The spiral and ramp-block dominoes are navy because that is how clever-sim's take paints them. The colours are rendered faithfully.
- **Camera blur on the spiral.** The low, fast camera move over the spiral produces strong camera-motion blur in the domino film's first seconds; the shutter was reduced to 0.3 for this reason.
- **Clay bump on moving bodies.** It is evaluated in world space, so it can swim slightly while a body is moving. Settled bodies are stable.
- **Keyframe-32 delta takes (`flags & 4`)** are rejected with a clear error. Neither clever-sim take uses them.
