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
- **Tests:** `tools/test_foliage.py` covers the white furnace on all three integrator paths (megakernel, wavefront, and optics via HDRI), mesh parts, lint and the DSL. ALL PASS.
- **Gate 1:**
  - The build passes, `./cleverfx check` passes on all examples, and the MCP and geometry tests pass.
  - studio, kinetic_vault (megakernel and wavefront), mesh_showcase and waterpark_pov are byte-identical to v1.1.0.
  - waterpark_pov_v2 and optics_showcase differ in 32–64 isolated firefly pixels. Two v1.1.0 runs of waterpark_pov_v2 differ from each other in the same way.
- **Gate 2:**
  - `out/v2_foliage_closeup_hero.png`: a procedural golden-hour backlit branch with glowing leaves, cuticle glints, smoothly tapered twigs and a bokeh shrub (1.3–3.9 s at 1080p, 128 spp, depending on GPU contention).
  - `out/v2_storeylab_balcony_living_leaves.png`: the real storeylab close-up at 1080p, 128 spp, OIDN high, with every leaf on Foliage. Render time is within noise of the original frame on a shared GPU.
  - Side-by-side with the `storeylab-studio` reference: `out/v2_storeylab_before_after.png`.
  - Deviations from the brief (variation amplitude, storeylab cuticle roughness) are explained in `BENCH_FOLIAGE_OPTICS.md` (repository root).
- **Gate 3:** `BENCH_FOLIAGE_OPTICS.md` (repository root) and this file. The commit is on `feat/cfx-foliage-optics`.

The storeylab, cleverfx and other worktrees were not touched. The storeylab scene was edited as a copy under `out/storeylab/`, which is gitignored. All code is original.
