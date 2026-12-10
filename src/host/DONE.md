# Lane 6: host loaders, EXR/AOVs, session, lint, ask and MCP in CleverLang

Branch `feat/cfx3-host-loaders`. Everything here is compiled CleverLang: the loaders are
modules of the `cleverfx` package (`src/host/loaders/`), the tools are one native binary,
`out/cleverfx-cli` (package `cli/`), which `./cleverfx lint | inspect | ask | session | mcp`
now run instead of the Python tools.

## What works, and what does not

Works, tested end to end:

- `./cleverfx lint`, `inspect`, `ask`: answered by `out/cleverfx-cli`. `lint` reports equal
  `tools/lint.py` on all 18 scenes; `ask` answers equal `tools/ask.py` on 14 scenes plus a
  GLB scene. On the three largest scenes `ask` runs but was not compared (see Tests).
- `./cleverfx session`: JSON-lines warm session with the dirty-tier cache
  (`reused` / `updated` / `rebuilt_tlas` / `reloaded`), scene cache, `ask`, `pick` naming and
  `stats`. Renders go to the GPU daemon and come back with the same tier the front half planned.
- `./cleverfx mcp`: stdio MCP server, seven tools. The repository's own `tools/test_mcp.py`
  passes against it unchanged.
- Zero-copy `CGEO0001`, `CFXT0001`, `CFXV0001` readers and writers; OBJ and glTF 2.0 `.glb`
  with `#part`, UVs, tangents, skins, morph targets and clips; Radiance HDR, PNG and a
  multi-channel OpenEXR writer with the AOV channels.

Not done, or done differently from the brief:

1. **The renderer still loads assets with its C loaders.** `out/cleverfx-rt` is Objective-C and
   Metal and has no way to call CleverLang host code yet, so `mesh_loader.h`, `skinning.h`,
   `cfxtake_rt.h`, `hdri_loader.h` and `fastpng.h` are still compiled into it. The CleverLang
   loaders are complete and tested against the same files, but switching the renderer over is
   the HAL lane's change. No C file was deleted.
2. **The renderer does not write EXR yet.** `exrWriteAovs` produces valid files with every AOV
   channel, but nothing in the render path calls it: the film renderer has no AOV buffers on
   the host side to hand over.
3. **A CleverLang process cannot start another process.** The binary therefore reads scene IR
   (`.cfx`); the `cleverfx` launcher (bash) compiles a `.clvr` scene to IR first, and for
   `session` and `mcp` it runs a small loopback helper that compiles scenes, runs
   `./cleverfx preview|render` and relays lines to `out/cleverfx-rt --session`. The helper is
   about 200 lines of bash in `cleverfx`; it listens on 127.0.0.1 with a per-run token. It
   needs `nc`, `perl`, `shasum`, `mkfifo` and BSD `stat`/`find` (all stock on macOS).
4. **The GPU half of the session is still `runtime/session.h`.** The CleverLang session decides
   the tier on scene IR before any GPU work and reports it as `front_tier`; the daemon's own
   `tier` stays in the reply. They agree on all seven steps of the GPU tier test.
5. **Session requests are handled one at a time.** `supersedes` reaches the daemon, but a
   request is not read while the previous one is rendering, so it cannot cancel in flight.
6. **`./cleverfx render` still uses `tools/scene_input.py`** (embedded-mesh materialising,
   character audio and lipsync). `tools/oracle.py` and `tools/lipsync.py` are untouched.
7. **Standard output of a CleverLang program is block-buffered and has no flush**, so `session`
   and `mcp` answer on the unbuffered error stream and the launcher swaps the two streams.
   Run through `./cleverfx`, replies arrive on standard output as before.
8. **File access refuses symbolic links in a path.** The launcher passes physical paths
   (`pwd -P`); a scene under a symlinked directory given by absolute path must be resolved first.
9. **Session replies differ from `tools/session.py` in four ways.** A `ready` line comes first.
   Render replies add `front_tier`, `front_ms`, `compiled` and `compile_ms`. `stats` reports
   the front half's counters, with the daemon's own (`blas_cached`, `hdri_cached`, `psos`, ...)
   under `"daemon"`. A daemon that dies is reported once with `daemon_restarted: true` and
   started again on the next render, as before. `tools/test_session.py` still drives the
   Python `Session` class, not this path; `tests/host/test_session_mcp.py` covers the new one.
10. **Scenes compile slightly slower uncached**, because the loaders are modules of the
   `cleverfx` package every scene depends on: `examples/kinetic_vault`, `--dev --no-cache`,
   5.1 s here against 4.3 s on `main` (one run each). Cached builds are unaffected.
11. `tools/lint.py`, `ask.py`, `session.py` and `cleverfx_mcp.py` stay in the tree as the parity
   oracles the tests import. The launcher no longer runs them.

## Lines

New CleverLang (`wc -l`):

| | Lines |
|---|---|
| `src/host/loaders/` (10 files) | 4,761 |
| `cli/src/` (23 files) | 5,773 |
| **Total** | **10,534** |
| `tests/host/` (Python tests and two CleverLang drivers) | 4,093 |
| `cleverfx` launcher, added | 207 |

`src/host/loaders/`: `bytes` 108, `cgeo` 225, `cfxtake` 216, `cfxvol` 160, `obj_glb` 1,276,
`gltf_skin` 955, `glb_math` 221, `image_io` 602, `exr` 529, `inflate` 469.

`cli/src/`: `util/` 808 (JSON writer, Python number formatting, shlex, paths), `ir/` 381,
`lint/` 1,049, `ask/` + `askglb/` 1,778, `session/` 752, `mcp/` 509, `probe/` 453, `main` 43.

What that stands in for. The brief estimated about 6,500 lines of C and 6,500 of Python; the
files it names measure less:

| Old file | Lines | Status |
|---|---|---|
| `tools/lint.py` | 672 | superseded: the launcher runs the CLI |
| `tools/ask.py` | 1,041 | superseded |
| `tools/cleverfx_mcp.py` | 263 | superseded |
| `tools/session.py` | 318 | superseded |
| **Python no longer run by `./cleverfx`** | **2,294** | |
| `tools/scene_input.py` + `mesh_assets.py` | 221 | superseded for lint/ask/session/mcp; still used by `render` |
| `runtime/session.h` | 927 | tier rules and shape keys ported; still the GPU daemon |
| `runtime/mesh_loader.h` | 957 | ported (`obj_glb`), still linked into the renderer |
| `runtime/skinning.h` | 844 | ported (`gltf_skin`; not the Metal upload and BLAS refit), still linked |
| `runtime/cfxtake_rt.h` + `cfxtake_shared.h` | 586 | readers ported (`cgeo`, `cfxtake`), still linked |
| `runtime/hdri_loader.h` + `fastpng.h` | 239 | ported (`image_io`; no importance CDFs, no parallel deflate), still linked |
| **C with a tested CleverLang counterpart, not yet switched** | **2,626** | |

## Timings

Apple Silicon, release builds, medians of 20 runs (5 for Python), other builds running.

| Command | `out/cleverfx-cli` | Python tool | |
|---|---|---|---|
| start and print usage | 5.2 ms (min 3.9) | 26 ms (`python3 -c pass`) | 5x |
| `lint benchmarks/door7_shot.cfx --json` | 8.2 ms | 93 ms | 11x |
| `ask door7_shot.cfx "bounds all"` | 7.7 ms | 133 ms | 17x |
| `ask door7_shot.cfx "screen all" "contact 3 4" "auto_frame all"` | 47 ms | 14,606 ms | 311x |

Startup is under the 20 ms target. Through the launcher a `.cfx` command adds bash startup;
a `.clvr` scene adds its compile (about 1 s cold, seconds on a first build).

Session, over the pipe through `./cleverfx session` (request to reply):

| Request | Time |
|---|---|
| `plan`, scene unchanged (`reused`) | 0.2 to 0.5 ms |
| `plan` after an edit (`updated`, `rebuilt_tlas`, `reloaded`) | 0.7 to 1.4 ms |
| `ask` on the cached scene | 0.2 to 1.0 ms |
| `.clvr` scene, sources unchanged (helper fingerprint in bash) | 80 to 190 ms |
| GPU render, cold (daemon start, pipelines, BLAS) | 2.4 to 3.5 s |
| GPU render, warm camera tweak, 1080p `fast` | 150 to 560 ms |

Loaders (whole process, file mapped, not copied): `probe` of a 144 MB `.cfxtake` in 11.9 ms,
an 11.6 MB take in 7.5 ms, a 126-part `.cgeo` in 10.3 ms. Character GLB (12.5 MB, 166,904
vertices): `glbOpen` 0.13 to 3.9 ms, `glbLoad` 54 to 235 ms, `glbRigLoad` 287 to 605 ms, `rigPose`
0.005 ms, `skinDeform` 35 to 99 ms (the spread is machine load across four runs). Images at 1920x1080: EXR with 15 channels, half, no
compression 605 ms (70.5 MB); float 493 ms (124 MB); half with ZIP 2.4 s; PNG RGB encode
460 ms, decode 489 ms. The PNG encoder is single-threaded with fixed Huffman codes, so it is
slower and its files larger than `fastpng.h`.

## Tests

`tests/host/run.sh` builds the CLI and runs the quick set; `--full` adds `ask` on every scene
and the image and GLB suites.

| Test | Result |
|---|---|
| `$CLEVER check` on all 10 loader files, `cli/src/main.clvr` and both drivers | ok |
| `$CLEVER build --release` of `cli` (76 units, reaches every loader but the EXR writer) and of both drivers | built |
| `./cleverfx check` (DSL, engine, examples) | ok, unchanged |
| `test_loaders.py` | PASS, 1,649 checks |
| `test_lint.py` | 0 failures: 18 scenes, `--frames`, 15 error messages, `--strict` |
| `test_ask.py` | 0 failures in 1,256 checks: 14 scenes and a GLB scene agree, 3 scenes CLI only |
| `test_launcher.py` (through `./cleverfx`) | 0 failures in 24 checks |
| `test_session_mcp.py` | PASS, 199 checks, GPU included |
| `tools/test_mcp.py` (the repository's own, unmodified) | MCP end-to-end PASS |
| `test_image_io.py` | PASS, 2,096 checks |
| `test_obj_glb.py` | PASS, 606,295 checks |

`test_loaders.py`:

```
ok   cgeo  boulders_test.cgeo (443584 bytes, 126 parts) matches the struct reader
ok   take  rockfall_test.cfxtake (40 bodies, 240 frames, indexed) matches the struct reader
ok   take  domino_test_10k.cfxtake (400 bodies, 300 frames, indexed) matches the struct reader
ok   take  32-byte poses without velocities, contiguous frames (scale 1, flags at +28)
ok   cgeo  part-relative indices detected; a part-less file reads as one part
ok   cfxv  four grids from a contract-table struct writer: header, f16 voxels, x + nx*(y + ny*z), trilinear sample
ok   cgeo    written by the CleverLang writer, parsed by struct (896 bytes), read back
ok   cfxtake written by the CleverLang writer, parsed by struct (1968 bytes), read back
ok   cfxvol  written by the CleverLang writer, parsed by struct (1504 bytes), read back
ok   bad   written.cgeo: 70 damaged files refused with a message, 58 read consistently, 0 traps
ok   bad   written.cfxtake: 68 damaged files refused with a message, 60 read consistently, 0 traps
ok   bad   written.cfxvol: 78 damaged files refused with a message, 55 read consistently, 0 traps
ok   bad   pose32.cfxtake: 64 damaged files refused with a message, 62 read consistently, 0 traps
ok   bad   relative.cgeo: 69 damaged files refused with a message, 59 read consistently, 0 traps
PASS: 1649 checks
```

The `.cgeo` and `.cfxtake` inputs come from `tools/gen_test_takes.py`, the writer whose files
the C runtime plays; the repository tracks no binary assets. The `.cfxvol` inputs come from a
`struct` writer written from the contract's header table. A "read consistently" damaged file
is one whose flipped bit lands in payload or an unchecked field.

`test_ask.py` (same query batch at two cameras; numbers compared to 2e-4):

```
ok   ask botanical_hero             cli only (51 MB of IR): 6 answers in 7756 ms, exit 0; not compared with Python
ok   ask cleverfx_studio             98 answers (82 ok, 16 errors)   cli    218.3 ms   python  115954.7 ms
ok   ask confession_room_tv          98 answers (72 ok, 26 errors)   cli     37.8 ms   python    6390.1 ms
ok   ask domino_sunrise_10k          98 answers (80 ok, 18 errors)   cli    685.7 ms   python  160097.4 ms
ok   ask kinetic_vault               98 answers (82 ok, 16 errors)   cli    140.0 ms   python   71936.5 ms
ok   ask mesh_showcase               96 answers (44 ok, 52 errors)   cli   2821.3 ms   python    8501.6 ms
ok   ask motion_graphics_showcase    98 answers (82 ok, 16 errors)   cli     61.6 ms   python   30539.8 ms
ok   ask optics_showcase             98 answers (82 ok, 16 errors)   cli    355.7 ms   python  123956.9 ms
ok   ask rockfall_avalanche         cli only (17 MB of IR): 6 answers in 3302 ms, exit 0; not compared with Python
ok   ask spectral_prism_studio       98 answers (82 ok, 16 errors)   cli    445.8 ms   python   21418.4 ms
ok   ask take_bench_domino10k        38 answers (22 ok, 16 errors)   cli     32.4 ms   python    8676.8 ms
ok   ask take_bench_rocks1000        38 answers (22 ok, 16 errors)   cli    174.2 ms   python    9199.0 ms
ok   ask v2_release_hero             98 answers (82 ok, 16 errors)   cli    162.0 ms   python   27260.5 ms
ok   ask waterpark_pov               98 answers (82 ok, 16 errors)   cli   7094.6 ms   python 1060996.3 ms
ok   ask waterpark_pov_v2           cli only (37 MB of IR): 6 answers in 8288 ms, exit 0; not compared with Python
ok   ask door7_shot_cfx              98 answers (82 ok, 16 errors)   cli    142.1 ms   python   77014.1 ms
ok   ask studio_cfx                  74 answers (58 ok, 16 errors)   cli     35.2 ms   python    9559.8 ms
ok   ask GLB meshes: node hierarchy, #part selectors, rigged tube (19 answers, 19 ok)
ask: 0 failure(s) in 1256 checks
```

Sixteen of the errors in each batch are deliberate bad queries, checked for the same message.
The other errors in `mesh_showcase` and `confession_room_tv` are mesh files this checkout does
not have; both tools report them identically. Three scenes are not compared: `botanical_hero`, `rockfall_avalanche` and
`waterpark_pov_v2` carry 17 to 51 MB of IR with embedded meshes, and the Python oracle needs
too long on them (`waterpark_pov`, at under 8 MB, took it 17.7 minutes). There the CLI alone
answers six queries and must exit cleanly with valid answers; `--all` compares them too, which
I did not run. `lint` parity covers all three. This table is one run of the final binary.

`test_session_mcp.py`, GPU part:

```
session GPU render           3222 ms cold, 564 ms warm camera tweak; pick {"index": 13, "id": "sphere#2", "line": 32, "kind": "sphere", "mat": "m13"}
session PASS ({"reused": 5, "updated": 1, "rebuilt_tlas": 3, "reloaded": 4})
gpu tier reloaded      (first load): front plan agrees with the daemon;   2438 ms, BLAS built 3
gpu tier reused        (unchanged): front plan agrees with the daemon;    151 ms, BLAS built 0
gpu tier reused        (camera only): front plan agrees with the daemon;    190 ms, BLAS built 0
gpu tier updated       (material): front plan agrees with the daemon;    213 ms, BLAS built 0
gpu tier rebuilt_tlas  (moved object): front plan agrees with the daemon;    194 ms, BLAS built 0
gpu tier reloaded      (new shape): front plan agrees with the daemon;    205 ms, BLAS built 1
gpu tier rebuilt_tlas  (cached shapes): front plan agrees with the daemon;    188 ms, BLAS built 0
mcp render_view              1238 ms cold, 169 ms warm camera tweak; pick {"index": 13, ...}
mcp preview                  2751 ms, oracle {"ok":true,"luma":0.294,"p05":0.017,"p95":0.946,...,"issues":[]}
gpu daemon killed: reported, restarted, next render is tier reloaded on both sides (830 ms); stats carry the daemon's counters (4 BLAS cached)
mcp PASS
PASS: 199 checks
```

`test_launcher.py` compares `./cleverfx lint` (text and `--json`), `inspect` and `ask` with the
Python tools for an IR file, a package directory, a `src/main.clvr` path and two standalone
`.clvr` scenes (one of which both refuse with the same message), plus `--strict`'s exit
status, `--stream FILE`, `--batch -` and a missing scene.

The MCP part also checks that `tools/list` equals the Python server's tool list exactly
(1,672 bytes), the handshake and version fallback, eight JSON-RPC error cases against
`cleverfx_mcp.dispatch`, `spec`, `inspect` on IR, a package and inline source, and argument
validation messages.

`test_image_io.py`: EXR files (half and float; no compression, ZIPS, ZIP) are read back by
OpenImageIO and the OpenEXR library (through Blender's Python), ffmpeg, ImageIO (`sips`) and
a parser written in the test. All 15 channels are compared sample for sample, except by
`sips` (opens, size and alpha only) and ffmpeg (R, G, B, A).

```
exr   ok  readers: ImageIO (sips), OpenEXR library, OpenImageIO, ffmpeg, python-exr-parser
hdr   ok
png   ok  decode: 104 generated files
png   ok  encode
zlib  ok
bad   ok  414 corrupt files: 333 rejected with an error, 81 decoded, 0 traps
PASS  2096 checks
```

`test_obj_glb.py`: static GLB with `#part`, rigs against a Python skinning reference and
against Blender's glTF importer, a generated 166,904-vertex character, malformed input, fuzz.

```
ok   obj: 37 checks
ok   static glb + #part + accessor API: 405 checks
  rig2.glb vs Python skinning: worst 4.61e-07 m over 15 poses
  blender test_rig.glb bend t=0.37: 400 verts matched (0 unmatched), error max 1.38e-05 m
ok   rigs: 7416 checks
  character.glb (166904 verts, 23 palette entries, 10 targets) vs Python skinning: worst 3.72e-07 m
  blender character.glb idle_talk t=2.5: 166903 verts matched (1 unmatched), error max 7.67e-06 m
ok   character: 595896 checks
ok   malformed input: 201 checks
ok   fuzz: 2340 checks (exit 0: 407, exit 1: 1933)
PASS: 606295 checks
```

## Formats and choices worth knowing

- **AOV channel names** are this lane's choice: `CLEVERFX_V3_CONTRACT.md` does not mention EXR
  or AOVs and the brief names the AOVs but not their channels, so other lanes should take the
  names from here: `R G B A`, `albedo.R/G/B`, `normal.X/Y/Z`, `depth.Z`, `motion.X/Y`, `object_id`, `shadow_catcher`. `depth.Z` is always 32-bit float and
  `object_id` is UINT; the rest are half or float. Single-part scanline files only (no tiles,
  PIZ or DWA).
- **Heap limit.** The CLI declares `@limits(heap = 16384 MiB)`; the default 64 MiB cannot hold
  a scene with tens of megabytes of embedded meshes.
- **Size caps** the C loaders do not have, so that bad input gives an error and not an
  out-of-memory trap: 8,388,608 vertices and 16,777,216 triangles per flattened GLB mesh.
- **A part-less `.cgeo`** reads as one part centred on the header bounds with unit mass, the
  renderer's rule. 32-byte take poses carry flags at byte 28 and scale 1. Delta-keyframe takes
  are refused, as in the C reader.
- **`ask` on a mesh with no triangles** (a `#part` that matches nothing) answers
  `mesh has no triangles`; `tools/ask.py` raises an uncaught `IndexError` there.
- **MCP `serverInfo.version`** is `3.0.0` (the Python server said `2.0.0`).
- **New session op `plan`** (also `"dry": true` on `render`): the tier a render would need,
  committed to the cache, without the GPU. `render` without the helper answers `ok: false`
  with the planned tier.
- **`probe` and `gen`** are new CLI commands: `probe FILE` prints what the loaders read from a
  `.cgeo`, `.cfxtake`, `.cfxvol`, `.glb`, `.obj`, `.hdr`, `.png` or `.exr`; `gen` writes small
  files from the CleverLang writers for the round-trip tests.
- Not ported from the C: lathe, capsule and shell mesh generators, texture loading, HDRI
  importance-sampling tables, Metal upload and BLAS refit.
