# CleverFX worlds

The three packages add 34 generators to `Scene`. Import the desired packages alongside `cleverfx.*`. Local Z points up. Place each assembly with `at`, pass angles in radians and sample a time in seconds for each kinetic model. These functions construct geometry at the supplied time. They do not start a frame stream.

```clvr
import cleverfx.*
import cleverfx.lib.arch.*
import cleverfx.lib.props.*
import cleverfx.lib.sci.*

// Inside runScene
monolithPedestal()
at(Vec3(z = 1.0f32)) { planetaryOrrery(t = 2.35f32) }
at(Vec3(x = 3.2f32)) { glassPrismSet() }
```

## cleverfx.lib.arch

| Generator | Placement and controls |
| --- | --- |
| `brutalistHall` | Nave along Y with an open roof bay, side slots and ribbed columns. Use an odd number of bays for a single central opening. |
| `glassSkyscraper` | Set the floor count and the seed of the occupied curtain-wall bays. |
| `cityBlock` | Seeded nine-tower block with rooftop plant, streetlights, kerbs and dashed road markings. |
| `japanesePavilion` | One or two swept hip roofs over a timber frame, illuminated screens and a planked engawa. Steps face −Y. |
| `toriiGate` | Set post span along X. The crest faces −Y. |
| `stoneArchBridge` | Set deck width across Y. The segmental arch spans about seven units along X. |
| `classicalColonnade` | Row along X with fluted, tapered shafts, turned capitals and a dentil course. |
| `spiralStaircase` | Set step count and starting azimuth. Each tread rises 0.185 units, with 22 steps per turn. |
| `modernLoft` | Set window bay count. The glazing faces +Y above a staggered hardwood floor. |
| `subwayTunnel` | Circular lining along Y with three-unit bays, recessed lights, sleepers and steel rails. |
| `courtyardPool` | Pool rim at Z zero, stepping stones along the east side. Adjust water ripple strength. |
| `monolithPedestal` | Set stage radius. The central chamfered plinth ends at Z one. |

The supporting `cleverfx.lib.arch.detail` module supplies the Scene extensions `slab`, `rod`, `disc`, `bead`, `rim`, `pipe`, `alloy`, `brassFinish`, `enamel`, `timber` and `masonry`. Its package-internal functions are `polar`, `phase`, `side` and `washer`.

## cleverfx.lib.props

| Generator | Placement and controls |
| --- | --- |
| `precisionWatch` | Face up, time relative to 10∶10. A window exposes two gears, the spiral spring and the jeweled rotating cage. |
| `cameraLens` | Optical axis +Z. The focus angle turns the knurling and engraved scale. |
| `vinylTurntable` | Record rotates at 33⅓ rpm with a curved arm, cartridge and strobe band. |
| `sportsCarSilhouette` | Nose toward −X. Optional body paint over a subdivided cage with raised wheel arches. |
| `espressoMachine` | Front toward −Y. Pressure moves the needle over the 0–20 scale. |
| `parametricChair` | Set back recline and shell width. Bent plywood over steel runners. |
| `chessSet` | Complete opening position on 64 inlaid squares. White sits at −Y. |
| `robotArm` | The six joint angles are yaw, shoulder, elbow, roll, wrist and spin. Gap sets jaw spacing separately. |
| `quadDrone` | Time drives alternating rotor directions. The gimbal faces −Y. |
| `serverRack` | Seeded blade activity, punched rack flanges and patch leads facing −Y. |
| `glassPrismSet` | Optical rail along X carrying a dispersive equilateral prism and two signed-sag lenses. |
| `neonSign` | Optional emission color for the bent waveform inside the cyan return loop. |

## cleverfx.lib.sci

| Generator | Placement and controls |
| --- | --- |
| `dnaDoubleHelix` | Pair count and twist time. Two swept backbones rise along Z with complementary colored half-rungs. |
| `crystalLattice` | Kind 0 selects FCC, 1 diamond and 2 graphene. Bonds follow nearest-neighbor distance. |
| `torusKnot` | Choose coprime positive p and q for a single closed knot. Set whole twists, section radius and aspect, finish and scale. Center at the local origin. |
| `lorenzAttractor` | RK4 step count controls trajectory length. Local speed drives ribbon width and 16 color bands. |
| `magneticFieldLines` | Dipole at the origin with time-driven markers on nested field lines. |
| `planetaryOrrery` | Time advances five planets, a moon and two meridians over the brass ring train. |
| `gearTrain` | Three 20° involute spur wheels with 32, 20 and 26 teeth. Set time and common module (`pitchUnit`). The first axle is at the origin. |
| `pendulumWave` | Fifteen suspension lengths produce 22–36 cycles per minute. Sample at 60 seconds for the return phase. |
| `acousticWaveGrid` | Two sources drive a 20 × 20 height field with colored caps. |
| `mengerSponge` | Level clamped to 1–3. Set size, material and yaw. The base sits at Z zero. |

The package-internal functions `spur` and `wheel` in `cleverfx.lib.sci.gearing` also build the watch movement. For each external pair with common center-line angle β and even tooth counts N and M, the driven phase is β + (π − N × (driver − β)) / M. The center distance is (N + M) × module / 2.

## Verification on feat/astra-lib-worlds

Clever 0.4.0 at `/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever` checked each file separately with `$CLEVER_BIN check <file>`. All 15 invocations exited successfully and reported 78 laws each.

| Files relative to src/lib | Files checked | Functions per check |
| --- | ---: | ---: |
| arch/city.clvr, arch/garden.clvr, arch/interiors.clvr, arch/detail/detail.clvr | 4 | 1115 |
| props/machines.clvr, props/optics.clvr, props/sculpture.clvr, props/studio.clvr | 4 | 1115 |
| sci/forms.clvr, sci/kinetics.clvr, sci/gearing/gearing.clvr | 3 | 1115 |

Additional temporary sandboxed scene programs exercised all props and the scientific models, including all three lattices and the level-three sponge. The prop run emitted 180 embedded meshes and 204,476 triangles. The combined architecture and science probe emitted 92 meshes and 676,038 triangles. Both scans found zero empty meshes and zero nonfinite vertex positions.

### Showcase receipts

Each package lives under `examples/lib_worlds_showcase/<scene>` with a local `clever.toml` and checked `src/main.clvr`. The canonical CLI built all four in its sandbox and used `/Users/betterclever/projects/clever/cleverfx/out/cleverfx-live` explicitly. Film grading was used because the AgX LUT was unavailable.

```text
/Users/betterclever/projects/clever/cleverfx/cleverfx render examples/lib_worlds_showcase/<scene> --engine live --frames 1 --w 1280 --h 800 --spp 32 --strict --grade film --out /tmp/cfx_lib_worlds_verify/<scene>.png
```

| Scene | Functions checked | Primitives | Live frames | Mean luma | Clipped % | Image issues |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| brutalist_cathedral | 1125 | 677 | 1 | 0.238 | 0.000 | 0 |
| kyoto_courtyard | 1129 | 1307 | 1 | 0.215 | 0.000 | 0 |
| horology_macro | 1125 | 615 | 1 | 0.322 | 0.094 | 0 |
| orbital_science_lab | 1128 | 446 | 1 | 0.214 | 0.047 | 0 |

All four live responses and strict image checks returned `ok=true`. The separate scene linter estimated all four within its GPU budget. It also flagged overlaps in the assembled geometry, including joined parts. Counts in table order were 625, 1875, 183 and 111. No overlap warnings were suppressed. These are single-frame visual smoke tests and do not certify collision clearance or temporal stability.

SHA-256 of the local 1280 × 800 RGB PNGs in `/tmp/cfx_lib_worlds_verify/` at verification time

```text
8a64536687e84dfa9297d200ddff268f18d96f0219c9dea984716aade682f922  brutalist_cathedral.png
126ac6b22101515f4e0c4524573c126cfabf1e0780a0ec079d11850be9506f25  kyoto_courtyard.png
4e131d409befbb2b12a18195ca1d4f075ef051ec00181353cca2b58fb4a93227  horology_macro.png
17fdc0a654555ab73a3c39076bd97ef85e71c0056dce56dd4cd845bc217c6f80  orbital_science_lab.png
```
