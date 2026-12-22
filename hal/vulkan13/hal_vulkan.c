/* hal_vulkan.c: the Vulkan 1.3 driver of cfx_hal.h (Linux/Windows NVIDIA and AMD, and Mesa
 * Lavapipe / SwiftShader for CPU testing). Device selection and ray-query enablement follow
 * clever-world/packages/clever-vulkan-rt. Design choices that keep it thin:
 *  - VK_KHR_push_descriptor: bindings are pushed when a dispatch or draw is recorded, so the
 *    HAL's "snapshot at record time" rule needs no descriptor pools.
 *  - Images live in VK_IMAGE_LAYOUT_GENERAL from creation to destruction.
 *  - Each command buffer begins with a full memory barrier and ends with one that includes the
 *    host, so work across submissions and host readback needs no extra tracking.
 *  - Ray queries have no instance motion: CFX_TLAS_MOTION builds key0 and CFX_INFO_MOTION is 0. */
#include "hal_internal.h"
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

typedef struct {
  DevBase b;
  VkInstance inst;
  VkPhysicalDevice phys;
  VkDevice dev;
  VkQueue queue;
  VkCommandPool pool;
  VkSampler sampler;
  VkQueryPool stamps;
  VkPhysicalDeviceProperties props;
  VkPhysicalDeviceMemoryProperties mem;
  char driver[VK_MAX_DRIVER_INFO_SIZE + VK_MAX_DRIVER_NAME_SIZE + 2];
  VkDeviceSize max_buffer, scratch_align;
  bool ray;
  PFN_vkCmdPushDescriptorSetKHR push;
  PFN_vkGetAccelerationStructureBuildSizesKHR as_sizes;
  PFN_vkCreateAccelerationStructureKHR as_create;
  PFN_vkDestroyAccelerationStructureKHR as_destroy;
  PFN_vkCmdBuildAccelerationStructuresKHR as_build;
  PFN_vkGetAccelerationStructureDeviceAddressKHR as_addr;
} VDev;
typedef struct { BufBase b; VkBuffer buf; VkDeviceMemory mem; VkDeviceAddress addr; } VBuf;
typedef struct { TexBase b; VkImage img; VkImageView view; VkDeviceMemory mem; VkFormat fmt; } VTex;
typedef struct {
  Obj o;
  VDev *dev;
  VkAccelerationStructureKHR as;
  VBuf *store;
  VkDeviceAddress addr;
  VkAccelerationStructureGeometryKHR geom; /* kept for refit */
  uint32_t prims;
  bool refit;
} VAccel;
typedef struct {
  PipeBase b;
  VkShaderModule module;
  VkDescriptorSetLayout set;
  VkPipelineLayout layout;
  VkPipeline pipe;
  VkFormat render_format;
} VPipe;
typedef struct {
  Obj o;
  VDev *dev;
  VkCommandBuffer cb;
  VBuf **trash; /* scratch and instance buffers freed after the submission */
  uint32_t ntrash;
} VCmd;

#define VK(call) do { VkResult r_ = (call); if (r_) return cfx_fail("%s failed (%d)", #call, r_), 0; } while (0)

/* ---- device ---- */
static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
  for (uint32_t i = 0; i < n; i++)
    if (!strcmp(e[i].extensionName, name)) return true;
  return false;
}
static bool open_device(VDev *d) {
  uint32_t n = 0;
  vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
  VkExtensionProperties *ext = calloc(n + 1, sizeof *ext);
  vkEnumerateInstanceExtensionProperties(NULL, &n, ext);
  bool portable = has_ext(ext, n, "VK_KHR_portability_enumeration");
  free(ext);
  const char *pe = "VK_KHR_portability_enumeration";
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "cleverfx-hal", .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
      .flags = portable ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0, .enabledExtensionCount = portable, .ppEnabledExtensionNames = &pe};
  VK(vkCreateInstance(&ici, NULL, &d->inst));
  VkPhysicalDevice list[16];
  n = 16;
  vkEnumeratePhysicalDevices(d->inst, &n, list);
  const char *want = getenv("CFX_VK_DEVICE");
  int best = -1;
  uint32_t family = 0;
  for (uint32_t i = 0; i < n; i++) { /* prefer discrete, then integrated, then CPU */
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(list[i], &p);
    if (p.apiVersion < VK_API_VERSION_1_3 || (want && !strstr(p.deviceName, want))) continue;
    VkQueueFamilyProperties q[16];
    uint32_t nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(list[i], &nq, q);
    int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
    for (uint32_t j = 0; j < nq && score > best; j++)
      if ((q[j].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
        d->phys = list[i], d->props = p, family = j, best = score;
  }
  if (!d->phys) return cfx_fail("no Vulkan 1.3 graphics+compute device%s%s", want ? " matching " : "", want ? want : "");
  vkGetPhysicalDeviceMemoryProperties(d->phys, &d->mem);
  VkPhysicalDeviceDriverProperties drv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
  VkPhysicalDeviceVulkan13Properties p13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, &drv};
  VkPhysicalDeviceAccelerationStructurePropertiesKHR asp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR, &p13};
  VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &asp};
  vkGetPhysicalDeviceProperties2(d->phys, &p2);
  snprintf(d->driver, sizeof d->driver, "%s %s", drv.driverName, drv.driverInfo);
  d->max_buffer = p13.maxBufferSize;
  d->scratch_align = asp.minAccelerationStructureScratchOffsetAlignment ? asp.minAccelerationStructureScratchOffsetAlignment : 256;
  vkEnumerateDeviceExtensionProperties(d->phys, NULL, &n, NULL);
  ext = calloc(n + 1, sizeof *ext);
  vkEnumerateDeviceExtensionProperties(d->phys, NULL, &n, ext);
  const char *names[6] = {"VK_KHR_push_descriptor"}, *ray_ext[3] = {"VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations"};
  uint32_t ne = 1;
  bool push = has_ext(ext, n, names[0]), ray = has_ext(ext, n, ray_ext[0]) && has_ext(ext, n, ray_ext[1]) && has_ext(ext, n, ray_ext[2]);
  if (has_ext(ext, n, "VK_KHR_portability_subset")) names[ne++] = "VK_KHR_portability_subset";
  free(ext);
  if (!push) return cfx_fail("%s lacks VK_KHR_push_descriptor", d->props.deviceName);
  VkPhysicalDeviceRayQueryFeaturesKHR rq = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR asf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rq};
  VkPhysicalDeviceVulkan13Features v13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, ray ? &asf : NULL};
  VkPhysicalDeviceVulkan12Features v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12};
  vkGetPhysicalDeviceFeatures2(d->phys, &f2);
  d->ray = ray && rq.rayQuery && asf.accelerationStructure && v12.bufferDeviceAddress;
  if (!v13.dynamicRendering) return cfx_fail("%s lacks dynamic rendering", d->props.deviceName);
  for (int i = 0; d->ray && i < 3; i++) names[ne++] = ray_ext[i];
  VkPhysicalDeviceRayQueryFeaturesKHR rq_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, .rayQuery = VK_TRUE};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR as_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rq_on, .accelerationStructure = VK_TRUE};
  VkPhysicalDeviceVulkan13Features v13_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, d->ray ? &as_on : NULL, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceVulkan12Features v12_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13_on, .bufferDeviceAddress = d->ray};
  VkPhysicalDeviceFeatures2 f_on = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12_on,
      .features = {.fragmentStoresAndAtomics = f2.features.fragmentStoresAndAtomics, .vertexPipelineStoresAndAtomics = f2.features.vertexPipelineStoresAndAtomics}};
  float prio = 1;
  VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f_on, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
                            .enabledExtensionCount = ne, .ppEnabledExtensionNames = names};
  VK(vkCreateDevice(d->phys, &dci, NULL, &d->dev));
  vkGetDeviceQueue(d->dev, family, 0, &d->queue);
  VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
  VK(vkCreateCommandPool(d->dev, &pci, NULL, &d->pool));
  VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE};
  VK(vkCreateSampler(d->dev, &sci, NULL, &d->sampler));
  VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
  VK(vkCreateQueryPool(d->dev, &qpi, NULL, &d->stamps));
#define PROC(f, s) *(void **)&d->f = (void *)vkGetDeviceProcAddr(d->dev, s)
  PROC(push, "vkCmdPushDescriptorSetKHR");
  if (d->ray) {
    PROC(as_sizes, "vkGetAccelerationStructureBuildSizesKHR");
    PROC(as_create, "vkCreateAccelerationStructureKHR");
    PROC(as_destroy, "vkDestroyAccelerationStructureKHR");
    PROC(as_build, "vkCmdBuildAccelerationStructuresKHR");
    PROC(as_addr, "vkGetAccelerationStructureDeviceAddressKHR");
  }
  return d->push != NULL;
}
cfx_dev cfx_hal_init(uint32_t backend) {
  if (backend == CFX_BACKEND_METAL) return cfx_fail("this is the Vulkan driver"), 0;
  VDev *d = cfx_new(sizeof *d, K_DEV);
  d->b.backend = CFX_BACKEND_VULKAN;
  if (open_device(d)) return H(d);
  cfx_hal_shutdown(H(d));
  return 0;
}
void cfx_hal_shutdown(cfx_dev dev) {
  VDev *d = cfx_obj(dev, K_DEV);
  if (!d) return;
  cfx_oidn_release(&d->b);
  if (d->dev) {
    vkDeviceWaitIdle(d->dev);
    vkDestroyQueryPool(d->dev, d->stamps, NULL);
    vkDestroySampler(d->dev, d->sampler, NULL);
    vkDestroyCommandPool(d->dev, d->pool, NULL);
    vkDestroyDevice(d->dev, NULL);
  }
  if (d->inst) vkDestroyInstance(d->inst, NULL);
  cfx_delete(d);
}
uint64_t cfx_be_info(DevBase *dev, uint32_t key) { /* no instance motion or MetalFX */
  VDev *d = (VDev *)dev;
  return key == CFX_INFO_RAY_QUERY ? d->ray : key == CFX_INFO_MAX_BUFFER ? d->max_buffer
       : key == CFX_INFO_SOFTWARE ? d->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU : 0;
}
int cfx_be_describe(DevBase *dev, char *out, size_t cap) {
  VDev *d = (VDev *)dev;
  uint32_t v = d->props.apiVersion;
  return snprintf(out, cap, "vulkan|%s|Vulkan %u.%u.%u %s", d->props.deviceName, VK_API_VERSION_MAJOR(v),
                  VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v), d->driver);
}

/* ---- memory, buffers, textures ---- */
static VkDeviceMemory alloc(VDev *d, VkMemoryRequirements req, bool host, bool address) {
  VkMemoryPropertyFlags want = host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                    : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  VkMemoryAllocateFlagsInfo flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, address ? &flags : NULL, req.size, UINT32_MAX};
  for (VkMemoryPropertyFlags cached = host ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0;; cached = 0) { /* the CPU reads uncached memory very slowly */
    for (uint32_t i = 0; i < d->mem.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; i++)
      if (req.memoryTypeBits & (1u << i) && (d->mem.memoryTypes[i].propertyFlags & (want | cached)) == (want | cached)) ai.memoryTypeIndex = i;
    if (!cached || ai.memoryTypeIndex != UINT32_MAX) break;
  }
  VkDeviceMemory m = VK_NULL_HANDLE;
  if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(d->dev, &ai, NULL, &m)) cfx_fail("cannot allocate %llu bytes", (unsigned long long)req.size);
  return m;
}
/* Public buffers are host visible; HAL-internal ones (AS storage, scratch) are device local. */
static VBuf *buffer(VDev *d, uint64_t bytes, VkBufferUsageFlags usage, bool host) {
  if (d->ray) usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = usage};
  VBuf *b = calloc(1, sizeof *b);
  VkMemoryRequirements req;
  if (vkCreateBuffer(d->dev, &bci, NULL, &b->buf)) return free(b), cfx_fail("cannot create buffer"), NULL;
  vkGetBufferMemoryRequirements(d->dev, b->buf, &req);
  if (!(b->mem = alloc(d, req, host, d->ray)) || vkBindBufferMemory(d->dev, b->buf, b->mem, 0) ||
      (host && vkMapMemory(d->dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->b.map))) {
    vkDestroyBuffer(d->dev, b->buf, NULL);
    vkFreeMemory(d->dev, b->mem, NULL);
    return free(b), NULL;
  }
  b->b.o.kind = K_BUF, b->b.dev = &d->b, b->b.bytes = bytes;
  VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b->buf};
  if (d->ray) b->addr = vkGetBufferDeviceAddress(d->dev, &ai);
  return b;
}
static void drop_buffer(VBuf *b) {
  VDev *d = (VDev *)b->b.dev;
  vkDestroyBuffer(d->dev, b->buf, NULL);
  vkFreeMemory(d->dev, b->mem, NULL);
  free(b);
}
static cfx_buf public_buffer(cfx_dev dev, uint64_t bytes, bool host) {
  VDev *d = cfx_obj(dev, K_DEV);
  if (!d || !bytes) return cfx_fail("buffer needs a device and a size"), 0;
  VkBufferUsageFlags u = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                         VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | (d->ray ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0);
  VBuf *b = buffer(d, bytes, u, host);
  if (b) cfx_track(1);
  return H(b);
}
cfx_buf cfx_hal_buffer_create(cfx_dev dev, uint64_t bytes) { return public_buffer(dev, bytes, true); }
cfx_buf cfx_hal_buffer_create_gpu(cfx_dev dev, uint64_t bytes) { return public_buffer(dev, bytes, false); }
static void barrier(VkCommandBuffer cb, bool host) {
  VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | (host ? VK_ACCESS_HOST_READ_BIT : 0)};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | (host ? VK_PIPELINE_STAGE_HOST_BIT : 0),
                       0, 1, &mb, 0, NULL, 0, NULL);
}
static VkFormat vk_format(uint32_t f) {
  static const VkFormat map[] = {VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
                                 VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R32_SFLOAT};
  return f <= CFX_FMT_R32F ? map[f] : VK_FORMAT_UNDEFINED;
}
cfx_tex cfx_hal_tex_create(cfx_dev dev, uint32_t w, uint32_t h, uint32_t depth, uint32_t fmt, uint32_t usage) {
  VDev *d = cfx_obj(dev, K_DEV);
  if (!d || !w || !h || !depth || !vk_format(fmt)) return cfx_fail("invalid texture"), 0;
  VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
      .format = vk_format(fmt), .extent = {w, h, depth}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
      .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               (usage & CFX_TEX_RENDER ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | (usage & CFX_TEX_STORAGE ? VK_IMAGE_USAGE_STORAGE_BIT : 0)};
  VTex *t = cfx_new(sizeof *t, K_TEX);
  *t = (VTex){{{K_TEX}, &d->b, w, h, depth, fmt, usage}, .fmt = ici.format};
  VkMemoryRequirements req;
  VkResult r = vkCreateImage(d->dev, &ici, NULL, &t->img);
  if (!r) vkGetImageMemoryRequirements(d->dev, t->img, &req);
  if (r || !(t->mem = alloc(d, req, false, false)) || vkBindImageMemory(d->dev, t->img, t->mem, 0))
    return cfx_hal_release(H(t)), cfx_fail("cannot create %ux%ux%u texture", w, h, depth), 0;
  VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .format = ici.format,
      .viewType = depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  cfx_cmd cmd = vkCreateImageView(d->dev, &vci, NULL, &t->view) ? 0 : cfx_hal_cmd_begin(dev);
  if (!cmd) return cfx_hal_release(H(t)), 0;
  VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = t->img, .subresourceRange = vci.subresourceRange};
  vkCmdPipelineBarrier(((VCmd *)(uintptr_t)cmd)->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
  if (!cfx_hal_submit_wait(cmd)) return cfx_hal_release(H(t)), 0;
  return H(t);
}
bool cfx_be_tex_copy(TexBase *base, uint8_t *data, uint64_t len, bool upload) {
  VTex *t = (VTex *)base;
  VDev *d = (VDev *)t->b.dev;
  VBuf *st = buffer(d, len, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
  cfx_cmd cmd = st ? cfx_hal_cmd_begin(H(d)) : 0;
  if (!cmd) return st ? drop_buffer(st), false : false;
  if (upload) memcpy(st->b.map, data, len);
  VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {t->b.w, t->b.h, t->b.d}};
  VkCommandBuffer cb = ((VCmd *)(uintptr_t)cmd)->cb;
  if (upload) vkCmdCopyBufferToImage(cb, st->buf, t->img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
  else vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
  bool ok = cfx_hal_submit_wait(cmd);
  if (ok && !upload) memcpy(data, st->b.map, len);
  drop_buffer(st);
  return ok;
}

/* ---- command buffers ---- */
cfx_cmd cfx_hal_cmd_begin(cfx_dev dev) {
  VDev *d = cfx_obj(dev, K_DEV);
  if (!d) return 0;
  VCmd *c = cfx_new(sizeof *c, K_CMD);
  c->dev = d;
  VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = d->pool, .commandBufferCount = 1};
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  if (vkAllocateCommandBuffers(d->dev, &ai, &c->cb) || vkBeginCommandBuffer(c->cb, &bi))
    return cfx_hal_release(H(c)), cfx_fail("cannot begin a command buffer"), 0;
  vkCmdResetQueryPool(c->cb, d->stamps, 0, 2);
  barrier(c->cb, false);
  vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, d->stamps, 0);
  return H(c);
}
void cfx_hal_barrier(cfx_cmd cmd) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  if (c) barrier(c->cb, false);
}
static void trash(VCmd *c, VBuf *b) {
  c->trash = realloc(c->trash, (c->ntrash + 1) * sizeof *c->trash);
  c->trash[c->ntrash++] = b;
}
bool cfx_hal_submit_wait(cfx_cmd cmd) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  if (!c) return false;
  VDev *d = c->dev;
  vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d->stamps, 1);
  barrier(c->cb, true);
  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c->cb};
  VkResult r = vkEndCommandBuffer(c->cb);
  if (!r) r = vkCreateFence(d->dev, &fci, NULL, &fence);
  if (!r) r = vkQueueSubmit(d->queue, 1, &si, fence);
  if (!r) r = vkWaitForFences(d->dev, 1, &fence, VK_TRUE, UINT64_MAX);
  uint64_t ts[2];
  if (!r && !vkGetQueryPoolResults(d->dev, d->stamps, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT))
    d->b.last_gpu_ns = (uint64_t)((double)(ts[1] - ts[0]) * d->props.limits.timestampPeriod);
  vkDestroyFence(d->dev, fence, NULL);
  cfx_hal_release(cmd);
  return r ? cfx_fail("submission failed (%d)", r) : true;
}

/* ---- acceleration structures ---- */
static VAccel *build(VCmd *c, VkAccelerationStructureTypeKHR type, VkAccelerationStructureGeometryKHR *g, uint32_t prims,
                     bool allow_update, VAccel *update) {
  VDev *d = c->dev;
  if (!d->ray) return cfx_fail("%s has no ray queries", d->props.deviceName), NULL;
  VkAccelerationStructureBuildGeometryInfoKHR info = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = type,
      .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | (allow_update ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR : 0),
      .mode = update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      .srcAccelerationStructure = update ? update->as : VK_NULL_HANDLE, .dstAccelerationStructure = update ? update->as : VK_NULL_HANDLE,
      .geometryCount = 1, .pGeometries = g};
  VkAccelerationStructureBuildSizesInfoKHR sz = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  d->as_sizes(d->dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &prims, &sz);
  VAccel *a = update;
  if (!a) {
    a = cfx_new(sizeof *a, type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR ? K_TLAS : K_BLAS);
    a->dev = d;
    VkAccelerationStructureCreateInfoKHR ci = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .size = sz.accelerationStructureSize, .type = type};
    if (!(a->store = buffer(d, sz.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false)) ||
        (ci.buffer = a->store->buf, d->as_create(d->dev, &ci, NULL, &a->as)))
      return cfx_hal_release(H(a)), cfx_fail("cannot create acceleration structure"), NULL;
    VkAccelerationStructureDeviceAddressInfoKHR ai = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, .accelerationStructure = a->as};
    a->addr = d->as_addr(d->dev, &ai);
    info.dstAccelerationStructure = a->as;
  }
  VBuf *scratch = buffer(d, (update ? sz.updateScratchSize : sz.buildScratchSize) + d->scratch_align, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
  if (!scratch) return update ? NULL : (cfx_hal_release(H(a)), NULL);
  trash(c, scratch);
  info.scratchData.deviceAddress = (scratch->addr + d->scratch_align - 1) & ~(d->scratch_align - 1);
  VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = prims};
  const VkAccelerationStructureBuildRangeInfoKHR *ranges = &range;
  d->as_build(c->cb, 1, &info, &ranges);
  barrier(c->cb, false);
  return a;
}
cfx_blas cfx_hal_blas_build(cfx_cmd cmd, cfx_buf vertices, uint32_t vertex_count, uint32_t stride, cfx_buf indices,
                            uint32_t triangles, uint32_t flags) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  VBuf *v = c ? cfx_obj(vertices, K_BUF) : NULL, *ix = indices ? cfx_obj(indices, K_BUF) : NULL;
  if (!v || (indices && !ix) || !cfx_blas_ok(&v->b, ix ? &ix->b : NULL, vertex_count, stride, triangles)) return 0;
  VkAccelerationStructureGeometryKHR g = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
      .flags = VK_GEOMETRY_OPAQUE_BIT_KHR, .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
      .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = v->addr, .vertexStride = stride, .maxVertex = vertex_count - 1,
      .indexType = ix ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_NONE_KHR, .indexData.deviceAddress = ix ? ix->addr : 0}};
  VAccel *a = build(c, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &g, triangles, flags & CFX_BLAS_REFIT, NULL);
  if (a) a->geom = g, a->prims = triangles, a->refit = flags & CFX_BLAS_REFIT;
  return H(a);
}
bool cfx_hal_blas_refit(cfx_cmd cmd, cfx_blas blas) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  VAccel *a = c ? cfx_obj(blas, K_BLAS) : NULL;
  if (!a) return false;
  if (!a->refit) return cfx_fail("BLAS was not built with CFX_BLAS_REFIT");
  return build(c, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &a->geom, a->prims, true, a) != NULL;
}
cfx_tlas cfx_hal_tlas_build(cfx_cmd cmd, const uint8_t *records, uint64_t bytes, uint32_t flags) {
  (void)flags; /* CFX_TLAS_MOTION: ray queries trace key0 */
  VCmd *c = cfx_obj(cmd, K_CMD);
  uint64_t n = 0;
  cfx_instance *in = c ? cfx_instances(records, bytes, &n) : NULL;
  if (!in) return 0;
  if (!c->dev->ray) return free(in), cfx_fail("%s has no ray queries", c->dev->props.deviceName), 0;
  VBuf *ib = buffer(c->dev, n * sizeof(VkAccelerationStructureInstanceKHR), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
  if (!ib) return free(in), 0;
  trash(c, ib);
  for (uint64_t i = 0; i < n; i++) {
    VkAccelerationStructureInstanceKHR *vi = (VkAccelerationStructureInstanceKHR *)ib->b.map + i;
    memset(vi, 0, sizeof *vi);
    memcpy(vi->transform.matrix, in[i].key0, sizeof in[i].key0); /* both row-major 3x4 */
    vi->instanceCustomIndex = in[i].user_id & 0xffffff;
    vi->mask = in[i].mask & 0xff ? in[i].mask & 0xff : 0xff;
    vi->flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    vi->accelerationStructureReference = ((VAccel *)(uintptr_t)in[i].blas)->addr;
  }
  free(in);
  VkAccelerationStructureGeometryKHR g = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
      .flags = VK_GEOMETRY_OPAQUE_BIT_KHR, .geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
      .data.deviceAddress = ib->addr}};
  return H(build(c, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &g, (uint32_t)n, false, NULL));
}

/* ---- pipelines ---- */
static const VkDescriptorType descriptor[] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                              VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
cfx_pipe cfx_hal_pipeline_load(cfx_dev dev, const uint8_t *bin, uint64_t len, const uint8_t *json, uint64_t json_len,
                               const uint8_t *entry, uint64_t entry_len) {
  return cfx_hal_pipeline_specialize(dev, bin, len, json, json_len, entry, entry_len, NULL, 0);
}
cfx_pipe cfx_hal_pipeline_specialize(cfx_dev dev, const uint8_t *bin, uint64_t len, const uint8_t *json, uint64_t json_len,
                                     const uint8_t *entry, uint64_t entry_len, const uint32_t *constants, uint32_t count) {
  VDev *d = cfx_obj(dev, K_DEV);
  Reflect r;
  uint32_t magic = 0;
  VkSpecializationMapEntry map[32];
  if (count > 32) return cfx_fail("at most 32 specialization constants"), 0;
  for (uint32_t i = 0; i < count; i++) map[i] = (VkSpecializationMapEntry){i, i * 4, 4};
  VkSpecializationInfo spec = {count, map, count * 4ull, constants};
  if (len >= 4) memcpy(&magic, bin, 4);
  if (!d || !cfx_reflect(json, json_len, "spirv", entry, entry_len, &r)) return 0;
  if (magic != 0x07230203u || len % 4) return cfx_fail("binary is not little-endian SPIR-V"), 0;
  if (r.ray && !d->ray) return cfx_fail("%s has no ray queries", d->props.deviceName), 0;
  const VkPhysicalDeviceLimits *lim = &d->props.limits;
  if (!r.graphics && ((uint64_t)r.wg[0] * r.wg[1] * r.wg[2] > lim->maxComputeWorkGroupInvocations || r.shared_bytes > lim->maxComputeSharedMemorySize))
    return cfx_fail("workgroup exceeds device limits"), 0;
  VPipe *p = cfx_new(sizeof *p, K_PIPE);
  p->b.dev = &d->b;
  p->b.r = r;
  VkDescriptorSetLayoutBinding binds[CFX_SLOTS];
  uint32_t nb = 0;
  for (uint32_t i = 0; i < CFX_SLOTS; i++)
    if (r.slot[i].kind)
      binds[nb++] = (VkDescriptorSetLayoutBinding){i, descriptor[r.slot[i].kind], 1,
          r.graphics ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_COMPUTE_BIT, NULL};
  VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = len, .pCode = (const uint32_t *)bin};
  VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = nb, .pBindings = binds};
  VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->set};
  VkComputePipelineCreateInfo cci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = p->b.r.entry, .pSpecializationInfo = count ? &spec : NULL}};
  VkResult res = vkCreateShaderModule(d->dev, &mci, NULL, &p->module);
  if (!res) res = vkCreateDescriptorSetLayout(d->dev, &dci, NULL, &p->set);
  if (!res) res = vkCreatePipelineLayout(d->dev, &lci, NULL, &p->layout);
  cci.stage.module = p->module, cci.layout = p->layout;
  if (!res && !r.graphics) res = vkCreateComputePipelines(d->dev, VK_NULL_HANDLE, 1, &cci, NULL, &p->pipe);
  if (res) return cfx_hal_release(H(p)), cfx_fail("pipeline creation failed (%d)", res), 0;
  return H(p);
}
static void push(VPipe *p, VkCommandBuffer cb, VkPipelineBindPoint point) {
  VDev *d = (VDev *)p->b.dev;
  VkWriteDescriptorSet w[CFX_SLOTS];
  VkDescriptorBufferInfo bi[CFX_SLOTS];
  VkDescriptorImageInfo ii[CFX_SLOTS];
  VkWriteDescriptorSetAccelerationStructureKHR ai[CFX_SLOTS];
  VkAccelerationStructureKHR as[CFX_SLOTS];
  uint32_t n = 0;
  for (uint32_t i = 0; i < CFX_SLOTS; i++) {
    uint32_t kind = p->b.r.slot[i].kind;
    Obj *o = (Obj *)(uintptr_t)p->b.res[i];
    if (!kind) continue;
    w[n] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1, .descriptorType = descriptor[kind]};
    if (kind == S_BUFFER) bi[i] = (VkDescriptorBufferInfo){((VBuf *)o)->buf, p->b.off[i], VK_WHOLE_SIZE}, w[n].pBufferInfo = &bi[i];
    if (kind == S_TEXTURE) ii[i] = (VkDescriptorImageInfo){0, ((VTex *)o)->view, VK_IMAGE_LAYOUT_GENERAL}, w[n].pImageInfo = &ii[i];
    if (kind == S_SAMPLER) ii[i] = (VkDescriptorImageInfo){d->sampler, 0, 0}, w[n].pImageInfo = &ii[i];
    if (kind == S_ACCEL) {
      as[i] = ((VAccel *)o)->as;
      ai[i] = (VkWriteDescriptorSetAccelerationStructureKHR){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, .accelerationStructureCount = 1,
                                                             .pAccelerationStructures = &as[i]};
      w[n].pNext = &ai[i];
    }
    n++;
  }
  vkCmdBindPipeline(cb, point, p->pipe);
  if (n) d->push(cb, point, p->layout, 0, n, w);
}
bool cfx_hal_dispatch(cfx_cmd cmd, cfx_pipe pipe, uint32_t x, uint32_t y, uint32_t z) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  VPipe *p = c ? cfx_obj(pipe, K_PIPE) : NULL;
  if (!p || !cfx_bound(&p->b)) return false;
  if (p->b.r.graphics) return cfx_fail("dispatch needs a compute pipeline");
  uint32_t g[3], *lim = c->dev->props.limits.maxComputeWorkGroupCount;
  cfx_groups(&p->b, x, y, z, g);
  if (g[0] > lim[0] || g[1] > lim[1] || g[2] > lim[2]) return cfx_fail("dispatch exceeds maxComputeWorkGroupCount");
  push(p, c->cb, VK_PIPELINE_BIND_POINT_COMPUTE);
  vkCmdDispatch(c->cb, g[0], g[1], g[2]);
  return true;
}
bool cfx_hal_dispatch_indirect(cfx_cmd cmd, cfx_pipe pipe, cfx_buf args, uint64_t off) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  VPipe *p = c ? cfx_obj(pipe, K_PIPE) : NULL;
  VBuf *a = p ? cfx_obj(args, K_BUF) : NULL;
  if (!a || !cfx_bound(&p->b)) return false;
  if (p->b.r.graphics || off % 4 || a->b.bytes < 12 || off > a->b.bytes - 12) return cfx_fail("invalid indirect dispatch");
  push(p, c->cb, VK_PIPELINE_BIND_POINT_COMPUTE);
  vkCmdDispatchIndirect(c->cb, a->buf, off);
  return true;
}
bool cfx_hal_copy(cfx_cmd cmd, cfx_buf src, uint64_t so, cfx_buf dst, uint64_t dof, uint64_t n) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  VBuf *s = c ? cfx_obj(src, K_BUF) : NULL, *d = s ? cfx_obj(dst, K_BUF) : NULL;
  if (!d || !cfx_copy_ok(&s->b, so, &d->b, dof, n)) return false;
  VkBufferCopy r = {so, dof, n};
  vkCmdCopyBuffer(c->cb, s->buf, d->buf, 1, &r);
  return true;
}
static bool graphics_pipeline(VPipe *p, VkFormat format) {
  VDev *d = (VDev *)p->b.dev;
  VkPipelineShaderStageCreateInfo st[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = p->module, .pName = p->b.r.entry},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = p->module, .pName = p->b.r.fragment}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
  VkPipelineColorBlendAttachmentState blend = {.colorWriteMask = 15};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &blend};
  VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
  VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, .stageCount = 2, .pStages = st, .pVertexInputState = &vi,
      .pInputAssemblyState = &ia, .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
      .pDynamicState = &ds, .layout = p->layout};
  vkDestroyPipeline(d->dev, p->pipe, NULL);
  p->pipe = VK_NULL_HANDLE;
  VK(vkCreateGraphicsPipelines(d->dev, VK_NULL_HANDLE, 1, &gi, NULL, &p->pipe));
  p->render_format = format;
  return true;
}
bool cfx_hal_render_pass(cfx_cmd cmd, cfx_pipe pipe, cfx_tex color, uint32_t vertices, uint32_t clear) {
  VCmd *c = cfx_obj(cmd, K_CMD);
  VPipe *p = c ? cfx_obj(pipe, K_PIPE) : NULL;
  VTex *t = p ? cfx_obj(color, K_TEX) : NULL;
  if (!t || !cfx_render_ok(&p->b, &t->b)) return false;
  if ((!p->pipe || p->render_format != t->fmt) && !graphics_pipeline(p, t->fmt)) return false;
  VkRenderingAttachmentInfo at = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = t->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue.color.float32 = {(clear & 255) / 255.0f, (clear >> 8 & 255) / 255.0f, (clear >> 16 & 255) / 255.0f, (clear >> 24) / 255.0f}};
  VkRect2D area = {{0, 0}, {t->b.w, t->b.h}};
  VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &at};
  VkViewport vp = {0, 0, (float)t->b.w, (float)t->b.h, 0, 1};
  vkCmdBeginRendering(c->cb, &ri);
  push(p, c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
  vkCmdSetViewport(c->cb, 0, 1, &vp);
  vkCmdSetScissor(c->cb, 0, 1, &area);
  vkCmdDraw(c->cb, vertices, 1, 0, 0);
  vkCmdEndRendering(c->cb);
  return true;
}

void cfx_hal_release(uint64_t handle) {
  Obj *o = (Obj *)(uintptr_t)handle;
  if (!o) return;
  switch (o->kind) {
  case K_BUF: cfx_oidn_forget((BufBase *)o), drop_buffer((VBuf *)o), cfx_track(-1); return;
  case K_TEX: {
    VTex *t = (VTex *)o;
    VkDevice d = ((VDev *)t->b.dev)->dev;
    vkDestroyImageView(d, t->view, NULL), vkDestroyImage(d, t->img, NULL), vkFreeMemory(d, t->mem, NULL);
    break;
  }
  case K_BLAS:
  case K_TLAS: {
    VAccel *a = (VAccel *)o;
    if (a->as) a->dev->as_destroy(a->dev->dev, a->as, NULL);
    if (a->store) drop_buffer(a->store);
    break;
  }
  case K_PIPE: {
    VPipe *p = (VPipe *)o;
    VkDevice d = ((VDev *)p->b.dev)->dev;
    vkDestroyPipeline(d, p->pipe, NULL), vkDestroyPipelineLayout(d, p->layout, NULL);
    vkDestroyDescriptorSetLayout(d, p->set, NULL), vkDestroyShaderModule(d, p->module, NULL);
    break;
  }
  case K_CMD: {
    VCmd *c = (VCmd *)o;
    if (c->cb) vkFreeCommandBuffers(c->dev->dev, c->dev->pool, 1, &c->cb);
    for (uint32_t i = 0; i < c->ntrash; i++) drop_buffer(c->trash[i]);
    free(c->trash);
    break;
  }
  default: cfx_fail("cfx_hal_release: not a releasable handle"); return;
  }
  cfx_delete(o);
}

/* ---- post and delivery: no MetalFX; OIDN on CUDA, else on its CPU device over mapped buffers; ffmpeg ---- */
bool cfx_hal_upscale(cfx_cmd cmd, cfx_tex src, cfx_tex dst) {
  (void)cmd, (void)src, (void)dst;
  return cfx_fail("MetalFX upscaling is only available on the Metal driver");
}
void *cfx_be_oidn_device(DevBase *dev, const Oidn *api) {
  dev->oidn_copies = !dev->oidn_cpu && ((VDev *)dev)->props.vendorID == 0x10de;
  return api->newDevice(dev->oidn_copies ? 3 /* CUDA */ : 1 /* CPU */);
}
void *cfx_be_oidn_buffer(const Oidn *api, void *odev, BufBase *b) { return api->newSharedBuffer(odev, b->map, b->bytes); }
/* No native encoder: cfx_hal_video_* use the ffmpeg pipe, so the write/close hooks never run. */
VideoBase *cfx_be_video_open(DevBase *d, const char *f, uint32_t w, uint32_t h, uint32_t fps, uint32_t fl) {
  return (void)d, (void)f, (void)w, (void)h, (void)fps, (void)fl, NULL;
}
bool cfx_be_video_write(VideoBase *v, const void *rgba) { return (void)v, (void)rgba, false; }
bool cfx_be_video_close(VideoBase *v) { return (void)v, false; }
