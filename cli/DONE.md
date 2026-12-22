# Native CleverFX CLI handoff

Branch `feat/astra-native-cli` starts at `6591862`. The release executable is
`out/build/cli/cleverfx_cli`. Run it directly. The repository launcher, existing
viewport client, renderer, tools and compiler are unchanged.

**Status** — All 18 requested command names dispatch in CleverLang. Full
standalone launcher parity remains incomplete. The pinned compiler's safe
`Io` API has no process launch facility. The CLI cannot start a compiler,
renderer, importer, plugin baker or media encoder, or install a Seatbelt
profile on another process. The native service tests below used separately
started binaries. No service starts implicitly.

## Commands

| Command | Native behavior and boundaries |
| --- | --- |
| `version`, `doctor` | Version aliases, repository or bundle detection, checks for tool files, DSL, shaders, libraries and LUT. Presence checks do not run the tools. |
| `install-skill` | Installs SKILL.md and the available SPEC.md in the user skill directories or an explicit `--dir`. |
| `init` | Creates studio, optics or animation packages. |
| `import` | Copies OBJ or GLB and writes a scene package. Blender conversion requires a separately provided JSON-line importer endpoint at `CFX_IMPORT_PORT`. The CLI checks for the importer when disconnected. Automatic binary launch and end-to-end Blender conversion remain unverified. |
| `spec` | Text and JSON scene reference with plugin information. |
| `inspect`, `lint` | Scene counts, estimates, geometry and asset diagnostics, strict mode and frame checks. Shared mesh playback keys now include `loop` on deformation paths and rigs, including paths with a part selector. Unknown keys remain errors. |
| `ask` | Local spatial queries, including bounds, screen projection, rays, contacts and framing. |
| `export` | Splits IR, embedded assets, audio and animation data into a content-keyed work directory. Outputs the directory path. No external simulation bake, audio mux or cache pruning. |
| `preview`, `render` | Live by default. `--engine auto` can try classic on a live failure. Classic sessions handle stills with a subset of settings. Live supports PNG, PPM, MP4, frame dumps and streams. Strict movie checks sample frame zero. Use `preview SCENE --out draft.png` for an offline geometry draft with flat material colors and no path tracing. |
| `live`, `session` | Persistent line-delimited JSON on standard input/output, local scene resolution, preparation and queries, connected renderer requests and session reuse. |
| `mcp` | JSON-RPC 2.0 over stdio with typed tool discovery, structured results, image content and tool errors. |
| `viewport` | Loopback HTTP serving the existing index.html, polling, image rendering, selection, drag feedback, camera changes, guarded source writes and undo. |
| `plugin` | Discovery, list, manifest validation, scaffolding, spec, fetch planning, pin verification and fetch from existing files or a SHA/size-verified local cache. Set `CFX_PLUGIN_CACHE` or use `CFX_WORK/plugin-cache`. No HTTPS downloader or compiler-based capability budget check. |

Existing `prepare`, `oracle`, `probe`, `gen` and `now-ms` remain available.
Repository maintenance commands and full legacy renderer option parity are outside
the implemented command set.

## Running and confinement

- Set `CFX_HOME` to the checkout or the installation prefix containing
  `share/cleverfx`. Set `CFX_WORK` to select the output/cache directory.
  Legacy root overrides and discovery using `CFX_LAUNCHER` or the shell's
  `_` value are supported. Safe Args omits argv[0], so use `CFX_HOME` when
  the invocation path is unavailable. Safe Fs defaults to the working directory.
  The cross-directory tests used `CLEVER_ROOT=/`, which grants broad file access.
- The native reader handles literal `runScene` calls with DSL builders. It
  does not execute scene source. Use compiler-emitted IR for computed values,
  loops, procedural programs and the animation template. A legacy helper
  transport is retained for compatible installations.
- `--sandbox` is the default. The literal reader screens explicit Fs and Net
  capabilities. IR asset paths are checked against scene, generated and shared
  roots, including texture and audio references. Shared assets are read-only
  for checked CLI outputs. `--no-sandbox` opts out of application checks and
  leaves runtime Fs boundaries in place. These checks do not provide compiler
  capability analysis or OS isolation. Apply Seatbelt independently to external
  compilation and renderer services.
- `CFX_LIVE_PORT` and `CFX_CLASSIC_PORT` select trusted loopback JSON-line
  services speaking the respective `cleverfx-live --serve` and
  `cleverfx-rt --session` protocols. Both programs normally use stdio.
  Tests used temporary loopback-only socat adapters and existing binaries from
  the sibling renderer build, with `CFX_SANDBOX=1` and the corresponding
  shader and core paths. Both adapters were stopped after testing.

## MCP and viewport behavior

The ten requested tools are `load`, `edit`, `render`, `vary`, `ask`, `see`,
`inspect`, `lint`, `animate` and `import`. Additional tools are `spec`,
`preview`, `render_view`, `pick` and `live`. A loaded scene stays active.
Edits batch pose, material and light changes and retain a camera view for
subsequent renders. `vary` makes a contact sheet. `see` reports visible
pixel counts, shares and boxes. Offline previews and coverage use local
first-hit geometry. `ask` queries authored geometry, so renderer-only pose
changes are not reflected in its bounds. Diagnostics include suggestions for
framing, contact gaps, penetration and high exposure.

The viewport polls for changed source and renders requested camera views.
Selection uses rendered frame identifiers and local geometry. Move and camera
saves splice supported literals, preserve surrounding code and check the source
snapshot before atomic replacement. Undo checks for intervening changes.
Computed expressions and animation scrubbing are not supported for writeback.

## Verification receipts

All command tests used the built binary directly. The compiler was the
mission-specified `CLEVER_BIN` (Clever 0.4.0).

```text
"$CLEVER_BIN" build cli --target exe --release --no-lock -o out/build/cli
"$CLEVER_BIN" build cli/tests --target exe --release --no-lock --sandbox -o out/build/cli/tests
out/build/cli/tests/loop_regression > out/build/cli/loop.cfx
out/build/cli/cleverfx_cli lint out/build/cli/loop.cfx --json
```

| Check | Observed result |
| --- | --- |
| Release and sandboxed test builds | Passed with zero errors or warnings. Regression checks cover playback keys, literal character emission, asset boundaries, capability refusal, exact literal edits, computed value refusal and MCP schema count. |
| Film regression | Synthetic `?deform=1&loop=0` and `?rig=1&loop=0` linted as two meshes. Only the expected no-light diagnostic remained. Misspelled `looop` exited 2. The original film fixture was unavailable. |
| `version`, `doctor` | Version 0.1.0-preview. Doctor exited 1 as expected in this worktree. Compiler and DSL found. Renderer binaries, importer, shader libraries, OIDN and LUT absent locally. |
| `init`, `install-skill`, `spec` | Created studio, optics and anim under `/tmp/astra_cli_150d64ad`. Used an explicit temporary skill directory. JSON spec worked in the checkout and discovery worked from /tmp. |
| `inspect`, `lint --strict`, `ask`, `export` | Studio IR matched the sandbox-compiled scene byte for byte. Seven primitives, seven materials, two lights, four contacts, zero issues. Optics had six primitives, five materials, two lights, zero issues. Bounds for sphere#0 centered at X = −1.05. Batch screen, ray, contact and auto-frame queries exercised. |
| `plugin`, `import` | Listed plugins, validated cfx-example-wave, verified ripple_profile.bin, scaffolded and validated astra-check. A tiny OBJ package compiled under the sandbox and linted. GLB and Blender conversion were not exercised end to end. |
| `live`, `session`, `preview`, `render` | Warm session plan, render and stats. Live and classic 320×180 stills passed strict image checks. Auto produced a two-frame MP4 and frame dump. Strict movie check sampled frame zero. Offline geometry PNG inspected separately. |
| `mcp` | Negotiated 2025-11-25, ignored the initialized notification and listed 15 tools. All ten requested tools succeeded in one connected run. A warm batched edit reported 0.09 ms on the renderer in the last run, excluding client round trip and subsequent camera render. Two 160×92 variants produced a 320×92 sheet. Two animation frames completed. Malformed JSON returned −32700 and an unknown tool returned −32602. |
| `viewport` | HTTP tests covered state, polling, 640×360 PNG, changed view, pick, object lookup, drag, save and undo. A one-line move shifted sphere#0 to X = −0.80. A second server saw version 2 and updated bounds. Camera save changed two literals, compiled under the sandbox and undo restored byte-identical IR. Browser automation was unavailable, so pointer gestures were not verified in a browser. |
| Ownership and source checks | Compared against main, checked whitespace and scanned the CLI tree for forbidden declarations, unchecked blocks and machine-specific home paths. Only CLI sources, its test package and this report changed. No push. |
