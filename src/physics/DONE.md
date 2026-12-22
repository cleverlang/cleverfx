# Astra physics

Verified on 2026-12-22 on `feat/astra-moonshot`, based on `6591862`. All six physics sources and all fifteen modeling sources passed `$CLEVER_BIN check` individually, including the existing botany package.

## Running the reference solver

Import `cleverfx.physics.*` with the modeling, math, mesh and loader APIs. Positions are in metres, time in seconds, and +Z is up. Create a world with `xpbd()`. A particle of mass zero is fixed. Use indexed cloth with shared vertices, then pin selected indices by setting their inverse mass to zero. The cloth builder creates unique stretch links, cotangent hinges and aerodynamic triangles.

`groom` returns the first particle of a root-first Strands buffer. It fixes the roots, stores each rest edge in a rotating frame and constrains relative rotation. Call `writeGroom` with the same offset and topology after stepping. A tetrahedron takes positive shear and bulk coefficients and rejects a singular rest shape. `rigid` and `shard` register oriented particles for take export. The shard adapter uses the diagonal inertia and a sphere with the smallest bounding-box half extent. Recenter render vertices about the shard COM before applying a pose.

Pass a positive substep and iteration count to `step`. Use `Sdf(Buf<SdfOp>())` for no obstacle. Multipliers reset each substep. A nonzero joint break threshold is in force units. The CPU contact search tests all positive-radius pairs. Contacts are discrete particle contacts, so large movements need substeps. This model does not perform triangle or full rigid hull collision detection.

Start an empty byte buffer with `beginTake` and check its result. Append exactly the requested number of frames with `appendFrame`, keeping the rigid body list fixed. The writer uses contiguous visible BodyPose48 records with unit scale, sequential mesh IDs and a whole-number frame rate. Both reflection manifests report 48 bytes, quaternion at byte 12, velocity at 28 and flags at 44.

## Dispatch contract

The modules expose compute entry points and host packing. Dispatch and synchronization belong to the caller. All workgroups have 64 lanes along X. Bind according to compiler reflection, including its emitted names, array capacities and 16-byte Float3 slots. Do not alias distinct input and output buffers.

1. Use `Xpbd.upload` for particle buffers and ordered constraint batches. Each batch is one independent set. Set the count to the logical record count. Preserve broken flags and clear scalar multipliers and active contact normals at the start of each substep.
2. Dispatch `predict` once. At each iteration run the batches in order through `solve_distance`, `solve_bend`, `solve_rod`, `solve_tet` and `solve_collide`. Insert a storage barrier after each dispatch. Supply inverse squared substep in Batch. Use `contactBatches` with candidate pairs or a second index of GEO_NONE for an SDF tangent plane. Refresh the plane for curved obstacles as predictions change.
3. Run `integrate`, then `contact_impulse` for the contact batches, then `write_poses` for registered bodies. The output is one frame payload. The CPU uses sequential Gauss-Seidel and per-triangle wind. GPU batches reorder independent sets and use per-vertex area normals, which should be refreshed for moving cloth.

## Sparse fluid

`sparseSmoke` accepts X-fastest linear voxel indices and adds a configurable halo. The compact arrays reserve slot zero for vacuum and support up to 1,048,575 active cells. The 27-neighbor table uses U32 IDs. Active boundaries have zero normal flux during projection. Expand the halo before advected material reaches its edge. To rebuild, pass the previous cell list excluding slot zero, then copy the existing state and velocity prefix into the new atlas. Use `packFloat3` for GPU vector data.

State channels are density, temperature above ambient in kelvin, and fuel. Keep the Courant number at most one on each axis. `smokeStep` provides a CPU reference. The GPU order is as follows.

1. For velocity and state separately run `advect` forward with direction −1 and backward with +1, then `macCormack`. Use the original velocity for both sweeps. Keep forward donor bounds for limiting.
2. Run `combust`, `vorticity`, `forces`, then `divergence`. Emission uses three normalized Planck samples. Zero burn, lift, weight and confinement give passive scalar transport. This is an incompressible grid solver without a liquid free-surface tracker.
3. Initialize pressure to zero. Alternate two pressure buffers through weighted `jacobi` passes and pass the last result to `project`. Keep slot zero cleared and synchronize every pass.
4. Use `beginVolume` with an empty byte buffer, then `appendVolume` for each frame with the same temperature flag. For GPU density output, use the 64-byte header, `exportMap` and `pack_r16f`. Set count to dense voxels in this slab, at most 16,777,216. Dispatch one lane per two voxels and append exactly twice the voxel count in bytes. The last high half is padding for an odd count. The CPU writer also supports interleaved half-precision temperature.

## Verification receipts

The compiler was `/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever`. The native build used `$CLEVER_BIN c src/physics/tests.clvr --backend natir --exe -o <owned-output>`. Two separate executions exited zero and their complete reports compared equal with `cmp`.

| Test | Observed result |
| --- | --- |
| Fixed 1 m pendulum, 960 substeps at 480 Hz, four iterations | Final length 1,000,000 µm and energy change approximately −0.828 J. All lengths within 10 µm and energy in [−1.5, 0.01] J |
| Coarser 240 Hz trial | Exceeded the 1.5 J loss bound. The solver dissipates energy and is timestep-sensitive |
| Coupled scene | Fixed cloth point and strand root, wind, tip motion, stretch bound and recovery from tetrahedral compression passed |
| Contacts and take | Pair COM, joint break, friction, rebound, angular response and normalized orientation passed. Two complete 192-byte takes matched byte for byte. FNV-1a 2074853696 |
| Shards and dispatch | Imported density-scaled mass and inertia, inspected packed strides and verified disjoint particle writes for each cloth batch |
| Fluid | 27 active cells in a 5³ domain. One-cell transport, fuel to soot conversion and emission passed. Sum of absolute scaled divergences below 0.0001 after 100 Jacobi iterations |
| Volume | Read back both frames and occupancy through cfxvOpen. 564 bytes, FNV-1a 19760093. Optional temperature round-trip recovered 293 K |

For every compute module the output of `$CLEVER_BIN metal <file> --msl` went directly to `xcrun -sdk macosx metal -O3 -c -x metal - -o <air>`. Apple Metal 32023.921 compiled all four modules and `xcrun -sdk macosx metallib` linked them together into a 112,998-byte library. `$CLEVER_BIN spirv <file> -o <spv>` produced SPIR-V 1.5. Both targets used `--emit-reflection` and agreed on all 20 entry point source names.

| Module | Entries | AIR bytes | SPIR-V bytes |
| --- | ---: | ---: | ---: |
| gpu_xpbd.clvr | 9 | 20,576 | 33,784 |
| fluid_gpu.clvr | 9 | 14,864 | 23,644 |

These are compiler and linker results. Hardware execution, GPU/CPU numerical parity, renderer playback and performance comparisons were not measured. A standalone SPIR-V validator was unavailable. Generated verification outputs were confined to the owned tree and removed.
