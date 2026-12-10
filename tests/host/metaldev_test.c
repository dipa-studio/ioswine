/* C/selector ABI, wire error paths, and real Vulkan offscreen pixels.
 * Run from the repository root. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mock_objc.h"
#include "vkshim.h"
#include "../apps/MetalTriangle/TriangleShaders.h"
#include "../../gpu/turnip/src/turnip_vktypes.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (cond) { \
        printf("PASS %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } else { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_METHOD(cls, sel) do { \
    g_checks++; \
    if (mock_lookup_method((cls), (sel)) != NULL) { \
        printf("PASS %s:%d: method %s registered\n", __FILE__, __LINE__, (sel)); \
    } else { \
        g_failures++; \
        printf("FAIL %s:%d: method %s missing\n", __FILE__, __LINE__, (sel)); \
    } \
} while (0)

/* Stub Vulkan get_proc_addr: resolves every name to one stub function. */
static int stub_vk_fn(void) {
    return 0;
}

static void *stub_get_proc_addr(const char *name) {
    (void)name;
    return (void *)stub_vk_fn;
}

/* Same, but vkQueueSubmit does not resolve (vkshim_load failure path). */
static void *missing_submit_get_proc_addr(const char *name) {
    if (strcmp(name, "vkQueueSubmit") == 0) {
        return NULL;
    }
    return (void *)stub_vk_fn;
}

/* Descriptors and NSString are the only foreign objects in this ABI test.
 * All device/encoder/texture methods are the production registered IMPs. */
static int descriptor_class;
struct descriptor {
    void *isa;
    const char *text;
    void *texture, *vertex, *fragment;
};
static void *class_of(const void *obj) { return *(void *const *)obj; }
static void *construct(void *cls, void *obj) { *(void **)obj = cls; return obj; }
static signed char add(void *cls, void *sel, void *imp, const char *types) {
    return mock_class_add_method(cls, sel, imp, types) == 0;
}
static void *selector(const char *s) { return (void *)s; }
static void *lookup_class(const char *s) {
    return !strcmp(s, "NSObject") ? (void *)&descriptor_class : mock_get_class(s);
}
static void *desc_id(void *obj, void *sel) {
    struct descriptor *d = obj;
    if (!strcmp(sel, "UTF8String")) return (void *)d->text;
    if (!strcmp(sel, "texture")) return d->texture;
    if (!strcmp(sel, "vertexFunction")) return d->vertex;
    if (!strcmp(sel, "fragmentFunction")) return d->fragment;
    return obj; /* colorAttachments */
}
static void *indexed(void *obj, void *sel, unsigned long i) { (void)sel; return i ? NULL : obj; }
static struct mtl_clear clear(void *obj, void *sel) { (void)obj; (void)sel; return (struct mtl_clear){0,0,0,1}; }
static unsigned long desc_uint(void *obj, void *sel) {
    (void)obj;
    if (!strcmp(sel,"width") || !strcmp(sel,"height")) return 64;
    if (!strcmp(sel,"textureType") || !strcmp(sel,"loadAction")) return 2;
    if (!strcmp(sel,"pixelFormat")) return 70;
    return 1;
}
static _Bool no_blend(void *obj, void *sel) { (void)obj; (void)sel; return 0; }
static void *method_imp(void *method) { return method; }
static void *get_method(void *cls, void *sel) {
    if (cls != &descriptor_class) return mock_lookup_method(cls, sel);
    if (!strcmp(sel,"objectAtIndexedSubscript:")) return indexed;
    if (!strcmp(sel,"clearColor")) return clear;
    if (!strcmp(sel,"isBlendingEnabled")) return no_blend;
    if (!strcmp(sel,"UTF8String") || !strcmp(sel,"texture") || !strcmp(sel,"colorAttachments") ||
        !strcmp(sel,"vertexFunction") || !strcmp(sel,"fragmentFunction")) return desc_id;
    return desc_uint;
}
static void *resolve_objc(const char *s) {
    if (!strcmp(s,"objc_allocateClassPair")) return mock_allocate_class_pair;
    if (!strcmp(s,"class_addMethod")) return add;
    if (!strcmp(s,"sel_registerName")) return selector;
    if (!strcmp(s,"object_getClass")) return class_of;
    if (!strcmp(s,"class_getInstanceMethod")) return get_method;
    if (!strcmp(s,"method_getImplementation")) return method_imp;
    if (!strcmp(s,"objc_constructInstance")) return construct;
    if (!strcmp(s,"objc_registerClassPair")) return mock_register_class_pair;
    if (!strcmp(s,"objc_getClass")) return lookup_class;
    return NULL;
}
typedef void *(*id0)(void *, const char *);
struct mtl_size { unsigned long width, height, depth; };
typedef struct mtl_size (*max_tg_fn_t)(void *, const char *);
typedef void *(*id1)(void *, const char *, void *);
typedef void *(*library_fn)(void *, const char *, void *, void *, void **);
typedef void *(*pipeline_fn)(void *, const char *, void *, void **);
typedef void (*set_fn)(void *, const char *, void *);
typedef void (*void_fn)(void *, const char *);
typedef void (*bytes_fn)(void *, const char *, const void *, size_t, size_t);
typedef void (*draw_fn)(void *, const char *, unsigned long, unsigned long, unsigned long);
typedef void (*read_fn)(void *, const char *, void *, size_t, struct mtl_region, size_t);
typedef unsigned long (*uint_fn)(void *, const char *);
#define SEND(type,obj,sel,...) ((type)mock_lookup_method(class_of(obj),sel))(obj,sel, ##__VA_ARGS__)

static void *new_pipeline(void *device, const char *source) {
    struct descriptor text = { .isa = &descriptor_class, .text = source };
    void *lib = SEND(library_fn, device, "newLibraryWithSource:options:error:", &text, NULL, NULL);
    if (!lib) return NULL;
    text.text = "missing";
    CHECK(!SEND(id1, lib, "newFunctionWithName:", &text));
    struct descriptor desc = { .isa = &descriptor_class };
    text.text = "position";
    desc.vertex = SEND(id1, lib, "newFunctionWithName:", &text);
    text.text = "color";
    desc.fragment = SEND(id1, lib, "newFunctionWithName:", &text);
    return SEND(pipeline_fn, device, "newRenderPipelineStateWithDescriptor:error:", &desc, NULL);
}

static int child_status(pid_t pid) {
    int st;
    if (pid <= 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

/* Decide the no-ICD case before requiring SDK headers to build a helper.
 * Use the existing, layout-checked Vulkan ABI declarations for the probe. */
static int probe_driver(void) {
    void *loader = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!loader) return 77;
    tw_VkResult (*create)(const tw_VkInstanceCreateInfo *, const void *, tw_VkInstance *) = dlsym(loader, "vkCreateInstance");
    tw_VkResult (*enumerate)(tw_VkInstance, uint32_t *, tw_VkPhysicalDevice *) = dlsym(loader, "vkEnumeratePhysicalDevices");
    void (*destroy)(tw_VkInstance, const void *) = dlsym(loader, "vkDestroyInstance");
    if (!create || !enumerate || !destroy) return 1;
    tw_VkInstanceCreateInfo info = {.sType = TW_VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    tw_VkInstance instance;
    uint32_t count = 0;
    int r = create(&info, NULL, &instance);
    if (r == TW_VK_SUCCESS) {
        r = enumerate(instance, &count, NULL);
        destroy(instance, NULL);
    }
    dlclose(loader);
    if (r == TW_VK_ERROR_INCOMPATIBLE_DRIVER || (r == TW_VK_SUCCESS && !count)) return 77;
    return r == TW_VK_SUCCESS ? 0 : 1;
}

static int probe_helper(char *path, size_t size, const char *dir) {
    pid_t probe = fork();
    if (!probe) _exit(probe_driver());
    int driver = child_status(probe);
    if (driver == 77) puts("SKIP real Vulkan: no loader or compatible ICD/device");
    if (driver) return driver;
    const char *helper = getenv("METALDEV_HELPER");
    if (helper) {
        if (snprintf(path, size, "%s", helper) >= (int)size) return 1;
    } else {
        snprintf(path, size, "%s/helper", dir);
        pid_t p = fork();
        if (!p) { execlp("bash", "bash", "tests/apps/MetalTriangle/build-helper.sh", path, (char *)NULL); _exit(126); }
        if (child_status(p)) return 1;
    }
    pid_t p = fork();
    if (!p) { execl(path, path, "--probe", (char *)NULL); _exit(126); }
    int status = child_status(p);
    if (status == 77) puts("SKIP real Vulkan: no compatible ICD/device");
    return status;
}

static pid_t wire_peer(int listener) {
    pid_t p = fork();
    if (p) return p;
    int fd = accept(listener, NULL, NULL);
    struct vkshim_draw req;
    if (fd < 0 || recv(fd, &req, sizeof(req), MSG_TRUNC) != sizeof(req) ||
        req.magic != VKSHIM_DRAW_MAGIC || req.frame != 1 || req.positions[0][0] != -.875f ||
        req.positions[2][1] != .75f || req.tint[0] != 1 || req.clear[3] != 1 || req.fragment_scale != 1) _exit(1);
    close(fd); /* No completion. Never fabricate successful pixels. */
    _exit(0);
}

static void invalid_replies(void) {
    uint8_t pixels[VKSHIM_RGBA_BYTES];
    struct vkshim_result reply = { .magic = VKSHIM_DRAW_MAGIC, .frame = 7 };
    memset(pixels, 0x5a, sizeof(pixels));
    for (int i = 0; i < 4; i++) {
        int fds[2];
        CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) == 0);
        reply.frame = i == 0 ? 3 : 7; reply.result = i == 1 ? -4 : 0;
        reply.magic = i == 2 ? 0 : VKSHIM_DRAW_MAGIC;
        size_t size = i == 3 ? 100 : sizeof(reply);
        CHECK(send(fds[0], &reply, size, 0) == (ssize_t)size);
        CHECK(vkshim_wait_draw(fds[1], 7, pixels) == -1);
        CHECK(pixels[0] == 0x5a && pixels[sizeof(pixels)-1] == 0x5a);
        close(fds[0]);
    }
}

static void triangle_test(void) {
    invalid_replies();
    CHECK(metaldev_init_objc(resolve_objc) == 0);
    struct mtl_device *dev = MTLCreateSystemDefaultDevice();
    if (!dev) exit(1);
    void *q = SEND(id0, dev, "newCommandQueue");
    struct descriptor desc = { .isa = &descriptor_class };
    struct mtl_texture *tex = SEND(id1, dev, "newTextureWithDescriptor:", &desc);
    desc.texture = tex;
    void *full = new_pipeline(dev, TRIANGLE_SOURCE("1.0")), *half = new_pipeline(dev, TRIANGLE_SOURCE("0.5"));
    CHECK(full && half && tex && q);
    CHECK(!new_pipeline(dev, TRIANGLE_SOURCE("0.5 + 0.5")));
    if (!full || !half || !tex || !q) exit(1);
    char dir[] = "build/metaldev-test-XXXXXX", helper[1024];
    mkdir("build", 0755);
    if (!mkdtemp(dir)) { perror("mkdtemp"); exit(1); }
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/socket", dir);
    dev->draw_socket = addr.sun_path;
    int listener = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (listener < 0 || bind(listener,(void *)&addr,sizeof(addr)) || listen(listener,8)) { perror("socket"); exit(1); }
    int probe = probe_helper(helper, sizeof(helper), dir);
    CHECK(probe == 0 || (probe == 77 && !getenv("IOSWINE_REQUIRE_VULKAN")));
    pid_t peer = wire_peer(listener);
    for (int i = 0; i <= (probe == 0 ? 4 : 0); i++) {
        if (i == 1) {
            CHECK(child_status(peer) == 0);
            char fd[32]; snprintf(fd, sizeof(fd), "%d", listener);
            peer = fork();
            if (!peer) { execl(helper, helper, "--listen-fd", fd, (char *)NULL); _exit(126); }
        }
        float x = i < 2 ? -.5f : .5f;
        /* The sentinel preceding the vertices exercises nonzero vertexStart. */
        float pos[4][4] = {{0},{x-.375f,-.75f,0,1},{x+.375f,-.75f,0,1},{x,.75f,0,1}};
        float tint[4] = {i < 3, i >= 3, 0, 1};
        void *cb = SEND(id0,q,"commandBuffer");
        void *enc = SEND(id1,cb,"renderCommandEncoderWithDescriptor:",&desc);
        CHECK(enc != NULL);
        if (!enc) exit(1);
        SEND(set_fn,enc,"setRenderPipelineState:",i == 4 ? half : full);
        SEND(bytes_fn,enc,"setVertexBytes:length:atIndex:",pos,sizeof(pos),0);
        SEND(bytes_fn,enc,"setFragmentBytes:length:atIndex:",tint,sizeof(tint),0);
        memset(pos, 0, sizeof(pos)); memset(tint, 0, sizeof(tint));
        SEND(draw_fn,enc,"drawPrimitives:vertexStart:vertexCount:",3,1,3);
        SEND(bytes_fn,enc,"setFragmentBytes:length:atIndex:",tint,sizeof(tint),0);
        SEND(void_fn,enc,"endEncoding");
        SEND(void_fn,cb,"commit"); SEND(void_fn,cb,"waitUntilCompleted");
        unsigned long status = SEND(uint_fn,cb,"status"), frame = SEND(uint_fn,cb,"ioswineFrameID");
        uint8_t pixels[64][64][4]; memset(pixels,0xcd,sizeof(pixels));
        const struct mtl_region region = {0,0,0,64,64,1};
        SEND(read_fn,tex,"getBytes:bytesPerRow:fromRegion:mipmapLevel:",pixels,256,region,0);
        if (!i) {
            CHECK(status == MTL_STATUS_ERROR && frame == 0 && pixels[0][0][0] == 0xcd);
            continue;
        }
        CHECK(frame == (unsigned long)i + 1 && status == MTL_STATUS_COMPLETED && tex->frame == frame);
        CHECK(metaldev_commit(cb) == 0 && SEND(uint_fn,cb,"ioswineFrameID") == frame);
        unsigned cx = i == 1 ? 16 : 48;
        const uint8_t bg[4] = {0,0,0,255}, lit[4] = {i < 3 ? 255 : 0,i < 3 ? 0 : i == 3 ? 255 : 128,0,i == 4 ? 128 : 255};
        CHECK(!memcmp(pixels[32][cx],lit,4) && !memcmp(pixels[32][64-cx],bg,4));
        CHECK(!memcmp(pixels[48][cx+6],lit,4) && !memcmp(pixels[16][cx+6],bg,4)); /* Y orientation */
        unsigned covered = 0, stray = 0;
        for (unsigned y = 0; y < 64; y++) for (unsigned x2 = 0; x2 < 64; x2++) {
            if (!memcmp(pixels[y][x2],lit,4)) covered++;
            else if (memcmp(pixels[y][x2],bg,4)) stray++;
        }
        CHECK(covered == 576 && stray == 0);
        uint8_t patch[32]; memset(patch, 0x5a, sizeof(patch));
        const struct mtl_region small = {cx-1,31,0,2,2,1};
        SEND(read_fn,tex,"getBytes:bytesPerRow:fromRegion:mipmapLevel:",patch,13,small,0);
        CHECK(!memcmp(patch,pixels[31][cx-1],8) && !memcmp(patch+13,pixels[32][cx-1],8) && patch[8] == 0x5a && patch[21] == 0x5a);
        SEND(read_fn,tex,"getBytes:bytesPerRow:fromRegion:mipmapLevel:",patch+8,13,small,1);
        CHECK(patch[8] == 0x5a);
        printf("real Vulkan: frame=%lu status=%lu left=%u,%u right=%u,%u covered=%u\n",frame,status,
               pixels[32][16][0],pixels[32][16][1],pixels[32][48][0],pixels[32][48][1],covered);
    }
    const char *objc = getenv("METALDEV_OBJC_FIXTURE");
    if (!probe && objc) {
        pid_t p = fork();
        if (!p) { execl(objc, objc, addr.sun_path, (char *)NULL); _exit(126); }
        CHECK(child_status(p) == 0);
    }
    shutdown(listener, SHUT_RDWR); close(listener);
    CHECK(child_status(peer) == 0);
    unlink(addr.sun_path);

    /* Malformed draw and disconnected helper never replace a good frame. */
    const unsigned previous = tex->frame;
    uint8_t previous_pixels[VKSHIM_RGBA_BYTES];
    memcpy(previous_pixels,tex->rgba,sizeof(previous_pixels));
    for (int invalid = 0; invalid < 3; invalid++) {
        void *cb = SEND(id0,q,"commandBuffer");
        void *enc = SEND(id1,cb,"renderCommandEncoderWithDescriptor:",&desc);
        float positions[3][4] = {{0}}, tint[4] = {0};
        SEND(set_fn,enc,"setRenderPipelineState:",full);
        SEND(bytes_fn,enc,"setVertexBytes:length:atIndex:",positions,sizeof(positions),invalid == 0 ? 1 : 0);
        SEND(bytes_fn,enc,"setFragmentBytes:length:atIndex:",tint,sizeof(tint),0);
        SEND(draw_fn,enc,"drawPrimitives:vertexStart:vertexCount:",3,invalid == 1 ? ~0ul : 0,3);
        SEND(void_fn,enc,"endEncoding");
        CHECK(((struct mtl_cmdbuf *)cb)->invalid == (invalid < 2));
        CHECK(metaldev_commit(cb) == -1);
        CHECK(SEND(uint_fn,cb,"status") == MTL_STATUS_ERROR && !SEND(uint_fn,cb,"ioswineFrameID"));
        CHECK(tex->frame == previous && !memcmp(tex->rgba,previous_pixels,sizeof(previous_pixels)));
    }
    if (!getenv("METALDEV_HELPER")) { snprintf(helper,sizeof(helper),"%s/helper",dir); unlink(helper); }
    rmdir(dir);
}

int main(void) {
    pid_t child = fork(); /* independent class registries and object pools */
    if (!child) {
        setvbuf(stdout, NULL, _IOLBF, 0);
        triangle_test();
        printf("triangle subtest: %d checks, %d failures\n", g_checks, g_failures);
        exit(g_failures != 0);
    }
    CHECK(child_status(child) == 0);
    struct mtl_objc_runtime rt;
    struct vk_shim shim;
    struct vk_shim bad_shim;
    mtl_device_t dev;
    struct mtl_device *dev_s;
    mtl_queue_t q;
    mtl_queue_t q2;
    mtl_buffer_t buf;
    mtl_texture_t tex;
    mtl_pipeline_t pipe;
    mtl_cmdbuf_t cb;
    mtl_cmdbuf_t cb2;
    mtl_cmdbuf_t cb3;
    struct mtl_cmdbuf *cb_s;
    void *cls_device;
    void *cls_queue;
    void *cls_cmdbuf;
    void *cls_encoder;
    void *cls_buffer;
    void *cls_texture;
    void *cls_pipeline;

    mock_reset();

    /* metaldev_init() is a stub that fails gracefully. */
    CHECK(metaldev_init() == -1);
    CHECK(metaldev_default_device() == NULL);
    CHECK(metaldev_init_with_runtime(NULL) == -1);

    rt = mock_runtime();
    CHECK(metaldev_init_with_runtime(&rt) == 0);
    /* Idempotent: a second init is a no-op success, no duplicate classes. */
    CHECK(metaldev_init_with_runtime(&rt) == 0);
    CHECK(mock_class_count() == 7);

    /* All seven classes exist, and only registered ones are found. */
    cls_device = mock_get_class("IOSwineMTLDevice");
    cls_queue = mock_get_class("IOSwineMTLCommandQueue");
    cls_cmdbuf = mock_get_class("IOSwineMTLCommandBuffer");
    cls_encoder = mock_get_class("IOSwineMTLRenderCommandEncoder");
    cls_buffer = mock_get_class("IOSwineMTLBuffer");
    cls_texture = mock_get_class("IOSwineMTLTexture");
    cls_pipeline = mock_get_class("IOSwineMTLRenderPipelineState");
    CHECK(cls_device != NULL);
    CHECK(cls_queue != NULL);
    CHECK(cls_cmdbuf != NULL);
    CHECK(cls_encoder != NULL);
    CHECK(cls_buffer != NULL);
    CHECK(cls_texture != NULL);
    CHECK(cls_pipeline != NULL);
    CHECK(mock_get_class("IOSwineMTLNoSuchClass") == NULL);

    /* Every expected method is registered on its class. */
    CHECK_METHOD(cls_device, "newCommandQueue");
    CHECK_METHOD(cls_device, "newBufferWithLength:options:");
    CHECK_METHOD(cls_device, "newTextureWithMemfd:width:height:pixelFormat:");
    CHECK_METHOD(cls_device, "newRenderPipelineStateWithVertexFunction:fragmentFunction:");
    CHECK_METHOD(cls_queue, "commandBuffer");
    CHECK_METHOD(cls_cmdbuf, "commit");
    CHECK_METHOD(cls_cmdbuf, "renderCommandEncoderWithDescriptor:");
    CHECK_METHOD(cls_encoder, "setRenderPipelineState:");
    CHECK_METHOD(cls_encoder, "setClearColor:");
    CHECK_METHOD(cls_encoder, "drawPrimitives:vertexStart:vertexCount:");
    CHECK_METHOD(cls_encoder, "endEncoding");
    CHECK_METHOD(cls_buffer, "contents");
    CHECK_METHOD(cls_buffer, "length");
    CHECK_METHOD(cls_texture, "width");
    CHECK_METHOD(cls_texture, "height");
    CHECK_METHOD(cls_texture, "pixelFormat");
    CHECK_METHOD(cls_pipeline, "vertexFunction");
    CHECK_METHOD(cls_pipeline, "fragmentFunction");

    /* Default device. */
    dev = metaldev_default_device();
    CHECK(dev != NULL);
    dev_s = (struct mtl_device *)dev;
    CHECK(dev_s->vk == NULL);
    CHECK(dev_s->device_index == 0);

    /* vkshim_load: all entries resolve through the stub. */
    CHECK(vkshim_load(stub_get_proc_addr, &shim) == 0);
    CHECK(shim.missing_count == 0);
    CHECK(shim.vk_create_instance != NULL);
    CHECK(shim.vk_create_device != NULL);
    CHECK(shim.vk_create_render_pass != NULL);
    CHECK(shim.vk_cmd_draw != NULL);
    CHECK(shim.vk_queue_submit != NULL);
    CHECK(shim.vk_queue_wait_idle != NULL);
    /* One missing entry fails the load and is recorded by name. */
    CHECK(vkshim_load(missing_submit_get_proc_addr, &bad_shim) == -1);
    CHECK(bad_shim.missing_count == 1);
    CHECK(strcmp(bad_shim.missing_names[0], "vkQueueSubmit") == 0);
    CHECK(bad_shim.vk_queue_submit == NULL);
    CHECK(bad_shim.vk_create_instance != NULL);
    /* NULL arguments fail. */
    CHECK(vkshim_load(NULL, &shim) == -1);
    CHECK(vkshim_load(stub_get_proc_addr, NULL) == -1);

    /* Queue, buffer, texture, pipeline creation. */
    q = metaldev_new_command_queue(dev);
    CHECK(q != NULL);
    CHECK(metaldev_new_command_queue(NULL) == NULL);
    buf = metaldev_new_buffer(dev, 256, 0);
    CHECK(buf != NULL);
    CHECK(((struct mtl_buffer *)buf)->length == 256);
    CHECK(((struct mtl_buffer *)buf)->options == 0);
    CHECK(metaldev_new_buffer(dev, 0, 0) == NULL);
    CHECK(metaldev_new_buffer(dev, MTLDEV_MAX_BUFFER_BYTES + 1, 0) == NULL);
    CHECK(metaldev_new_buffer(NULL, 64, 0) == NULL);
    /* The memfd value 42 is never touched, only stored. */
    tex = metaldev_new_texture_iosurface(dev, 42, 1080, 2400, 80);
    CHECK(tex != NULL);
    CHECK(((struct mtl_texture *)tex)->memfd == 42);
    CHECK(((struct mtl_texture *)tex)->width == 1080);
    CHECK(((struct mtl_texture *)tex)->height == 2400);
    CHECK(((struct mtl_texture *)tex)->pixel_format == 80);
    CHECK(metaldev_new_texture_iosurface(dev, -1, 1080, 2400, 80) == NULL);
    CHECK(metaldev_new_texture_iosurface(dev, 42, 0, 2400, 80) == NULL);
    CHECK(metaldev_new_texture_iosurface(NULL, 42, 1080, 2400, 80) == NULL);
    pipe = metaldev_new_render_pipeline(dev, "vertex_passthrough", "fragment_passthrough");
    CHECK(pipe != NULL);
    CHECK(strcmp(((struct mtl_pipeline *)pipe)->vertex_fn, "vertex_passthrough") == 0);
    CHECK(strcmp(((struct mtl_pipeline *)pipe)->fragment_fn, "fragment_passthrough") == 0);
    CHECK(((struct mtl_pipeline *)pipe)->passthrough == 1);
    CHECK(metaldev_new_render_pipeline(dev, NULL, "fragment_passthrough") == NULL);
    CHECK(metaldev_new_render_pipeline(dev, "vertex_passthrough", NULL) == NULL);
    CHECK(metaldev_new_command_buffer(NULL) == NULL);

    /* ObjC dispatch path: call IMPs retrieved from the mock registry. */
    {
        typedef void *(*imp_new_queue_fn)(void *, const char *);
        typedef void *(*imp_cmdbuf_fn)(void *, const char *);
        imp_new_queue_fn imp_q;
        imp_cmdbuf_fn imp_cb;
        imp_q = (imp_new_queue_fn)mock_lookup_method(cls_device, "newCommandQueue");
        CHECK(imp_q != NULL);
        q2 = (mtl_queue_t)imp_q(dev, "newCommandQueue");
        CHECK(q2 != NULL);
        imp_cb = (imp_cmdbuf_fn)mock_lookup_method(cls_queue, "commandBuffer");
        CHECK(imp_cb != NULL);
        cb = (mtl_cmdbuf_t)imp_cb(q2, "commandBuffer");
        CHECK(cb != NULL);
    }

    /* Buffer and texture getters through their IMPs. */
    {
        typedef unsigned long (*imp_ulong_fn)(void *, const char *);
        typedef void *(*imp_ptr_fn)(void *, const char *);
        imp_ulong_fn imp_len;
        imp_ptr_fn imp_contents;
        imp_ulong_fn imp_w;
        imp_ulong_fn imp_h;
        imp_ulong_fn imp_fmt;
        imp_len = (imp_ulong_fn)mock_lookup_method(cls_buffer, "length");
        imp_contents = (imp_ptr_fn)mock_lookup_method(cls_buffer, "contents");
        CHECK(imp_len != NULL && imp_len(buf, "length") == 256);
        CHECK(imp_contents != NULL &&
              imp_contents(buf, "contents") ==
                  (void *)((struct mtl_buffer *)buf)->storage);
        imp_w = (imp_ulong_fn)mock_lookup_method(cls_texture, "width");
        imp_h = (imp_ulong_fn)mock_lookup_method(cls_texture, "height");
        imp_fmt = (imp_ulong_fn)mock_lookup_method(cls_texture, "pixelFormat");
        CHECK(imp_w != NULL && imp_w(tex, "width") == 1080);
        CHECK(imp_h != NULL && imp_h(tex, "height") == 2400);
        CHECK(imp_fmt != NULL && imp_fmt(tex, "pixelFormat") == 80);
    }

    /* Pipeline getters through their IMPs. */
    {
        typedef const char *(*imp_str_fn)(void *, const char *);
        imp_str_fn imp_v;
        imp_str_fn imp_f;
        imp_v = (imp_str_fn)mock_lookup_method(cls_pipeline, "vertexFunction");
        imp_f = (imp_str_fn)mock_lookup_method(cls_pipeline, "fragmentFunction");
        CHECK(imp_v != NULL &&
              strcmp(imp_v(pipe, "vertexFunction"), "vertex_passthrough") == 0);
        CHECK(imp_f != NULL &&
              strcmp(imp_f(pipe, "fragmentFunction"), "fragment_passthrough") == 0);
    }

    /* Render encoder flow through its IMPs: set pipeline, set clear
     * color, draw, end. The draw is recorded in the command buffer. */
    cb_s = (struct mtl_cmdbuf *)cb;
    CHECK(cb_s->count == 0);
    {
        typedef void *(*imp_new_encoder_fn)(void *, const char *, void *);
        typedef void (*imp_set_pipeline_fn)(void *, const char *, void *);
        typedef void (*imp_set_clear_fn)(void *, const char *, float, float, float, float);
        typedef void (*imp_draw_fn)(void *, const char *, unsigned long, unsigned long, unsigned long);
        typedef void (*imp_void_fn)(void *, const char *);
        imp_new_encoder_fn imp_new_enc;
        imp_set_pipeline_fn imp_set;
        imp_set_clear_fn imp_cc;
        imp_draw_fn imp_draw;
        imp_void_fn imp_end;
        void *enc;
        imp_new_enc = (imp_new_encoder_fn)mock_lookup_method(cls_cmdbuf, "renderCommandEncoderWithDescriptor:");
        CHECK(imp_new_enc != NULL);
        enc = imp_new_enc(cb, "renderCommandEncoderWithDescriptor:", NULL);
        CHECK(enc != NULL);
        imp_set = (imp_set_pipeline_fn)mock_lookup_method(cls_encoder, "setRenderPipelineState:");
        CHECK(imp_set != NULL);
        imp_set(enc, "setRenderPipelineState:", pipe);
        CHECK(((struct mtl_encoder *)enc)->pipeline == pipe);
        imp_cc = (imp_set_clear_fn)mock_lookup_method(cls_encoder, "setClearColor:");
        CHECK(imp_cc != NULL);
        imp_cc(enc, "setClearColor:", 0.1f, 0.2f, 0.3f, 1.0f);
        CHECK(((struct mtl_encoder *)enc)->has_clear_color == 1);
        CHECK(((struct mtl_encoder *)enc)->r == 0.1f);
        imp_draw = (imp_draw_fn)mock_lookup_method(cls_encoder, "drawPrimitives:vertexStart:vertexCount:");
        CHECK(imp_draw != NULL);
        imp_draw(enc, "drawPrimitives:vertexStart:vertexCount:", 4, 0, 3);
        CHECK(cb_s->count == 1);
        CHECK(cb_s->cmds[0].kind == MTL_CMD_DRAW);
        CHECK(cb_s->cmds[0].pipeline == pipe);
        CHECK(cb_s->cmds[0].primitive == 4);
        CHECK(cb_s->cmds[0].vertex_start == 0);
        CHECK(cb_s->cmds[0].vertex_count == 3);
        imp_end = (imp_void_fn)mock_lookup_method(cls_encoder, "endEncoding");
        CHECK(imp_end != NULL);
        imp_end(enc, "endEncoding");
        CHECK(((struct mtl_encoder *)enc)->ended == 1);
        /* A draw after endEncoding is ignored. */
        imp_draw(enc, "drawPrimitives:vertexStart:vertexCount:", 4, 0, 3);
        CHECK(cb_s->count == 1);
    }

    /* Clear-color encoding through the C entry point. */
    CHECK(metaldev_clear_color(cb, tex, 0.1f, 0.2f, 0.3f, 1.0f) == 0);
    CHECK(cb_s->count == 2);
    CHECK(cb_s->cmds[1].kind == MTL_CMD_CLEAR_COLOR);
    CHECK(cb_s->cmds[1].texture == tex);
    CHECK(cb_s->cmds[1].r == 0.1f);
    CHECK(cb_s->cmds[1].g == 0.2f);
    CHECK(cb_s->cmds[1].b == 0.3f);
    CHECK(cb_s->cmds[1].a == 1.0f);
    CHECK(metaldev_clear_color(NULL, tex, 0.0f, 0.0f, 0.0f, 0.0f) == -1);
    CHECK(metaldev_clear_color(cb, NULL, 0.0f, 0.0f, 0.0f, 0.0f) == -1);

    /* Commit with no Vulkan shim attached: records and succeeds. */
    CHECK(metaldev_commit(cb) == 0);
    CHECK(cb_s->committed == 1);
    CHECK(cb_s->submitted_via_shim == 0);
    /* Commit is idempotent. */
    CHECK(metaldev_commit(cb) == 0);
    CHECK(metaldev_commit(NULL) == -1);
    /* Commit through the IMP as well. */
    {
        typedef void (*imp_commit_fn)(void *, const char *);
        imp_commit_fn imp_c;
        imp_c = (imp_commit_fn)mock_lookup_method(cls_cmdbuf, "commit");
        CHECK(imp_c != NULL);
        imp_c(cb, "commit");
        CHECK(cb_s->committed == 1);
    }
    /* No encoding after commit. */
    CHECK(metaldev_clear_color(cb, tex, 0.0f, 0.0f, 0.0f, 0.0f) == -1);

    /* Presence of entry points alone is not a real submission. */
    dev_s->vk = &shim;
    cb2 = metaldev_new_command_buffer(q);
    CHECK(cb2 != NULL);
    CHECK(metaldev_clear_color(cb2, tex, 0.0f, 0.0f, 0.0f, 1.0f) == 0);
    CHECK(metaldev_commit(cb2) == -1);
    CHECK(((struct mtl_cmdbuf *)cb2)->submitted_via_shim == 0);
    CHECK(((struct mtl_cmdbuf *)cb2)->committed == 1);

    /* Commit with a broken shim (submit entries missing) fails. */
    dev_s->vk = &bad_shim;
    cb3 = metaldev_new_command_buffer(q);
    CHECK(cb3 != NULL);
    CHECK(metaldev_clear_color(cb3, tex, 0.0f, 0.0f, 0.0f, 1.0f) == 0);
    CHECK(metaldev_commit(cb3) == -1);
    CHECK(((struct mtl_cmdbuf *)cb3)->status == MTL_STATUS_ERROR);
    dev_s->vk = NULL;

    /* App Store Metal capability, buffer/texture upload, and pipeline queries. */
    {
        typedef unsigned long long (*ull0_fn)(void *, const char *);
        typedef _Bool (*bool0_fn)(void *, const char *);
        typedef _Bool (*bool_l_fn)(void *, const char *, long);
        typedef _Bool (*bool_ul_fn)(void *, const char *, unsigned long);
        typedef void *(*buf_bytes_fn)(void *, const char *, const void *, unsigned long, unsigned int);
        typedef void *(*q_max_fn)(void *, const char *, unsigned long);
        typedef void (*replace_fn)(void *, const char *, struct mtl_region, size_t, const void *, size_t);
        max_tg_fn_t max_tg_fn;

        CHECK_METHOD(cls_device, "registryID");
        CHECK_METHOD(cls_device, "supportsFamily:");
        CHECK_METHOD(cls_device, "supportsFeatureSet:");
        CHECK_METHOD(cls_device, "hasUnifiedMemory");
        CHECK_METHOD(cls_device, "maxBufferLength");
        CHECK_METHOD(cls_device, "maxThreadsPerThreadgroup");
        CHECK_METHOD(cls_device, "newBufferWithBytes:length:options:");
        CHECK_METHOD(cls_device, "newCommandQueueWithMaxCommandBufferCount:");
        CHECK_METHOD(cls_device, "newSamplerStateWithDescriptor:");
        CHECK_METHOD(cls_device, "newDepthStencilStateWithDescriptor:");
        CHECK_METHOD(cls_queue, "commandBufferWithUnretainedReferences");
        CHECK_METHOD(cls_cmdbuf, "waitUntilScheduled");
        CHECK_METHOD(cls_encoder, "setVertexBuffer:offset:atIndex:");
        CHECK_METHOD(cls_encoder, "setFragmentBuffer:offset:atIndex:");
        CHECK_METHOD(cls_encoder, "setFragmentTexture:atIndex:");
        CHECK_METHOD(cls_encoder, "setFragmentSamplerState:atIndex:");
        CHECK_METHOD(cls_texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:");
        CHECK_METHOD(cls_pipeline, "maxTotalThreadsPerThreadgroup");
        CHECK_METHOD(cls_pipeline, "threadExecutionWidth");

        CHECK(((ull0_fn)mock_lookup_method(cls_device, "registryID"))(dev, "registryID") == 1ULL);
        CHECK(((bool_l_fn)mock_lookup_method(cls_device, "supportsFamily:"))(dev, "supportsFamily:", 1007) == 1);
        CHECK(((bool_l_fn)mock_lookup_method(cls_device, "supportsFamily:"))(dev, "supportsFamily:", 3003) == 1);
        CHECK(((bool_l_fn)mock_lookup_method(cls_device, "supportsFamily:"))(dev, "supportsFamily:", 9999) == 0);
        CHECK(((bool_ul_fn)mock_lookup_method(cls_device, "supportsFeatureSet:"))(dev, "supportsFeatureSet:", 12) == 1);
        CHECK(((bool_ul_fn)mock_lookup_method(cls_device, "supportsFeatureSet:"))(dev, "supportsFeatureSet:", 99) == 0);
        CHECK(((bool0_fn)mock_lookup_method(cls_device, "hasUnifiedMemory"))(dev, "hasUnifiedMemory") == 1);
        CHECK(((bool_ul_fn)mock_lookup_method(cls_device, "supportsTextureSampleCount:"))(dev, "supportsTextureSampleCount:", 4) == 1);
        CHECK(((bool_ul_fn)mock_lookup_method(cls_device, "supportsTextureSampleCount:"))(dev, "supportsTextureSampleCount:", 8) == 0);
        CHECK(((uint_fn)mock_lookup_method(cls_device, "maxBufferLength"))(dev, "maxBufferLength") == MTLDEV_MAX_BUFFER_BYTES);
        CHECK(((uint_fn)mock_lookup_method(cls_device, "maxThreadgroupMemoryLength"))(dev, "maxThreadgroupMemoryLength") == 32768UL);
        max_tg_fn = (max_tg_fn_t)mock_lookup_method(cls_device, "maxThreadsPerThreadgroup");
        CHECK(max_tg_fn != NULL);
        if (max_tg_fn) {
            CHECK(max_tg_fn(dev, "maxThreadsPerThreadgroup").width == 256);
        }

        /* newBufferWithBytes:length:options: copies payload cleanly. */
        {
            const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            void *b2 = ((buf_bytes_fn)mock_lookup_method(cls_device, "newBufferWithBytes:length:options:"))(
                dev, "newBufferWithBytes:length:options:", payload, sizeof(payload), 0);
            CHECK(b2 != NULL);
            if (b2) {
                const uint8_t *p = ((id0)mock_lookup_method(cls_buffer, "contents"))(b2, "contents");
                CHECK(p != NULL && memcmp(p, payload, sizeof(payload)) == 0);
                CHECK(((id0)mock_lookup_method(cls_buffer, "device"))(b2, "device") == dev);
            }
        }

        /* newCommandQueueWithMaxCommandBufferCount: and pipeline queries. */
        {
            void *q2 = ((q_max_fn)mock_lookup_method(cls_device, "newCommandQueueWithMaxCommandBufferCount:"))(
                dev, "newCommandQueueWithMaxCommandBufferCount:", 16);
            CHECK(q2 != NULL);
            if (q2) CHECK(((id0)mock_lookup_method(cls_queue, "device"))(q2, "device") == dev);
            CHECK(((uint_fn)mock_lookup_method(cls_pipeline, "maxTotalThreadsPerThreadgroup"))(pipe, "maxTotalThreadsPerThreadgroup") == 256);
            CHECK(((uint_fn)mock_lookup_method(cls_pipeline, "threadExecutionWidth"))(pipe, "threadExecutionWidth") == 32);
        }

        /* Texture replaceRegion: + getBytes: round-trip on an offscreen texture. */
        {
            struct mtl_texture t_local;
            uint8_t px_in[16] = {10,20,30,255, 40,50,60,255, 70,80,90,255, 100,110,120,255};
            uint8_t px_out[16] = {0};
            struct mtl_region reg = {2, 3, 0, 2, 2, 1};
            memset(&t_local, 0, sizeof(t_local));
            t_local.isa = cls_texture;
            t_local.device = dev_s;
            t_local.memfd = -1;
            t_local.width = VKSHIM_SIDE;
            t_local.height = VKSHIM_SIDE;
            t_local.pixel_format = 70;
            ((replace_fn)mock_lookup_method(cls_texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:"))(
                &t_local, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", reg, 0, px_in, 8);
            ((read_fn)mock_lookup_method(cls_texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:"))(
                &t_local, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", px_out, 8, reg, 0);
            CHECK(memcmp(px_in, px_out, sizeof(px_in)) == 0);
            CHECK(((uint_fn)mock_lookup_method(cls_texture, "textureType"))(&t_local, "textureType") == 2);
            CHECK(((uint_fn)mock_lookup_method(cls_texture, "mipmapLevelCount"))(&t_local, "mipmapLevelCount") == 1);
        }
    }

    printf("metaldev_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
