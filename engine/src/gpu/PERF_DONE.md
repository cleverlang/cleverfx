# GPU performance and integration notes

Measured on Apple M5 Max with the existing live renderer and the prepared
`waterpark_pov` still. Relative to `6591862`, median GPU time fell **19.79% at
8 spp** and **10.03% at 32 spp**. The error against a common reference changed
by less than 0.000001 linear RGB RMSE at both sample counts. The fastest 32 spp
times were essentially tied. These measurements cover the live renderer's
existing dispatch sequence and scene mask.

## Live comparison

| spp | Baseline median GPU ms | Revised median GPU ms | Baseline min–max ms | Revised min–max ms |
|---:|---:|---:|---:|---:|
| 8 | 7.98402 | 6.40377 | 6.47625–11.0285 | 6.37233–10.0701 |
| 32 | 29.6881 | 26.7112 | 24.6656–43.2932 | 24.6907–40.9531 |

The worktree had no built live executable. I used the existing
`../../cleverfx/out/cleverfx-live --serve` and sibling `cleverfx_core`, loading
`../../cleverfx/out/scenes/waterpark_pov/scene.cfx` once per process. The load
reported 1,388 objects, 33 materials, 8 lights, 16,894,994 triangles and 17 BLAS.
The live executable SHA-256 was
`09117129dbb1417ed4fad87bbbfc82c056525070db081fcda3bd2ba7f3c2a9eb`.
The scene file SHA-256 was
`fb4931746319d79fea740e7e4f7d4623884b44fdaecdc75cbd6f0c031c7283f9`.

I selected separate scratch metallibs and reflection via `CFXR_SHADERS`,
keeping the executable and scene fixed. Each process rendered at 640 × 360,
seed 0, exposure 1, denoising off, linear PFM output. I discarded two 32 spp
warmups, then alternated 8 and 32 spp six times. Process order was baseline,
revised, revised, baseline, revised, baseline, baseline, revised. Each cell
summarizes 24 `gpu_ms` values. This field excludes image writing. The ranges
overlap considerably. No classic-renderer, animation, Vulkan runtime or
cross-renderer speed comparison was made.

### Quality at matched sample counts

The common reference used the baseline at 512 spp and seed 997. I accumulated
squared differences in F64 across 691,200 linear RGB components per image and
took the square root of their mean. The last two columns compare the two
seed-0 images directly. Values are truncated at twelve decimal places.

| spp | Baseline RMSE vs reference | Revised RMSE vs reference | Direct RMSE | Direct max absolute difference |
|---:|---:|---:|---:|---:|
| 8 | 0.134689905336 | 0.134689687859 | 0.000215764940 | 0.100400507450 |
| 32 | 0.064876599183 | 0.064876686741 | 0.000091507450 | 0.029949933290 |

This is a near-equal-error comparison at two fixed budgets. The reference has
residual noise and the two shaders do differ at individual pixels. The stock
host does not schedule the new reservoir passes or upload graph programs.
These numbers cannot establish a ReSTIR sample reduction on Classroom or a
performance win over classic, Vork or Cycles.

### Diagnosis and queue measurements

The original fused path already dropped terminated paths and specialized a
coarse feature mask. Each survivor still contended on a global append counter.
The water scene also paid for repeated wave phases, general Sobol direction
iteration, sampling on deterministic events, a full lamp selection loop,
and shadow work for absent lights. Changes include folding the water phase,
computing the first Sobol pair with fixed XOR transforms, deferring rough and
spectral draws, skipping deterministic roulette draws, ending lamp selection
once a choice is made, specializing the sky path and limiting shadow slots
and repeated glass traversal. A continuing path writes its state once.
A terminated path writes radiance and contributes zero to the next queue.
The timings measure the combined changes. Individual savings were not isolated.

A separate instrumented GPU run recorded the active count at each dispatch
and counted reservations at the group append site for one 640 × 360 × 8 wave.

| Bounce | Baseline active | Revised active | Revised reservations |
|---:|---:|---:|---:|
| 0 | 1843200 | 1843200 | 10079 |
| 1 | 1264344 | 1264344 | 6721 |
| 2 | 277743 | 277743 | 2170 |
| 3 | 178886 | 178886 | 1398 |
| 4 | 112196 | 112197 | 877 |
| 5 | 87258 | 87258 | 682 |
| 6 | 49560 | 49559 | 388 |
| 7 | 34287 | 34288 | 268 |
| 8 | 11576 | 11576 | 91 |
| 9 | 5978 | 5977 | 0 |
| 10 | 0 | 0 | 0 |

Both runs used 3,865,028 active lanes in 30,199 groups of 128, or 444 padding
lanes and 99.9885% logical fill. At width 32 this corresponds to 120,796 SIMD
groups. The original per-survivor append implies 2,021,828 reservations.
The revised run counted 22,674, a reduction by a factor of 89.17.

Metal System Trace at 256 spp showed compiled address spans of 57,724 to
45,796 bytes for the two secondary pipelines and 58,942 to 47,360 bytes for
the camera pipeline. A further 2,048 spp trace with Metal GPU Counters exposed
only `RT Unit Active` in the exported counter inventory. **Physical registers
per thread and hardware SIMD occupancy were unavailable.** Code spans measure
compiled size and logical fill measures dispatch padding. Neither measures
register allocation, stalls or divergence inside a group.

## Dispatch contracts

### Fused and split compaction

The existing fused sequence uses `wfBegin`, then `wfBounce` at indirect byte
offset 16 in control binding 5. Set bit 30 only for the initial bounce, which
generates primary paths directly. Use groups of 128. The secondary input
queue is binding 3 and the opposite queue is binding 8. Each group scans 16
runs of eight votes using 644 bytes of workgroup memory. Inactive tail lanes
participate in every barrier. One lane reserves contiguous output for each
nonempty group. Order within a group is stable. Group order is unspecified.
Dispatch `wfAdvance` once, swap queue bindings and repeat. It promotes word 2
to word 0, clears the append count and writes the next three indirect words
starting at word 4. A zero count yields zero groups. Finish with `wfGather`
at byte 48 in groups of 64.

The split sequence starts with `wfBegin` and `wfGenerate`. Keep `wfShade`
and `wfTraceShadow` together so all pending
shadows resolve. Preserve the shade count in word 11 from `wfArgs` or
`wfSortScan`. Then dispatch `wfCompactBegin` once and `wfCompact` indirectly
at byte 32. It scans alive flags from sorted queue 8 and writes live indices
to the freed queue 3, using paths 2 and control 5. Dispatch `wfAdvance` once
before the next intersection at byte 16. Insert storage barriers between
producer and consumer passes, including indirect argument reads. The fused
path performs its own compaction and needs no split passes.

### Scene specialization

Use `cfx_hal_pipeline_specialize` with U32 constant 0. The established mask
uses values 1 sun, 2 HDRI, 8 tree, 16 glass, 32 film or dispersion, 64 surface
optics, 128 OpenPBR, 256 textures, 512 leaf, 1024 haze, 2048 water, 4096 clay,
8192 mesh PBR, 16384 plastic, 32768 metal, 65536 Lambert, 131072 terrain,
262144 alpha coverage, 524288 smoke and 1048576 hair. Bits 28, 29 and 30
retain the caustic, photon landing and camera roles.

Set bit 31 only when providing the full optional inventory below. Leaving it
clear preserves legacy handling for these six features. Include every feature
reachable through materials, graph outputs and lights across the scene.

| Bit | Include when the scene uses |
|---:|---|
| 21 | Coat |
| 22 | Spot cone |
| 23 | Glass straight-through component |
| 24 | Sheen, also requiring mask value 128 |
| 25 | Skipping hidden panel backs |
| 26 | Direct analytic light selection outside the tree |

Bit 2 enables reservoir use and bit 27 enables graphs independently of bit
31. The existing host supplies its coarse mask. A caller must explicitly opt
in and provide the associated resources for these extensions.

### Direct illumination reservoirs

1. Run `wfPrimaryGbuf` for the current pose. Retain the previous guides and
   reservoirs separately. Set bit 2 on camera and secondary variants, mask
   value 8 for the tree and frame flag 8. Use the same lighting features for
   both reservoir kernels. The two new passes use 8 × 8 groups.
2. Dispatch `diInitial` with frame 0, settings 1, fresh output 2, tree 9,
   emitters 10, analytic lights 17 and guides 27. Supply a valid rooted tree
   with one leaf per emitter, including analytic lamps and emissive triangles.
   Limits are 1,048,576 nodes, 4,194,304 emitters and 256 analytic lights.
3. After a barrier, dispatch `diReuse` with frame 0, settings 1, fresh 2,
   history 3, previous guides 4, next output 5, emitters 10, acceleration
   structure 11, lights 17, guides 27 and writable table 28. Keep input and
   output buffers disjoint. Reserve eight floats per padded pixel in binding
   28 following any HDR CDF. Set `frame.stride` to the starting float index.
   Require `stride + 8 × width × height ≤ 67,108,864` and at most 8,388,608
   pixels. The table holds emitter ID, u, v, weight, xyz and signed emitter
   count. A negative count indicates a blocked segment.
4. Barrier before reading table 28 in `wfBounce`. Rotate history and guides
   only after consumers finish. Each wave shares one reservoir per pixel.
   For independent fresh proposals use one sample per wave and change the
   seed each time. Reuse across waves introduces correlation.

`DiSettings` contains eight U32 fields in order. Supply the emitter count,
candidate count (1–32), neighbour count (0–8), radius (0–64 pixels), epoch,
history enable, seed and maximum represented history count. Disable history
on reset, camera cuts and size changes. Advance the epoch for changed emitter
indices, lights, geometry, masks or ray offsets. History reprojection checks
object, depth, normal, roughness and reactivity. Each reservoir is 48 bytes.

The sample space is emitter ID and two uniform coordinates. Initial selection
uses the product `q` of the tree branch probabilities, with each split clamped
to [0.01, 0.99]. The positive target `t` includes the receiver's conditional
solid-angle density in its denominator. Selection mass is `t/q`. The selected
weight is `sum(t/q) / (M × t_selected)`. For reuse the mass of candidate i is
`m_i × W_i × t_destination(i)`. The new weight divides total mass by
`sum(m_i) × t_destination(selected)`. Multiplying by the selection probability
cancels the destination target, leaving each represented estimate weighted
by its fraction of the count. This requires full support and counts independent
of the selected sample. The history cap enters both sums.

The bounce replays the sample at the actual hit, evaluates its BSDF and
multiplies by the reservoir weight divided by the local conditional PDF.
For competing BSDF hits the power heuristic uses the same fixed density
`conditional PDF / emitter count` on both sides. The continuation carries
`-1 / emitter count` in `lightSum`. A cached opaque visibility result is valid
only at the identical point with unchanged mask and epoch. A known blocker
reduces the selection target without removing support. Changed points retrace.
Glass attenuation, coverage, smoke and haze remain in the shadow path.
The weighting argument assumes valid PDFs and visibility and precedes any
renderer radiance clamp. Full image-level unbiasedness remains untested.

### Graph programs, strands and AOVs

Store a topologically ordered program in a dedicated RGBA32F row of binding
24, preserving rows used by other materials. Set `MaterialGpu.flags` bit 27,
place the row in the low 16 bits of `pattern`, and enable scene bit 27.
Store a length of 0–64 at x=0 and instructions at x=1 through length.
Encode the integer `op | dst<<8 | a<<11 | b<<14 | c<<17` as a numeric float
in x. The remaining channels carry literals. Eight Float3 registers start
with base colour, UV0 padded with zero, world point, normal and four zeros.
Reuse registers after their final read. Ensure the texture contains all
addressed rows and instructions.

| Opcodes | Operation in ascending order |
|---|---|
| 0–8 | Literal, add, subtract, multiply, guarded divide, min, max, clamp, mix by c.x |
| 9 | Ramp from b to c at a.x, with y/z stops and positive w for smooth interpolation. Chain for additional stops. |
| 10–14 | Value noise, Perlin, Voronoi distance, layer facing, Fresnel at IOR a.x |
| 15–17 | Sample atlas 22 at a.xy with LOD y, tangent normal with strength y, bump from three heights with strength/step y |
| 18–23 | Dot, combine, extract channel y, absolute value, sine, positive-base power |
| 32–37 | Write base, metallic, roughness, specular, IOR, coat from a |
| 38–43 | Write coat roughness, sheen, transmission, emission, alpha, normal from a |

`graphEvaluate` runs 64 sites per group for preview or baking. Bind count 0,
sites 1, results 2, sampler 15, materials 16 and textures 22/24. Site and
output stride are both 96 bytes. The fused shader chooses dielectric with
probability `transmission × (1 − metallic)` and mesh PBR otherwise. Specular
scales opaque dielectric F0. Include mesh mask 8192, glass 16 for transmission,
and the appropriate coat and sheen bits. Avoid legacy optics overrides on
graph materials. For coverage set `texMode & 64`, TLAS mask 16 and scene mask
262144. Graph emission alone does not register a tree emitter. A host importer
must compile nodes, upload the row and build any corresponding light records.

For kind 11 set material flag bit 26 to interpolate from base to auxiliary
colour along normalized UV.y. A positive `rectA` extent modulates that result
using strand key and length in atlas 22.

Run `presentAov` after `wfPrimaryGbuf`, in 8 × 8 groups with guide binding 1
and pack parameters 2. Use the same padded input width as `presentPack`.
Bindings 4–8 receive albedo, normal, view depth, full U32 object ID and a
16-byte matte pair in raster order. Supply raw Cryptomatte name hashes
matching the manifest at 9 and instances at 12, both indexed by TLAS slot.
The former spare guide field stores the slot. The first ID receives the
exponent fix and binary center-sample coverage. The second pair is empty.
Multisample layer accumulation and manifest export are host work.

## Verification

Used `$CLEVER_BIN` at
`/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever`.
Each module passed `check`, `metal --msl --emit-reflection`, Apple Metal
32023.921 compilation at `-O3` and metallib linking, plus
`spirv --emit-reflection` and `spirv-val --target-env vulkan1.3`. Generated MSL
went directly to compiler stdin. Metal warnings were errors except for unused
variables because `wfSplat` binds the three atomic return values. All 56 entry
points agreed across reflection on workgroup size and binding number, name,
access and stride. Struct sizes, field types and offsets also matched. The
original wavefront and presentation entries retained their binding layouts.

| Module | Entries | metallib bytes | SPIR-V bytes |
|---|---:|---:|---:|
| adapters | 1 | 7790 | 18884 |
| compact | 2 | 9877 | 5688 |
| dynamic_scene | 2 | 26437 | 36040 |
| post | 20 | 135686 | 78292 |
| present | 8 | 56036 | 53076 |
| restir_di | 2 | 52082 | 48900 |
| shader_graph | 1 | 22204 | 26868 |
| shading | 1 | 84510 | 177468 |
| types | 1 | 14408 | 40084 |
| wavefront | 18 | 525736 | 430812 |

An isolated 256 × 256 Metal diagnostic compared the optimized second Sobol
coordinate with the original recurrence over all 65,536 indices. It also
checked graph add and base output with injected instructions and tested the
two complementary power weights against one at tolerance 0.000001. All three
error channels were zero. The graph test bypassed texture upload. A live
guide render also succeeded. The new split, reservoir, graph upload, strand
and AOV interfaces still need end-to-end host tests. No host files changed.
