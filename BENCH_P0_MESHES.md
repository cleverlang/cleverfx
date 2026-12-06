# Triangle meshes on Metal HW-RT

```clvr
val tile = it.mesh(Mesh(path = "assets/tile plaque.glb",
  pos = Vec3(1.38f32, 0.0f32, 0.99f32), smooth = true))
it.animate(48u32, 30u32) { sc, _, t ->
  sc.set(tile, Pose(rot = Vec3(0.99f32, 0.0f32, t)))
}
```

```text
mesh path "tile plaque.glb" pos 1.38 0 0.99 rot 0.99 0 0 scale 1 1 1
mesh path "knotted tube.obj" mat m0 tex color.png norm normals.png rough roughness.png nosmooth
```

- The DSL resolves assets from the example package or standalone scene's directory. CFX resolves them from the file's directory. `--asset-dir DIR` overrides either. Quote paths containing spaces or `#`.
- `pos` is in metres and respects `at`. `rot` applies Euler XYZ angles in radians, with X first. `scale` defaults to `(1, 1, 1)` and must be invertible. `Pose.pos` is an offset from the original pivot. Streamed rotation and scale replace their current values. `col`, `em` and `rough` override the instance material. Omitted pose fields retain their values.
- Mesh scenes pack renderable primitives in source order. `Obj.id`, NDJSON `objs[i].i`, and the TLAS instance ID correspond even with analytic geometry mixed in. Repeated canonical paths share geometry and a BLAS. Each instance can use its own transform, material, smoothing and texture overrides.
- OBJ uses Z up. GLB converts glTF Y up to Z up and applies static glTF node transforms. Smooth shading interpolates vertex normals. `nosmooth` uses face normals. Tangent-space maps use supplied glTF tangents or a frame derived from UV gradients.
- `mat` and `withMat` set the base material. The default is white plastic at roughness 1. Embedded glTF factors and textures modulate the base. Albedo samples in linear space after sRGB decoding. The GLB metallic-roughness texture uses green for roughness and blue for metallic. An explicit `roughMap` or IR `rough` uses red to modulate roughness. An explicit map replaces the embedded map for that channel.
- The GLB path renders opaque static triangle geometry with `TEXCOORD_0`, embedded images, and per-primitive PBR materials. The importer uses bilinear repeat sampling at mip level zero. glTF animation, skinning, compression, alpha modes, and texture transforms are outside this implementation.

| Metal binding | Contents |
| --- | --- |
| `buffer(4)`, `buffer(5)` | TLAS and double-buffered per-instance transforms |
| `buffer(10)` | 48-byte vertices with position, normal, UV and signed tangent |
| `buffer(11)` | Three local vertex indices plus the surface index, 16 bytes per triangle |
| `buffer(12)` | 24-byte per-instance offsets, texture overrides and flags |
| `buffer(13)` | Tier 2 argument buffer with the surface table and up to 256 texture handles |
| `buffer(18)`, `buffer(19)` | Shadow work and accumulation in the mesh wavefront variant |

Megakernel, wavefront and the primary G-buffer use the same Metal mesh evaluator. The geometric normal is used for ray offsets. Shading and OIDN guides use the smooth or mapped normal. Mesh-free scenes use the original shader binaries.

## Reproduce

```bash
export CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever
export OIDN_LIB=/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib
./cleverfx check
./cleverfx build
examples/mesh_showcase/demo.sh all
```

The script generates its assets and writes verification images, clips, timing logs and comparison frames under `out/mesh_showcase/`. Use `test`, `showcase` or `bench` to run a subset. The test renders external PNG maps on an OBJ and checks that flat shading, replacing the normal map, and applying an indexed stream pose each change the result in both backends.

## M5 Max results

macOS 27.3, Metal 32023.921, 48 GB unified memory. Timings are the renderer's `RENDER` milliseconds per frame, excluding setup and video finalization.

| 983,040 mesh triangles, 10 instances of one 98,304-triangle BLAS | RENDER median | GPU TLAS update median |
| --- | ---: | ---: |
| Megakernel | 76.7 ms/frame | 0.146 ms/frame |
| Wavefront | 72.4 ms/frame | 0.143 ms/frame |

Three alternating runs per backend, 12 streamed frames at 1920 × 1080 and 16 spp. The raw benchmark used fixed sampling, ungraded output and no denoising. A separate 12-instance smoke test rendered **1,179,648 mesh triangles** through the same BLAS at 640 × 360 and 8 spp in 19.3 ms.

Both 1920 × 1080 showcase stills were visually inspected at 64 spp with OIDN High and film grade. The 98,304-triangle polished trefoil had smooth highlights and the 34,304-triangle plaque showed crisp albedo, raised grout in the normal map and separate metallic trim. The two stills measured 71.94 dB PSNR. The 48-frame DSL stream rendered at 1280 × 720 and 24 spp with OIDN High. Frame 24 shows both rotated meshes.

## Legacy scene parity

Compare frame dumps before HEVC encoding. Door 7's first raw frame at 1920 × 1080 and 128 spp with adaptive sampling, denoising and grading disabled was byte-identical to `95a2b98`. Its PPM SHA-256 is `bb35c1dae113b975cd23a65a2802f69205d28a0295ec3ced76a92a20c5006478`. All six pre-existing Metal libraries were byte-identical to the baseline build.

Film comparisons used 1920 × 1080, adaptive threshold 0.020, OIDN High and the default megakernel. Door 7 ran three frames at 128 spp. Kinetic Vault and Waterpark POV ran four streamed frames at 48 spp.

| Scene | Film parity | Baseline ms/frame | Mesh branch ms/frame |
| --- | ---: | ---: | ---: |
| Door 7 | Byte-identical | 1,459.9 | 1,399.3 |
| Kinetic Vault | 85.89 dB minimum | 2,077.3 | 2,044.7 |
| Waterpark POV | Byte-identical | 628.9 | 635.6 |

The timing columns are medians across eight alternating pairs. The machine was on battery and shared with other GPU work. Individual same-scene pairs varied from −46% to +50%. The Waterpark median was 1.1% higher on the branch, within the timing spread. These wall-clock runs cannot resolve a zero-percent difference. Kinetic Vault frames 1 and 3 were byte-identical. Frames 0 and 2 measured 87.97 and 85.89 dB, with a maximum difference of one RGB code value. Door 7 and Waterpark frame-zero dumps and all tested decoded frames were identical. VideoToolbox also produced different decoded Kinetic Vault output between runs of the unchanged baseline, so render parity is reported from PPM dumps.

To reproduce the raw comparison, build at both revisions and run the following from each worktree. Compare the two PPM files with `cmp`.

```bash
./cleverfx render benchmarks/door7_shot.cfx --w 1920 --h 1080 --frames 1 --spp 128 \
  --adaptive 0 --denoiser none --grade none --dump-frame 0 out/door7-raw.ppm --out out/door7-raw.mp4
```
