// Vulkan renderer. The game draws into one offscreen image scaled to the
// display, which each present blits, letterboxed, into the swapchain. One
// command buffer is in flight at a time; all entry points take g_lock.
#define VK_USE_PLATFORM_ANDROID_KHR
#include "zvk.h"
#include "zvk_shaders.h"

#include <android/log.h>
#include <pthread.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "zvk", __VA_ARGS__)
#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    LOG("%s failed: %d (line %d)", #x, r_, __LINE__); abort(); } } while (0)

#define VERTEX_BYTES  (4u * 1024u * 1024u)
#define STAGING_BYTES (4u * 1024u * 1024u)
#define MAX_PIPELINES 64
#define MAX_TEXTURES  8192

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    uint32_t width, height;
} Image;

struct ZvkTexture {
    Image image;
    VkDescriptorSet sets[4];   // linear | wrap
    bool initialized;
    struct ZvkTexture *next_dead;
};

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint8_t *map;
    VkDeviceSize used, size;
} Buffer;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static VkInstance g_instance;
static VkPhysicalDevice g_gpu;
static VkDevice g_device;
static VkQueue g_queue;
static VkCommandPool g_pool;
static VkCommandBuffer g_cmd;
static VkFence g_fence;
static VkSemaphore g_acquired, g_rendered;
static VkRenderPass g_pass;
static VkFramebuffer g_framebuffer;
static VkDescriptorSetLayout g_set_layout;
static VkPipelineLayout g_layout;
static VkDescriptorPool g_descriptors;
static VkSampler g_samplers[4];
static VkShaderModule g_vs, g_fs;
static struct { uint32_t key; VkPipeline pipeline; } g_pipelines[MAX_PIPELINES];
static uint32_t g_pipeline_count;
static Image g_target, g_logical;
static Buffer g_vertices, g_staging, g_readback;
static ZvkTexture *g_white, *g_dead;
static uint32_t g_width = 640, g_height = 480;
static uint32_t g_frames, g_draws, g_uploads, g_readbacks;
static bool g_recording, g_in_pass, g_ready;

static ANativeWindow *g_window;
static bool g_window_changed;
static VkSurfaceKHR g_surface;
static VkSwapchainKHR g_swapchain;
static VkImage *g_swap_images;
static uint32_t g_family;
static VkFormat g_format = VK_FORMAT_B8G8R8A8_UNORM;
static uint32_t g_swap_count;
static VkExtent2D g_extent;
static pthread_mutex_t g_view_lock = PTHREAD_MUTEX_INITIALIZER;
static bool original_aspect;
typedef struct { int32_t x, y, w, h; uint32_t width, height; } View;
static View g_view = { 0, 0, 640, 480, 640, 480 };
typedef struct { bool visible; float x, y; } Frog;
static Frog drawing_frog, displayed_frog;
static uint32_t g_screen_w = 1920, g_screen_h = 1080;

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(g_gpu, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (p.memoryTypes[i].propertyFlags & flags) == flags) return i;
    abort();
}

static Image image_create(uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    Image out = { .width = w, .height = h };
    VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = g_format, .extent = { w, h, 1 }, .mipLevels = 1,
        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage };
    CHECK(vkCreateImage(g_device, &info, NULL, &out.image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(g_device, out.image, &need);
    VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
        .memoryTypeIndex = memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    CHECK(vkAllocateMemory(g_device, &alloc, NULL, &out.memory));
    CHECK(vkBindImageMemory(g_device, out.image, out.memory, 0));
    // Transfer-only images cannot have a VkImageView (VUID-04441).
    if (!(usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))) return out;
    VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = out.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    CHECK(vkCreateImageView(g_device, &view, NULL, &out.view));
    return out;
}

static void image_destroy(Image *image) {
    if (!image->image) return;
    vkDestroyImageView(g_device, image->view, NULL);
    vkDestroyImage(g_device, image->image, NULL);
    vkFreeMemory(g_device, image->memory, NULL);
    memset(image, 0, sizeof(*image));
}

static Buffer buffer_create(VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer out = { .size = size };
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage };
    CHECK(vkCreateBuffer(g_device, &info, NULL, &out.buffer));
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(g_device, out.buffer, &need);
    VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
        .memoryTypeIndex = memory_type(need.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    CHECK(vkAllocateMemory(g_device, &alloc, NULL, &out.memory));
    CHECK(vkBindBufferMemory(g_device, out.buffer, out.memory, 0));
    CHECK(vkMapMemory(g_device, out.memory, 0, size, 0, (void **)&out.map));
    return out;
}

static void ensure_buffer(Buffer *buffer, VkDeviceSize size, VkBufferUsageFlags usage);

static void barrier(VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static bool pending_frame;
static void finish_frame(void);
static void begin(void) {
    if (g_recording) return;
    finish_frame();
    VkCommandBufferBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkResetCommandBuffer(g_cmd, 0));
    CHECK(vkBeginCommandBuffer(g_cmd, &info));
    g_recording = true;
}

static void end_pass(void) {
    if (g_in_pass) { vkCmdEndRenderPass(g_cmd); g_in_pass = false; }
}

// Wait at buffer reuse so the game can update while Vulkan presents.
static void flush(VkSemaphore wait, VkSemaphore signal) {
    finish_frame();
    if (!g_recording) return;
    end_pass();
    CHECK(vkEndCommandBuffer(g_cmd));
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = wait ? 1 : 0, .pWaitSemaphores = &wait,
        .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &g_cmd,
        .signalSemaphoreCount = signal ? 1 : 0, .pSignalSemaphores = &signal };
    CHECK(vkQueueSubmit(g_queue, 1, &submit, g_fence));
    g_recording = false;
    pending_frame = true;
#ifdef ZUMA_REVENGE
    if (signal) return;
#endif
    finish_frame();
}

static void finish_frame(void) {
    if (!pending_frame) return;
    CHECK(vkWaitForFences(g_device, 1, &g_fence, VK_TRUE, UINT64_MAX));
    CHECK(vkResetFences(g_device, 1, &g_fence));
    pending_frame = false;
    g_vertices.used = 0;
    g_staging.used = 0;
    while (g_dead) {
        ZvkTexture *t = g_dead;
        g_dead = t->next_dead;
        vkFreeDescriptorSets(g_device, g_descriptors, 4, t->sets);
        image_destroy(&t->image);
        free(t);
    }
}

static void ensure_buffer(Buffer *buffer, VkDeviceSize size, VkBufferUsageFlags usage) {
    if (buffer->size >= size) return;
    if (buffer->buffer) {
        flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
        vkUnmapMemory(g_device, buffer->memory);
        vkDestroyBuffer(g_device, buffer->buffer, NULL);
        vkFreeMemory(g_device, buffer->memory, NULL);
    }
    *buffer = buffer_create((size + 15u) & ~(VkDeviceSize)15u, usage);
}

static void begin_pass(void) {
    begin();
    if (g_in_pass) return;
    VkRenderPassBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = g_pass,
        .framebuffer = g_framebuffer,
        .renderArea = { { 0, 0 }, { g_target.width, g_target.height } } };
    vkCmdBeginRenderPass(g_cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
    g_in_pass = true;
}

static ZvkTexture *texture_new(uint32_t w, uint32_t h) {
    ZvkTexture *t = calloc(1, sizeof(*t));
    t->image = image_create(w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkDescriptorSetLayout layouts[4] = { g_set_layout, g_set_layout, g_set_layout, g_set_layout };
    VkDescriptorSetAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_descriptors, .descriptorSetCount = 4, .pSetLayouts = layouts };
    CHECK(vkAllocateDescriptorSets(g_device, &alloc, t->sets));
    for (int i = 0; i < 4; ++i) {
        VkDescriptorImageInfo info = { g_samplers[i], t->image.view,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = t->sets[i],
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &info };
        vkUpdateDescriptorSets(g_device, 1, &write, 0, NULL);
    }
    return t;
}

static void copy_pixels(uint32_t *dst, const uint32_t *src, size_t bytes) {
    if (g_format == VK_FORMAT_B8G8R8A8_UNORM) {
        memcpy(dst, src, bytes);
        return;
    }
    for (size_t i = 0; i < bytes / 4; ++i) {
        uint32_t c = src[i];
        dst[i] = (c & 0xff00ff00u) | ((c & 255u) << 16) | ((c >> 16) & 255u);
    }
}

static void upload_locked(ZvkTexture *t, const uint32_t *argb) {
    VkDeviceSize size = (VkDeviceSize)t->image.width * t->image.height * 4u;
    ensure_buffer(&g_staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (g_staging.used + size > g_staging.size) flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
    begin();
    end_pass();
    copy_pixels((uint32_t *)(g_staging.map + g_staging.used), argb, size);
    barrier(t->image.image,
            t->initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy copy = {
        .bufferOffset = g_staging.used,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { t->image.width, t->image.height, 1 } };
    vkCmdCopyBufferToImage(g_cmd, g_staging.buffer, t->image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(t->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    t->initialized = true;
    ++g_uploads;
    g_staging.used += (size + 15u) & ~(VkDeviceSize)15u;
}

static void target_create(void) {
#ifdef ZUMA_REVENGE
    // Sprite art is authored at the logical size. Scale once at presentation.
    uint32_t w = g_width, h = g_height;
#else
    // Rendered at the display's own resolution.
    uint32_t w = g_screen_w > g_width ? g_screen_w : g_width;
    uint32_t h = g_screen_h > g_height ? g_screen_h : g_height;
#endif
    flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
    if (g_framebuffer) vkDestroyFramebuffer(g_device, g_framebuffer, NULL);
    image_destroy(&g_target);
    image_destroy(&g_logical);
    g_target = image_create(w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    g_logical = image_create(g_width, g_height,
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkFramebufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = g_pass,
        .attachmentCount = 1, .pAttachments = &g_target.view,
        .width = w, .height = h, .layers = 1 };
    CHECK(vkCreateFramebuffer(g_device, &info, NULL, &g_framebuffer));
    begin();
    barrier(g_target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = { { 0, 0, 0, 1 } };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(g_cmd, g_target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &black, 1, &range);
    barrier(g_target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    barrier(g_logical.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
}

static void initialize(void) {
    if (g_ready) return;
    const char *instance_ext[] = { VK_KHR_SURFACE_EXTENSION_NAME,
                                   VK_KHR_ANDROID_SURFACE_EXTENSION_NAME };
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo instance = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_ext };
    CHECK(vkCreateInstance(&instance, NULL, &g_instance));
    uint32_t count = 1;
    vkEnumeratePhysicalDevices(g_instance, &count, &g_gpu);
    if (!count) abort();
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_gpu, &families, NULL);
    VkQueueFamilyProperties *props = calloc(families, sizeof(*props));
    if (!props) { LOG("No memory for Vulkan queue properties"); abort(); }
    vkGetPhysicalDeviceQueueFamilyProperties(g_gpu, &families, props);
    for (g_family = 0; g_family < families; ++g_family)
        if (props[g_family].queueCount && (props[g_family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) break;
    free(props);
    if (g_family == families) { LOG("No Vulkan graphics queue"); abort(); }
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = g_family, .queueCount = 1, .pQueuePriorities = &priority };
    const char *device_ext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo device = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue, .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = device_ext };
    CHECK(vkCreateDevice(g_gpu, &device, NULL, &g_device));
    vkGetDeviceQueue(g_device, g_family, 0, &g_queue);

    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(g_gpu, &properties);
    VkFormatProperties bgra;
    vkGetPhysicalDeviceFormatProperties(g_gpu, VK_FORMAT_B8G8R8A8_UNORM, &bgra);
    const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((bgra.optimalTilingFeatures & required) != required) g_format = VK_FORMAT_R8G8B8A8_UNORM;
    LOG("Vulkan device: %s driver %#x queue %u format %d", properties.deviceName,
        properties.driverVersion, g_family, g_format);

    VkCommandPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = g_family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    CHECK(vkCreateCommandPool(g_device, &pool, NULL, &g_pool));
    VkCommandBufferAllocateInfo cmd = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_pool,
        .commandBufferCount = 1 };
    CHECK(vkAllocateCommandBuffers(g_device, &cmd, &g_cmd));
    VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK(vkCreateFence(g_device, &fence, NULL, &g_fence));
    VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    CHECK(vkCreateSemaphore(g_device, &semaphore, NULL, &g_acquired));
    CHECK(vkCreateSemaphore(g_device, &semaphore, NULL, &g_rendered));

    VkAttachmentDescription attachment = {
        .format = g_format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference reference = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &reference };
    VkRenderPassCreateInfo pass = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass };
    CHECK(vkCreateRenderPass(g_device, &pass, NULL, &g_pass));

    for (int i = 0; i < 4; ++i) {
        VkFilter filter = (i & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        VkSamplerAddressMode mode = (i & 2) ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                                            : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkSamplerCreateInfo sampler = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = filter,
            .minFilter = filter, .addressModeU = mode, .addressModeV = mode,
            .addressModeW = mode };
        CHECK(vkCreateSampler(g_device, &sampler, NULL, &g_samplers[i]));
    }
    VkDescriptorSetLayoutBinding binding = {
        0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo set_layout = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding };
    CHECK(vkCreateDescriptorSetLayout(g_device, &set_layout, NULL, &g_set_layout));
    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT, 0, 8 };
    VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &g_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    CHECK(vkCreatePipelineLayout(g_device, &layout, NULL, &g_layout));
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_TEXTURES * 4 };
    VkDescriptorPoolCreateInfo descriptors = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = MAX_TEXTURES * 4, .poolSizeCount = 1, .pPoolSizes = &size };
    CHECK(vkCreateDescriptorPool(g_device, &descriptors, NULL, &g_descriptors));
    VkShaderModuleCreateInfo shader = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(kQuadVert), .pCode = kQuadVert };
    CHECK(vkCreateShaderModule(g_device, &shader, NULL, &g_vs));
    shader.codeSize = sizeof(kQuadFrag);
    shader.pCode = kQuadFrag;
    CHECK(vkCreateShaderModule(g_device, &shader, NULL, &g_fs));

    g_vertices = buffer_create(VERTEX_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    g_staging = buffer_create(STAGING_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    g_ready = true;
    g_white = texture_new(1, 1);
    uint32_t white = 0xFFFFFFFFu;
    upload_locked(g_white, &white);
    target_create();
}

static VkBlendFactor blend_factor(uint32_t d3d) {
    static const VkBlendFactor map[] = {
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR };
    return d3d < sizeof(map) / sizeof(map[0]) ? map[d3d] : VK_BLEND_FACTOR_ONE;
}

static VkPipeline pipeline_for(const ZvkState *s) {
    uint32_t key = (uint32_t)s->topology | (s->blend ? 8u : 0u) |
                   (s->blend ? (s->src_blend << 4) | (s->dst_blend << 12) : 0u);
    for (uint32_t i = 0; i < g_pipeline_count; ++i)
        if (g_pipelines[i].key == key) return g_pipelines[i].pipeline;
    if (g_pipeline_count == MAX_PIPELINES) return g_pipelines[0].pipeline;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = g_fs, .pName = "main" } };
    VkVertexInputBindingDescription binding = { 0, sizeof(ZvkVertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription attributes[3] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT, 8 },
        { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, 16 } };
    VkPipelineVertexInputStateCreateInfo input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = attributes };
    static const VkPrimitiveTopology topologies[] = {
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP };
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topologies[s->topology] };
    VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = s->blend,
        .srcColorBlendFactor = blend_factor(s->src_blend),
        .dstColorBlendFactor = blend_factor(s->dst_blend),
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo blending = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend };
    VkDynamicState states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = states };
    VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &input, .pInputAssemblyState = &assembly,
        .pViewportState = &viewport, .pRasterizationState = &raster,
        .pMultisampleState = &multisample, .pColorBlendState = &blending,
        .pDynamicState = &dynamic, .layout = g_layout, .renderPass = g_pass };
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(g_device, VK_NULL_HANDLE, 1, &info, NULL, &pipeline));
    g_pipelines[g_pipeline_count].key = key;
    g_pipelines[g_pipeline_count++].pipeline = pipeline;
    return pipeline;
}

void zvk_set_logical_size(uint32_t width, uint32_t height) {
    pthread_mutex_lock(&g_lock);
    if (width && height && width <= 2048 && height <= 2048 &&
        (width != g_width || height != g_height)) {
        g_width = width;
        g_height = height;
        if (g_ready) target_create();
    }
    initialize();
    pthread_mutex_unlock(&g_lock);
}

ZvkTexture *zvk_texture_create(uint32_t width, uint32_t height) {
    pthread_mutex_lock(&g_lock);
    initialize();
    ZvkTexture *t = texture_new(width, height);
    pthread_mutex_unlock(&g_lock);
    return t;
}

void zvk_texture_upload(ZvkTexture *texture, const uint32_t *argb) {
    pthread_mutex_lock(&g_lock);
    upload_locked(texture, argb);
    pthread_mutex_unlock(&g_lock);
}

void zvk_texture_destroy(ZvkTexture *texture) {
    if (!texture) return;
    pthread_mutex_lock(&g_lock);
    texture->next_dead = g_dead;   // freed once the GPU is idle
    g_dead = texture;
    pthread_mutex_unlock(&g_lock);
}

// Identify the shooter sprite by its source rectangle, independent of
// texture padding and rotation. Use the diagonal midpoint for moving frogs.
static void track_frog(const Image *image, const ZvkVertex *v) {
    float u = fmaxf(v[0].u, fmaxf(v[1].u, v[2].u)) - fminf(v[0].u, fminf(v[1].u, v[2].u));
    float t = fmaxf(v[0].v, fmaxf(v[1].v, v[2].v)) - fminf(v[0].v, fminf(v[1].v, v[2].v));
    int w = (int)(u * image->width + 0.5f), h = (int)(t * image->height + 0.5f);
#ifdef ZUMA_REVENGE
    if (!((w == 109 && h == 94) || (w == 110 && h == 97))) return;
#else
    if (w != 108 || h != 108) return;
#endif
    for (int i = 0; i < 3; ++i) {
        const ZvkVertex *a = &v[i], *b = &v[(i+1)%3];
        if (fabsf(a->u-b->u) < u || fabsf(a->v-b->v) < t) continue;
        drawing_frog = (Frog){ true, (a->x+b->x)/2, (a->y+b->y)/2 };
        break;
    }
}

void zvk_draw(const ZvkState *state, const ZvkVertex *vertices, uint32_t count) {
    VkDeviceSize size = (VkDeviceSize)count * sizeof(ZvkVertex);
    if (!count || size > VERTEX_BYTES) return;
    pthread_mutex_lock(&g_lock);
    initialize();
    if (g_vertices.used + size > g_vertices.size) flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
    ZvkTexture *texture = state->texture && state->texture->initialized ? state->texture : g_white;
    if (texture != g_white && count >= 3 && !drawing_frog.visible) {
        uint32_t end = state->topology == ZVK_TRIANGLES ? count : 3;
        for (uint32_t i = 0; i+2 < end && !drawing_frog.visible; i += 3)
            track_frog(&texture->image, vertices+i);
    }
    VkPipeline pipeline = pipeline_for(state);
    begin_pass();
    VkDeviceSize offset = g_vertices.used;
    memcpy(g_vertices.map + offset, vertices, size);
    g_vertices.used += size;
    VkViewport viewport = { 0, 0, (float)g_target.width, (float)g_target.height, 0, 1 };
    VkRect2D scissor = { { 0, 0 }, { g_target.width, g_target.height } };
    float scale[2] = { 2.0f / (float)g_width, 2.0f / (float)g_height };
    vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdSetViewport(g_cmd, 0, 1, &viewport);
    vkCmdSetScissor(g_cmd, 0, 1, &scissor);
    vkCmdPushConstants(g_cmd, g_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 8, scale);
    vkCmdBindDescriptorSets(g_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, 1,
                            &texture->sets[(state->linear ? 1 : 0) | (state->wrap ? 2 : 0)],
                            0, NULL);
    vkCmdBindVertexBuffers(g_cmd, 0, 1, &g_vertices.buffer, &offset);
    vkCmdDraw(g_cmd, count, 1, 0, 0);
    ++g_draws;
    pthread_mutex_unlock(&g_lock);
}

void zvk_clear(const int32_t *rect, uint32_t argb) {
    pthread_mutex_lock(&g_lock);
    initialize();
    begin_pass();
    float sx = (float)g_target.width / (float)g_width;
    float sy = (float)g_target.height / (float)g_height;
    int32_t l = 0, t = 0, r = (int32_t)g_width, b = (int32_t)g_height;
    if (rect) {
        if (rect[0] > l) l = rect[0];
        if (rect[1] > t) t = rect[1];
        if (rect[2] < r) r = rect[2];
        if (rect[3] < b) b = rect[3];
    }
    if (r > l && b > t) {
        VkClearAttachment clear = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .clearValue.color.float32 = {
                ((argb >> 16) & 255) / 255.0f, ((argb >> 8) & 255) / 255.0f,
                (argb & 255) / 255.0f, 1.0f } };
        VkClearRect area = {
            { { (int32_t)(l * sx), (int32_t)(t * sy) },
              { (uint32_t)((r - l) * sx + 0.5f), (uint32_t)((b - t) * sy + 0.5f) } }, 0, 1 };
        if (area.rect.offset.x + area.rect.extent.width > g_target.width)
            area.rect.extent.width = g_target.width - area.rect.offset.x;
        if (area.rect.offset.y + area.rect.extent.height > g_target.height)
            area.rect.extent.height = g_target.height - area.rect.offset.y;
        vkCmdClearAttachments(g_cmd, 1, &clear, 1, &area);
    }
    pthread_mutex_unlock(&g_lock);
}

static void blit(VkImage from, int32_t fw, int32_t fh, VkImage to, VkImageLayout to_layout,
                 int32_t x, int32_t y, int32_t w, int32_t h) {
    VkImageBlit region = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { fw, fh, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { x, y, 0 }, { x + w, y + h, 1 } } };
    vkCmdBlitImage(g_cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, to_layout,
                   1, &region, VK_FILTER_LINEAR);
}

void zvk_readback(uint32_t *argb) {
    pthread_mutex_lock(&g_lock);
    ++g_readbacks;
    initialize();
    ensure_buffer(&g_readback, (VkDeviceSize)g_width * g_height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    begin();
    end_pass();
    barrier(g_target.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    blit(g_target.image, g_target.width, g_target.height, g_logical.image,
         VK_IMAGE_LAYOUT_GENERAL, 0, 0, g_width, g_height);
    barrier(g_logical.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy copy = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { g_width, g_height, 1 } };
    vkCmdCopyImageToBuffer(g_cmd, g_logical.image, VK_IMAGE_LAYOUT_GENERAL,
                           g_readback.buffer, 1, &copy);
    barrier(g_target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
    copy_pixels(argb, (const uint32_t *)g_readback.map, (size_t)g_width * g_height * 4u);
    pthread_mutex_unlock(&g_lock);
}

static void swapchain_destroy(void) {
    free(g_swap_images);
    g_swap_images = NULL;
    g_swap_count = 0;
    if (g_swapchain) vkDestroySwapchainKHR(g_device, g_swapchain, NULL);
    g_swapchain = VK_NULL_HANDLE;
}

static void surface_destroy(void) {
    swapchain_destroy();
    if (g_surface) vkDestroySurfaceKHR(g_instance, g_surface, NULL);
    g_surface = VK_NULL_HANDLE;
}

static bool swapchain_create(void) {
    if (!g_window) return false;
    if (!g_surface) {
        VkAndroidSurfaceCreateInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = g_window };
        if (vkCreateAndroidSurfaceKHR(g_instance, &info, NULL, &g_surface) != VK_SUCCESS)
            return false;
    }
    VkBool32 supported = 0;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(g_gpu, g_family, g_surface, &supported) != VK_SUCCESS || !supported)
        return false;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_gpu, g_surface, &caps) != VK_SUCCESS)
        return false;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return false;
    uint32_t count = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &count, NULL) != VK_SUCCESS || !count) return false;
    VkSurfaceFormatKHR *formats = calloc(count, sizeof(*formats));
    if (!formats) return false;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &count, formats) != VK_SUCCESS || !count) {
        free(formats);
        return false;
    }
    VkSurfaceFormatKHR format = formats[0];
    for (uint32_t i = 0; i < count; ++i)
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM ||
            formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) { format = formats[i]; break; }
    free(formats);
    if (format.format == VK_FORMAT_UNDEFINED) format.format = VK_FORMAT_R8G8B8A8_UNORM;
    int32_t width = ANativeWindow_getWidth(g_window), height = ANativeWindow_getHeight(g_window);
    if (width <= 0 || height <= 0) return false;
    VkExtent2D extent = { (uint32_t)width, (uint32_t)height };
    if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
    if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
    if (extent.width > caps.maxImageExtent.width) extent.width = caps.maxImageExtent.width;
    if (extent.height > caps.maxImageExtent.height) extent.height = caps.maxImageExtent.height;
    if (!extent.width || !extent.height) return false;
    uint32_t requested = caps.minImageCount + 1;
    if (caps.maxImageCount && requested > caps.maxImageCount) requested = caps.maxImageCount;
    VkCompositeAlphaFlagsKHR alpha = caps.supportedCompositeAlpha;
    if (!alpha) return false;
    VkSwapchainCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_surface,
        .minImageCount = requested,
        .imageFormat = format.format, .imageColorSpace = format.colorSpace,
        .imageExtent = extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform,
        .compositeAlpha = alpha & (0u - alpha),
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE };
    if (vkCreateSwapchainKHR(g_device, &info, NULL, &g_swapchain) != VK_SUCCESS) return false;
    if (vkGetSwapchainImagesKHR(g_device, g_swapchain, &g_swap_count, NULL) != VK_SUCCESS || !g_swap_count) {
        swapchain_destroy();
        return false;
    }
    g_swap_images = calloc(g_swap_count, sizeof(*g_swap_images));
    if (!g_swap_images || vkGetSwapchainImagesKHR(g_device, g_swapchain, &g_swap_count, g_swap_images) != VK_SUCCESS || !g_swap_count) {
        swapchain_destroy();
        return false;
    }
    g_extent = extent;
    LOG("swapchain %ux%u, game %ux%u", extent.width, extent.height, g_width, g_height);
    return true;
}

void zvk_set_original_aspect(bool enabled) {
    pthread_mutex_lock(&g_view_lock);
    original_aspect = enabled;
    pthread_mutex_unlock(&g_view_lock);
}

static View letterbox(void) {
    View v = { 0, 0, g_extent.width, g_extent.height, g_width, g_height };
    pthread_mutex_lock(&g_view_lock);
    if (original_aspect) {
        if (v.w * 3 > v.h * 4) v.w = v.h * 4 / 3;
        else v.h = v.w * 3 / 4;
        v.x = (g_extent.width - v.w) / 2;
        v.y = (g_extent.height - v.h) / 2;
    }
    g_view = v;
    displayed_frog = drawing_frog;
    drawing_frog = (Frog){0};
    pthread_mutex_unlock(&g_view_lock);
    return v;
}

void zvk_set_window(ANativeWindow *window) {
    pthread_mutex_lock(&g_lock);
    if (g_ready) {
        flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
        vkDeviceWaitIdle(g_device);
        surface_destroy();
    }
    g_window = window;
    if (window) {
        g_screen_w = (uint32_t)ANativeWindow_getWidth(window);
        g_screen_h = (uint32_t)ANativeWindow_getHeight(window);
    }
    pthread_mutex_unlock(&g_lock);
}

// Every five seconds: frame rate and what each frame cost.
static void report(void) {
    static struct timespec since;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    ++g_frames;
    double seconds = (double)(now.tv_sec - since.tv_sec) + (now.tv_nsec - since.tv_nsec) / 1e9;
    if (seconds < 5.0) return;
    if (since.tv_sec)
        LOG("%.1f fps, per frame: %u draws, %u uploads, %u readbacks", g_frames / seconds,
            g_draws / g_frames, g_uploads / g_frames, g_readbacks / g_frames);
    since = now;
    g_frames = g_draws = g_uploads = g_readbacks = 0;
}

void zvk_present(void) {
    pthread_mutex_lock(&g_lock);
    initialize();
    report();
#ifdef ZUMA_REVENGE
    finish_frame();
    end_pass();
#else
    flush(VK_NULL_HANDLE, VK_NULL_HANDLE);
#endif
    if (!g_swapchain && !swapchain_create()) {
        pthread_mutex_unlock(&g_lock);
        usleep(16000);   // backgrounded: keep the game loop from spinning
        return;
    }
    uint32_t index = 0;
    VkResult result = vkAcquireNextImageKHR(g_device, g_swapchain, UINT64_MAX, g_acquired,
                                            VK_NULL_HANDLE, &index);
    if ((result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) || index >= g_swap_count) {
        vkDeviceWaitIdle(g_device);
        swapchain_destroy();
        if (result == VK_ERROR_SURFACE_LOST_KHR) surface_destroy();
        pthread_mutex_unlock(&g_lock);
        return;
    }
    begin();
    View view = letterbox();
    VkImage image = g_swap_images[index];
    barrier(g_target.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (view.w != g_extent.width || view.h != g_extent.height) {
        VkClearColorValue black = { { 0, 0, 0, 1 } };
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(g_cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        barrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    blit(g_target.image, g_target.width, g_target.height, image,
         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, view.x, view.y, view.w, view.h);
    barrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    barrier(g_target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    flush(g_acquired, g_rendered);
    VkPresentInfoKHR present = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
        .pWaitSemaphores = &g_rendered, .swapchainCount = 1,
        .pSwapchains = &g_swapchain, .pImageIndices = &index };
    result = vkQueuePresentKHR(g_queue, &present);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR) {
        vkDeviceWaitIdle(g_device);
        surface_destroy();
    }
    pthread_mutex_unlock(&g_lock);
}

void zvk_window_to_logical(float x, float y, int32_t *out_x, int32_t *out_y) {
    pthread_mutex_lock(&g_view_lock);
    View v = g_view;
    pthread_mutex_unlock(&g_view_lock);
    int32_t gx = (int32_t)((x - v.x) * v.width / v.w);
    int32_t gy = (int32_t)((y - v.y) * v.height / v.h);
    *out_x = gx < 0 ? 0 : gx >= (int32_t)v.width ? (int32_t)v.width - 1 : gx;
    *out_y = gy < 0 ? 0 : gy >= (int32_t)v.height ? (int32_t)v.height - 1 : gy;
}

bool zvk_on_frog(float x, float y) {
    pthread_mutex_lock(&g_view_lock);
    View v = g_view;
    Frog frog = displayed_frog;
    pthread_mutex_unlock(&g_view_lock);
    float dx = (x - v.x) * v.width / v.w - frog.x;
    float dy = (y - v.y) * v.height / v.h - frog.y;
    return frog.visible && dx*dx + dy*dy <= 40*40;
}
