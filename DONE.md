# DONE: Wave 3C, thin-sheet foliage optics

- **Foliage BSDF** (`M_LEAF = 8`) is shared by the CleverLang megakernel, the wavefront kernel and the optics megakernel. It has:
  - a waxy GGX cuticle;
  - chlorophyll diffuse reflection;
  - energy-limited diffuse transmission;
  - two-sided NEE, with back-face shadow rays for sun, HDRI, haze and fog;
  - transmitted bounces;
  - emitter MIS that knows the previous bounce was a leaf.
- **Per-leaf variation:** a 16-bit connected-component key on each mesh triangle drives value, lime-to-emerald hue and about 2% dry leaves.
- **`Mesh(part = "*-leaf" | "!*-leaf")`** splits one GLB by material name, so foliage leaves and bark can live in one tree asset.
- **DSL, IR, lint and docs:** `Foliage` in `types`, `scene.foliage`, the IR material line `leaf`, `lint` and the docs (`SPEC.md`, `README.md`).
- **Tests:** `tools/test_foliage.py` covers the white furnace (energy), mesh parts, lint and the DSL. ALL PASS.
- **Gate 1:**
  - The build passes, `./cleverfx check` passes on all examples, and the MCP and geometry tests pass.
  - The non-foliage examples are byte-identical to v1.1.0. waterpark_pov_v2 and optics_showcase differ only within v1.1.0's own run-to-run noise.
- **Gate 2:**
  - `out/v2_foliage_closeup_hero.png`: a procedural golden-hour backlit branch with glowing leaves, cuticle glints, twigs and a bokeh shrub (3.9 s at 1080p, 128 spp).
  - `out/v2_storeylab_balcony_living_leaves.png`: the real storeylab close-up at 1080p, 128 spp, OIDN high, with every leaf on Foliage (3.14 s against 3.08 s before).
  - Side-by-side: `out/v2_storeylab_before_after.png`.
- **Gate 3:** `BENCH_FOLIAGE_OPTICS.md` and this file. The commit is on `feat/cfx-foliage-optics`.

The storeylab, cleverfx and other worktrees were not touched. The storeylab scene was edited as a copy under `out/storeylab/`, which is gitignored. All code is original.
