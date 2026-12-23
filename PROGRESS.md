# perf/c2-cfx progress

Sprint of 2026-12-23/24. Clever 0.4.2, Apple M5 Max, shared machine under heavy load (load average 150 to 300), so
the signal is instructions retired and cycles, not wall time. Startup (about 15M instructions) is included.
Outputs are byte-identical to the baseline wherever a row says so.

## Wins

| Workload | Instructions, before → now | Cycles, before → now | Peak RSS | Output | Commit |
| --- | ---: | ---: | ---: | --- | --- |
| PNG decode, 1024x1024 RGB | 753.7M → 128.7M | 173M → 45.7M (3.8x) | | same | 5c25099, e0c44eb |
| PNG encode, 1024x1024 RGB | 542.1M → 366.0M | 144.8M → 73.7M (2.0x) | | same | 5c25099, e0c44eb |
| inflate, 1.2 MB | 167.6M → 43.0M | 46.5M → 14.6M (3.2x) | | same | 5c25099 |
| deflate, 1.2 MB | 139.4M → 94.5M | 50.5M → 33.3M (1.5x) | | same | e0c44eb |
| EXR ZIP write, 1280x720 half AOVs | 2,319M → 1,398M | 460M → 268M (1.7x) | 78–79 MB, same | same | 5c25099, e0c44eb, 8104294 |
| Display PNG, nine 1080p frames (four renders) | 2.67–2.74G → 2.14–2.20G | 696–750M → 570–614M (1.2x) | 25 MB, same | same | 5e2738a |
| OBJ load, 160K vertices, 318K triangles | about 4% fewer | within noise | 61.6 → 47–49 MB | same | 81b1015 |
| `cleverfx-live`: that OBJ and a 1024x1024 map, loaded and rendered | 3.21–3.28G → 2.39–2.44G | 834–902M → 674–732M (1.2x) | about 150 → 135–143 MB | same linear image | f3a1d65 and all above |
| `cleverfx-cli lint`, 50 MB scene (botanical_hero) | 1,315M → 334M | 324–346M → 152–157M (2.2x) | 162 → 114 MB | same | bfb3be8 |

HDR read and write (58M and 54M) are unchanged. There is no comparison with a rival renderer: none was run.
The renderer's own GPU kernels, the BVH build and the integrator were not made faster in this sprint.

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

## Fixed: the build with Clever 0.4.2 (13defbe)

`tools/build.sh` stopped in `runtime/hwrt_xform.py`, which expected the Metal of Clever 0.4.0. The script now takes both
forms, and all 12 legacy metallibs compile. The whole of `tools/build.sh` has not been run again since the fix.
Renders at 480x270, 16 spp, old metallibs against new:

- door (wavefront), optics, vault (wavefront) and the mesh kernels: identical.
- door and vault: 2 bytes differ, as they do between two runs of the old one.
- waterpark_pov (wavefront): 193 of 388,815 bytes differ, 63.3 dB (the repo's threshold is 40 dB). Not explained.

`examples/fur_creature` fails to build with 0.4.2 (`clever build ... --dev`). The cause is not known.
`src/importer/clever.lock` names another toolchain and the old hashes of functions changed here. Builds use `--no-lock`;
the lock was not regenerated, because `clever lock --accept` is a decision about trust.

## Checks after the changes

Passed on the final binaries: `test_live` (79), `test_loaders` (1,649), `test_lint`, `test_session`, `test_mcp`,
`test_session_mcp`, `cleverfx-import --test`; and with the final loaders `test_image_io` (2,096) and `test_obj_glb`
(606,295, the baseline's count). The core's two hashes above still hold.
Passed on binaries from before the EXR commit: `test_ask` (753), `test_launcher`, `test_outputs`, `test_scene_values`,
`test_session_assets`, `test_slice`, `test_exports`, `test_fingerprint`.

Failed, in the same way with the code or binaries of 9bb1747:

- `test_bombs`: `test_jpeg_with_many_scans` (15 s limit) and `test_dust_of_many_large_puffs` (20 s limit).
- `test_films`: `test_cancelled_halfway` (30 s limit), a C driver over `hal/`, which is unchanged.
- `test_viewport`: `KeyError: 'center'` after 60 passes. The test calls this check "red on purpose since 2026-12-22".
  It ends the test, so the checks after it do not run.

The three time limits have not been tried on an idle machine. `test_session_mcp` failed once ("cannot reach native
service on port") while other suites were running, and passed in every later run. Not run: `test_examples`, `fuzz.py`,
`fuzz_live.py`, and the other `tools/test_*`. New: the law `bytesFindAll`. The display PNG was also compared with the old
one on 225 pictures of 75 widths, and decoded with Python's zlib.

## Next

- `glbRigLoad`, 72 ms against 23 ms for `glbLoad` on the same file (measured under load, not profiled).
- `f32ToF16` and the row gathering in `exrRowF`; the Sub filter in `pngEncodeWith`.
- `cleverfx-cli lint`: what is left is mostly copying the embedded OBJ text.
- `buildBvh` scans each node's primitives up to 21 times. On door7 the whole scene dump is about 7M instructions
  above startup, so it needs a larger scene to be worth it.
