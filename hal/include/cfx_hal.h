/* cfx_hal.h: the CleverFX v3 thin GPU hardware abstraction layer (contract section 2).
 *
 * One C ABI, two drivers: hal/metal4/hal_metal.m (Apple Silicon Metal, HW ray tracing) and
 * hal/vulkan13/hal_vulkan.c (Vulkan 1.3 + VK_KHR_ray_query + VK_KHR_acceleration_structure).
 *
 * ABI rules, chosen so CleverLang `extern fun` declarations bind to these symbols directly:
 *  - Every object is an opaque uint64_t handle; 0 means "none" or failure.
 *  - Strings and byte arrays are (const uint8_t *ptr, uint64_t len) pairs, the C form of a
 *    CleverLang `&Bytes` parameter. Strings need no NUL terminator.
 *  - Functions that can fail return 0 / false. cfx_hal_last_error() then describes the failure
 *    for the calling thread.
 *  - Buffers are host-visible (unified memory on Apple Silicon, HOST_VISIBLE|COHERENT on
 *    Vulkan). Textures and acceleration structures are GPU-private.
 *  - Pipelines come from compiler output only: a .metallib or .spv plus the reflection JSON that
 *    `clever metal --msl --emit-reflection` / `clever spirv --emit-reflection` write. Resources
 *    are bound by shader parameter name; binding indices and kinds come from the reflection.
 *  - Bindings are snapshotted when a dispatch or render pass is recorded, so a pipeline may be
 *    rebound and dispatched again within one command buffer on both backends.
 *  - Within a command buffer, call cfx_hal_barrier() between a write and a dependent read.
 *    Acceleration-structure builds carry their own barriers.
 *  - Objects recorded into a command buffer must stay alive until cfx_hal_submit_wait()
 *    returns. Scratch memory created by the HAL is freed by cfx_hal_submit_wait().
 */
#ifndef CFX_HAL_H
#define CFX_HAL_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t cfx_dev, cfx_buf, cfx_tex, cfx_blas, cfx_tlas, cfx_pipe, cfx_cmd, cfx_video;

enum { CFX_BACKEND_AUTO = 0, CFX_BACKEND_METAL = 1, CFX_BACKEND_VULKAN = 2 };

enum { /* cfx_hal_info keys */
  CFX_INFO_BACKEND = 1,      /* CFX_BACKEND_METAL or CFX_BACKEND_VULKAN */
  CFX_INFO_RAY_QUERY = 2,    /* 1 when acceleration structures and ray queries work */
  CFX_INFO_MOTION = 3,       /* 1 when TLAS instance motion (two keys) is traced natively */
  CFX_INFO_METALFX = 4,      /* 1 when cfx_hal_upscale is hardware accelerated */
  CFX_INFO_SOFTWARE = 5,     /* 1 for CPU implementations (Lavapipe, SwiftShader) */
  CFX_INFO_MAX_BUFFER = 6,   /* largest buffer in bytes */
  CFX_INFO_LAST_GPU_NS = 7,  /* GPU execution time of the last cfx_hal_submit_wait */
  CFX_INFO_LIVE_OBJECTS = 8, /* handles not yet destroyed (leak check) */
};

enum { /* texture formats */
  CFX_FMT_RGBA8 = 1,   /* unorm, 4 bytes */
  CFX_FMT_RGBA16F = 2, /* 8 bytes */
  CFX_FMT_RGBA32F = 3, /* 16 bytes */
  CFX_FMT_R16F = 4,    /* 2 bytes: the CFXV0001 volume density format */
  CFX_FMT_R32F = 5,    /* 4 bytes */
};
enum { CFX_TEX_SAMPLED = 1, CFX_TEX_RENDER = 2, CFX_TEX_STORAGE = 4 };

enum { CFX_BLAS_REFIT = 1 };  /* blas flags: keep geometry so cfx_hal_blas_refit works */
enum { CFX_TLAS_MOTION = 1 }; /* tlas flags: use both transform keys (shutter 0..1) */

/* TLAS instance record, 112 bytes, little-endian. Transforms are row-major 3x4 object-to-world
 * matrices (like VkTransformMatrixKHR). key1 is the transform at shutter time 1 and is used only
 * with CFX_TLAS_MOTION. user_id reaches shaders as the user instance id (Metal) or the
 * instance custom index (Vulkan, low 24 bits). */
typedef struct {
  cfx_blas blas;
  uint32_t user_id;
  uint32_t mask; /* low 8 bits are the visibility mask; 0 means 0xff */
  float key0[12];
  float key1[12];
} cfx_instance;

/* ---- lifecycle ---- */
cfx_dev cfx_hal_init(uint32_t backend);
void cfx_hal_shutdown(cfx_dev dev);
uint64_t cfx_hal_info(cfx_dev dev, uint32_t key);
/* Writes "backend|device name|driver" (at most cap bytes, not terminated); returns the length. */
uint64_t cfx_hal_describe(cfx_dev dev, uint8_t *out, uint64_t cap);
uint64_t cfx_hal_last_error(uint8_t *out, uint64_t cap);
/* Destroys any handle (buffer, texture, BLAS, TLAS, pipeline, unsubmitted command buffer). */
void cfx_hal_release(uint64_t handle);

/* ---- buffers ---- */
cfx_buf cfx_hal_buffer_create(cfx_dev dev, uint64_t bytes);
/* Memory only the GPU reaches: VRAM on a discrete card, private on Apple Silicon. Render state and
 * static geometry belong here; fill and read it with cfx_hal_copy. Map, write and read fail. */
cfx_buf cfx_hal_buffer_create_gpu(cfx_dev dev, uint64_t bytes);
void cfx_hal_buffer_destroy(cfx_buf buf);
void *cfx_hal_buffer_map(cfx_buf buf); /* persistent host pointer, valid until destroy */
bool cfx_hal_buffer_write(cfx_buf buf, uint64_t offset, const uint8_t *src, uint64_t len);
bool cfx_hal_buffer_read(cfx_buf buf, uint64_t offset, uint8_t *dst, uint64_t len);

/* ---- textures (2D when depth == 1, 3D volume when depth > 1) ---- */
cfx_tex cfx_hal_tex_create(cfx_dev dev, uint32_t width, uint32_t height, uint32_t depth,
                           uint32_t format, uint32_t usage);
/* Whole-texture copies of tightly packed texels; len must equal w*h*d*texel_bytes. */
bool cfx_hal_tex_upload(cfx_tex tex, const uint8_t *src, uint64_t len);
bool cfx_hal_tex_download(cfx_tex tex, uint8_t *dst, uint64_t len);
void cfx_hal_tex_destroy(cfx_tex tex);

/* ---- hardware ray tracing ---- */
/* Triangles: float3 positions at `stride` bytes (>= 12); indices are uint32 triples, or
 * 0 for a non-indexed triangle list. The vertex and index buffers must outlive a refittable
 * BLAS. The structure is built when `cmd` executes. */
cfx_blas cfx_hal_blas_build(cfx_cmd cmd, cfx_buf vertices, uint32_t vertex_count,
                            uint32_t stride, cfx_buf indices, uint32_t triangle_count,
                            uint32_t flags);
/* Refits in place after the vertex buffer contents changed (same topology). */
bool cfx_hal_blas_refit(cfx_cmd cmd, cfx_blas blas);
/* `instances` holds bytes / 112 cfx_instance records. */
cfx_tlas cfx_hal_tlas_build(cfx_cmd cmd, const uint8_t *instances, uint64_t bytes,
                            uint32_t flags);

/* ---- pipelines ---- */
/* `entry` selects a compute entry by CleverLang source name, or "vertex+fragment" for a graphics
 * pipeline. An empty entry selects the only compute entry, or the only vertex/fragment pair. */
cfx_pipe cfx_hal_pipeline_load(cfx_dev dev, const uint8_t *binary, uint64_t len,
                               const uint8_t *reflection_json, uint64_t json_len,
                               const uint8_t *entry, uint64_t entry_len);
/* The same for a compute entry, compiled for fixed values: constants[i] sets `@specialize(i)`, so the
 * driver removes what the values rule out. Constants past `count` keep their default (all ones). */
cfx_pipe cfx_hal_pipeline_specialize(cfx_dev dev, const uint8_t *binary, uint64_t len,
                                     const uint8_t *reflection_json, uint64_t json_len,
                                     const uint8_t *entry, uint64_t entry_len,
                                     const uint32_t *constants, uint32_t count);
/* Binds a buffer (at byte offset), texture or TLAS to the shader parameter `name`. Samplers in
 * the reflection are bound automatically to a linear clamp-to-edge sampler. */
bool cfx_hal_bind(cfx_pipe pipe, const uint8_t *name, uint64_t name_len, uint64_t resource,
                  uint64_t offset);
/* Reflected workgroup size along axis 0..2 (compute pipelines). */
uint32_t cfx_hal_workgroup(cfx_pipe pipe, uint32_t axis);

/* ---- execution ---- */
cfx_cmd cfx_hal_cmd_begin(cfx_dev dev);
/* x, y, z count invocations; the HAL rounds up to whole workgroups. */
bool cfx_hal_dispatch(cfx_cmd cmd, cfx_pipe pipe, uint32_t x, uint32_t y, uint32_t z);
/* Workgroup counts are three uint32 at `offset` (a multiple of 4) of `args`, read on the GPU. */
bool cfx_hal_dispatch_indirect(cfx_cmd cmd, cfx_pipe pipe, cfx_buf args, uint64_t offset);
/* Offsets and size are multiples of 4. Needs cfx_hal_barrier() around it like a dispatch. */
bool cfx_hal_copy(cfx_cmd cmd, cfx_buf src, uint64_t src_offset, cfx_buf dst, uint64_t dst_offset, uint64_t bytes);
/* Clears `color` to clear_rgba8 (0xAABBGGRR) and draws vertex_count vertices, no vertex buffers. */
bool cfx_hal_render_pass(cfx_cmd cmd, cfx_pipe pipe, cfx_tex color, uint32_t vertex_count,
                         uint32_t clear_rgba8);
void cfx_hal_barrier(cfx_cmd cmd);
bool cfx_hal_submit_wait(cfx_cmd cmd); /* always consumes cmd */

/* ---- post and delivery ---- */
/* MetalFX spatial upscale of src into a larger dst. Returns false where unsupported. */
bool cfx_hal_upscale(cfx_cmd cmd, cfx_tex src, cfx_tex dst);
/* OIDN "RT" filter over float4 pixels (16-byte stride). albedo/normal may be 0.
 * quality: 0 default, 1 fast, 2 balanced, 3 high. Library: $OIDN_LIB or the bundled paths. */
bool cfx_hal_oidn_denoise(cfx_dev dev, cfx_buf color, cfx_buf albedo, cfx_buf normal,
                          cfx_buf out, uint32_t width, uint32_t height, uint32_t quality);
/* H.264 .mp4 from RGBA8 frames. macOS: VideoToolbox through AVAssetWriter. Elsewhere, or with
 * CFX_VIDEO_FFMPEG: an ffmpeg pipe ($FFMPEG, default "ffmpeg"). */
enum { CFX_VIDEO_FFMPEG = 1, CFX_VIDEO_HEVC = 2 };
cfx_video cfx_hal_video_open(cfx_dev dev, const uint8_t *path, uint64_t path_len,
                             uint32_t width, uint32_t height, uint32_t fps, uint32_t flags);
bool cfx_hal_video_write_frame(cfx_video video, cfx_buf rgba8);
bool cfx_hal_video_close(cfx_video video);

#ifdef __cplusplus
}
#endif
#endif
