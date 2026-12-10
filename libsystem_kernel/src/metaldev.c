/*
 * metaldev.c: our own MTLDevice on Vulkan for ioswine (task 006).
 * See metaldev.h for the API, the class list, and the object layouts.
 *
 * Style: freestanding C, no libc. No printf, no malloc, no
 * memset/strcpy: objects come from fixed-size static pools, strings
 * are copied with a small explicit loop, and command records are
 * copied field by field. All dispatch is by if/switch and explicit
 * calls, never by static function-pointer tables (see ARCHITECTURE.md
 * section 6).
 */
#include "metaldev.h"
#include "vkshim.h"

/* Readers of a target and waiters on the same command buffer can live on
 * different guest threads. Do not burn a CPU while the helper owns the GPU. */
#if defined(__APPLE__) && defined(__aarch64__) && defined(METALDEV_LINK_OBJC)
extern int usleep(unsigned int);
static void mtl_futex(unsigned int *word, int op, unsigned int value) {
    (void)word; (void)value;
    if (op == 128) usleep(100);
}
#elif defined(__APPLE__) && defined(__aarch64__)
#include "linux.h"
static void mtl_futex(unsigned int *word, int op, unsigned int value) {
    sys6(SYS_futex, (long)word, op, value, 0, 0, 0);
}
#else
#include <sys/syscall.h>
extern long syscall(long, ...);
static void mtl_futex(unsigned int *word, int op, unsigned int value) {
    syscall(SYS_futex, word, op, value, NULL, NULL, 0);
}
#endif
enum { MTL_WAIT_PRIVATE = 128, MTL_WAKE_PRIVATE = 129 };
static void texture_lock(struct mtl_texture *t) {
    while (__atomic_exchange_n(&t->busy, 1, __ATOMIC_ACQUIRE)) mtl_futex(&t->busy, MTL_WAIT_PRIVATE, 1);
}
static void publish(unsigned int *word, unsigned int value) {
    __atomic_store_n(word, value, __ATOMIC_RELEASE);
    mtl_futex(word, MTL_WAKE_PRIVATE, 0x7fffffff);
}

/* Registered class pointers, filled by metaldev_init_with_runtime().
 * They are also what the isa checks below compare against. */
static void *g_class_device;
static void *g_class_queue;
static void *g_class_cmdbuf;
static void *g_class_encoder;
static void *g_class_buffer;
static void *g_class_texture;
static void *g_class_pipeline;
static void *g_class_library, *g_class_function, *g_root;
static void *g_class_sampler, *g_class_depth_stencil;
static void *(*g_get_class)(const void *);
static void *(*g_sel)(const char *);
static void *(*g_instance_method)(void *, void *);
static void *(*g_implementation)(void *);
static void *(*g_construct)(void *, void *);
static void *(*g_alloc_class)(void *, const char *, unsigned long);
static signed char (*g_add_method)(void *, void *, void *, const char *);
static uint32_t g_frame;

struct shader_function { void *isa; char name[MTLDEV_MAX_FN_NAME]; int fragment; float scale; };
struct shader_library { void *isa; unsigned int used; struct shader_function vertex, fragment; };
static struct shader_library g_libraries[MTLDEV_MAX_PIPELINES];

struct mtl_state_obj { void *isa; unsigned int in_use; struct mtl_device *device; };
static struct mtl_state_obj g_mtl_samplers[16];
static struct mtl_state_obj g_mtl_depth_stencils[16];

struct mtl_size { unsigned long width, height, depth; };
struct mtl_viewport { double originX, originY, width, height, znear, zfar; };
struct mtl_scissor_rect { unsigned long x, y, width, height; };
struct mtl_nsrange { unsigned long location, length; };

static int g_metaldev_initialized;
static struct mtl_device *g_metaldev_default_device;

/* Object pools. No release path in this skeleton: once a slot is
 * taken it stays taken until process exit, and a full pool makes the
 * corresponding new_* call return NULL. */
static struct mtl_device g_mtl_devices[MTLDEV_MAX_DEVICES];
static struct mtl_queue g_mtl_queues[MTLDEV_MAX_QUEUES];
static struct mtl_buffer g_mtl_buffers[MTLDEV_MAX_BUFFERS];
static struct mtl_texture g_mtl_textures[MTLDEV_MAX_TEXTURES];
static struct mtl_cmdbuf g_mtl_cmdbufs[MTLDEV_MAX_CMDBUFS];
static struct mtl_pipeline g_mtl_pipelines[MTLDEV_MAX_PIPELINES];
static struct mtl_encoder g_mtl_encoders[MTLDEV_MAX_ENCODERS];

/* Every object struct starts with the isa pointer, so one small
 * header type reads it for all of them. */
struct mtl_object_head {
    void *isa;
};

static int mtl_is_a(const void *obj, const void *cls) {
    if (obj == NULL || cls == NULL) {
        return 0;
    }
    return (g_get_class ? g_get_class(obj) : ((const struct mtl_object_head *)obj)->isa) == cls;
}

static void mtl_set_class(void *obj, void *cls) {
    if (g_construct) g_construct(cls, obj); /* runtime encodes/signs isa */
    else ((struct mtl_object_head *)obj)->isa = cls;
}

static void *mtl_method(void *obj, const char *name, void **sel) {
    if (!obj || !g_sel || !g_instance_method) return NULL;
    *sel = g_sel(name);
    void *method = g_instance_method(g_get_class(obj), *sel);
    return method ? g_implementation(method) : NULL;
}

static void *mtl_id(void *obj, const char *name) {
    void *sel;
    void *(*imp)(void *, void *) = mtl_method(obj, name, &sel);
    return imp ? imp(obj, sel) : NULL;
}

static unsigned long mtl_uint(void *obj, const char *name) {
    void *sel;
    unsigned long (*imp)(void *, void *) = mtl_method(obj, name, &sel);
    return imp ? imp(obj, sel) : 0;
}

static int mtl_blending_disabled(void *attachment) {
    void *sel;
    _Bool (*imp)(void *, void *) = mtl_method(attachment, "isBlendingEnabled", &sel);
    return imp && !imp(attachment, sel);
}

static void *color_attachment(void *descriptor) {
    void *array = mtl_id(descriptor, "colorAttachments"), *sel;
    void *(*imp)(void *, void *, unsigned long) = mtl_method(array, "objectAtIndexedSubscript:", &sel);
    return imp ? imp(array, sel, 0) : NULL;
}

static void copy_bytes(void *dst, const void *src, size_t n) {
    for (size_t i = 0; i < n; i++) ((uint8_t *)dst)[i] = ((const uint8_t *)src)[i];
}

/* Copy a NUL-terminated string into a fixed-size field without
 * strcpy. Truncates with NUL termination if it does not fit. */
static void mtl_copy_name(char *dst, const char *src, unsigned int dst_size) {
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

/* Pool allocators. Each marks the slot taken and returns it, or NULL
 * when the pool is full. Callers fill the remaining fields. */
static struct mtl_device *mtl_device_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_DEVICES; i++) {
        if (!__atomic_exchange_n(&g_mtl_devices[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_devices[i];
        }
    }
    return NULL;
}

static struct mtl_queue *mtl_queue_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_QUEUES; i++) {
        if (!__atomic_exchange_n(&g_mtl_queues[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_queues[i];
        }
    }
    return NULL;
}

static struct mtl_buffer *mtl_buffer_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_BUFFERS; i++) {
        if (!__atomic_exchange_n(&g_mtl_buffers[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_buffers[i];
        }
    }
    return NULL;
}

static struct mtl_texture *mtl_texture_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_TEXTURES; i++) {
        if (!__atomic_exchange_n(&g_mtl_textures[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_textures[i];
        }
    }
    return NULL;
}

static struct mtl_cmdbuf *mtl_cmdbuf_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_CMDBUFS; i++) {
        if (!__atomic_exchange_n(&g_mtl_cmdbufs[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_cmdbufs[i];
        }
    }
    return NULL;
}

static struct mtl_pipeline *mtl_pipeline_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_PIPELINES; i++) {
        if (!__atomic_exchange_n(&g_mtl_pipelines[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_pipelines[i];
        }
    }
    return NULL;
}

static struct mtl_encoder *mtl_encoder_alloc(void) {
    unsigned int i;
    for (i = 0; i < MTLDEV_MAX_ENCODERS; i++) {
        if (!__atomic_exchange_n(&g_mtl_encoders[i].in_use, 1, __ATOMIC_RELAXED)) {
            return &g_mtl_encoders[i];
        }
    }
    return NULL;
}

/* Append one value record, including the bindings captured by a draw. */
static int mtl_cmdbuf_append(struct mtl_cmdbuf *b, const struct mtl_cmd *cmd) {
    struct mtl_cmd *dst;
    if (b == NULL || cmd == NULL) {
        return -1;
    }
    if (b->count >= MTLDEV_MAX_COMMANDS) {
        return -1;
    }
    dst = &b->cmds[b->count];
    dst->kind = cmd->kind;
    dst->texture = cmd->texture;
    dst->r = cmd->r;
    dst->g = cmd->g;
    dst->b = cmd->b;
    dst->a = cmd->a;
    dst->pipeline = cmd->pipeline;
    dst->primitive = cmd->primitive;
    dst->vertex_start = cmd->vertex_start;
    dst->vertex_count = cmd->vertex_count;
    if (cmd->kind == MTL_CMD_DRAW) dst->draw = cmd->draw;
    b->count++;
    return 0;
}

/* Internal encoder constructor (no public constructor in the contract
 * API; encoders are created by the command buffer's
 * renderCommandEncoderWithDescriptor: method). */
static void *mtl_encoder_new(struct mtl_cmdbuf *cb) {
    struct mtl_encoder *e;
    if (!mtl_is_a(cb, g_class_cmdbuf) || cb->active || cb->committed) {
        return NULL;
    }
    e = mtl_encoder_alloc();
    if (e == NULL) {
        return NULL;
    }
    mtl_set_class(e, g_class_encoder);
    cb->active = 1;
    e->cmdbuf = cb;
    e->pipeline = NULL;
    e->r = 0.0f;
    e->g = 0.0f;
    e->b = 0.0f;
    e->a = 0.0f;
    e->has_clear_color = 0;
    e->ended = 0;
    return e;
}

/* ObjC method implementations (IMPs). Each takes self and the
 * selector first, like a real IMP, then the method arguments. The
 * test calls them through the mock registry to exercise ObjC dispatch.
 * Invalid self pointers fail silently (return NULL/0), as a fake
 * driver must never crash the app on a bad message send. */

/* IOSwineMTLDevice */
static void *imp_device_new_command_queue(void *self, const char *sel) {
    (void)sel;
    return metaldev_new_command_queue((mtl_device_t)self);
}

static void *imp_device_new_buffer(void *self, const char *sel,
                                   unsigned long length, unsigned int options) {
    (void)sel;
    return metaldev_new_buffer((mtl_device_t)self, length, options);
}

static void *imp_device_new_texture(void *self, const char *sel,
                                    int memfd, int width, int height,
                                    unsigned int pixel_format) {
    (void)sel;
    return metaldev_new_texture_iosurface((mtl_device_t)self, memfd,
                                          width, height, pixel_format);
}

static void *imp_device_new_pipeline(void *self, const char *sel,
                                     const char *vertex_fn,
                                     const char *fragment_fn) {
    (void)sel;
    return metaldev_new_render_pipeline((mtl_device_t)self,
                                        vertex_fn, fragment_fn);
}

/* IOSwineMTLCommandQueue */
static void *imp_queue_command_buffer(void *self, const char *sel) {
    (void)sel;
    return metaldev_new_command_buffer((mtl_queue_t)self);
}

/* IOSwineMTLCommandBuffer */
static void imp_cmdbuf_commit(void *self, const char *sel) {
    (void)sel;
    (void)metaldev_commit((mtl_cmdbuf_t)self);
}

static void *imp_cmdbuf_new_encoder(void *self, const char *sel,
                                    void *descriptor) {
    (void)sel;
    if (!descriptor && !g_sel) return mtl_encoder_new(self); /* legacy recorder */
    struct mtl_cmdbuf *cb = self;
    if (!mtl_is_a(cb, g_class_cmdbuf) || cb->count || cb->active || cb->committed) return NULL;
    void *att = color_attachment(descriptor), *clear_sel;
    struct mtl_texture *t = mtl_id(att, "texture");
    struct mtl_clear (*get_clear)(void *, void *) = mtl_method(att, "clearColor", &clear_sel);
    if (!mtl_is_a(t, g_class_texture) || t->memfd != -1 || !get_clear ||
        mtl_uint(att, "loadAction") != 2 || mtl_uint(att, "storeAction") != 1) return NULL;
    struct mtl_encoder *e = mtl_encoder_new(self);
    if (!e) return NULL;
    struct mtl_clear c = get_clear(att, clear_sel);
    e->target = t;
    e->r = c.r; e->g = c.g; e->b = c.b; e->a = c.a;
    return e;
}

/* IOSwineMTLRenderCommandEncoder */
static void imp_encoder_set_pipeline(void *self, const char *sel,
                                     void *pipeline) {
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    (void)sel;
    if (!mtl_is_a(e, g_class_encoder) || e->ended || e->cmdbuf->committed) {
        return;
    }
    if (pipeline != NULL && !mtl_is_a(pipeline, g_class_pipeline)) {
        e->cmdbuf->invalid = 1;
        return;
    }
    e->pipeline = (mtl_pipeline_t)pipeline;
}

static void imp_encoder_set_clear_color(void *self, const char *sel,
                                        float r, float g, float b, float a) {
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    (void)sel;
    if (!mtl_is_a(e, g_class_encoder)) {
        return;
    }
    e->r = r;
    e->g = g;
    e->b = b;
    e->a = a;
    e->has_clear_color = 1;
}

static void imp_encoder_draw(void *self, const char *sel,
                             unsigned long primitive,
                             unsigned long vertex_start,
                             unsigned long vertex_count) {
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    struct mtl_cmd cmd = {0};
    (void)sel;
    if (!mtl_is_a(e, g_class_encoder)) {
        return;
    }
    if (e->ended || e->cmdbuf == NULL || e->cmdbuf->committed) {
        return;
    }
    cmd.kind = MTL_CMD_DRAW;
    cmd.texture = NULL;
    cmd.r = 0.0f;
    cmd.g = 0.0f;
    cmd.b = 0.0f;
    cmd.a = 0.0f;
    cmd.pipeline = e->pipeline;
    cmd.primitive = (unsigned int)primitive;
    cmd.vertex_start = vertex_start;
    cmd.vertex_count = vertex_count;
    if (e->target) {
        struct mtl_pipeline *p = e->pipeline;
        if (!p || p->passthrough || primitive != 3 || vertex_count != 3 ||
            e->tint_length != sizeof(e->tint) || e->vertex_length / 16 < 3 ||
            vertex_start > e->vertex_length / 16 - 3 || e->cmdbuf->count) {
            e->cmdbuf->invalid = 1;
            return;
        }
        cmd.texture = e->target;
        cmd.draw.magic = VKSHIM_DRAW_MAGIC;
        cmd.draw.clear[0] = e->r; cmd.draw.clear[1] = e->g;
        cmd.draw.clear[2] = e->b; cmd.draw.clear[3] = e->a;
        copy_bytes(cmd.draw.positions, e->vertex_bytes + vertex_start * 16, sizeof(cmd.draw.positions));
        copy_bytes(cmd.draw.tint, e->tint, sizeof(cmd.draw.tint));
        cmd.draw.fragment_scale = p->fragment_scale;
    }
    if (mtl_cmdbuf_append(e->cmdbuf, &cmd)) e->cmdbuf->invalid = 1;
}

static void encoder_bytes(void *self, const void *src, size_t len, size_t index, int fragment) {
    struct mtl_encoder *e = self;
    if (!mtl_is_a(e, g_class_encoder) || e->ended || e->cmdbuf->committed) return;
    if (!src || index || !len || len > (fragment ? sizeof(e->tint) : sizeof(e->vertex_bytes))) {
        e->cmdbuf->invalid = 1; return;
    }
    if (fragment) { copy_bytes(e->tint, src, len); e->tint_length = len; }
    else { copy_bytes(e->vertex_bytes, src, len); e->vertex_length = len; }
}

static void imp_vertex_bytes(void *self, const char *sel, const void *p, size_t n, size_t i) {
    (void)sel; encoder_bytes(self, p, n, i, 0);
}
static void imp_fragment_bytes(void *self, const char *sel, const void *p, size_t n, size_t i) {
    (void)sel; encoder_bytes(self, p, n, i, 1);
}

static void imp_encoder_end_encoding(void *self, const char *sel) {
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    (void)sel;
    if (!mtl_is_a(e, g_class_encoder)) {
        return;
    }
    if (!e->ended) e->cmdbuf->active = 0;
    e->ended = 1;
}

/* IOSwineMTLBuffer */
static void *imp_buffer_contents(void *self, const char *sel) {
    struct mtl_buffer *b = (struct mtl_buffer *)self;
    (void)sel;
    if (!mtl_is_a(b, g_class_buffer)) {
        return NULL;
    }
    return b->storage;
}

static unsigned long imp_buffer_length(void *self, const char *sel) {
    struct mtl_buffer *b = (struct mtl_buffer *)self;
    (void)sel;
    if (!mtl_is_a(b, g_class_buffer)) {
        return 0;
    }
    return b->length;
}

/* IOSwineMTLTexture */
static unsigned long imp_texture_width(void *self, const char *sel) {
    struct mtl_texture *t = (struct mtl_texture *)self;
    (void)sel;
    if (!mtl_is_a(t, g_class_texture)) {
        return 0;
    }
    return (unsigned long)t->width;
}

static unsigned long imp_texture_height(void *self, const char *sel) {
    struct mtl_texture *t = (struct mtl_texture *)self;
    (void)sel;
    if (!mtl_is_a(t, g_class_texture)) {
        return 0;
    }
    return (unsigned long)t->height;
}

static unsigned long imp_texture_pixel_format(void *self, const char *sel) {
    struct mtl_texture *t = (struct mtl_texture *)self;
    (void)sel;
    if (!mtl_is_a(t, g_class_texture)) {
        return 0;
    }
    return (unsigned long)t->pixel_format;
}

/* IOSwineMTLRenderPipelineState */
static const char *imp_pipeline_vertex_fn(void *self, const char *sel) {
    struct mtl_pipeline *p = (struct mtl_pipeline *)self;
    (void)sel;
    if (!mtl_is_a(p, g_class_pipeline)) {
        return NULL;
    }
    return p->vertex_fn;
}

static const char *imp_pipeline_fragment_fn(void *self, const char *sel) {
    struct mtl_pipeline *p = (struct mtl_pipeline *)self;
    (void)sel;
    if (!mtl_is_a(p, g_class_pipeline)) {
        return NULL;
    }
    return p->fragment_fn;
}

/* Source-library subset. Match the declarations, parameter bindings and
 * return expressions, not entry names. Reject any unconsumed source. */
static const char *skip_space(const char *s) {
    while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t') s++;
    return s;
}
static int ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= '0' && c <= '9');
}
static int take(const char **cursor, const char *pattern) {
    const char *s = *cursor;
    while (*pattern) {
        s = skip_space(s); pattern = skip_space(pattern);
        if (!*pattern) break;
        if (ident_char(*pattern)) {
            do { if (*s++ != *pattern++) return 0; } while (ident_char(*pattern));
            if (ident_char(*s)) return 0;
        } else if (*s++ != *pattern++) return 0;
    }
    *cursor = s;
    return 1;
}
static int identifier(const char **cursor, char *out) {
    const char *s = skip_space(*cursor);
    size_t n = 0;
    if (!ident_char(*s) || (*s >= '0' && *s <= '9')) return 0;
    while (ident_char(s[n])) {
        if (n + 1 >= MTLDEV_MAX_FN_NAME) return 0;
        out[n] = s[n]; n++;
    }
    out[n] = 0; *cursor = s + n; return 1;
}

static int parse_library(const char *s, struct shader_library *lib) {
    char vid[MTLDEV_MAX_FN_NAME], pos[MTLDEV_MAX_FN_NAME], tint[MTLDEV_MAX_FN_NAME];
    if (!s || !take(&s, "#include <metal_stdlib> using namespace metal; vertex float4") ||
        !identifier(&s, lib->vertex.name) || !take(&s, "(uint") || !identifier(&s, vid) ||
        !take(&s, "[[vertex_id]],constant float4 *") || !identifier(&s, pos) ||
        !take(&s, "[[buffer(0)]]) {return") || !take(&s, pos) || !take(&s, "[") ||
        !take(&s, vid) || !take(&s, "]; } fragment float4") || !identifier(&s, lib->fragment.name) ||
        !take(&s, "(constant float4 &") || !identifier(&s, tint) || !take(&s, "[[buffer(0)]]) {return") ||
        !take(&s, tint) || !take(&s, "*")) return -1;
    /* Unsuffixed or f-suffixed decimal literal in [0,1]. */
    s = skip_space(s);
    if (*s != '0' && *s != '1') return -1;
    float scale = (float)(*s++ - '0');
    if (*s == '.') {
        s++;
        float place = 0.1f;
        while (*s >= '0' && *s <= '9') { scale += (float)(*s++ - '0') * place; place *= 0.1f; }
    }
    if (*s == 'f') s++;
    if (scale > 1.0f || !take(&s, ";}") || *skip_space(s)) return -1;
    lib->fragment.fragment = 1;
    lib->fragment.scale = scale;
    return 0;
}

static void *imp_new_library(void *self, const char *sel, void *source, void *options, void **error) {
    (void)sel;
    if (error) *error = NULL;
    if (!mtl_is_a(self, g_class_device) || options) return NULL;
    const char *s = mtl_id(source, "UTF8String");
    for (size_t i = 0; i < MTLDEV_MAX_PIPELINES; i++) {
        struct shader_library *lib = &g_libraries[i];
        if (__atomic_exchange_n(&lib->used, 1, __ATOMIC_ACQUIRE)) continue;
        if (parse_library(s, lib)) { __atomic_store_n(&lib->used, 0, __ATOMIC_RELEASE); return NULL; }
        mtl_set_class(lib, g_class_library);
        mtl_set_class(&lib->vertex, g_class_function);
        mtl_set_class(&lib->fragment, g_class_function);
        return lib;
    }
    return NULL;
}
static unsigned long imp_function_type(void *self, const char *sel) {
    (void)sel;
    struct shader_function *fn = self;
    if (!mtl_is_a(fn, g_class_function)) return 0;
    return fn->fragment ? 2UL : 1UL; /* MTLFunctionTypeFragment : MTLFunctionTypeVertex */
}
static void *imp_new_function(void *self, const char *sel, void *name) {
    (void)sel;
    struct shader_library *lib = self;
    if (!mtl_is_a(lib, g_class_library)) return NULL;
    const char *s = mtl_id(name, "UTF8String");
    if (!s) return NULL;
    for (int i = 0; i < 2; i++) {
        struct shader_function *fn = i ? &lib->fragment : &lib->vertex;
        size_t j = 0;
        while (s[j] && s[j] == fn->name[j]) j++;
        if (s[j] == fn->name[j]) return fn;
    }
    return NULL;
}
static void *imp_pipeline_desc(void *self, const char *sel, void *desc, void **error) {
    (void)sel;
    if (error) *error = NULL;
    struct shader_function *v = mtl_id(desc, "vertexFunction"), *f = mtl_id(desc, "fragmentFunction");
    void *att = color_attachment(desc);
    if (!mtl_is_a(v, g_class_function) || v->fragment || !mtl_is_a(f, g_class_function) || !f->fragment ||
        mtl_uint(att, "pixelFormat") != 70 || !mtl_blending_disabled(att) || mtl_uint(desc, "sampleCount") != 1) return NULL;
    struct mtl_pipeline *pipe = metaldev_new_render_pipeline(self, v->name, f->name);
    if (pipe) { pipe->passthrough = 0; pipe->fragment_scale = f->scale; }
    return pipe;
}
static void *imp_texture_desc(void *self, const char *sel, void *desc) {
    (void)sel;
    if (!mtl_is_a(self, g_class_device) || mtl_uint(desc, "textureType") != 2 || mtl_uint(desc, "pixelFormat") != 70 ||
        mtl_uint(desc, "width") != VKSHIM_SIDE || mtl_uint(desc, "height") != VKSHIM_SIDE ||
        mtl_uint(desc, "mipmapLevelCount") != 1 || mtl_uint(desc, "sampleCount") != 1 ||
        mtl_uint(desc, "depth") != 1 || mtl_uint(desc, "arrayLength") != 1) return NULL;
    struct mtl_texture *t = mtl_texture_alloc();
    if (!t) return NULL;
    mtl_set_class(t, g_class_texture);
    t->device = self; t->memfd = -1; t->width = t->height = VKSHIM_SIDE; t->pixel_format = 70;
    return t;
}

static void imp_get_bytes(void *self, const char *sel, void *out, size_t stride, struct mtl_region r, size_t level) {
    (void)sel;
    struct mtl_texture *t = self;
    if (!mtl_is_a(t, g_class_texture) || t->memfd != -1 || !out || level || r.z || r.depth != 1 ||
        r.x > VKSHIM_SIDE || r.y > VKSHIM_SIDE || !r.width || !r.height ||
        r.width > VKSHIM_SIDE - r.x || r.height > VKSHIM_SIDE - r.y || stride < r.width * 4 ||
        (r.height > 1 && stride > (SIZE_MAX - r.width * 4) / (r.height - 1))) return;
    texture_lock(t);
    if (t->frame) {
        for (size_t y = 0; y < r.height; y++) copy_bytes((uint8_t *)out + y * stride,
            t->rgba + ((r.y + y) * VKSHIM_SIDE + r.x) * 4, r.width * 4);
    }
    publish(&t->busy, 0);
}

static unsigned long imp_status(void *self, const char *sel) {
    (void)sel;
    struct mtl_cmdbuf *cb = self;
    return __atomic_load_n(&cb->status, __ATOMIC_ACQUIRE);
}
static unsigned long imp_frame(void *self, const char *sel) {
    struct mtl_cmdbuf *cb = self;
    return imp_status(self, sel) == MTL_STATUS_COMPLETED ? cb->frame : 0;
}
static void imp_wait(void *self, const char *sel) {
    /* Synchronous commit receives the fence before returning. Another
     * thread can wait on that same commit without consuming its socket. */
    struct mtl_cmdbuf *cb = self;
    while (imp_status(self, sel) == MTL_STATUS_COMMITTED) mtl_futex(&cb->status, MTL_WAIT_PRIVATE, MTL_STATUS_COMMITTED);
}

/* App Store Metal capability queries & resource/encoder helpers. */
static struct mtl_state_obj *mtl_state_alloc(struct mtl_state_obj *pool, unsigned int n,
                                             void *cls, struct mtl_device *dev) {
    unsigned int i;
    if (!cls || !mtl_is_a(dev, g_class_device)) return NULL;
    for (i = 0; i < n; i++) {
        if (!__atomic_exchange_n(&pool[i].in_use, 1, __ATOMIC_RELAXED)) {
            mtl_set_class(&pool[i], cls);
            pool[i].device = dev;
            return &pool[i];
        }
    }
    return NULL;
}

static unsigned long long imp_device_registry_id(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_device) ? 1ULL : 0ULL;
}
static _Bool imp_device_supports_family(void *self, const char *sel, long family) {
    (void)sel;
    if (!mtl_is_a(self, g_class_device)) return 0;
    /* Apple1..Apple8 (1001..1008) and Common1..Common3 (3001..3003). */
    return (family >= 1001 && family <= 1008) || (family >= 3001 && family <= 3003);
}
static _Bool imp_device_supports_feature_set(void *self, const char *sel, unsigned long fs) {
    (void)sel;
    if (!mtl_is_a(self, g_class_device)) return 0;
    return fs <= 17UL;
}
static _Bool imp_ret_true(void *self, const char *sel) { (void)self; (void)sel; return 1; }
static _Bool imp_ret_false(void *self, const char *sel) { (void)self; (void)sel; return 0; }
static unsigned long imp_ret_zero(void *self, const char *sel) { (void)self; (void)sel; return 0; }
static unsigned long imp_ret_one(void *self, const char *sel) { (void)self; (void)sel; return 1; }
static unsigned long imp_ret_two(void *self, const char *sel) { (void)self; (void)sel; return 2; }
static void *imp_ret_null(void *self, const char *sel) { (void)self; (void)sel; return NULL; }
static unsigned long imp_device_working_set(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_device) ? (512UL * 1024UL * 1024UL) : 0UL;
}
static unsigned long imp_device_max_buffer_len(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_device) ? (unsigned long)MTLDEV_MAX_BUFFER_BYTES : 0UL;
}
static unsigned long imp_device_max_tg_mem(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_device) ? 32768UL : 0UL;
}
static struct mtl_size imp_device_max_threads_per_tg(void *self, const char *sel) {
    (void)sel;
    struct mtl_size s = {0, 0, 0};
    if (mtl_is_a(self, g_class_device)) { s.width = 256; s.height = 256; s.depth = 64; }
    return s;
}
static _Bool imp_device_supports_sample_count(void *self, const char *sel, unsigned long count) {
    (void)sel;
    if (!mtl_is_a(self, g_class_device)) return 0;
    return count == 1 || count == 4;
}
static void *imp_device_new_queue_max(void *self, const char *sel, unsigned long max_cb) {
    (void)sel; (void)max_cb;
    return metaldev_new_command_queue((mtl_device_t)self);
}
static void *imp_device_new_buffer_bytes(void *self, const char *sel,
                                         const void *bytes, unsigned long length,
                                         unsigned int options) {
    (void)sel;
    if (!bytes) return NULL;
    struct mtl_buffer *b = (struct mtl_buffer *)metaldev_new_buffer((mtl_device_t)self, length, options);
    if (!b) return NULL;
    copy_bytes(b->storage, bytes, (size_t)length);
    return b;
}
static void *imp_device_new_lib_data(void *self, const char *sel, void *data, void **error) {
    (void)self; (void)sel; (void)data;
    if (error) *error = NULL;
    return NULL;
}
static void *imp_device_new_compute_pipe(void *self, const char *sel, void *fn, void **error) {
    (void)self; (void)sel; (void)fn;
    if (error) *error = NULL;
    return NULL;
}
static void *imp_device_new_sampler(void *self, const char *sel, void *desc) {
    (void)sel; (void)desc;
    return mtl_state_alloc(g_mtl_samplers, 16, g_class_sampler, (struct mtl_device *)self);
}
static void *imp_device_new_depth_stencil(void *self, const char *sel, void *desc) {
    (void)sel; (void)desc;
    return mtl_state_alloc(g_mtl_depth_stencils, 16, g_class_depth_stencil, (struct mtl_device *)self);
}

static void *imp_queue_device(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_queue) ? ((struct mtl_queue *)self)->device : NULL;
}
static void *imp_cmdbuf_device(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_cmdbuf) ? ((struct mtl_cmdbuf *)self)->device : NULL;
}
static void *imp_cmdbuf_queue(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_cmdbuf) ? ((struct mtl_cmdbuf *)self)->queue : NULL;
}
static void imp_noop0(void *self, const char *sel) { (void)self; (void)sel; }
static void imp_noop1(void *self, const char *sel, void *a) { (void)self; (void)sel; (void)a; }
static void imp_noop_u(void *self, const char *sel, unsigned long a) { (void)self; (void)sel; (void)a; }
static void imp_noop_ptr_u(void *self, const char *sel, void *a, unsigned long b) {
    (void)self; (void)sel; (void)a; (void)b;
}
static void imp_noop_viewport(void *self, const char *sel, struct mtl_viewport vp) {
    (void)self; (void)sel; (void)vp;
}
static void imp_noop_scissor(void *self, const char *sel, struct mtl_scissor_rect r) {
    (void)self; (void)sel; (void)r;
}
static void imp_noop_range(void *self, const char *sel, struct mtl_nsrange r) {
    (void)self; (void)sel; (void)r;
}
static void *imp_encoder_device(void *self, const char *sel) {
    (void)sel;
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    return (mtl_is_a(e, g_class_encoder) && e->cmdbuf) ? e->cmdbuf->device : NULL;
}
static void imp_encoder_set_vbuf(void *self, const char *sel, void *buf,
                                 unsigned long offset, unsigned long index) {
    (void)sel;
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    struct mtl_buffer *b = (struct mtl_buffer *)buf;
    if (!mtl_is_a(e, g_class_encoder) || e->ended || !e->cmdbuf || e->cmdbuf->committed) return;
    if (index != 0 || !mtl_is_a(b, g_class_buffer) || offset >= b->length) return;
    size_t n = (size_t)(b->length - offset);
    if (n > sizeof(e->vertex_bytes)) n = sizeof(e->vertex_bytes);
    copy_bytes(e->vertex_bytes, b->storage + offset, n);
    e->vertex_length = n;
}
static void imp_encoder_set_fbuf(void *self, const char *sel, void *buf,
                                 unsigned long offset, unsigned long index) {
    (void)sel;
    struct mtl_encoder *e = (struct mtl_encoder *)self;
    struct mtl_buffer *b = (struct mtl_buffer *)buf;
    if (!mtl_is_a(e, g_class_encoder) || e->ended || !e->cmdbuf || e->cmdbuf->committed) return;
    if (index != 0 || !mtl_is_a(b, g_class_buffer) || offset >= b->length) return;
    size_t n = (size_t)(b->length - offset);
    if (n > sizeof(e->tint)) n = sizeof(e->tint);
    copy_bytes(e->tint, b->storage + offset, n);
    e->tint_length = n;
}
static void *imp_buffer_device(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_buffer) ? ((struct mtl_buffer *)self)->device : NULL;
}
static void *imp_texture_device(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_texture) ? ((struct mtl_texture *)self)->device : NULL;
}
static unsigned long imp_texture_usage(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_texture) ? 7UL : 0UL;
}
static void imp_replace_region(void *self, const char *sel, struct mtl_region r,
                               size_t level, const void *bytes, size_t stride) {
    (void)sel;
    struct mtl_texture *t = (struct mtl_texture *)self;
    if (!mtl_is_a(t, g_class_texture) || t->memfd != -1 || !bytes || level || r.z || r.depth != 1 ||
        r.x > VKSHIM_SIDE || r.y > VKSHIM_SIDE || !r.width || !r.height ||
        r.width > VKSHIM_SIDE - r.x || r.height > VKSHIM_SIDE - r.y || stride < r.width * 4 ||
        (r.height > 1 && stride > (SIZE_MAX - r.width * 4) / (r.height - 1))) return;
    texture_lock(t);
    for (size_t y = 0; y < r.height; y++)
        copy_bytes(t->rgba + ((r.y + y) * VKSHIM_SIDE + r.x) * 4,
                   (const uint8_t *)bytes + y * stride, r.width * 4);
    if (!t->frame) t->frame = 1;
    publish(&t->busy, 0);
}
static void *imp_pipeline_device(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_pipeline) ? ((struct mtl_pipeline *)self)->device : NULL;
}
static unsigned long imp_pipeline_max_threads(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_pipeline) ? 256UL : 0UL;
}
static unsigned long imp_pipeline_exec_width(void *self, const char *sel) {
    (void)sel;
    return mtl_is_a(self, g_class_pipeline) ? 32UL : 0UL;
}
static void *imp_state_device(void *self, const char *sel) {
    (void)sel;
    struct mtl_state_obj *s = (struct mtl_state_obj *)self;
    return (mtl_is_a(s, g_class_sampler) || mtl_is_a(s, g_class_depth_stencil)) ? s->device : NULL;
}
static void *imp_default_device_getter(void *self, const char *sel) {
    (void)self; (void)sel;
    return g_metaldev_default_device;
}

/* Register one class and its methods. The methods are registered with
 * explicit calls, one by one: no static method table (see
 * ARCHITECTURE.md section 6). Returns 0 on success, -1 on failure. */
static int metaldev_register_classes(const struct mtl_objc_runtime *rt) {
    void *cls;

    /* IOSwineMTLDevice */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLDevice", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_device = cls;
    if (rt->class_add_method(cls, "newTextureWithDescriptor:", imp_texture_desc, "@@:@") ||
        rt->class_add_method(cls, "newLibraryWithSource:options:error:", imp_new_library, "@@:@@^@") ||
        rt->class_add_method(cls, "newRenderPipelineStateWithDescriptor:error:", imp_pipeline_desc, "@@:@^@")) return -1;
    if (rt->class_add_method(cls, "newCommandQueue", imp_device_new_command_queue, "@@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "newBufferWithLength:options:", imp_device_new_buffer, "@@:QQ") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "newTextureWithMemfd:width:height:pixelFormat:", imp_device_new_texture, "@@:iiiI") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "newRenderPipelineStateWithVertexFunction:fragmentFunction:", imp_device_new_pipeline, "@@:@@") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "registryID", imp_device_registry_id, "Q@:") ||
        rt->class_add_method(cls, "supportsFamily:", imp_device_supports_family, "B@:q") ||
        rt->class_add_method(cls, "supportsFeatureSet:", imp_device_supports_feature_set, "B@:Q") ||
        rt->class_add_method(cls, "hasUnifiedMemory", imp_ret_true, "B@:") ||
        rt->class_add_method(cls, "isLowPower", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "isHeadless", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "isRemovable", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "recommendedMaxWorkingSetSize", imp_device_working_set, "Q@:") ||
        rt->class_add_method(cls, "maxBufferLength", imp_device_max_buffer_len, "Q@:") ||
        rt->class_add_method(cls, "maxThreadgroupMemoryLength", imp_device_max_tg_mem, "Q@:") ||
        rt->class_add_method(cls, "maxThreadsPerThreadgroup", imp_device_max_threads_per_tg, "{MTLSize=QQQ}@:") ||
        rt->class_add_method(cls, "supportsTextureSampleCount:", imp_device_supports_sample_count, "B@:Q") ||
        rt->class_add_method(cls, "supports32BitFloatFiltering", imp_ret_true, "B@:") ||
        rt->class_add_method(cls, "supports32BitMSAA", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "supportsBCTextureCompression", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "supportsPullModelInterpolation", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "supportsShaderBarycentricCoordinates", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "supportsRaytracing", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "supportsFunctionPointers", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "supportsDynamicLibraries", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "areRasterOrderGroupsSupported", imp_ret_false, "B@:") ||
        rt->class_add_method(cls, "readWriteTextureSupport", imp_ret_two, "Q@:") ||
        rt->class_add_method(cls, "argumentBuffersSupport", imp_ret_one, "Q@:") ||
        rt->class_add_method(cls, "currentAllocatedSize", imp_ret_zero, "Q@:") ||
        rt->class_add_method(cls, "newCommandQueueWithMaxCommandBufferCount:", imp_device_new_queue_max, "@@:Q") ||
        rt->class_add_method(cls, "newBufferWithBytes:length:options:", imp_device_new_buffer_bytes, "@@:^vQQ") ||
        rt->class_add_method(cls, "newDefaultLibrary", imp_ret_null, "@@:") ||
        rt->class_add_method(cls, "newLibraryWithData:error:", imp_device_new_lib_data, "@@:@^@") ||
        rt->class_add_method(cls, "newComputePipelineStateWithFunction:error:", imp_device_new_compute_pipe, "@@:@^@") ||
        rt->class_add_method(cls, "newSamplerStateWithDescriptor:", imp_device_new_sampler, "@@:@") ||
        rt->class_add_method(cls, "newDepthStencilStateWithDescriptor:", imp_device_new_depth_stencil, "@@:@"))
        return -1;
    rt->register_class_pair(cls);

    /* IOSwineMTLCommandQueue */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLCommandQueue", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_queue = cls;
    if (rt->class_add_method(cls, "commandBuffer", imp_queue_command_buffer, "@@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "device", imp_queue_device, "@@:") ||
        rt->class_add_method(cls, "commandBufferWithUnretainedReferences", imp_queue_command_buffer, "@@:"))
        return -1;
    rt->register_class_pair(cls);

    /* IOSwineMTLCommandBuffer */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLCommandBuffer", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_cmdbuf = cls;
    if (rt->class_add_method(cls, "status", imp_status, "Q@:") ||
        rt->class_add_method(cls, "ioswineFrameID", imp_frame, "Q@:") ||
        rt->class_add_method(cls, "waitUntilCompleted", imp_wait, "v@:")) return -1;
    if (rt->class_add_method(cls, "commit", imp_cmdbuf_commit, "v@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "renderCommandEncoderWithDescriptor:", imp_cmdbuf_new_encoder, "@@:@") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "device", imp_cmdbuf_device, "@@:") ||
        rt->class_add_method(cls, "commandQueue", imp_cmdbuf_queue, "@@:") ||
        rt->class_add_method(cls, "enqueue", imp_noop0, "v@:") ||
        rt->class_add_method(cls, "waitUntilScheduled", imp_wait, "v@:") ||
        rt->class_add_method(cls, "error", imp_ret_null, "@@:") ||
        rt->class_add_method(cls, "presentDrawable:", imp_noop1, "v@:@"))
        return -1;
    rt->register_class_pair(cls);

    /* IOSwineMTLRenderCommandEncoder */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLRenderCommandEncoder", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_encoder = cls;
    if (rt->class_add_method(cls, "setVertexBytes:length:atIndex:", imp_vertex_bytes, "v@:^vQQ") ||
        rt->class_add_method(cls, "setFragmentBytes:length:atIndex:", imp_fragment_bytes, "v@:^vQQ")) return -1;
    if (rt->class_add_method(cls, "setRenderPipelineState:", imp_encoder_set_pipeline, "v@:@") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "setClearColor:", imp_encoder_set_clear_color, "v@:ffff") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "drawPrimitives:vertexStart:vertexCount:", imp_encoder_draw, "v@:QQQ") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "endEncoding", imp_encoder_end_encoding, "v@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "device", imp_encoder_device, "@@:") ||
        rt->class_add_method(cls, "setViewport:", imp_noop_viewport, "v@:{MTLViewport=dddddd}") ||
        rt->class_add_method(cls, "setScissorRect:", imp_noop_scissor, "v@:{MTLScissorRect=QQQQ}") ||
        rt->class_add_method(cls, "setCullMode:", imp_noop_u, "v@:Q") ||
        rt->class_add_method(cls, "setFrontFacingWinding:", imp_noop_u, "v@:Q") ||
        rt->class_add_method(cls, "setDepthStencilState:", imp_noop1, "v@:@") ||
        rt->class_add_method(cls, "setVertexBuffer:offset:atIndex:", imp_encoder_set_vbuf, "v@:@QQ") ||
        rt->class_add_method(cls, "setFragmentBuffer:offset:atIndex:", imp_encoder_set_fbuf, "v@:@QQ") ||
        rt->class_add_method(cls, "setFragmentTexture:atIndex:", imp_noop_ptr_u, "v@:@Q") ||
        rt->class_add_method(cls, "setFragmentSamplerState:atIndex:", imp_noop_ptr_u, "v@:@Q"))
        return -1;
    rt->register_class_pair(cls);

    /* IOSwineMTLBuffer */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLBuffer", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_buffer = cls;
    if (rt->class_add_method(cls, "contents", imp_buffer_contents, "^v@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "length", imp_buffer_length, "Q@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "device", imp_buffer_device, "@@:") ||
        rt->class_add_method(cls, "storageMode", imp_ret_zero, "Q@:") ||
        rt->class_add_method(cls, "cpuCacheMode", imp_ret_zero, "Q@:") ||
        rt->class_add_method(cls, "didModifyRange:", imp_noop_range, "v@:{_NSRange=QQ}"))
        return -1;
    rt->register_class_pair(cls);

    /* IOSwineMTLTexture */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLTexture", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_texture = cls;
    if (rt->class_add_method(cls, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", imp_get_bytes,
                             "v@:^vQ{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}Q")) return -1;
    if (rt->class_add_method(cls, "width", imp_texture_width, "Q@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "height", imp_texture_height, "Q@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "pixelFormat", imp_texture_pixel_format, "Q@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "device", imp_texture_device, "@@:") ||
        rt->class_add_method(cls, "textureType", imp_ret_two, "Q@:") ||
        rt->class_add_method(cls, "depth", imp_ret_one, "Q@:") ||
        rt->class_add_method(cls, "mipmapLevelCount", imp_ret_one, "Q@:") ||
        rt->class_add_method(cls, "sampleCount", imp_ret_one, "Q@:") ||
        rt->class_add_method(cls, "arrayLength", imp_ret_one, "Q@:") ||
        rt->class_add_method(cls, "usage", imp_texture_usage, "Q@:") ||
        rt->class_add_method(cls, "storageMode", imp_ret_zero, "Q@:") ||
        rt->class_add_method(cls, "cpuCacheMode", imp_ret_zero, "Q@:") ||
        rt->class_add_method(cls, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", imp_replace_region,
                             "v@:{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}Q^vQ"))
        return -1;
    rt->register_class_pair(cls);

    /* IOSwineMTLRenderPipelineState */
    cls = rt->allocate_class_pair(NULL, "IOSwineMTLRenderPipelineState", 0);
    if (cls == NULL) {
        return -1;
    }
    g_class_pipeline = cls;
    if (rt->class_add_method(cls, "vertexFunction", imp_pipeline_vertex_fn, "@@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "fragmentFunction", imp_pipeline_fragment_fn, "@@:") != 0) {
        return -1;
    }
    if (rt->class_add_method(cls, "device", imp_pipeline_device, "@@:") ||
        rt->class_add_method(cls, "maxTotalThreadsPerThreadgroup", imp_pipeline_max_threads, "Q@:") ||
        rt->class_add_method(cls, "threadExecutionWidth", imp_pipeline_exec_width, "Q@:") ||
        rt->class_add_method(cls, "supportIndirectCommandBuffers", imp_ret_false, "B@:"))
        return -1;
    rt->register_class_pair(cls);

    /* Verify the runtime can find every class back by name. */
    if (rt->get_class("IOSwineMTLDevice") != g_class_device) {
        return -1;
    }
    if (rt->get_class("IOSwineMTLCommandQueue") != g_class_queue) {
        return -1;
    }
    if (rt->get_class("IOSwineMTLCommandBuffer") != g_class_cmdbuf) {
        return -1;
    }
    if (rt->get_class("IOSwineMTLRenderCommandEncoder") != g_class_encoder) {
        return -1;
    }
    if (rt->get_class("IOSwineMTLBuffer") != g_class_buffer) {
        return -1;
    }
    if (rt->get_class("IOSwineMTLTexture") != g_class_texture) {
        return -1;
    }
    if (rt->get_class("IOSwineMTLRenderPipelineState") != g_class_pipeline) {
        return -1;
    }
    return 0;
}

int metaldev_init_with_runtime(const struct mtl_objc_runtime *rt) {
    struct mtl_device *dev;
    if (__atomic_load_n(&g_metaldev_initialized, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    if (rt == NULL || rt->allocate_class_pair == NULL ||
        rt->class_add_method == NULL || rt->register_class_pair == NULL ||
        rt->get_class == NULL) {
        return -1;
    }
    if (metaldev_register_classes(rt) != 0) {
        return -1;
    }
    dev = mtl_device_alloc();
    if (dev == NULL) {
        return -1;
    }
    mtl_set_class(dev, g_class_device);
    dev->vk = NULL;
    dev->draw_socket = VKSHIM_DRAW_SOCKET;
    dev->device_index = 0;
    g_metaldev_default_device = dev;
    __atomic_store_n(&g_metaldev_initialized, 1, __ATOMIC_RELEASE);
    return 0;
}

static void *alloc_subclass(void *super, const char *name, unsigned long extra) {
    return g_alloc_class(super ? super : g_root, name, extra);
}
static int add_method(void *cls, const char *name, void *imp, const char *types) {
    return g_add_method(cls, g_sel(name), imp, types) ? 0 : -1;
}
static void *keep_object(void *self, const char *sel) { (void)sel; return self; }
static void release_object(void *self, const char *sel) { (void)self; (void)sel; }

static int init_objc_classes(void *(*resolve)(const char *)) {
    if (!resolve) return -1;
    struct mtl_objc_runtime rt;
    g_alloc_class = resolve("objc_allocateClassPair");
    g_add_method = resolve("class_addMethod");
    g_sel = resolve("sel_registerName");
    g_get_class = resolve("object_getClass");
    g_instance_method = resolve("class_getInstanceMethod");
    g_implementation = resolve("method_getImplementation");
    g_construct = resolve("objc_constructInstance");
    rt.register_class_pair = resolve("objc_registerClassPair");
    rt.get_class = resolve("objc_getClass");
    if (!g_alloc_class || !g_add_method || !g_sel || !g_get_class || !g_instance_method || !g_implementation ||
        !g_construct || !rt.register_class_pair || !rt.get_class) return -1;
    void *nsobject = rt.get_class("NSObject");
    if (!nsobject) return -1;
    /* Existing pools own the storage. Apple descriptors retain their
     * textures and functions; never let NSObject free a pooled address. */
    g_root = g_alloc_class(nsobject, "IOSwineMTLObject", 0);
    if (!g_root || add_method(g_root, "retain", keep_object, "@@:") ||
        add_method(g_root, "autorelease", keep_object, "@@:") ||
        add_method(g_root, "release", release_object, "v@:")) return -1;
    rt.register_class_pair(g_root);
    rt.allocate_class_pair = alloc_subclass;
    rt.class_add_method = add_method;
    g_class_library = alloc_subclass(NULL, "IOSwineMTLLibrary", 0);
    g_class_function = alloc_subclass(NULL, "IOSwineMTLFunction", 0);
    g_class_sampler = alloc_subclass(NULL, "IOSwineMTLSamplerState", 0);
    g_class_depth_stencil = alloc_subclass(NULL, "IOSwineMTLDepthStencilState", 0);
    if (!g_class_library || !g_class_function || !g_class_sampler || !g_class_depth_stencil ||
        add_method(g_class_library, "newFunctionWithName:", imp_new_function, "@@:@") ||
        add_method(g_class_library, "device", imp_default_device_getter, "@@:") ||
        add_method(g_class_function, "functionType", imp_function_type, "Q@:") ||
        add_method(g_class_function, "device", imp_default_device_getter, "@@:") ||
        add_method(g_class_sampler, "device", imp_state_device, "@@:") ||
        add_method(g_class_depth_stencil, "device", imp_state_device, "@@:")) return -1;
    rt.register_class_pair(g_class_library);
    rt.register_class_pair(g_class_function);
    rt.register_class_pair(g_class_sampler);
    rt.register_class_pair(g_class_depth_stencil);
    return metaldev_init_with_runtime(&rt);
}

int metaldev_init_objc(void *(*resolve)(const char *)) {
    static unsigned char lock;
    while (__atomic_test_and_set(&lock, __ATOMIC_ACQUIRE)) {}
    int rc = __atomic_load_n(&g_metaldev_initialized, __ATOMIC_ACQUIRE) ? 0 : init_objc_classes(resolve);
    __atomic_clear(&lock, __ATOMIC_RELEASE);
    return rc;
}

#ifdef METALDEV_LINK_OBJC
/* Standalone Mach-O clients link libSystem; the freestanding replacement
 * dylib can use dyld directly or receive an injected resolver. */
extern void *dlsym(void *, const char *);
static void *guest_resolve(const char *name) { return dlsym((void *)(intptr_t)-2, name); }
#elif defined(__arm64e__)
/* Same pinned dyld4::gAPIs dlsym slot as mainscreen.c. Use the compiler
 * intrinsics so the indirect call uses the arm64e function-pointer ABI. */
#include <ptrauth.h>
static void *guest_resolve(const char *name) {
    void **apis = *(void **volatile *)0x1ec954040ull;
    if (!apis) return NULL;
    void **vt = ptrauth_auth_data(*apis, ptrauth_key_asda, ptrauth_blend_discriminator(apis, 0x63fa));
    typedef void *(*lookup_fn)(void *, void *, const char *);
    lookup_fn lookup = ptrauth_auth_function((lookup_fn)vt[16], ptrauth_key_asia,
                                             ptrauth_blend_discriminator(vt + 16, 0x839d));
    void *p = lookup(apis, (void *)(intptr_t)-2, name);
    return p ? ptrauth_sign_unauthenticated(ptrauth_strip(p, ptrauth_key_asia), ptrauth_key_asia, 0) : NULL;
}
#endif
int metaldev_init(void) {
    if (__atomic_load_n(&g_metaldev_initialized, __ATOMIC_ACQUIRE)) return 0;
#if defined(METALDEV_LINK_OBJC) || defined(__arm64e__)
    return metaldev_init_objc(guest_resolve);
#else
    return -1;
#endif
}
mtl_device_t MTLCreateSystemDefaultDevice(void) {
    return metaldev_init() ? NULL : metaldev_default_device();
}

mtl_device_t metaldev_default_device(void) {
    return (mtl_device_t)g_metaldev_default_device;
}

mtl_queue_t metaldev_new_command_queue(mtl_device_t dev) {
    struct mtl_device *d = (struct mtl_device *)dev;
    struct mtl_queue *q;
    if (!mtl_is_a(d, g_class_device)) {
        return NULL;
    }
    q = mtl_queue_alloc();
    if (q == NULL) {
        return NULL;
    }
    mtl_set_class(q, g_class_queue);
    q->device = d;
    return (mtl_queue_t)q;
}

mtl_buffer_t metaldev_new_buffer(mtl_device_t dev, unsigned long length,
                                 unsigned int options) {
    struct mtl_device *d = (struct mtl_device *)dev;
    struct mtl_buffer *b;
    if (!mtl_is_a(d, g_class_device)) {
        return NULL;
    }
    if (length == 0 || length > MTLDEV_MAX_BUFFER_BYTES) {
        return NULL;
    }
    b = mtl_buffer_alloc();
    if (b == NULL) {
        return NULL;
    }
    mtl_set_class(b, g_class_buffer);
    b->device = d;
    b->length = length;
    b->options = options;
    /* storage is left uninitialized: contents are undefined until the
     * app writes them, same as a real Metal buffer. */
    return (mtl_buffer_t)b;
}

mtl_texture_t metaldev_new_texture_iosurface(mtl_device_t dev, int memfd,
                                            int width, int height,
                                            unsigned int pixel_format) {
    struct mtl_device *d = (struct mtl_device *)dev;
    struct mtl_texture *t;
    if (!mtl_is_a(d, g_class_device)) {
        return NULL;
    }
    if (memfd < 0 || width <= 0 || height <= 0) {
        return NULL;
    }
    t = mtl_texture_alloc();
    if (t == NULL) {
        return NULL;
    }
    mtl_set_class(t, g_class_texture);
    t->device = d;
    t->memfd = memfd;
    t->width = width;
    t->height = height;
    t->pixel_format = pixel_format;
    return (mtl_texture_t)t;
}

mtl_cmdbuf_t metaldev_new_command_buffer(mtl_queue_t q) {
    struct mtl_queue *queue = (struct mtl_queue *)q;
    struct mtl_cmdbuf *b;
    if (!mtl_is_a(queue, g_class_queue)) {
        return NULL;
    }
    b = mtl_cmdbuf_alloc();
    if (b == NULL) {
        return NULL;
    }
    mtl_set_class(b, g_class_cmdbuf);
    b->queue = queue;
    b->device = queue->device;
    b->count = 0;
    b->committed = 0;
    b->submitted_via_shim = 0;
    return (mtl_cmdbuf_t)b;
}

mtl_pipeline_t metaldev_new_render_pipeline(mtl_device_t dev,
                                            const char *vertex_fn,
                                            const char *fragment_fn) {
    struct mtl_device *d = (struct mtl_device *)dev;
    struct mtl_pipeline *p;
    if (!mtl_is_a(d, g_class_device)) {
        return NULL;
    }
    if (vertex_fn == NULL || fragment_fn == NULL) {
        return NULL;
    }
    p = mtl_pipeline_alloc();
    if (p == NULL) {
        return NULL;
    }
    mtl_set_class(p, g_class_pipeline);
    p->device = d;
    mtl_copy_name(p->vertex_fn, vertex_fn, MTLDEV_MAX_FN_NAME);
    mtl_copy_name(p->fragment_fn, fragment_fn, MTLDEV_MAX_FN_NAME);
    p->passthrough = 1;
    return (mtl_pipeline_t)p;
}

int metaldev_clear_color(mtl_cmdbuf_t cb, mtl_texture_t tex,
                         float r, float g, float b, float a) {
    struct mtl_cmdbuf *buf = (struct mtl_cmdbuf *)cb;
    struct mtl_cmd cmd;
    if (!mtl_is_a(buf, g_class_cmdbuf)) {
        return -1;
    }
    if (!mtl_is_a(tex, g_class_texture)) {
        return -1;
    }
    if (buf->committed) {
        return -1;
    }
    cmd.kind = MTL_CMD_CLEAR_COLOR;
    cmd.texture = tex;
    cmd.r = r;
    cmd.g = g;
    cmd.b = b;
    cmd.a = a;
    cmd.pipeline = NULL;
    cmd.primitive = 0;
    cmd.vertex_start = 0;
    cmd.vertex_count = 0;
    return mtl_cmdbuf_append(buf, &cmd);
}

int metaldev_commit(mtl_cmdbuf_t cb) {
    struct mtl_cmdbuf *b = (struct mtl_cmdbuf *)cb;
    if (!mtl_is_a(b, g_class_cmdbuf)) {
        return -1;
    }
    unsigned int expected = 0;
    if (!__atomic_compare_exchange_n(&b->status, &expected, MTL_STATUS_COMMITTED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        imp_wait(b, NULL);
        return imp_status(b, NULL) == MTL_STATUS_ERROR ? -1 : 0;
    }
    b->committed = 1;
    struct mtl_cmd *cmd = &b->cmds[0];
    int rc = -1;
    unsigned int final_status = MTL_STATUS_ERROR;
    if (!b->active && !b->invalid && b->count == 1 && cmd->kind == MTL_CMD_DRAW && cmd->texture) {
        struct mtl_texture *t = cmd->texture;
        texture_lock(t);
        cmd->draw.frame = __atomic_add_fetch(&g_frame, 1, __ATOMIC_RELAXED);
        int fd = vkshim_submit_draw(b->device->draw_socket, &cmd->draw);
        if (fd >= 0 && vkshim_wait_draw(fd, cmd->draw.frame, t->rgba) == 0) {
            b->submitted_via_shim = 1;
            t->frame = b->frame = cmd->draw.frame;
            final_status = MTL_STATUS_COMPLETED;
            rc = 0;
        }
        publish(&t->busy, 0);
    } else if (!g_sel && !b->device->vk && !b->active && !b->invalid) {
        /* Legacy mock-runtime encoding tests. No completion or frame ID. */
        final_status = 1;
        rc = 0;
    }
    publish(&b->status, final_status);
    return rc;
}
