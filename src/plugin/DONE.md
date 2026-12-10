# CleverFX Plugin SDK

A CleverFX plugin is an ordinary CleverLang package. It depends on `cleverfx`, implements one or
more of five traits, and declares itself in a `[cleverfx.plugin]` block of its `clever.toml`.
There is no C, no Objective-C and no registration call: a scene lists the package under `[deps]`,
imports it, and hands a plugin value to a `Scene` hook.

| File | What it holds |
| --- | --- |
| `src/plugin/traits.clvr` | `Plugin`, `GeometryPlugin`, `SimPlugin`, `ShaderPlugin`, `PassPlugin`, `OraclePlugin` and their records |
| `src/plugin/registry.clvr` | `PluginRegistry` and the `Scene` hooks (`simulate`, `addGeometry`, `useMaterialShader`, `useVolumeShader`, `addPostPass`, `oracle`, `askOracle`) |
| `src/plugin/manifest.clvr` | `parsePluginManifest`, the field rules, `sha256Hex`, `verifyAssetPin` |
| `tools/plugin_discover.py` | discovery from `clever.toml`, `spec` and MCP integration, pin checks, `plugin init/list/validate/fetch` |
| `tools/plugin_manifest/` | a CleverLang program that runs the manifest parser, SHA-256 and the registry (used by the tests) |
| `plugins/cfx-example-wave/` | the reference plugin: a `SimPlugin` + `OraclePlugin`, with an example scene |
| `tools/test_plugin_sdk.py` | the tests |

## Build a CleverFX plugin in 5 minutes

**1. Scaffold it.** The kind is one or more of `geometry`, `sim`, `shader`, `pass`, `oracle`.

```sh
./cleverfx plugin init my-solver --kind sim            # or --kind sim,oracle
```

That writes `my-solver/clever.toml` (package `my_solver`, with the manifest), `src/my_solver.clvr`
(a working implementation of the trait) and `example/` (a scene that uses it, sandboxed).

**2. Write the solver.** A plugin is a `data` type and its `impl`s. State lives in `Buf` fields.

```clvr
package my_solver
import std.*
import cleverfx.*

/// A ball dropped from `height` metres that bounces on the floor.
data MySolver(
  val height: F32 = 2.5f32,
  val radius: F32 = 0.3f32,
  val mat: Mat? = null,
  val state: Buf<F32> = Buf<F32>(), // [0] = centre height (m), [1] = vertical speed (m/s)
  val body: Buf<U32> = Buf<U32>()   // the sphere's object id
)

impl Plugin for MySolver {
  fun info(&this): PluginInfo = PluginInfo("my-solver", "0.1.0", "A bouncing ball.")
}

impl SimPlugin for MySolver {
  fun init(&mut this, sc: &mut Scene) {
    this.state.push(this.height); this.state.push(0.0f32)
    val ball = sc.sphere(Sphere(c = v3(0.0f32, 0.0f32, this.height), r = this.radius, mat = this.mat))
    this.body.push(ball.id)
  }
  fun step(&mut this, dt: F32) {
    var v = this.state[1u64] - 9.81f32 * dt
    var z = this.state[0u64] + v * dt
    if (z < this.radius) { z = this.radius; v = 0.0f32 - v * 0.8f32 }
    this.state[0u64] = z
    this.state[1u64] = v
  }
  fun syncAccel(&this, sc: &mut Scene) {
    sc.set(Obj(this.body[0u64]), Pose(pos = v3(0.0f32, 0.0f32, this.state[0u64] - this.height)))
  }
  fun substeps(&this): U32 = 8u32
}
```

**3. Declare it** in `my-solver/clever.toml`. See [the manifest](#the-manifest) for every key.

```toml
[package]
name = "my_solver"

[deps]
cleverfx = { path = "../cleverfx" }

#: [cleverfx.plugin]
#: name = "my-solver"
#: version = "0.1.0"
#: api = 1
#: kind = ["sim"]
#: doc = "A bouncing ball."
#: gpu = []
#: caps = []
```

**4. Use it in a scene.** The scene's `clever.toml` grants the plugin no capability:

```toml
[deps]
cleverfx  = { path = "../cleverfx" }
my_solver = { path = "../my-solver", caps = [] }
```

```clvr
import cleverfx.*
import my_solver.*
...
runScene(out) {
  sunSky(SunSky())
  darkStudioFloor()
  var sim = MySolver(mat = plastic(Plastic()))
  simulate(sim, 48u32, 24u32) { s, f, t ->
    camera(Cam(pos = v3(0.0f32, -6.0f32, 2.2f32), target = v3(0.0f32, 0.0f32, 0.9f32)))
  }
}
```

**5. Check and render it.**

```sh
./cleverfx plugin validate my-solver          # manifest, trait impls, asset pins
./cleverfx plugin list my-solver/example      # what the scene depends on, and its sandbox
./cleverfx spec my-solver/example             # the agent reference, with your plugin appended
./cleverfx lint my-solver/example             # evaluates the scene: your solver runs here
./cleverfx preview my-solver/example --out ball.mp4
```

## The five traits

These are the exact signatures in `traits.clvr` (`PLUGIN_API = 1`). CleverLang resolves traits
statically: there are no trait objects and a function cannot be stored, so a hook is generic over
the plugin type and takes the plugin *value*. Every trait extends `Plugin`, so one type can
implement several (`cfx-example-wave` is a `SimPlugin` and an `OraclePlugin`).

```clvr
data PluginInfo(val name: String, val version: String, val doc: String = "")

trait Plugin {
  fun info(&this): PluginInfo
}

trait GeometryPlugin : Plugin {
  fun build(&this): TriMesh
}

trait SimPlugin : Plugin {
  fun init(&mut this, sc: &mut Scene)
  fun step(&mut this, dt: F32)
  fun syncAccel(&this, sc: &mut Scene)
  fun substeps(&this): U32 = 1u32
}

trait ShaderPlugin : Plugin {
  fun shaderKind(&this): U32                      // SHADER_MATERIAL | SHADER_VOLUME
  fun kernel(&this): String                       // name of the package's `kernel fun`
  fun params(&this): ShaderParams = ShaderParams()
  fun fallback(&this, sc: &mut Scene): Mat
  fun evalMaterial(&this, x: ShadeIn): ShadeOut = ..            // default: 50% grey
  fun evalVolume(&this, pos: Vec3, time: F32): VolumeSample = .. // default: empty
}

trait PassPlugin : Plugin {
  fun beforeTonemap(&this, fg: &mut FrameGraph) {}
  fun afterTonemap(&this, fg: &mut FrameGraph) {}
  fun onFrameReady(&this, frame: FrameInfo, ov: &mut Overlay) {}
}

trait OraclePlugin : Plugin {
  fun queries(&this, out: &mut OracleSink)
  fun ask(&this, q: &String, out: &mut OracleSink): Bool
  fun lint(&this, out: &mut OracleSink) {}
}
```

Records the traits use:

```clvr
data ShadeIn(val pos: Vec3, val n: Vec3, val wo: Vec3, val u: F32 = 0.0f32, val v: F32 = 0.0f32,
             val time: F32 = 0.0f32, val p0: F32 = 0.0f32, val p1: F32 = 0.0f32,
             val p2: F32 = 0.0f32, val p3: F32 = 0.0f32)
data ShadeOut(val base: Vec3, val emission: Vec3, val rough: F32 = 0.5f32, val metallic: F32 = 0.0f32,
              val ior: F32 = 1.5f32, val transmission: F32 = 0.0f32)
data VolumeSample(val density: F32, val albedo: Vec3, val emission: Vec3)   // density in 1/m
data ShaderParams(val p0: F32 = 0.0f32, val p1: F32 = 0.0f32, val p2: F32 = 0.0f32, val p3: F32 = 0.0f32)
data FrameInfo(val frame: U32, val time: F32)

// FrameGraph: fg.pass(name, kernel, reads = "color", writes = "color", p0, p1, p2, p3)
// OracleSink: out.query(name, doc)   out.num(key, F32)   out.vec(key, Vec3)   out.text(key, String)
//             out.flag(key, Bool)    out.error(code, fix)   out.warn(code, fix)
```

Constants: `KIND_GEOMETRY = 1`, `KIND_SIM = 2`, `KIND_SHADER = 4`, `KIND_PASS = 8`,
`KIND_ORACLE = 16`; `GPU_COMPUTE = 1`, `GPU_RAY_QUERY = 2`, `GPU_F16 = 4`;
`SHADER_SLOT_BASE = 16`, `SHADER_SLOT_LIMIT = 256`; `STAGE_BEFORE_TONEMAP = 0`,
`STAGE_AFTER_TONEMAP = 1`.

### Scene hooks

```clvr
fun <P: SimPlugin>      Scene.simulate(&mut this, sim: &mut P, frames: U32, fps: U32 = 30u32,
                                       body: (&mut Scene).(&P, U32, F32) -> Unit)
fun <P: GeometryPlugin> Scene.addGeometry(&mut this, builder: &P, mat: Mat? = null, pos: Vec3? = null,
                                          rot: Vec3? = null, scale: Vec3? = null): Obj
fun <P: ShaderPlugin>   Scene.useMaterialShader(&mut this, shader: &P): Mat
fun <P: ShaderPlugin>   Scene.useVolumeShader(&mut this, shader: &P, lo: Vec3, hi: Vec3): U32
fun <P: PassPlugin>     Scene.addPostPass(&mut this, pass: &P, frame: U32 = 0u32, time: F32 = 0.0f32)
fun <P: OraclePlugin>   Scene.oracle(&mut this, plugin: &P): U32        // lint error count
fun <P: OraclePlugin>   Scene.askOracle(&mut this, plugin: &P, query: String): Bool
```

`simulate` calls `init` once, then for each frame: `substeps()` × `step(1 / (fps · substeps))`
(frame 0 shows the initial state), then `body(sim, frame, time)`, then `syncAccel`. Author the
camera, exposure and overlays in `body`; a frame record takes them before the object poses.

`PluginRegistry` (`newPluginRegistry()`, `register(info, kind)`, `allocSlot(info)`, `find`,
`kindsOf`) is the same bookkeeping as a value, for a host or a test: one entry per name, one
version per name, material slots from `SHADER_SLOT_BASE` without overlap.

## The manifest

```toml
[cleverfx.plugin]
name    = "cfx-example-wave"          # [a-z][a-z0-9-]*, at most 64 bytes; equals PluginInfo.name
version = "0.1.0"                     # MAJOR.MINOR.PATCH; equals PluginInfo.version
api     = 1                           # PLUGIN_API of the traits it was written for
kind    = ["sim", "oracle"]           # geometry | sim | shader | pass | oracle (a string or a list)
gpu     = ["compute"]                 # compute | ray_query | f16: what it requires of the device
caps    = []                          # Fs | Net | Clock | Rng | In | Out: what a scene must grant it
doc     = "One line for agents."

[[cleverfx.plugin.ask]]               # a query its OraclePlugin declares (listed by `spec`)
query = "wave.energy"
doc   = "what the answer holds"

[[cleverfx.plugin.assets]]            # a pinned download: weights, textures, tables
path   = "assets/weights.bin"         # relative, inside the package
url    = "https://host/weights.bin"   # https://, http:// or file://
sha256 = "<64 lowercase hex digits>"
size   = 1048576                      # bytes; optional
```

**Write the block behind `#:`.** The CleverLang compiler this repository pins
(`gpu-reg-lean`) rejects every `clever.toml` section it does not know
(``unknown section `[cleverfx.plugin]` ``), including `[package.metadata]`. So each line of the
block is written as a comment that starts with `#:`, as in step 3 above. CleverFX reads the
block with or without the prefix, so the prefix can go once the compiler lets tool tables through.
The block stays in `clever.toml`, which the package's content hash covers, so a dependency pinned
by hash pins its manifest and its asset hashes too.

`./cleverfx plugin validate DIR` reports every broken rule, checks that each declared kind has an
`impl <Kind>Plugin for ..` in the sources, compares `gpu` with the device
(`CLEVERFX_GPU_CAPS=compute,f16` overrides the guess), and verifies each asset: `verified`,
`missing` (a warning: run `./cleverfx plugin fetch DIR`), or a size or SHA-256 mismatch (an error).
`plugin fetch` downloads to `NAME.part`, checks the size and the hash, and only then renames it.

## Discovery: `spec`, `ask`, `lint`, MCP

When a scene package lists a plugin under `[deps]` (directly or through another dependency):

- `./cleverfx spec SCENE` prints `SPEC.md` and appends, for each plugin: its kinds and hooks, the
  `import`, its sandbox and asset status, every public declaration of the package with its `///`
  docstring, its `impl` lines, and its `ask` queries. `./cleverfx spec` alone is unchanged.
- `./cleverfx mcp`: the `spec` tool takes the same `path` argument; `inspect` reports the plugins
  a scene used; `ask` takes `{"op":"plugin","name":"wave.energy"}`. The tool list keeps its seven
  names and stays under the 1800-byte bound.
- `./cleverfx ask SCENE "plugin wave.energy"` returns the answer the oracle baked;
  `"plugin"` alone returns every fact and finding.
- `./cleverfx lint SCENE` adds an `OraclePlugin` error as issue `plugin:<code>` (it fails
  `--strict`), a warning as a note, and lists the plugins the scene used.
- `./cleverfx plugin list [SCENE] [--json] [--strict]` checks manifests, pins and the sandbox.

## The sandbox

No trait method receives a capability, so a plugin sees the `Scene` it is handed and its own
state. A scene makes that a compiler-checked fact by declaring the dependency with `caps = []`:
CleverLang's capability budget then refuses to build the scene if any function of the plugin
takes `Fs`, `Net`, `Clock`, `Rng`, `In` or `Out`:

```
capability budget: dependency `cfx_example_wave` of package `wave_pool` is declared with caps = []
in clever.toml, but it uses capability `Fs` (`cfx_example_wave::waveSnoop` takes it)
```

Every `render`, `preview`, `lint` and `ask` builds the scene, so the budget is enforced each time.
`plugin list` builds it too and reports the violation; it also warns when a plugin dependency has
no `caps` key (unsandboxed), or is granted more than its manifest's `caps` asks for.

The budget covers capabilities, not what a plugin writes into the scene it is handed. A plugin
holds `&mut Scene`, so it can add any scene statement, including a `mesh`, `hdri` or `take` whose
path the renderer will open, and `Scene.ir` and `OracleSink.out` are public fields. Review a
plugin's source as you would any dependency; the sandbox stops it reading files, the network,
the clock and randomness in its own code.

## What a hook records

Each hook writes one line of the scene IR. IR readers skip `#` lines, so the v2 renderer ignores
them; the tools above and the v3 renderer lanes read them.

```
#@cleverfx-plugin {"v":1,"op":"use","plugin":"cfx-example-wave","version":"0.1.0","kind":"sim","frames":72,"fps":24,"substeps":4}
#@cleverfx-plugin {"v":1,"op":"use",...,"kind":"geometry","vertices":18,"triangles":6,"prim":2}
#@cleverfx-plugin {"v":1,"op":"shader",...,"kind":"material","kernel":"stripeMask","slot":16,"mat":"m3","params":[8.0,0.35,0.0,0.0]}
#@cleverfx-plugin {"v":1,"op":"shader",...,"kind":"volume","kernel":"dustDensity","slot":17,"aabb":[x0,y0,z0,x1,y1,z1],"params":[..]}
#@cleverfx-plugin {"v":1,"op":"pass",...,"stage":"beforeTonemap","order":0,"name":"vignette","kernel":"vignetteGain","reads":"color","writes":"color","params":[..]}
#@cleverfx-plugin {"v":1,"op":"fact",...,"query":"wave.energy","doc":"..","answer":{"energy":5.2953,"time":2.95834}}
#@cleverfx-plugin {"v":1,"op":"lint",...,"findings":[{"level":"error","code":"wave-unstable","fix":".."}]}
```

## What runs today, and what is a contract

| Kind | Today (v2 renderer on this branch) | Waiting on a v3 renderer lane |
| --- | --- | --- |
| `SimPlugin` | Runs on the CPU while the scene is evaluated; `syncAccel` poses go into the frame stream and render with HW-RT. | A GPU solver (`kernel fun` + `par(gpu)`), and a take writer (`.cfxtake`) for sims too large to stream as JSON. |
| `GeometryPlugin` | Runs fully: the mesh is embedded like any `triMesh`. | — |
| `OraclePlugin` | Runs fully: queries and lint are baked at evaluation and read by `ask`, `lint`, MCP. | Queries with arguments chosen after evaluation (today: bake them with `askOracle`). |
| `PassPlugin` | `onFrameReady` runs (it draws through the 2D overlay). `beforeTonemap` / `afterTonemap` passes are recorded, not executed. | The v3 frame graph must load each `pass` record's kernel and run it at its stage. |
| `ShaderPlugin` | The material-ID slot, kernel name and parameters are recorded; the renderer shows `fallback`. `evalMaterial` / `evalVolume` run on the CPU (tests, baking). | The v3 shading stage must dispatch `slot >= 16` to the named kernel (`cfx3-shaders-rt`), and the volume march must call `evalVolume`'s kernel (`cfx3-volumes-dust`). |

The `gpu` manifest key is checked against the device, not against what a kernel uses.

## For `cfx3-nedo-plugin`

- Package `cfx_nedo` in `plugins/cfx-nedo/`; manifest `name = "cfx-nedo"`, `kind = ["sim"]` (add
  `"oracle"` for diagnostics such as divergence or CFL), `api = 1`, `caps = []`, and
  `gpu = ["compute"]` (plus `"f16"` if it writes `CFXV0001` density).
- `impl Plugin` + `impl SimPlugin for NedoSolver`. Keep solver state in `Buf` fields with
  defaults so a scene writes `var sim = NedoSolver(res = 128u32)`; `Buf<Obj>` does not work as a
  field default (use `Buf<U32>` of ids and `Obj(id)`).
- `init(sc)` creates the bodies or the volume; `step(dt)` gets `1 / (fps · substeps)`;
  `syncAccel(sc)` publishes with `sc.set(Obj(id), Pose(..))`. `Pose.pos` is an offset from where
  `init` placed the body.
- Pinned weights go in `[[cleverfx.plugin.assets]]`; `plugin fetch` and `plugin validate` handle them.
- `./cleverfx check` type-checks `plugins/*/src/*.clvr` and `plugins/*/example/src/main.clvr`.
  A generic hook is only checked when a scene instantiates it, so ship an `example/` scene.

### What API 1 does not cover yet

- **No GPU handle reaches a solver.** `step(&mut this, dt)` receives no device. The HAL lane's
  `GpuDevice` and `GpuEncoder` (`cfx3-gpu-hal/src/hal/gpu_hal.clvr`) are `cap class`es, so a solver
  that drives them needs the capability passed in and granted in `caps`; API 1 passes none.
  A probe of the other route, `par(gpu) for` over the solver's `Buf<F32>` state inside `step`,
  was refused by the compiler's kernel profile (`a pointer is read from memory`); no GPU-stepped
  plugin has been built. A GPU solver therefore needs API 2 (for example
  `stepGpu(&mut this, gpu: &mut GpuDevice, dt)`), to be designed with `cfx3-gpu-hal` and
  `cfx3-nedo-plugin`. Until then a `SimPlugin` steps on the CPU.
- **Evaluation limits.** `tools/scene_input.py` builds the scene with `--dev` and gives the
  compile and the run 60 seconds each; every pose travels as JSON in the frame stream. That suits
  hundreds of bodies (the example: 100 bodies × 72 frames), not a 128³ grid or 550 bodies × 264
  frames. A large solver should write a `.cfxtake` / `.cfxvol` offline and play it with `take(..)`.
- **One solver per shot.** `simulate` owns the `animate` timeline, and a scene has one. Two
  solvers in a shot must be stepped by one `SimPlugin` that wraps both.

## Language notes that shaped the design

- No trait objects and no stored functions: the registry holds records, dispatch is generic.
- A method cannot take explicit type arguments (`useShader<Toon>()` is refused), so every hook
  takes a plugin value.
- `private` applies to top-level declarations only; `data` and `continue` cannot be used as
  names or statements.
- `clever lock` takes 20 s or more on a scene that depends on `cleverfx`; `clever build --no-lock`
  enforces the same capability budget in a few seconds, so the tools use the build.

## Verification

Run on macOS (Apple silicon) with `CLEVER_BIN` = the pinned `gpu-reg-lean` compiler.

```sh
./cleverfx check                    # every module, example and plugin
python3 tools/test_plugin_sdk.py    # 13 tests, no GPU or built renderer needed
```

Results on this branch (2026-12-10): `./cleverfx check` passes all 14 entries;
`tools/test_plugin_sdk.py` 13/13; the existing `tools/test_mcp.py` and `tools/test_session.py`
pass after the edits to `ask.py`, `lint.py` and `cleverfx_mcp.py`; and
`./cleverfx preview plugins/cfx-example-wave/example --frames 24 --strict` renders the solver's
101 TLAS instances with a clean pixel oracle.

`tools/test_plugin_sdk.py` covers:

| Test | What it proves |
| --- | --- |
| `manifest_rules` | every manifest rule and its message |
| `manifest_parity` | `parsePluginManifest` (CleverLang) and `parse_manifest` (Python) agree on 10 fixtures |
| `sha256_parity` | `sha256Hex` (CleverLang) equals `hashlib` across the padding boundaries |
| `registry` | `PluginRegistry` rules and `verifyAssetPin`, run in CleverLang |
| `hooks` | `useMaterialShader` / `useVolumeShader` slots from 16, `addPostPass` records and per-frame overlays, CPU kernel meanings |
| `asset_pins` | verified / tampered / resized / missing / fetched / refused download / path escape |
| `gpu_capabilities` | a missing device capability is an error |
| `spec_discovery` | `spec SCENE` appends signatures, docstrings, queries, sandbox and pin status |
| `example_end_to_end` | cfx-example-wave: records, 72 solver-driven frames, oracle answers, lint |
| `oracle_lint` | an oracle error fails `lint --strict`; a warning is a note |
| `sandbox` | the compiler refuses a plugin that takes `Fs` under `caps = []` |
| `scaffold` | `plugin init` for each kind and all five together: validates, compiles, lints clean |
| `mcp_discovery` | MCP `spec`, `inspect` and `ask` carry the plugin |
