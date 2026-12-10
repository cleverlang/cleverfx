# CleverFX v3 — Lane 2: thin cross-platform GPU HAL — DONE

Branch `feat/cfx3-gpu-hal`. One C ABI (`hal/include/cfx_hal.h`), two drivers (Metal 4, Vulkan 1.3)
over a shared core, and a typed CleverLang capability wrapper (`src/hal/gpu_hal.clvr`) that is
type-checked by `./cleverfx check` and link-tested against both archives.

**Up front, where the lane misses its brief:**
- `hal_vulkan.c` is **589 lines**, over the ~500 budget. `hal_metal.m` is 499.
- The ABI has **31 functions**, where the contract says ~20. The extra functions and changed
  signatures are listed under Deviations.

I stopped trimming Vulkan once the remaining code was Vulkan-specific. That code is device and
feature negotiation, push-descriptor writes, dynamic-rendering pipeline state, and the AS
build/update path. Getting under 500 from there would mean denser packing or dropping tested
features. The Vulkan file is also dense already: 72 of its lines exceed 120 columns, and the
widest is 173.

## Line counts (plain `wc -l`, `make loc`)

| File | Lines | Widest line | Lines > 120 cols |
| --- | ---: | ---: | ---: |
| `hal/include/cfx_hal.h` (public ABI) | 150 | 100 | 0 |
| `hal/common/hal_internal.h` (driver contract) | 109 | 100 | 0 |
| `hal/common/hal_common.c` (shared core) | 396 | 122 | 1 |
| `hal/metal4/hal_metal.m` (Metal 4 driver) | **499** | 131 | 11 |
| `hal/vulkan13/hal_vulkan.c` (Vulkan 1.3 driver) | **589** | 173 | 72 |
| `src/hal/gpu_hal.clvr` (CleverLang wrapper) | 341 | 166 | 10 |
| **Total HAL + wrapper** | **2084** | | |

Support files: `tests/test_hal.c` 487, `tests/clever_link.c` 13, `tests/abi_check.py` 27,
`Makefile` 127, `shaders/` 113 (`hal_probe.metal` 44, `hal_probe.comp` 38,
`hal_raster.clvr` 13, two reflection JSONs 18).

For scale, the runtime this HAL is meant to replace is `runtime/` at 11,399 lines in total,
including `cleverfx_rt.m` at 1,374. Nothing in `runtime/` was changed or deleted, and the
renderer is not yet ported onto the HAL; that is the next lane's job.

`hal_common.c` holds everything the two drivers share:
- handle kinds and the live-object count
- thread-local errors
- the reflection JSON parser and entry selection (json-c)
- bind validation (kind, `minBindingSize`, 256-byte offsets)
- buffer read/write range checks and texture byte-count checks
- BLAS/TLAS argument checks and `cfx_instance` decoding
- workgroup rounding
- OIDN `dlopen` and the filter
- the ffmpeg pipe encoder

Each driver contains only API calls.

## API (`hal/include/cfx_hal.h`)

All handles are `uint64_t`. Strings and byte arrays are passed as `(const uint8_t *, uint64_t
len)`, which matches CleverLang's `&Bytes` ABI exactly. A function that fails returns 0 or
false, and `cfx_hal_last_error` then describes the failure.

| Group | Function | Metal 4 | Vulkan 1.3 | CleverLang (`gpu_hal.clvr`) |
| --- | --- | --- | --- | --- |
| Lifecycle | `cfx_hal_init(backend)` | system default device, queue, linear-clamp sampler | instance + portability enum, device pick (`CFX_VK_DEVICE`, discrete > integrated > CPU), 1.3 + push descriptor + dynamic rendering, ray extensions when present | `GpuDevice.init` |
| | `cfx_hal_shutdown(dev)` | ✓ | wait idle, destroy | `shutdown` |
| | `cfx_hal_info(dev, key)` | BACKEND, RAY_QUERY, MOTION, METALFX, SOFTWARE, MAX_BUFFER, LAST_GPU_NS, LIVE_OBJECTS | same; MOTION and METALFX are 0 | `info` |
| | `cfx_hal_describe(dev, out, cap)` | `metal\|name\|Metal 4 family` | `vulkan\|name\|Vulkan x.y.z driver` | `describe` |
| | `cfx_hal_last_error(out, cap)` | thread-local | thread-local | `lastError` |
| | `cfx_hal_release(handle)` | any handle | any handle | `release` |
| Buffers | `cfx_hal_buffer_create/destroy` | shared storage | host-visible, coherent (+ device address when ray) | `bufferCreate/Destroy` |
| | `cfx_hal_buffer_map` | `contents` | persistent map | not bound: a raw pointer has no CleverLang type |
| | `cfx_hal_buffer_write/read(buf, off, ptr, len)` | memcpy, range-checked | same | `bufferWrite/Read` |
| Textures | `cfx_hal_tex_create(dev, w, h, d, fmt, usage)` | private 2D or 3D (`d > 1`) | image + view, kept in `GENERAL` | `texCreate` |
| | `cfx_hal_tex_upload/download(tex, ptr, len)` | staging buffer + blit | staging buffer + copy | `texUpload/Download` |
| | `cfx_hal_tex_destroy` | ✓ | ✓ | `texDestroy` |
| HW-RT | `cfx_hal_blas_build(cmd, v, n, stride, idx, tris, flags)` | triangle descriptor, `CFX_BLAS_REFIT` | opaque triangles, ALLOW_UPDATE | `GpuEncoder.blasBuild` |
| | `cfx_hal_blas_refit(cmd, blas)` | in-place `refitAccelerationStructure` | UPDATE mode, src = dst | `blasRefit` |
| | `cfx_hal_tlas_build(cmd, records, bytes, flags)` | UserID descriptors, or with `CFX_TLAS_MOTION` motion descriptors + 2-key packed 4x3 transforms | `instanceCustomIndex = user_id & 0xffffff`; key0 only | `tlasBuild` |
| Pipelines | `cfx_hal_pipeline_load(dev, bin, len, json, json_len, entry, entry_len)` | metallib (`MTLB`) or MSL source, Metal 4.0 | SPIR-V, push-descriptor set layout built from the reflection | `pipelineLoad` |
| | `cfx_hal_bind(pipe, name, name_len, res, off)` | binding n → `[[buffer/texture(n)]]` | binding n → descriptor n | `bind` |
| | `cfx_hal_workgroup(pipe, axis)` | reflected | reflected | `workgroup` |
| Execution | `cfx_hal_cmd_begin(dev)` | command buffer | command buffer + full barrier + timestamp | `begin` |
| | `cfx_hal_dispatch(cmd, pipe, x, y, z)` (invocations) | compute encoder, `useResource` on BLASes | push descriptors + dispatch | `dispatch` |
| | `cfx_hal_render_pass(cmd, pipe, color, verts, clear)` | lazy render pipeline per format | dynamic rendering | `renderPass` |
| | `cfx_hal_barrier(cmd)` | `memoryBarrierWithScope` | memory barrier | `barrier` |
| | `cfx_hal_submit_wait(cmd)` | commit, wait, GPU ns | host barrier, fence, timestamps | `submitWait` |
| Post | `cfx_hal_upscale(cmd, src, dst)` | MetalFX spatial scaler (cached) | returns false | `upscale` |
| | `cfx_hal_oidn_denoise(dev, c, a, n, out, w, h, q)` | OIDN Metal device over shared `MTLBuffer`s | OIDN CPU device over mapped memory | `denoise` |
| Delivery | `cfx_hal_video_open/write_frame/close` | AVAssetWriter H.264/HEVC (VideoToolbox), or the ffmpeg pipe with `CFX_VIDEO_FFMPEG` | ffmpeg pipe (`h264_videotoolbox` on Apple, `libx264` elsewhere) | `videoOpen/WriteFrame/Close` |

## CleverLang wrapper: `src/hal/gpu_hal.clvr`

The wrapper has these parts:
- **Two capabilities.** `GpuDevice` covers resources, pipelines, post and delivery. `GpuEncoder`
  covers command recording. Each is an `@symbol("cfx_hal_…") extern fun` over the exact C ABI,
  with `models` reference models (`HalModel`, `EncoderModel`) for model mode.
- **Typed handles.** `Gpu`, `GpuBuffer`, `GpuTexture`, `GpuBlas`, `GpuTlas`, `GpuPipeline` and
  `GpuCommands` are plain data; only the capabilities can act on them.
- **Wrappers.** They include `gpuVolume`, `gpuUploadCfxvFrame` and `gpuWriteInstance`.
  `gpuUploadCfxvFrame` validates the CFXV0001 header (magic, version, f16-density-only, grid
  equals texture) before uploading frame *f*. `gpuWriteInstance` writes the 112-byte
  `cfx_instance` record.
- **Frame-graph integration.** This imports `clevergpu`, i.e.
  `clever-world/packages/clever-gpu/src/frame_graph.clvr`. `gpuTransientHeap` allocates one HAL
  buffer of `plan.heapBytes`, the aliased size, not the sum. `gpuBindTransient` binds a
  transient at its `plan.offset`. `planHalAligned` requires each offset to be a multiple of 256,
  the HAL bind alignment. `gpuEncodeGraph` records the surviving passes in `plan.order`, with a
  barrier between passes; culled passes never reach the GPU. **Coverage:** on real hardware,
  `gpuHalSmoke` exercises `compile` → `gpuTransientHeap`. `gpuBindTransient` and
  `gpuEncodeGraph` are **type-checked only**: they need real pipelines, and the smoke test
  loads none.
- **`clever.toml`** gains `[deps] clevergpu = { path = "/Users/…/clever-world/packages/clever-gpu" }`.
  The path is absolute so that the main checkout and the lane worktrees resolve it the same way.
  No `clever.lock` was produced.
- **`./cleverfx check`** now includes `src/hal/gpu_hal.clvr`.

Verification:
- `./cleverfx check` with the default `CLEVER_BIN` (gpu-reg-lean) passes all 12 files.
  `src/hal/gpu_hal.clvr` reports `ok: 355 functions, 82 laws`. The 11 pre-existing files have the
  same counts as the baseline taken before `clever.toml` changed.
- `./cleverfx build`, which runs `clever build engine` and the Metal kernels, still succeeds
  with the new dependency (exit 0) and leaves the tree clean. `engine/` is its own package.
- The file's four laws each pass `clever test src/hal/gpu_hal.clvr --law <name> --n 1000`:
  - `cfxvFrameIsTwoBytesPerVoxel` (1169 inputs)
  - `bufferLifecycleBalances` (1188): the device model's handle accounting
  - `bindNeedsAlignedOffset` (1188): bind accepts exactly the 256-byte-aligned offsets
  - `encoderCountsAndCloses` (1169): the encoder model counts dispatches, and submit closes
    the command buffer

  A deliberately false law added temporarily was reported `FAIL … k = 1`.
  - An unfiltered `clever test src/hal/gpu_hal.clvr` also runs every law imported from std and
    clevergpu. It took well over 10 minutes on the loaded machine and reported
    `80 laws: 80 ok, 0 failed`. That run checked the earlier version of the file (two HAL laws),
    not the current one (82 laws); the three model laws added since were run individually
    as shown above.
- `make test-clever` does three things:
  - Compiles the wrapper with `clever c --caps=host`.
  - Runs `tests/abi_check.py`, which compares every extern prototype `clever` emits with
    `cfx_hal.h`: **30 prototypes match, 0 mismatches**. `cfx_hal.h` declares 31 functions; the
    only one not bound is `cfx_hal_buffer_map`. A negative test with one parameter changed
    from `uint64_t` to `uint32_t` is reported as `MISMATCH` and exits 1.
  - Links the generated C with `libcfx_hal_metal.a` and with `libcfx_hal_vulkan.a`, then runs the
    exported `gpuHalSmoke`. That function:
    1. round-trips a 1 KiB buffer
    2. uploads frame 1 of a two-frame 4×4×4 CFXV0001 archive into a 3D R16F volume and reads it
       back byte for byte
    3. checks that out-of-range frame 2 is rejected
    4. compiles a two-pass frame graph and allocates its aliased heap
    5. checks that the live-handle count returns to its baseline

  Results: `gpuHalSmoke(backend=1) = 0 (ok)` on Metal, and `gpuHalSmoke(backend=2) = 0 (ok)` on
  Vulkan through Lavapipe.

## Hardware and driver results

`make clean && make test-metal && make test-vulkan` runs from a clean tree. The test is one
source file for both backends, `tests/test_hal.c`, and its binaries are built at
`hal/tests/test_hal_metal` and `hal/tests/test_hal_vulkan`. The logs are in `hal/results/`, and
the probe images are `hal/results/hal_metal.png` and `hal/results/hal_lavapipe.png`. The two
images are visually identical: four coloured boxes, a fog volume and a sky gradient.

What the test does:
1. **Buffers.** A 4 KiB round trip; an out-of-range write is rejected.
2. **Ray query, compiler-emitted.** `hwrt_shadow_query.clvr` is compiled by `clever` with
   `--emit-reflection` and loaded through that reflection. Two BLASes and a TLAS (user ids
   27/42) give 64 lanes, checked exactly for hit distance, instance, primitive and barycentrics.
   The BLAS vertices are then moved, the BLAS is **refit in place**, the TLAS is rebuilt, and
   the new distance 3 is checked.
3. **Probe: motion TLAS, user ids, 3D f16 volume.**
   - A 32³ R16F volume round trip is bit exact.
   - Four indexed BLAS boxes are hit by a 512² orthographic ray query. Each user id 100..103
     covers exactly 9216 px, with 225280 misses, at shutter 0 and at shutter 1, where instance 0
     moves +1.5 m (Metal).
   - The ray-marched volume transmittance is compared with a CPU trilinear reference
     (limit 5e-3).
4. **Render pass.** A CleverLang `@vertex fullscreen` / `@fragment tinted` pair is
   compiler-emitted and draws a 64×64 RGBA8 target, which must equal texture × tint at every
   pixel.
5. **Post.**
   - MetalFX 128→256 on a linear ramp, error < 0.03.
   - OIDN RT on a noisy 512² image, where MSE must fall by more than 4×.
   - 24 frames to `.mp4`.
6. **Teardown.** Exactly one live handle, the device, remains before shutdown.

### Metal 4: Apple M5 Max (`device: metal|Apple M5 Max|Metal 4 family`) — PASSED, 0 failures

Capabilities: `ray_query=1 motion=1 metalfx=1 software=0 max_buffer=28753 MB`.

| Check | Result |
| --- | --- |
| Shadow query, initial / after in-place refit | 64/64 lanes / 64/64 lanes |
| 32³ R16F upload/download | bit exact |
| User-id coverage, shutter 0 and 1 | 9216 × 4 px, 225280 misses; instance 0 moved +1.5 m at shutter 1 |
| Transmittance vs CPU reference | max abs error 6.41e-05 over 262144 px; miss colour 4.32e-05 |
| Render pass | max error 0 codes |
| MetalFX spatial 128→256 | max interior error 0.0117 |
| OIDN RT 512² | MSE 7.50e-03 → 6.68e-05 |
| Video (VideoToolbox H.264, 24 frames 512²) | about 356 KB `.mp4` |
| 512² motion-ray-query + volume dispatch | 0.399 ms GPU / 1.53 ms wall (saved log); 0.142 ms GPU / 7.66 ms wall in an earlier, unlogged run before the common-code refactor |
| OIDN warm / first call | 1451 ms / 1699 ms (saved log); 209 ms / about 3.5 s in that earlier, unlogged run |

The final runs happened while other lanes loaded the machine; `uptime` showed a load average of
183. The timings in the saved logs are therefore contended. The correctness results were the
same in every run.

### Vulkan 1.3 on this Mac (four ICDs, through the Android-emulator loader and ICDs)

| ICD | Device / driver | Result |
| --- | --- | --- |
| **Lavapipe** (`lvp_icd.json`) | llvmpipe (LLVM 21.1.8, 128 bits), Vulkan 1.4.363, Mesa 26.3.0-devel; `ray_query=1 motion=0 software=1` | **PASSED, 0 failures; run under `VK_LAYER_KHRONOS_validation` with 0 validation messages.** Shadow query 64/64 before and after refit. Volume bit exact. Ids 9216 × 4 / 225280 misses at both shutters, with instance 0 at key0 (no Vulkan motion). Transmittance error 1.79e-07. Render pass error 0. MetalFX skipped. OIDN on CPU: MSE 7.50e-03 → 6.96e-05. Video 393 KB. Dispatch 14–40 ms GPU (CPU rasteriser, load-dependent). |
| **KosmicKrisp** (`libkosmickrisp_icd.json`) | Apple M5 Max, Vulkan 1.4.363, KosmicKrisp Mesa 26.3.0-devel; `ray_query=0` | Exit 77: ray stages skipped because the driver exposes no ray queries. Buffers, the 3D volume (bit exact), render pass (error 0), OIDN (MSE 7.31e-03 → 1.10e-04 on the synthetic image) and video all pass, and 1 live handle remains. |
| **MoltenVK 1.4.0** (`MoltenVK_icd.json`) | Apple M5 Max, Vulkan 1.3.323; `ray_query=0` | Exit 77, with the same results as KosmicKrisp. |
| **SwiftShader** (`vk_swiftshader_icd.json`) | SwiftShader Device (LLVM 10.0.0) | **Rejected at init:** `SwiftShader Device (LLVM 10.0.0) lacks VK_KHR_push_descriptor`. It has no ray queries either. Supporting it would need a descriptor-pool fallback, which I judged not worth the lines. |

Reproduce with `make test-vulkan VK_ICD=<path to icd.json>`. On macOS the default ICD is the
emulator's Lavapipe. Validation needs `VK_LAYER_PATH=$E/layers
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`, where `$E` is
`~/Library/Android/sdk/emulator/lib64/vulkan`.

Without hardware ray queries under Vulkan (an NVIDIA or AMD GPU), the full Vulkan ray path has
been exercised only on Lavapipe. **No Linux or Windows host was available, so neither was run.**
- Linux: the build uses `-std=gnu11` so that glibc exposes `popen` and `clock_gettime`, and links
  `-lvulkan -ldl`. It has not been built there.
- Windows: not supported as written. There is no `dlfcn.h` or `popen`, and OIDN loading and the
  ffmpeg pipe would need Win32 equivalents.

## Deviations from the contract and brief

1. **Vulkan driver over budget** (589 lines against ~500), as stated above.
2. **The ABI has 31 functions, not ~20.**
   - Added functions:
     - `describe`, `last_error`, `release`: errors and diagnostics.
     - `buffer_write/read`: so CleverLang, which cannot hold a pointer, can move bytes.
     - `tex_download`: verification and readback.
     - `bind` and `workgroup`: name-based, reflection-driven binding.
     - `upscale`: MetalFX.
   - Changed signatures:
     - `cfx_hal_info` takes `(dev, key)`, not `(dev)`.
     - `cfx_hal_pipeline_load` takes `dev`, the JSON length and an entry selector: the reflection
       can describe several entry points, and lengths match `&Bytes`.
     - `tex_upload` takes a length.
     - `video_open` takes a path and length plus flags.
3. **Metal uses the classic queue API** (`MTLCommandQueue` and compute/render encoders) with
   shaders compiled to the **Metal 4.0 language** (`-std=metal4.0`, `MTLLanguageVersion4_0`). It
   does not use `MTL4CommandQueue` or argument tables. This matches the existing runtime and
   keeps residency implicit (`useResource`). Capability reporting says "Metal 4 family".
4. **Vulkan has no instance motion.** A `CFX_TLAS_MOTION` TLAS is built from key0, and
   `CFX_INFO_MOTION` reports 0. Cross-vendor Vulkan 1.3 ray queries have no motion instances.
5. **The probe kernel is hand-written** (`hal_probe.metal` and `hal_probe.comp`), with
   reflection JSON hand-authored in the compiler's schema. The `clever` compiler has no
   `Texture3D`, motion intersector or user-instance-id intrinsic. The shadow-query compute
   kernel and the raster vertex/fragment pair are compiler-emitted, with compiler reflection.
6. **There is an offline SPIR-V layout fix.** `clever spirv` output triggers
   `VUID-StandaloneSpirv-None-10684` (Offset decorations on a function-local struct): two
   validation errors on Lavapipe. The Makefile pipes `.spv` through clever-vulkan-rt's
   `build/spirv-layout`, which can be overridden with `SPIRV_LAYOUT`. With the fix, validation
   reports 0 messages. The compiler should eventually fix this itself.
7. **New link dependency: json-c**, used for reflection parsing in `hal_common.c` (found through
   `pkg-config`).
8. **OIDN is loaded with `dlopen`** at the first denoise, so there is no link dependency. The
   library is taken from `$OIDN_LIB`, the Blender bundle, Homebrew or `.so`/`.dll` names. The
   Vulkan driver uses OIDN's CPU device.
9. **`runtime/` is left in place.** The HAL sits beside it and the renderer has not been ported.
10. **The frame graph's transient textures are realised as byte ranges** in one aliased HAL
    buffer, bound through `bind(…, offset)`. Aliasing true textures would need heap-placed
    textures, which the HAL does not expose.

## Layout

```
hal/include/cfx_hal.h        public C ABI
hal/common/hal_internal.h    driver contract (base structs, hooks)
hal/common/hal_common.c      shared core (reflection, validation, OIDN, ffmpeg)
hal/metal4/hal_metal.m       Metal 4 driver          -> build/libcfx_hal_metal.a
hal/vulkan13/hal_vulkan.c    Vulkan 1.3 driver       -> build/libcfx_hal_vulkan.a
hal/shaders/                 probe kernel (MSL + GLSL), reflections, CleverLang raster fixture
hal/tests/test_hal.c         backend-neutral hardware test -> tests/test_hal_{metal,vulkan}
hal/tests/clever_link.c      runs gpu_hal.clvr's gpuHalSmoke linked against an archive
hal/tests/abi_check.py       clever-emitted extern prototypes vs cfx_hal.h
hal/results/                 logs and probe PNGs from the runs above
src/hal/gpu_hal.clvr         CleverLang GpuDevice / GpuEncoder + frame-graph integration
```

Make targets: `metal`, `vulkan`, `test-metal`, `test-vulkan` (`VK_ICD=`), `test-clever`, `loc`
and `clean`. They use these environment variables:

| Variable | Purpose |
| --- | --- |
| `CLEVER` | the gpu-reg-lean compiler |
| `CLEVER_STAGES` | the gpu-graphics-stages compiler, for MSL/SPIR-V with reflection |
| `VK_SDK` | Vulkan headers |
| `VK_LOADER` | Vulkan loader |
| `SPIRV_LAYOUT` | SPIR-V layout-fix tool |
| `OIDN_LIB` | OIDN library path |
| `FFMPEG` | ffmpeg binary |
