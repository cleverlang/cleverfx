# CleverFX v0.1.0 baseline

Machine: Apple M5 Max, macOS 27.3. Compiler: CleverLang v0.2.1 + PR #29 (GPU reg-lean) + PR #32 (`impl Type`),
`worktrees/gpu-reg-lean`. Build: `./cleverfx build`. All runs use the default hardware-RT path (`rt=HW-RT`),
OIDN `high` (Metal, loaded from Blender's `libOpenImageDenoise.dylib`), HEVC, RIS=4, and the GPU adaptive
sampler (threshold 0.020, 3x3 tile dilation, initN=16 at spp>=64, 8 below).

Timings are the renderer's own `RENDER` (GPU render + denoise + grade + encode of all frames) and `TOTAL WALL`
(adds setup: scene export, BVH/TLAS build, pipeline creation) lines. The first (cold) run after a build
pays ~1 s of extra Metal pipeline compilation in `setup`; it is shown separately and left out of the medians.

## door7 — fixed benchmark scene

```
./cleverfx render benchmarks/door7_shot.cfx --spp 128 --frames 1 --grade film --out out/bench_door7.mp4
```

1920x1080, 128 spp requested (adaptive avg 77.9 spp), 26,456 HW-RT triangles, 1 frame.

| run | setup | RENDER | TOTAL WALL |
|-----|------:|-------:|-----------:|
| 1   | 288 ms | 963.1 ms | 1283.9 ms |
| 2   | 206 ms | 892.4 ms | 1130.9 ms |
| 3   | 217 ms | 869.8 ms | 1123.2 ms |
| **median** | **217 ms** | **892 ms** | **1131 ms** |

## kinetic_vault — 4-frame animated smoke test

```
./cleverfx render examples/kinetic_vault --spp 32 --frames 4 --dump-frame 0 out/smoke_f0.png --out out/smoke.mp4
```

1920x1080, 32 spp requested (adaptive avg 29.3 spp), 15,810 HW-RT triangles, 4 streamed frames
(TLAS update 0.27–0.29 ms/frame), no grade.

| run | setup | RENDER (per frame) | TOTAL WALL (per frame) |
|-----|------:|-------------------:|-----------------------:|
| cold | 1263 ms | 5.52 s (1381 ms) | 6.80 s (1700 ms) |
| 2   | 293 ms | 5.06 s (1264 ms) | 5.36 s (1340 ms) |
| 3   | 301 ms | 5.57 s (1391 ms) | 5.88 s (1470 ms) |

Warm runs average about **1.33 s per frame** for RENDER, and the run-to-run spread is about 10%.

## Build artefacts

| file | bytes |
|------|------:|
| out/build/cleverfx_rt.metallib        | 77,122 |
| out/build/cleverfx_rt_hwrt.metallib   | 75,410 |
| out/build/cleverfx_gbuf.metallib      | 30,521 |
| out/build/cleverfx_gbuf_hwrt.metallib | 30,377 |
| out/build/cleverfx_fx_bridge.metallib | 71,210 |
| out/cleverfx_core                     | 229,992 |
| out/cleverfx-rt                       | 119,352 |

The metallibs match penumbra's last build to within 300 bytes (rt 76,826 / rt_hwrt 75,114 / gbuf 30,369 /
gbuf_hwrt 30,209 / fx_bridge 71,210). The small growth comes from the vertical+horizontal `ribNormal`.

`cleverfx_core` is built with `clever build --release`. It exports door7 at 1080p (`--dump-gpu-scene`) in about 3.2 ms,
compared with about 3.9 ms for `clever c --exe`, and the output bytes are identical.

## Notes for benchmarking

- Kernel symbols are module-qualified: `clever_metal_cleverfx_rt___rt__renderPass_k0` and
  `clever_metal_cleverfx_rt___rt__renderPrimaryGbuf_k2`. Helpers follow the same pattern
  (`cleverfx_rt___<module>__<fn>`, e.g. `cleverfx_rt___math__norm`).
- `out/cleverfx-rt --stream FILE` always plays the stream to EOF and ignores `--frames`. `./cleverfx render`
  honours `--frames N` for animated scenes by truncating the stream to its first N records. For a static
  `.cfx` such as door7, `--frames N` renders N frames directly.
- `--dump-frame N FILE` writes PPM. `./cleverfx` converts `.png`/`.jpg` targets with `sips`.
