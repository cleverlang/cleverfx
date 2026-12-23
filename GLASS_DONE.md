# Glass and reflections: state of `fix/glass`

22 December. Two commits on top of main `9166163` (the CleverLang live renderer). No `.c`, `.h` or `.m` file is touched.
The renderer in this branch is main's, unchanged. Only letters and the launcher differ.

## Done

### Letters
- The baked faces now hold lines and quadratic curves instead of polylines, and overlapping strokes are merged into one outline
  before baking (`src/font/ttf.clvr`). The bake stops with an error if an outline does not close.
- `text3d` cuts the curves finely, takes side normals from the curve itself, keeps real corners sharp and rounds the bevel
  (`extrudeOutline` in `src/geo/ops/ops.clvr`). A new argument `detail` (default 1) makes lighter meshes for small or distant text.

| 94 printable characters in each of 4 faces | before | after |
| --- | --- | --- |
| closed meshes | all | all |
| worst angle between a side and its normal | 175 degrees | 10 degrees |
| mean triangles a character | about 515 | about 1480 |
| area error against the font file | not measured | at most 0.014% |

- `r` was already one solid. Its false inner walls came from normals averaged across 90 degree corners.
- The geometric capitals (face 0) get flat side normals: worst error 128 degrees before, 0 now.
- The 2D text atlas uses the same outlines: 85 of 1,966,080 texels change side.
- Tests: `examples/geo_selftest/tests` checks every character of every face, with and without a bevel.

### Launcher
`printf | grep -q` under `pipefail` called a confined scene unconfined when `grep` closed the pipe early. The check now uses no pipe.
Real symbol table, 60 processes at once: 3 false refusals in 36,000 checks before, 0 in 36,000 after. With a symbol table too long
for a pipe: 20 of 20 refused before, 0 of 20 after. Test: `tests/host/test_launcher.py`.
The native command line cannot start a compiler, so scenes still go through this launcher and the fix is still needed.

## The 15 findings on main 9166163

Old and new engine were measured with the same script and scenes. They agree on every finding.

| # | Finding | Now |
| --- | --- | --- |
| 1 | Petals are mostly noise | remains: error 72 levels at 64 samples, denoised 65 |
| 2 | Small bright lamps behind glass | remains: 47 levels without dispersion, 34 without the hearts as well |
| 3 | One wavelength a path | remains: colour part 53 levels, 34 without dispersion. See the new finding |
| 4 | Poor denoiser guides | remains, read in the source: one centre ray, first surface only |
| 5 | Stretched floor reflections | remains: roughness 0 and 0.035 reflect the same; a 4 px lamp is 6 px, 11 px denoised |
| 6 | Overlapping letter solids | fixed here |
| 7 | Polygonal curves | fixed here |
| 8 | Clear glass is green | remains by design: (0.925, 0.981, 0.962) through a sphere |
| 9 | Tint ignores thickness | remains by design |
| 10 | Frosted glass loses light at edges | remains: 0.747 against 0.925 |
| 11 | Floor reflections too bright | remains: 0.754 for 0.717, 0.636 for 0.595, 0.476 for 0.441 |
| 12 | Overlapping glass not tracked | remains, now measured: a ball inside a block of the same glass is plainly visible |
| 13 | `--grade none` is not neutral | remains: 0.5 is written as 0.617 |
| 14 | Random sandbox failure | fixed here, still in main |
| 15 | Unknown option changes the renderer | remains with the default engine; `CLEVERFX_ENGINE=live`, as in `film/env.sh`, refuses it |

### New finding: dispersion and the firefly clamp remove red
Mean red of the tree's crown, 8 seeds of 256 samples:

| | clamp 10 | clamp 0 |
| --- | --- | --- |
| dispersion on | 0.080 | 2.259 |
| dispersion off | 1.032 | 2.241 |

A petal's red tint on a single-wavelength sample gives large negative and large positive reds. `clampSum` cuts only the positive
ones, so red glass goes dark and 58% of the crown's pixels end up with negative red. The old engine does the same.
Until it is fixed: `clamp = 0` in scenes with coloured dispersive glass, or `abbe = 0` on the petals.

## Not done
- Denoiser guides through glass. A shader draft against the old engine is on the local branch `wip/glass-guides`. It has never
  rendered a picture and needs porting: the kernel changed in main, and its host half belongs in `live/src/host/{gpu,render}.clvr`.
- Lamps through glass, wavelengths, true mirror, exact plastic Fresnel, frosted energy, nested glass.

Recommendations only: make the default tint white and offer today's green as a preset; add a truly neutral grade under a new name.

## Using this build in the film before it is merged
    . /Users/betterclever/projects/clever/cleverfx-launch/film/env.sh
    export CFX=/Users/betterclever/projects/clever/worktrees/cfx-glass-fix/cleverfx
That gives the launcher fix. The letters are compiled into each scene, so a shot also needs its `clever.toml`, and those of the film
libraries it uses, to point `cleverfx` at `/Users/betterclever/projects/clever/worktrees/cfx-glass-fix`.
