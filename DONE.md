# Wave 5A: glTF skeletal skinning, facial blendshapes and lipsync, BLAS refit

Branch `feat/cfx-skinning`, starting from `v1.1.0`. Numbers and method are in [BENCH_SKINNING.md](BENCH_SKINNING.md).

## Delivered

- **glTF 2.0 character loader**
  - skins (`joints`, `inverseBindMatrices`);
  - `JOINTS_0` as u8 or u16;
  - `WEIGHTS_0` as float or normalized;
  - the node hierarchy;
  - animations: translation, rotation (slerp), scale and weights channels, with LINEAR, STEP and CUBICSPLINE interpolation;
  - morph targets with POSITION and NORMAL deltas, dense or sparse;
  - target names read from `mesh.extras.targetNames`.
- **Per-frame GPU pipeline**
  - a 1.5 KB bone palette;
  - the `skin_deform` compute kernel: morphs, 4-bone LBS, and cofactor normals and tangents;
  - an in-place BLAS refit, then the TLAS update.

  Measured medians: skin 0.053 ms; refit 0.43 ms (6× cheaper than a 2.6 ms rebuild). This **misses the 0.3 ms refit target** for a 332k-triangle character. The refit uses the classic Metal refit API.
- **DSL:** `character("assets/character.glb", anim = "idle_talk", audio = "assets/voice.wav", lipsync = true, ...)`.
  - `cleverfx render` computes the lipsync curves from the audio and muxes the audio into the mp4.
  - In `.cfx`, the same settings ride on the mesh path as a query.
- **`tools/lipsync.py`:** speech WAV in, or a voice synthesized with `--say`. It writes ARKit-named curves at 24 or 60 fps (jaw, funnel, pucker, wide/stretch, smile, blinks every ~3.5 s, brow) plus head pitch, yaw and roll.
- **`tools/gen_rigged_character.py`:** a procedural humanoid in the rigged-character layout (one skinned mesh node; joint hierarchy under `root`; u8 JOINTS / f32 WEIGHTS; ARKit morph names; a node-TRS clip; PBR materials). It has:
  - a 22-joint body: torso, head, eyes, arms, hands, legs;
  - 10 face morphs;
  - a real mouth opening into a cavity with teeth and tongue;
  - an 18 s `idle_talk` seated, gesturing clip.

  It is checked by `tools/check_gltf.py` (0 errors) and by Blender's importer (vertices match to 7.5e-6 m). I made no specific claim of Tripo compatibility: no Tripo export was available to compare against.
- **`examples/confession_room_tv`**
  - A velvet wingback in a dark, ribbed room.
  - A warm key spot, magenta and cyan neon rims, a magenta neon ring and cyan bars.
  - A string of fairy lights, rendered as bokeh at f/1.8–2.8.
  - Three shots with two cuts.
  - The character talks, blinks, nods and gestures to a synthesized speech track. The content is generic, with no show branding.
  - `make_assets.sh` generates the GLB and WAV; `demo.sh` renders everything.

## Outputs (`out/`, not committed)

- `v2_confession_room.mp4`: 1920×1080, 408 frames at 24 fps, 48 spp, OIDN high plus the film grade. It has 17.000 s of HEVC with 16.981 s of AAC voice muxed in; the 1080p render took 274 s.
- `v2_character_talking.png`: frame 310, the close-up, with the jaw open onto a dark cavity and the lower teeth.
- `v2_character_gesture.png`: frame 170, the medium close-up during the two-handed "honestly" beat.
- `v2_confession_room_contact.png`: a 1 fps contact sheet of the whole video. I inspected every still and the sheet.

## Verified

- `./cleverfx check` passes on every package, including the new example.
- `tools/test_mcp.py` passes: preview PASS, MCP end-to-end PASS.
- `tools/test_skinning.py` passes on the test rig (1.4e-5 m) and on the character (7.5e-6 m).
- `tools/check_gltf.py`: 0 errors and 0 warnings on both assets.
- Non-character scenes are byte-identical to a pristine v1.1.0 build (5 examples).

## Known gaps

- **Validation:** the official Khronos glTF-Validator was not run, because the npm install was not permitted.
- **Refit time:** a 0.43 ms median, against the 0.3 ms target.
- **Character look:** stylized, with a long neck, a cap-like hair mass, slightly frayed collar and cuff edges at the 6.5 mm body mesh resolution, and visible LBS creasing at the wrists.
- **Lights:** a `softbox` with `oneside` (the DSL default) emits away from its aim point. The example passes `oneside = false`; the engine is unchanged.
- **Engine change:** clay's subsurface tint now follows a mesh's glTF base colour (`runtime/mesh_variant.py`). This is a no-op for untinted meshes, and parity holds.
