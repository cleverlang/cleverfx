# perf/c2-cfx progress

No optimization has landed yet. This file records the baseline and what blocks the build.

## Baseline (9bb1747, Clever 0.4.2, Apple M5 Max, shared machine)

One run each, so use instructions retired, not wall time.

| Workload (`out/cleverfx_core`) | Instructions | Cycles | Max RSS | Output SHA-1 |
| --- | ---: | ---: | ---: | --- |
| `--scene benchmarks/door7_shot.cfx --w 1920 --h 1080 --dump-gpu-scene` | 22,620,553 | 11,754,618 | 3,194,880 B | `e90b5079c124c4ab99abf89955e07e37a1bc5e86` |
| `--w 160 --h 90 --spp 8` | 2,969,393,131 | 849,155,577 | 2,981,888 B | `6a0dd3b81294e8842ba5204b580672863b486d36` |

Tests that passed: `cleverfx-import --test`, `test_live`, `test_outputs`, `test_loaders` (1,649 checks),
`test_image_io` (2,096), `test_obj_glb` (606,295). `test_ask` and `test_lint` need a fixtures directory
and have not been run properly. The other suites have not been run.

`test_obj_glb` timings on character.glb (12.5 MB), measured under load: `glbRigLoad` 72.4 ms, `glbLoad` 23.2 ms,
`skinDeform` 13.4 ms.

## Build problem with Clever 0.4.2

`tools/build.sh` stops at `runtime/hwrt_xform.py:289` (`assert first_hit`). The script expects `intersect` to
write its result through a first pointer argument (`l0`), as Clever 0.4.0 emits. Clever 0.4.2 returns it in
registers (`clv_r_u32_u32`). The replacement `intersect` body also writes to `l0`, so it needs the same fix.
For the baseline, the legacy metallibs and `cleverfx-rt` were copied from the `cfx-loop` worktree (same commit).
The core, live shaders, live, importer and CLI were built here with 0.4.2.

`examples/fur_creature` also fails to build with 0.4.2 (`clever build ... --dev`). The cause is not known.

## Candidates from reading the code (not profiled)

- `engine/src/scene/scene.clvr`, `buildBvh`: each node scans its primitives up to 21 times (3 axes, 7 splits).
  One binning pass could replace them. The output hash above must not change.
- `engine/src/main.clvr`, `readAll` and the scene dump copy byte by byte.
- `glbRigLoad` takes about three times as long as `glbLoad` on the same file.
