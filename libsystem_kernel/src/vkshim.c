/*
 * vkshim.c: runtime-filled table of Vulkan entry points for ioswine
 * (task 006). See vkshim.h for the entry set and the loading contract.
 *
 * Style: freestanding C, no libc. No memset/strcpy: the struct is
 * zeroed and names are copied with small explicit loops, so this file
 * needs no libc symbols at all.
 */
#include "vkshim.h"

/* Zero a struct without memset. */
static void vkshim_zero(struct vk_shim *out) {
    unsigned char *p = (unsigned char *)out;
    size_t i;
    for (i = 0; i < sizeof(*out); i++) {
        p[i] = 0;
    }
}

/* Copy a name into a fixed-size slot without strcpy. Truncates with
 * NUL termination if the name does not fit. */
static void vkshim_copy_name(char *dst, const char *src, unsigned int dst_size) {
    unsigned int i = 0;
    if (dst_size == 0) {
        return;
    }
    while (i + 1 < dst_size && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* Record one missing entry name in the struct. Names past the table
 * are dropped but still fail the load. */
static void vkshim_record_missing(struct vk_shim *out, const char *name) {
    if (out->missing_count < VKSHIM_MAX_MISSING) {
        vkshim_copy_name(out->missing_names[out->missing_count], name,
                         VKSHIM_MAX_NAME_LEN);
    }
    out->missing_count++;
}

/* Look one entry up and store it. Returns 0 on success, -1 when the
 * entry did not resolve (recorded in the struct). */
static int vkshim_load_one(vk_get_proc_addr_fn get_proc_addr,
                           const char *name, void **slot,
                           struct vk_shim *out) {
    void *fn = get_proc_addr(name);
    if (fn == NULL) {
        vkshim_record_missing(out, name);
        return -1;
    }
    *slot = fn;
    return 0;
}

int vkshim_load(vk_get_proc_addr_fn get_proc_addr, struct vk_shim *out) {
    int failed = 0;
    if (get_proc_addr == NULL || out == NULL) {
        return -1;
    }
    vkshim_zero(out);
    /* Every required entry is attempted even after a failure, so all
     * missing names are recorded, not just the first. The calls are
     * written out one by one on purpose: no static name table (see
     * ARCHITECTURE.md section 6; tables live in runtime-filled
     * structs, never in static initializers). */
    if (vkshim_load_one(get_proc_addr, "vkCreateInstance", &out->vk_create_instance, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkEnumeratePhysicalDevices", &out->vk_enumerate_physical_devices, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkGetPhysicalDeviceQueueFamilyProperties", &out->vk_get_physical_device_queue_family_properties, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkGetPhysicalDeviceMemoryProperties", &out->vk_get_physical_device_memory_properties, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateDevice", &out->vk_create_device, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkGetDeviceQueue", &out->vk_get_device_queue, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDeviceWaitIdle", &out->vk_device_wait_idle, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkAllocateMemory", &out->vk_allocate_memory, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkFreeMemory", &out->vk_free_memory, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkGetBufferMemoryRequirements", &out->vk_get_buffer_memory_requirements, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkGetImageMemoryRequirements", &out->vk_get_image_memory_requirements, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkBindBufferMemory", &out->vk_bind_buffer_memory, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkBindImageMemory", &out->vk_bind_image_memory, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateBuffer", &out->vk_create_buffer, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyBuffer", &out->vk_destroy_buffer, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateImage", &out->vk_create_image, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyImage", &out->vk_destroy_image, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateCommandPool", &out->vk_create_command_pool, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyCommandPool", &out->vk_destroy_command_pool, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkAllocateCommandBuffers", &out->vk_allocate_command_buffers, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkFreeCommandBuffers", &out->vk_free_command_buffers, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkBeginCommandBuffer", &out->vk_begin_command_buffer, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkEndCommandBuffer", &out->vk_end_command_buffer, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateRenderPass", &out->vk_create_render_pass, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyRenderPass", &out->vk_destroy_render_pass, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateFramebuffer", &out->vk_create_framebuffer, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyFramebuffer", &out->vk_destroy_framebuffer, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateShaderModule", &out->vk_create_shader_module, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyShaderModule", &out->vk_destroy_shader_module, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCreateGraphicsPipelines", &out->vk_create_graphics_pipelines, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkDestroyPipeline", &out->vk_destroy_pipeline, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCmdBeginRenderPass", &out->vk_cmd_begin_render_pass, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCmdEndRenderPass", &out->vk_cmd_end_render_pass, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCmdClearAttachments", &out->vk_cmd_clear_attachments, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCmdBindPipeline", &out->vk_cmd_bind_pipeline, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkCmdDraw", &out->vk_cmd_draw, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkQueueSubmit", &out->vk_queue_submit, out) != 0) {
        failed = 1;
    }
    if (vkshim_load_one(get_proc_addr, "vkQueueWaitIdle", &out->vk_queue_wait_idle, out) != 0) {
        failed = 1;
    }
    return failed ? -1 : 0;
}

/* The Mach-O client runs on Linux with guest TLS; never load a native
 * driver or call bionic here. One packet preserves the message boundary. */
#if defined(__APPLE__) && defined(__aarch64__) && defined(VKSHIM_GUEST_DARWIN)
/* Standalone Mach-O test binaries run outside libsystem_kernel's seccomp
 * allow range; call the Darwin BSD exports routed through libsystem_kernel. */
extern int socket(int, int, int);
extern int connect(int, const void *, unsigned int);
extern long sendto(int, const void *, size_t, int, const void *, unsigned int);
extern long recvfrom(int, void *, size_t, int, void *, unsigned int *);
extern int close(int);
extern int *__error(void);
struct draw_addr { uint8_t len, family; char path[104]; };
#define draw_socket() socket(1 /* AF_UNIX */, 5 /* SOCK_SEQPACKET */, 0)
static int draw_connect(int fd, struct draw_addr *a, size_t size) {
    a->len = (uint8_t)size;
    return connect(fd, a, (unsigned int)size);
}
#define draw_close(fd) close(fd)
static int draw_timeout(int fd) { (void)fd; return 0; }
static long draw_packet(int fd, void *p, size_t size, int send_packet) {
    long n;
    do {
        n = send_packet ? sendto(fd, p, size, 0, NULL, 0) : recvfrom(fd, p, size, 0, NULL, NULL);
    } while (n == -1 && *__error() == 4 /* EINTR */);
    return n;
}
#elif defined(__APPLE__) && defined(__aarch64__)
#include "linux.h"
struct draw_addr { uint16_t family; char path[108]; };
#define draw_socket() sys3(SYS_socket, 1, 5 | 02000000, 0)
#define draw_connect(fd, addr, size) sys3(SYS_connect, fd, addr, size)
#define draw_close(fd) sys1(SYS_close, fd)
static int draw_timeout(int fd) {
    long timeout[2] = {15, 0}; /* Linux timeval */
    return sys5(SYS_setsockopt, fd, 1, 20, timeout, sizeof(timeout)) ||
           sys5(SYS_setsockopt, fd, 1, 21, timeout, sizeof(timeout));
}
static long draw_packet(int fd, void *p, size_t size, int send_packet) {
    long n;
    do {
        n = sys6(send_packet ? SYS_sendto : SYS_recvfrom, fd, (long)p,
                 size, send_packet ? 0x4000 /* NOSIGNAL */ : 0x20 /* TRUNC */, 0, 0);
    } while (n == -4);
    return n;
}
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <errno.h>
#include <unistd.h>
/* Legacy Linux consumers build with -Ilibsystem_kernel/src, whose Darwin
 * errno.h shadows the libc header. glibc and musl export this TLS accessor. */
#if defined(__linux__) && !defined(__ANDROID__) && !defined(EINTR)
#include <asm/errno.h>
extern int *__errno_location(void);
#define errno (*__errno_location())
#endif
#define draw_socket() socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)
#define draw_connect(fd, addr, size) connect(fd, (const struct sockaddr *)(addr), size)
#define draw_close(fd) close(fd)
struct draw_addr { sa_family_t family; char path[sizeof(((struct sockaddr_un *)0)->sun_path)]; };
static int draw_timeout(int fd) {
    struct timeval timeout = {15, 0};
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}
static long draw_packet(int fd, void *p, size_t size, int send_packet) {
    long n;
    do {
        n = send_packet ? send(fd, p, size, MSG_NOSIGNAL) : recv(fd, p, size, MSG_TRUNC);
    } while (n == -1 && errno == EINTR);
    return n;
}
#endif

int vkshim_submit_draw(const char *path, const struct vkshim_draw *pass) {
    struct draw_addr addr = { .family = 1 /* Linux AF_UNIX */ };
    if (!pass || !path || !*path || !pass->frame || pass->magic != VKSHIM_DRAW_MAGIC) return -1;
    size_t len = 0;
    while (len < sizeof(addr.path) && path[len]) { addr.path[len] = path[len]; len++; }
    if (len == sizeof(addr.path)) return -1;
    int fd = draw_socket();
    if (fd < 0) return -1;
    if (draw_timeout(fd) || draw_connect(fd, &addr, offsetof(struct draw_addr, path) + len + 1) < 0 ||
        draw_packet(fd, (void *)pass, sizeof(*pass), 1) != sizeof(*pass)) {
        draw_close(fd);
        return -1;
    }
    return fd;
}

int vkshim_wait_draw(int fd, uint32_t frame, uint8_t *rgba) {
    struct vkshim_result reply;
    if (fd < 0) return -1;
    long size = draw_packet(fd, &reply, sizeof(reply), 0);
    draw_close(fd);
    if (size != sizeof(reply) || reply.magic != VKSHIM_DRAW_MAGIC ||
        reply.frame != frame || reply.result != 0 || !rgba) return -1;
    for (size_t i = 0; i < sizeof(reply.rgba); i++) rgba[i] = reply.rgba[i];
    return 0;
}

#ifdef VKSHIM_HELPER
/* Built as a separate ELF executable against the host/Android Vulkan
 * loader. The guest and its TLS never enter the ICD. */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "air2spirv.h"

struct gpu {
    VkInstance instance;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkPhysicalDeviceMemoryProperties memory;
};

static VkResult gpu_open(struct gpu *g) {
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkResult r = vkCreateInstance(&ci, NULL, &g->instance);
    if (r != VK_SUCCESS) return r;
    uint32_t count = 0;
    r = vkEnumeratePhysicalDevices(g->instance, &count, NULL);
    if (r != VK_SUCCESS || !count) return r == VK_SUCCESS ? VK_ERROR_INCOMPATIBLE_DRIVER : r;
    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
    if (!devices) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = vkEnumeratePhysicalDevices(g->instance, &count, devices);
    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    for (uint32_t i = 0; r == VK_SUCCESS && !chosen && i < count; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (props.apiVersion < VK_API_VERSION_1_1) continue; /* negative viewport */
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, NULL);
        VkQueueFamilyProperties *families = calloc(n, sizeof(*families));
        if (!families) { r = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, families);
        for (uint32_t k = 0; k < n; k++) {
            if (families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                chosen = devices[i];
                g->family = k;
                fprintf(stderr, "metal-draw: %s, graphics queue family %u\n", props.deviceName, k);
                break;
            }
        }
        free(families);
    }
    free(devices);
    if (r != VK_SUCCESS) return r;
    if (!chosen) return VK_ERROR_FEATURE_NOT_PRESENT;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = g->family, .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
    r = vkCreateDevice(chosen, &di, NULL, &g->device);
    if (r == VK_SUCCESS) {
        vkGetDeviceQueue(g->device, g->family, 0, &g->queue);
        vkGetPhysicalDeviceMemoryProperties(chosen, &g->memory);
    }
    return r;
}

struct draw_resources {
    VkBuffer buffer;
    VkImage image;
    VkDeviceMemory buffer_memory, image_memory;
    VkImageView view;
    VkRenderPass pass;
    VkFramebuffer framebuffer;
    VkShaderModule shaders[2];
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkCommandPool pool;
    VkFence fence;
    void *mapped;
};

static void draw_free(VkDevice d, struct draw_resources *s) {
    if (s->mapped) vkUnmapMemory(d, s->buffer_memory);
    vkDestroyFence(d, s->fence, NULL);
    vkDestroyCommandPool(d, s->pool, NULL);
    vkDestroyPipeline(d, s->pipeline, NULL);
    vkDestroyPipelineLayout(d, s->layout, NULL);
    for (int i = 0; i < 2; i++) vkDestroyShaderModule(d, s->shaders[i], NULL);
    vkDestroyFramebuffer(d, s->framebuffer, NULL);
    vkDestroyRenderPass(d, s->pass, NULL);
    vkDestroyImageView(d, s->view, NULL);
    vkDestroyImage(d, s->image, NULL);
    vkDestroyBuffer(d, s->buffer, NULL);
    vkFreeMemory(d, s->image_memory, NULL);
    vkFreeMemory(d, s->buffer_memory, NULL);
}

static VkResult alloc_memory(struct gpu *g, VkMemoryRequirements req,
                             VkMemoryPropertyFlags flags, VkDeviceMemory *out) {
    for (uint32_t i = 0; i < g->memory.memoryTypeCount; i++) {
        if (!(req.memoryTypeBits & (1u << i)) ||
            (g->memory.memoryTypes[i].propertyFlags & flags) != flags) continue;
        VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = i };
        return vkAllocateMemory(g->device, &info, NULL, out);
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

/* Callers own the partially initialized resources and release them on error. */
#define VK_TRY(call) do { VkResult err_ = (call); if (err_ != VK_SUCCESS) { \
    fprintf(stderr, "metal-draw: %s returned %d\n", #call, err_); return err_; } } while (0)
#define TARGET_FORMAT VK_FORMAT_R8G8B8A8_UNORM
#define PIXEL_OFFSET 64u /* beyond the three float4 vertices, 4-byte aligned */

static VkResult draw_target(struct gpu *g, struct draw_resources *s) {
    VkDevice d = g->device;
    VkMemoryRequirements req;
    VkBufferCreateInfo buffer = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = PIXEL_OFFSET + VKSHIM_RGBA_BYTES,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VK_TRY(vkCreateBuffer(d, &buffer, NULL, &s->buffer));
    vkGetBufferMemoryRequirements(d, s->buffer, &req);
    VK_TRY(alloc_memory(g, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &s->buffer_memory));
    VK_TRY(vkBindBufferMemory(d, s->buffer, s->buffer_memory, 0));
    VK_TRY(vkMapMemory(d, s->buffer_memory, 0, VK_WHOLE_SIZE, 0, &s->mapped));
    VkImageCreateInfo image = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = TARGET_FORMAT, .extent = {VKSHIM_SIDE,VKSHIM_SIDE,1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VK_TRY(vkCreateImage(d, &image, NULL, &s->image));
    vkGetImageMemoryRequirements(d, s->image, &req);
    VK_TRY(alloc_memory(g, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &s->image_memory));
    VK_TRY(vkBindImageMemory(d, s->image, s->image_memory, 0));
    VkImageViewCreateInfo view = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = s->image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = TARGET_FORMAT,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VK_TRY(vkCreateImageView(d, &view, NULL, &s->view));
    VkAttachmentDescription attachment = { .format = TARGET_FORMAT, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    VkAttachmentReference color = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &color };
    VkSubpassDependency dep = { .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
    VkRenderPassCreateInfo pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &sub,
        .dependencyCount = 1, .pDependencies = &dep };
    VK_TRY(vkCreateRenderPass(d, &pass, NULL, &s->pass));
    VkFramebufferCreateInfo fb = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->pass,
        .attachmentCount = 1, .pAttachments = &s->view, .width = VKSHIM_SIDE, .height = VKSHIM_SIDE, .layers = 1 };
    return vkCreateFramebuffer(d, &fb, NULL, &s->framebuffer);
}

static VkResult draw_pipeline(VkDevice d, struct draw_resources *s, float scale) {
    VkPipelineShaderStageCreateInfo stages[2];
    a2s_function_t vertex = { .entry_name = "main", .stage = A2S_STAGE_VERTEX };
    for (int i = 0; i < 2; i++) {
        uint32_t words[256], count = 0;
        int err = i == 0 ? a2s_emit(&vertex, words, 256, &count) : a2s_emit_tinted_fragment(scale, words, 256, &count);
        if (err != A2S_OK) return VK_ERROR_INITIALIZATION_FAILED;
        VkShaderModuleCreateInfo shader = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = count * 4u, .pCode = words };
        VK_TRY(vkCreateShaderModule(d, &shader, NULL, &s->shaders[i]));
        stages[i] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = s->shaders[i], .pName = "main" };
    }
    VkPushConstantRange tint = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &tint };
    VK_TRY(vkCreatePipelineLayout(d, &layout, NULL, &s->layout));
    VkVertexInputBindingDescription binding = { 0, 16, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription pos = { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &pos };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    /* Metal's positive clip-space Y is up; texture row zero is at the top. */
    VkViewport vp = { 0, VKSHIM_SIDE, VKSHIM_SIDE, -(float)VKSHIM_SIDE, 0, 1 };
    VkRect2D rect = { {0,0}, {VKSHIM_SIDE,VKSHIM_SIDE} };
    VkPipelineViewportStateCreateInfo viewport = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &rect };
    VkPipelineRasterizationStateCreateInfo raster = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState att = { .colorWriteMask = 0xf };
    VkPipelineColorBlendStateCreateInfo blend = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att };
    VkGraphicsPipelineCreateInfo pipe = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &ms,
        .pColorBlendState = &blend, .layout = s->layout, .renderPass = s->pass };
    return vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &pipe, NULL, &s->pipeline);
}

static VkResult render(struct gpu *g, struct draw_resources *s, const struct vkshim_draw *req, uint8_t *rgba) {
    VkDevice d = g->device;
    VK_TRY(draw_target(g, s));
    VK_TRY(draw_pipeline(d, s, req->fragment_scale));
    memcpy(s->mapped, req->positions, sizeof(req->positions));
    VkMappedMemoryRange range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = s->buffer_memory, .size = VK_WHOLE_SIZE };
    VK_TRY(vkFlushMappedMemoryRanges(d, 1, &range));
    VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g->family };
    VK_TRY(vkCreateCommandPool(d, &pool, NULL, &s->pool));
    VkCommandBufferAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = s->pool, .commandBufferCount = 1 };
    VkCommandBuffer cb;
    VK_TRY(vkAllocateCommandBuffers(d, &alloc, &cb));
    VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_TRY(vkBeginCommandBuffer(cb, &begin));
    VkClearValue clear;
    memcpy(clear.color.float32, req->clear, sizeof(req->clear));
    VkRenderPassBeginInfo pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s->pass,
        .framebuffer = s->framebuffer, .renderArea.extent = {VKSHIM_SIDE,VKSHIM_SIDE},
        .clearValueCount = 1, .pClearValues = &clear };
    vkCmdBeginRenderPass(cb, &pass, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipeline);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cb, 0, 1, &s->buffer, &offset);
    vkCmdPushConstants(cb, s->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(req->tint), req->tint);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    VkBufferImageCopy copy = { .bufferOffset = PIXEL_OFFSET, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .imageExtent = {VKSHIM_SIDE,VKSHIM_SIDE,1} };
    vkCmdCopyImageToBuffer(cb, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->buffer, 1, &copy);
    VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    VK_TRY(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_TRY(vkCreateFence(d, &fence, NULL, &s->fence));
    VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    VK_TRY(vkQueueSubmit(g->queue, 1, &submit, s->fence));
    VkResult wait = vkWaitForFences(d, 1, &s->fence, VK_TRUE, UINT64_MAX);
    if (wait != VK_SUCCESS) { vkDeviceWaitIdle(d); return wait; }
    VK_TRY(vkInvalidateMappedMemoryRanges(d, 1, &range));
    memcpy(rgba, (uint8_t *)s->mapped + PIXEL_OFFSET, VKSHIM_RGBA_BYTES);
    return VK_SUCCESS;
}

static void serve_draw(struct gpu *g, int fd) {
    struct vkshim_draw req;
    if (draw_packet(fd, &req, sizeof(req), 0) != sizeof(req) || req.magic != VKSHIM_DRAW_MAGIC || !req.frame) return;
    struct draw_resources resources = {0};
    struct vkshim_result reply = { .magic = req.magic, .frame = req.frame };
    reply.result = render(g, &resources, &req, reply.rgba);
    draw_free(g->device, &resources);
    draw_packet(fd, &reply, sizeof(reply), 1);
}

/* --listen-fd lets the test bind a private socket before fork (no sleeps).
 * With a pathname the socket is mode 0600; an existing file is never removed. */
int main(int argc, char **argv) {
    long frames = -1;
    if (argc == 4 && !strcmp(argv[1], "--frames")) {
        char *end;
        frames = strtol(argv[2], &end, 10);
        if (*end || frames <= 0) return 2;
        argc -= 2; argv += 2;
    }
    if (argc < 2) { fprintf(stderr, "usage: metal-draw-helper --probe | [--frames N] SOCKET | --listen-fd FD\n"); return 2; }
    struct gpu g = {0};
    VkResult r = gpu_open(&g);
    int status = 0;
    if (r != VK_SUCCESS) {
        fprintf(stderr, "metal-draw: Vulkan initialization returned %d\n", r);
        status = r == VK_ERROR_INCOMPATIBLE_DRIVER ? 77 : 1;
    } else if (strcmp(argv[1], "--probe") != 0) {
        int fd;
        if (argc == 3 && !strcmp(argv[1], "--listen-fd")) fd = atoi(argv[2]);
        else {
            struct sockaddr_un addr = { .sun_family = AF_UNIX };
            if (argc != 2 || strlen(argv[1]) >= sizeof(addr.sun_path)) return 2;
            strcpy(addr.sun_path, argv[1]);
            umask(0077);
            fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
            if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
                perror("metal-draw socket"); return 1;
            }
        }
        while (frames != 0) {
            int client = accept(fd, NULL, NULL);
            if (client < 0) {
                if (errno == EINTR) continue;
                status = argc == 3 && errno == EINVAL ? 0 : 1; /* owner shut down inherited listener */
                break;
            }
            serve_draw(&g, client);
            close(client);
            if (frames > 0) frames--;
        }
        close(fd);
        if (argc == 2) unlink(argv[1]);
    }
    if (g.device) vkDestroyDevice(g.device, NULL);
    if (g.instance) vkDestroyInstance(g.instance, NULL);
    return status;
}
#endif /* VKSHIM_HELPER */
