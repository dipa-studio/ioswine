/*
 * iosurface.c: IOSurfaceRoot user-client emulation for ioswine
 * (task 005, Part 2). See iosurface.h for the design, sources and
 * [guess] list.
 *
 * Freestanding on the target. MIG methods run with ipc_lock held. A raw
 * shared-event wait releases that lock before sleeping.
 * Surfaces live in one global fixed table (see iosurface.h for
 * the per-client vs global id scope note).
 *
 * No em dashes are used in this file.
 */
#include "iosurface.h"
#include "bsd_io.h"
#include "ipc_relay_io.h"
#include "webkit_relay_api.h"
#include "gap_log.h"

#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
#include "linux.h"
#else
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#pragma weak relay_backing_info
#pragma weak webkit_relay_tracing
#endif

/* ------------------------------------------------------------------ */
/* Small helpers.                                                      */
/* ------------------------------------------------------------------ */

static size_t is_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static int is_strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

static void is_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0; i < n; i++) d[i] = s[i];
}

static void is_memset(void *dst, int val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    size_t i;
    for (i = 0; i < n; i++) d[i] = (uint8_t)val;
}

static uint32_t is_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t is_rd64(const uint8_t *p) {
    return (uint64_t)is_rd32(p) | ((uint64_t)is_rd32(p + 4) << 32);
}

static void is_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void is_wr64(uint8_t *p, uint64_t v) {
    is_wr32(p, (uint32_t)(v & 0xffffffffu));
    is_wr32(p + 4, (uint32_t)(v >> 32));
}

static void is_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint32_t is_align_up(uint32_t v, uint32_t align) {
    return (v + align - 1) & ~(align - 1);
}

/* fd 2 output: raw syscall on the target, libc write() on host. */
#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
static long is_fd_write(int fd, const void *buf, size_t n) {
    return sys_write(fd, buf, n);
}
#else
extern long write(int fd, const void *buf, unsigned long count);
static long is_fd_write(int fd, const void *buf, size_t n) {
    return write(fd, buf, (unsigned long)n);
}
#endif

static void is_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        long n = is_fd_write(fd, p, len);
        if (n <= 0) return;
        p += (size_t)n;
        len -= (size_t)n;
    }
}

static size_t is_u32_dec(char *buf, size_t cap, uint32_t v) {
    char tmp[12];
    size_t n = 0;
    size_t i;
    if (v == 0) {
        if (cap > 0) buf[0] = '0';
        return 1;
    }
    while (v > 0) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    if (n > cap) n = cap;
    for (i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    return n;
}

/* ------------------------------------------------------------------ */
/* Backing store: memfd on the target, host hook otherwise.            */
/* ------------------------------------------------------------------ */

#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
#define IS_MEMFD_CREATE_NR 279
#define IS_PROT_READ  1
#define IS_PROT_WRITE 2
#define IS_MAP_SHARED 1

static int is_alloc_backing(uint64_t size, int *fd_out, void **ptr_out) {
    long fd;
    void *addr;
    if (size == 0 || size > 0x100000000ULL) return -1;
    fd = sys2(IS_MEMFD_CREATE_NR, "ioswine-surface", 3 /* CLOEXEC | ALLOW_SEALING */);
    if (fd < 0) return -1;
    if (sys2(SYS_ftruncate, fd, (long)size) != 0 || sys3(SYS_fcntl, fd, 1033 /* F_ADD_SEALS */, 6 /* SHRINK | GROW */)) {
        sys1(SYS_close, fd);
        return -1;
    }
    addr = sys_mmap(NULL, (size_t)size, IS_PROT_READ | IS_PROT_WRITE,
                    IS_MAP_SHARED, (int)fd, 0);
    if ((uintptr_t)addr >= (uintptr_t)-4095) {
        sys1(SYS_close, fd);
        return -1;
    }
    *fd_out = (int)fd;
    *ptr_out = addr;
    return 0;
}

static void is_free_backing(int fd, void *ptr, uint64_t size) {
    if (ptr) {
        (void)sys_munmap(ptr, (size_t)size);
    }
    if (fd >= 0) {
        (void)sys1(SYS_close, fd);
    }
}
#else
static int is_alloc_backing(uint64_t size, int *fd_out, void **ptr_out) {
    return iosurface_host_alloc(size, fd_out, ptr_out);
}

static void is_free_backing(int fd, void *ptr, uint64_t size) {
    iosurface_host_free(fd, ptr, size);
}
#endif

/* ------------------------------------------------------------------ */
/* Surface table.                                                      */
/* ------------------------------------------------------------------ */

static iosurface_surface g_surfaces[IOSURFACE_MAX_SURFACES];
/* Kept separate from the public surface record: a legacy explicit release
 * can retire the mapping while an old port name is still around. */
static struct ipc_port *g_import_ports[IOSURFACE_MAX_SURFACES];
static struct ipc_port *g_surface_ports[IOSURFACE_MAX_SURFACES][4];
static struct is_export_port { struct ipc_port *object; uint32_t sid; } g_export_ports[IOSURFACE_MAX_SURFACES * 4];
/* Pointees of result +8 and +16. These are shared by the clients of
 * one surface and never point into the reusable MIG reply buffer. */
static struct is_shared_state {
    uint64_t registry_id;
    uint32_t accel;
    uint32_t seed;
    uint8_t status_10[8];
    uint64_t category_counts; /* category 0: low u32, category 1: high u32 */
    uint32_t values_seed;     /* +0x20: 23G90 non-bulk attachment cache seed */
    uint8_t other_status[0xcc - 0x24];
    uint64_t times_and_detach[6];
    uint32_t purgeable_state; /* 0=NonVolatile, 1=Volatile, 2=Empty */
} g_shared[IOSURFACE_MAX_SURFACES];
static struct is_shared_state *g_shared_ptr[IOSURFACE_MAX_SURFACES];
static uint64_t g_backing_size[IOSURFACE_MAX_SURFACES];
_Static_assert(offsetof(struct is_shared_state, seed) == 0xc, "23G90 shared seed");
_Static_assert(offsetof(struct is_shared_state, category_counts) == 0x18, "23G90 category counts");
_Static_assert(offsetof(struct is_shared_state, values_seed) == 0x20, "23G90 values seed");
_Static_assert(offsetof(struct is_shared_state, other_status) == 0x24, "23G90 other status");
_Static_assert(sizeof(struct is_shared_state) <= 4096, "shared state fits in one tail page");

static struct is_shared_state *is_shared(int idx) {
    return g_shared_ptr[idx] ? g_shared_ptr[idx] : &g_shared[idx];
}

static uint64_t is_shared_page_offset(uint64_t alloc_size) {
    return (alloc_size + 4095ULL) & ~4095ULL;
}

static uint64_t is_shared_backing_size(uint64_t alloc_size) {
    uint64_t off = is_shared_page_offset(alloc_size);
    if (off < alloc_size || off > 0x100000000ULL - 4096ULL) return alloc_size;
    return off + 4096ULL;
}
static uint32_t g_next_id = 1;
enum { IS_UNINITIALIZED, IS_INITIALIZING, IS_READY };
static int g_init_state;
static mach_port_name_t g_root_port = MACH_PORT_NULL;

/* OSSerialize scratch pools for this file (single-threaded under
 * ipc_lock, like iokit.c's). */
static osser_value g_is_vals[128];
static osser_key g_is_keys[128];
static osser_value *g_is_objs[128];
static uint8_t g_is_text[2048];
/* Process-wide CoreVideo attachment names, protected by ipc_lock like the
 * property table. They are registered once, not once per pixel buffer. */
static char cv_keys[IOKIT_MAX_STRUCT_IN];
static uint32_t cv_keys_size;

static void is_pool_reset(osser_pool *pool) {
    pool->vals = g_is_vals;
    pool->vals_cap = 128;
    pool->vals_used = 0;
    pool->keys = g_is_keys;
    pool->keys_cap = 128;
    pool->keys_used = 0;
    pool->objs = g_is_objs;
    pool->objs_cap = 128;
    pool->objs_used = 0;
    pool->text = g_is_text;
    pool->text_cap = 2048;
    pool->text_used = 0;
}

static int is_find(uint32_t id) {
    int i;
    if (id == 0) return -1;
    for (i = 0; i < IOSURFACE_MAX_SURFACES; i++) {
        if (g_surfaces[i].in_use && g_surfaces[i].id == id) return i;
    }
    return -1;
}

static int is_find_by_port(mach_port_name_t port) {
    int i;
    uint32_t j;
    struct ipc_port *object = ipc_port_from_name(port);
    if (!object) return -1;
    for (i = 0; i < IOSURFACE_MAX_SURFACES; i++) {
        if (!g_surfaces[i].in_use) continue;
        if (object == g_import_ports[i]) return i;
        for (j = 0; j < g_surfaces[i].port_count; j++) {
            if (g_surface_ports[i][j] == object) return i;
        }
    }
    return -1;
}

/* Keep the root service's SurfaceCount property in step with the
 * live surface count. The property is named "SurfaceCount"
 * [guess: the root properties include a surface count, per the
 * Part 1 doc; the key name is not pinned down by any source]. */
static void is_update_root_count(void) {
    uint32_t n = iosurface_surface_count();
    if (g_root_port != MACH_PORT_NULL) {
        (void)iokit_service_set_property_u64(g_root_port, "SurfaceCount",
                                             n);
    }
}

static void is_destroy(int idx) {
    iosurface_surface *s = &g_surfaces[idx];
    uint64_t map_len = g_backing_size[idx] ? g_backing_size[idx] : s->map_size;
    g_backing_size[idx] = 0;
    g_shared_ptr[idx] = NULL;
    is_free_backing(s->fd, s->addr, map_len);
    is_memset(s, 0, sizeof(*s));
    is_update_root_count();
}

int iosurface_init(void) {
    int rc;
    const char *keys[1];
    uint64_t vals[1];
    mach_port_name_t port;
    for (;;) {
        int state = __atomic_load_n(&g_init_state, __ATOMIC_ACQUIRE);
        if (state == IS_READY) return KERN_SUCCESS;
        if (state == IS_UNINITIALIZED && __atomic_compare_exchange_n(&g_init_state, &state,
                IS_INITIALIZING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
    }
    rc = iokit_init();
    if (rc == KERN_SUCCESS) {
        keys[0] = "SurfaceCount";
        vals[0] = 0;
        rc = iokit_register_service_simple("IOSurfaceRoot", IOKIT_SERVICE_KIND_IOSURFACE_ROOT,
                                           keys, vals, 1, &port);
        if (rc == KERN_SUCCESS) g_root_port = port;
    }
    __atomic_store_n(&g_init_state, rc == KERN_SUCCESS ? IS_READY : IS_UNINITIALIZED,
                     __ATOMIC_RELEASE);
    return rc;
}

mach_port_name_t iosurface_root_port(void) {
    return g_root_port;
}

uint32_t iosurface_surface_count(void) {
    uint32_t n = 0;
    int i;
    for (i = 0; i < IOSURFACE_MAX_SURFACES; i++) {
        if (g_surfaces[i].in_use) n++;
    }
    return n;
}

int iosurface_get_surface(uint32_t surface_id, iosurface_surface *out) {
    int idx;
    if (!out) return KERN_INVALID_ARGUMENT;
    idx = is_find(surface_id);
    if (idx < 0) return KERN_INVALID_NAME;
    *out = g_surfaces[idx];
    return KERN_SUCCESS;
}

int iosurface_fd(uint32_t surface_id, int *fd_out) {
    int idx;
    if (!fd_out) return KERN_INVALID_ARGUMENT;
    idx = is_find(surface_id);
    if (idx < 0) return KERN_INVALID_NAME;
    *fd_out = g_surfaces[idx].fd;
    return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Per-surface property table.                                         */
/* ------------------------------------------------------------------ */

static int is_prop_find(iosurface_surface *s, const char *key) {
    uint32_t i;
    for (i = 0; i < s->prop_count; i++) {
        if (is_strcmp(s->props[i].key, key) == 0) return (int)i;
    }
    return -1;
}

static int is_prop_set(iosurface_surface *s, const char *key,
                       uint32_t kind, uint64_t num, const char *str,
                       const uint8_t *data, uint32_t data_len) {
    int idx = is_prop_find(s, key);
    iosurface_prop *p;
    size_t klen;
    if (idx < 0) {
        if (s->prop_count >= IOSURFACE_MAX_PROPS) return -1;
        idx = (int)s->prop_count++;
    }
    p = &s->props[idx];
    is_memset(p, 0, sizeof(*p));
    klen = is_strlen(key);
    if (klen >= IOSURFACE_PROP_KEY_MAX) klen = IOSURFACE_PROP_KEY_MAX - 1;
    is_memcpy(p->key, key, klen);
    p->key[klen] = '\0';
    p->kind = kind;
    p->num = num;
    if (kind == IOSURFACE_PROP_STRING && str) {
        size_t slen = is_strlen(str);
        if (slen >= IOSURFACE_PROP_STR_MAX) {
            slen = IOSURFACE_PROP_STR_MAX - 1;
        }
        is_memcpy(p->str, str, slen);
        p->str[slen] = '\0';
    }
    if (kind == IOSURFACE_PROP_DATA && data) {
        uint32_t dlen = data_len;
        if (dlen > IOSURFACE_PROP_DATA_MAX) dlen = IOSURFACE_PROP_DATA_MAX;
        is_memcpy(p->data, data, dlen);
        p->data_len = dlen;
    }
    return 0;
}

static int is_prop_set_number(iosurface_surface *s, const char *key,
                              uint64_t num) {
    return is_prop_set(s, key, IOSURFACE_PROP_NUMBER, num, NULL, NULL, 0);
}

/* Store one decoded value as a surface property. Dicts, arrays and
 * reals cannot be stored in the fixed table and are skipped
 * (returns 0, not an error). Returns 0 on success/skip, -1 when
 * the table is full. */
static int is_prop_from_value(iosurface_surface *s, const char *key,
                              const osser_value *v) {
    if (v->type == OSSER_NUMBER) {
        return is_prop_set_number(s, key, v->num);
    }
    if (v->type == OSSER_BOOL) {
        return is_prop_set_number(s, key, v->boolean ? 1 : 0);
    }
    if (v->type == OSSER_STRING) {
        char tmp[IOSURFACE_PROP_STR_MAX];
        uint32_t len = v->len;
        if (len >= sizeof(tmp)) len = (uint32_t)sizeof(tmp) - 1;
        is_memcpy(tmp, v->bytes, len);
        tmp[len] = '\0';
        return is_prop_set(s, key, IOSURFACE_PROP_STRING, 0, tmp, NULL, 0);
    }
    if (v->type == OSSER_DATA) {
        return is_prop_set(s, key, IOSURFACE_PROP_DATA, 0, NULL, v->bytes,
                           v->len);
    }
    return 0;
}

/* Encode one surface's properties as an OSSerializeBinary dict into
 * buf (cap bytes): the prop-table entries plus a PlaneInfo array
 * built from the planes array. Returns the byte length, or 0 on
 * failure. */
static uint32_t is_surface_props_blob(iosurface_surface *s, uint8_t *buf,
                                      uint32_t cap) {
    osser_writer w;
    uint32_t i;
    uint32_t j;
    if (osser_w_init(&w, buf, cap) != OSSER_ERR_OK) return 0;
    if (osser_w_begin_dict(&w, s->prop_count + 1) != OSSER_ERR_OK) {
        return 0;
    }
    for (i = 0; i < s->prop_count; i++) {
        iosurface_prop *p = &s->props[i];
        if (osser_w_key(&w, p->key) != OSSER_ERR_OK) return 0;
        if (p->kind == IOSURFACE_PROP_NUMBER) {
            if (osser_w_u64(&w, p->num) != OSSER_ERR_OK) return 0;
        } else if (p->kind == IOSURFACE_PROP_STRING) {
            if (osser_w_string(&w, p->str) != OSSER_ERR_OK) return 0;
        } else {
            if (osser_w_data(&w, p->data, p->data_len) != OSSER_ERR_OK) {
                return 0;
            }
        }
    }
    if (osser_w_key(&w, "PlaneInfo") != OSSER_ERR_OK) return 0;
    if (osser_w_begin_array(&w, s->plane_count) != OSSER_ERR_OK) {
        return 0;
    }
    for (j = 0; j < s->plane_count; j++) {
        iosurface_plane *pl = &s->planes[j];
        if (osser_w_begin_dict(&w, 5) != OSSER_ERR_OK) return 0;
        if (osser_w_key(&w, "PlaneWidth") != OSSER_ERR_OK) return 0;
        if (osser_w_u32(&w, pl->width) != OSSER_ERR_OK) return 0;
        if (osser_w_key(&w, "PlaneHeight") != OSSER_ERR_OK) return 0;
        if (osser_w_u32(&w, pl->height) != OSSER_ERR_OK) return 0;
        if (osser_w_key(&w, "PlaneBytesPerRow") != OSSER_ERR_OK) {
            return 0;
        }
        if (osser_w_u32(&w, pl->bytes_per_row) != OSSER_ERR_OK) {
            return 0;
        }
        if (osser_w_key(&w, "PlaneOffset") != OSSER_ERR_OK) return 0;
        if (osser_w_u32(&w, pl->offset) != OSSER_ERR_OK) return 0;
        if (osser_w_key(&w, "PlaneSize") != OSSER_ERR_OK) return 0;
        uint32_t legacy_size = pl->size > UINT32_MAX ? UINT32_MAX : (uint32_t)pl->size;
        if (osser_w_u32(&w, legacy_size) != OSSER_ERR_OK) return 0;
        if (osser_w_end_dict(&w) != OSSER_ERR_OK) return 0;
    }
    if (osser_w_end_array(&w) != OSSER_ERR_OK) return 0;
    if (osser_w_end_dict(&w) != OSSER_ERR_OK) return 0;
    return osser_w_len(&w);
}

/* ------------------------------------------------------------------ */
/* Create-dict parsing.                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    iosurface_plane base;
    uint32_t pixel_format;
    uint64_t alloc_size; /* 0 = derive */
    uint32_t cache_mode;
    uint32_t plane_count; /* 0 = derive a single plane */
    iosurface_plane planes[IOSURFACE_MAX_PLANES];
} is_create_args;

/* The public constants contain the IOSurface prefix. Retain the old
 * short-key vocabulary for existing callers, including nested planes. */
static const osser_value *is_create_field(const osser_value *dict, const char *key) {
    const osser_value *v = NULL;
    if (osser_dict_find(dict, key, &v) != OSSER_ERR_OK)
        (void)osser_dict_find(dict, key + sizeof("IOSurface") - 1, &v);
    return v;
}

static uint64_t is_number(const osser_value *dict, const char *key, uint64_t fallback) {
    const osser_value *v = is_create_field(dict, key);
    uint64_t n;
    if (!v) return fallback;
    return osser_as_uint64(v, &n) == OSSER_ERR_OK ? n : UINT64_MAX;
}

/* Read the same geometry for a surface or an explicit plane, checking
 * bounds before narrowing to the wire types or multiplying dimensions. */
static int is_read_layout(const osser_value *dict, iosurface_plane *pl, int plane) {
#define GEOMETRY(key, fallback) (plane ? is_number(dict, "IOSurfacePlane" key, \
    is_number(dict, "IOSurface" key, fallback)) : is_number(dict, "IOSurface" key, fallback))
    uint64_t w = GEOMETRY("Width", pl->width), h = GEOMETRY("Height", pl->height);
    uint64_t bpe = GEOMETRY("BytesPerElement", pl->bytes_per_element);
    uint64_t ew = GEOMETRY("ElementWidth", pl->element_width);
    uint64_t eh = GEOMETRY("ElementHeight", pl->element_height);
    if (!w || w > IOSURFACE_LIMIT_MAX_WIDTH || !h || h > IOSURFACE_LIMIT_MAX_HEIGHT ||
        !bpe || bpe > UINT16_MAX || !ew || ew > UINT8_MAX || !eh || eh > UINT8_MAX) return -1;
    uint64_t row_min = ((w + ew - 1) / ew) * bpe;
    uint64_t row = GEOMETRY("BytesPerRow", pl->bytes_per_row ? pl->bytes_per_row : row_min);
    uint64_t offset = GEOMETRY("Offset", pl->offset);
    if (row < row_min || row > IOSURFACE_LIMIT_MAX_BYTES_PER_ROW || offset > UINT32_MAX) return -1;
    if (!plane) row = is_align_up((uint32_t)row, IOSURFACE_ROW_ALIGN);
    uint64_t extent = ((h + eh - 1) / eh) * row;
    uint64_t size = plane ? GEOMETRY("Size", extent) : extent;
#undef GEOMETRY
    if (size < extent || size > UINT64_C(0x100000000) - offset) return -1;
    pl->width = (uint32_t)w;
    pl->height = (uint32_t)h;
    pl->bytes_per_element = (uint16_t)bpe;
    pl->element_width = (uint8_t)ew;
    pl->element_height = (uint8_t)eh;
    pl->bytes_per_row = (uint32_t)row;
    pl->offset = (uint32_t)offset;
    pl->size = size;
    return 0;
}

static int is_parse_create_dict(const osser_value *dict,
                                is_create_args *args) {
    is_memset(args, 0, sizeof(*args));
    if (!dict || dict->type != OSSER_DICT) return -1;
    uint64_t format = is_number(dict, "IOSurfacePixelFormat", IOSURFACE_PIXEL_FORMAT_NONE);
    uint64_t cache = is_number(dict, "IOSurfaceCacheMode", IOSURFACE_CACHE_DEFAULT);
    if (format > UINT32_MAX || cache > UINT32_MAX) return -1;
    args->pixel_format = (uint32_t)format;
    args->cache_mode = (uint32_t)cache;
    args->base.element_width = args->base.element_height = 1;
    if (format == IOSURFACE_FOURCC_BGRA || format == IOSURFACE_PIXEL_FORMAT_BGRA ||
        format == 0x52474241U /* 'RGBA' */ || format == 0x42475258U /* 'BGRX' */ ||
        format == 0x77333072U /* 'w30r' */) {
        args->base.bytes_per_element = 4;
    } else if (format == 0x52476841U /* 'RGhA' */) {
        args->base.bytes_per_element = 8;
    } else {
        args->base.bytes_per_element = 1;
    }
    if (is_read_layout(dict, &args->base, 0)) return -1;
    args->alloc_size = is_number(dict, "IOSurfaceAllocSize", 0);
    if (args->alloc_size > UINT64_C(0x100000000)) return -1;
    uint64_t required = args->base.offset + args->base.size;
    const osser_value *planes = is_create_field(dict, "IOSurfacePlaneInfo");
    if (planes) {
        if (planes->type != OSSER_ARRAY || planes->count > IOSURFACE_MAX_PLANES) return -1;
        args->plane_count = planes->count;
    }
    uint64_t next_offset = args->base.offset;
    for (uint32_t i = 0; i < args->plane_count; i++) {
        iosurface_plane *p = &args->planes[i];
        *p = args->base;
        if (next_offset > UINT32_MAX) return -1;
        p->offset = (uint32_t)next_offset;
        if (planes->items[i].type != OSSER_DICT || is_read_layout(&planes->items[i], p, 1)) return -1;
        next_offset = p->offset + p->size;
        if (next_offset > required) required = next_offset;
    }
    if (args->alloc_size < required) args->alloc_size = required;
    if (!args->plane_count) {
        args->planes[0] = args->base;
        args->planes[0].size = args->alloc_size - args->base.offset;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Method handlers.                                                    */
/* ------------------------------------------------------------------ */

/* Read scalar_in[idx] as a u32 (surface ids and port names are
 * 32-bit). Returns 0 on success, -1 when the scalar is missing or
 * does not fit in 32 bits. */
static int is_scalar(const iokit_method_call *call, uint32_t idx,
                     uint32_t *out) {
    if (idx >= call->scalar_in_cnt) return -1;
    if (call->scalar_in[idx] > 0xffffffffULL) return -1;
    *out = (uint32_t)call->scalar_in[idx];
    return 0;
}

/* Shared event names are Mach send rights, not surface IDs. Each event owns
 * two mappings of one page: only the service can write the guest's counter.
 * The port namespace and the opaque callback cookies are process-local. */
enum { IS_MAX_EVENTS = 64, IS_MAX_LISTENERS = 32, IS_MAX_NOTIFICATIONS = 128 };
struct is_event {
    struct ipc_port *object;
    uint64_t *writer;
    const uint64_t *reader;
    uint64_t trace_id;
    uint32_t waiters, generation;
};
struct is_listener {
    struct ipc_port *connection;
    struct ipc_iokit_wake wake;
    uint64_t callback, refcon;
};
struct is_notification {
    struct is_event *event;
    struct is_listener *listener;
    uint64_t target;
    struct ipc_kmsg *message;
};
static struct is_event g_events[IS_MAX_EVENTS];
static struct is_listener g_listeners[IS_MAX_LISTENERS];
static struct is_notification g_notifications[IS_MAX_NOTIFICATIONS];
static uint64_t g_next_event_trace = 1;

/* The host fixture supplies the equivalent mappings and observes futex waits
 * for deterministic cross-thread signal/release tests. */
#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
static int is_event_map(uint64_t **writer, const uint64_t **reader) {
    long fd = sys2(SYS_memfd_create, "ioswine-event", 1 /* MFD_CLOEXEC */);
    if (fd < 0) return -1;
    uint64_t *w = (void *)-1, *r = (void *)-1;
    if (sys2(SYS_ftruncate, fd, 4096) == 0) {
        w = sys_mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
        if ((uintptr_t)w < (uintptr_t)-4095) r = sys_mmap(NULL, 4096, PROT_READ, MAP_SHARED, (int)fd, 0);
    }
    sys1(SYS_close, fd);
    if ((uintptr_t)r >= (uintptr_t)-4095) {
        if ((uintptr_t)w < (uintptr_t)-4095) sys_munmap(w, 4096);
        return -1;
    }
    *writer = w;
    *reader = r;
    return 0;
}
static void is_event_unmap(const void *p) { (void)sys_munmap((void *)p, 4096); }
#else
#define is_event_map iosurface_host_event_map
#define is_event_unmap iosurface_host_event_unmap
#endif

struct is_timespec { long sec, nsec; };
static int is_event_deadline(uint32_t ms, struct is_timespec *deadline) {
#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
    if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, deadline) < 0) return -1;
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return -1;
    deadline->sec = now.tv_sec;
    deadline->nsec = now.tv_nsec;
#endif
    deadline->nsec += (long)(ms % 1000) * 1000000;
    deadline->sec += ms / 1000 + deadline->nsec / 1000000000;
    deadline->nsec %= 1000000000;
    return 0;
}

static long is_event_futex(uint32_t *word, int op, uint32_t val, const struct is_timespec *timeout) {
#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
    return sys6(SYS_futex, (long)word, op, val, (long)timeout, 0, UINT32_MAX);
#else
    return iosurface_host_event_futex(word, op, val, timeout);
#endif
}

static struct is_event *is_find_event(mach_port_name_t port) {
    struct ipc_port *object = ipc_iokit_send_object_locked(port);
    if (!object) return NULL;
    for (unsigned i = 0; i < IS_MAX_EVENTS; ++i)
        if (g_events[i].object == object) return &g_events[i];
    return NULL;
}

static void is_finish_notification(struct is_notification *n, int deliver) {
    ipc_iokit_finish_callout_locked(&n->listener->wake, n->message, deliver);
    n->message = NULL;
}

static void is_drop_listener(struct is_listener *l) {
    for (unsigned i = 0; i < IS_MAX_NOTIFICATIONS; ++i) {
        struct is_notification *n = &g_notifications[i];
        if (n->message && n->listener == l) is_finish_notification(n, 0);
    }
    ipc_iokit_drop_wake_locked(&l->wake);
    l->connection = NULL;
}

static void is_wake_waiters(struct is_event *e) {
    if (!e->waiters) return;
    __atomic_add_fetch(&e->generation, 1, __ATOMIC_RELEASE);
    (void)is_event_futex(&e->generation, 129 /* FUTEX_WAKE_PRIVATE */, INT32_MAX, NULL);
}

void iosurface_event_cleanup_locked(struct ipc_port *object) {
    for (unsigned i = 0; i < IS_MAX_LISTENERS; ++i)
        if (g_listeners[i].connection == object) is_drop_listener(&g_listeners[i]);
}

/* Last namespace/in-flight right. A waiter pins the slot, not the guest
 * mapping: on wake it notices the retired object before reading the page. */
static void is_destroy_event(struct ipc_port *object) {
    for (unsigned i = 0; i < IS_MAX_EVENTS; ++i) {
        struct is_event *e = &g_events[i];
        if (e->object != object) continue;
        for (unsigned j = 0; j < IS_MAX_NOTIFICATIONS; ++j) {
            struct is_notification *n = &g_notifications[j];
            if (n->message && n->event == e) is_finish_notification(n, 0);
        }
        is_event_unmap(e->writer);
        is_event_unmap(e->reader);
        is_wake_waiters(e);
        return; /* IPC clears e->object after this callback. */
    }
}

static uint32_t is_create_event(iokit_method_call *c) {
    if (c->scalar_in[0]) return kIOReturnUnsupported; /* monotonic events only */
    for (unsigned i = 0; i < IS_MAX_EVENTS; ++i) {
        struct is_event *e = &g_events[i];
        if (e->object || e->waiters) continue;
        if (is_event_map(&e->writer, &e->reader)) return kIOReturnNoMemory;
        mach_port_name_t port = ipc_iokit_port_create_locked(&e->object);
        if (!port) {
            is_event_unmap(e->writer);
            is_event_unmap(e->reader);
            return kIOReturnNoResources;
        }
        ipc_iokit_on_last_right_locked(e->object, is_destroy_event);
        ipc_iokit_return_event_locked(port);
        e->trace_id = g_next_event_trace++;
        c->scalar_out[0] = port;
        c->scalar_out[1] = (uintptr_t)e->reader;
        c->scalar_out_cnt = 2;
        return kIOReturnSuccess;
    }
    return kIOReturnNoResources;
}

static struct is_listener *is_find_listener(struct ipc_port *connection, uint64_t refcon) {
    for (unsigned i = 0; i < IS_MAX_LISTENERS; ++i) {
        struct is_listener *l = &g_listeners[i];
        if (l->connection == connection && l->refcon == refcon) return l;
    }
    return NULL;
}

static uint32_t is_add_listener(struct ipc_port *connection, const iokit_method_call *c) {
    if (!c->wake_receive || c->async_ref_count != 3 || !c->async_ref[1] || !c->async_ref[2])
        return kIOReturnBadArgument;
    struct is_listener *slot = NULL;
    for (unsigned i = 0; i < IS_MAX_LISTENERS; ++i) {
        struct is_listener *l = &g_listeners[i];
        if (l->connection && !ipc_iokit_wake_live_locked(&l->wake)) is_drop_listener(l);
        if (l->connection == connection && l->refcon == c->async_ref[2]) return kIOReturnExclusiveAccess;
        if (!l->connection && !slot) slot = l;
    }
    if (!slot) return kIOReturnNoResources;
    int rc = ipc_iokit_make_wake_locked(c->wake_receive, &slot->wake);
    if (rc) return (uint32_t)rc;
    slot->callback = c->async_ref[1];
    slot->refcon = c->async_ref[2];
    slot->connection = connection;
    ipc_iokit_on_last_right_locked(connection, iosurface_event_cleanup_locked);
    return kIOReturnSuccess;
}

static uint32_t is_arm_event(struct is_event *e, struct is_listener *l, const iokit_method_call *c) {
    if (!l || !c->scalar_in[2] || !c->scalar_in[3]) return kIOReturnBadArgument;
    struct ipc_iokit_callout args = {l->callback, l->refcon, c->scalar_in[3], c->scalar_in[2], c->scalar_in[4]};
    for (unsigned i = 0; i < IS_MAX_NOTIFICATIONS; ++i) {
        struct is_notification *n = &g_notifications[i];
        if (n->message) continue;
        int rc = ipc_iokit_prepare_callout_locked(&l->wake, &args, &n->message);
        if (rc) return (uint32_t)rc;
        n->event = e;
        n->listener = l;
        n->target = args.value;
        if (*e->writer >= n->target) is_finish_notification(n, 1);
        return kIOReturnSuccess;
    }
    return kIOReturnNoResources;
}

/* A real user client must reject malformed event requests, not reinterpret
 * them as 005's synthetic surface methods with the same numbers. */
int iosurface_is_event_method(const iokit_method_call *c, int native_open) {
    if (native_open) return c->selector >= IOSURFACE_EVENT_CREATE && c->selector <= IOSURFACE_EVENT_REMOVE_LISTENER;
    if (c->wake_receive) return c->selector == IOSURFACE_EVENT_ADD_LISTENER;
    if (c->struct_in_len || c->struct_out_cap) return 0;
    switch (c->selector) {
    case IOSURFACE_EVENT_CREATE: return c->scalar_in_cnt == 1 && c->scalar_out_cap == 2;
    case IOSURFACE_EVENT_SIGNAL: return c->scalar_in_cnt == 2 && !c->scalar_out_cap;
    case IOSURFACE_EVENT_INFO: return c->scalar_in_cnt == 1 && c->scalar_out_cap == 4;
    case IOSURFACE_EVENT_NOTIFY: return c->scalar_in_cnt == 5 && !c->scalar_out_cap;
    case IOSURFACE_EVENT_ADD_LISTENER: return !c->scalar_in_cnt && !c->scalar_out_cap;
    case IOSURFACE_EVENT_REMOVE_LISTENER: return c->scalar_in_cnt == 1 && !c->scalar_out_cap;
    default: return 0;
    }
}

void iosurface_event_method_locked(struct ipc_port *connection, iokit_method_call *c) {
    c->retcode = kIOReturnBadArgument;
    if (c->ool_in || c->ool_out || c->ool_in_size || c->ool_out_size_cap || c->struct_in_len || c->struct_out_cap) return;
    if (c->selector == IOSURFACE_EVENT_ADD_LISTENER) {
        if (!c->scalar_in_cnt && !c->scalar_out_cap) c->retcode = is_add_listener(connection, c);
    } else if (c->selector == IOSURFACE_EVENT_REMOVE_LISTENER) {
        if (c->scalar_in_cnt != 1 || c->scalar_out_cap) return;
        struct is_listener *l = is_find_listener(connection, c->scalar_in[0]);
        if (l) { is_drop_listener(l); c->retcode = kIOReturnSuccess; }
    } else if (c->selector == IOSURFACE_EVENT_CREATE) {
        if (c->scalar_in_cnt == 1 && c->scalar_out_cap == 2) c->retcode = is_create_event(c);
    } else {
        uint32_t name;
        if (is_scalar(c, 0, &name)) return;
        if (c->selector == IOSURFACE_EVENT_SIGNAL) {
            if (c->scalar_in_cnt == 2 && !c->scalar_out_cap)
                c->retcode = iosurface_event_trap_locked(IOSURFACE_TRAP_EVENT_SIGNAL, name, c->scalar_in[1], 0);
            return;
        }
        struct is_event *e = is_find_event(name);
        if (!e) return;
        if (c->selector == IOSURFACE_EVENT_INFO) {
            if (c->scalar_in_cnt != 1 || c->scalar_out_cap != 4) return;
            c->scalar_out[0] = *e->writer;
            c->scalar_out[1] = (uintptr_t)e->reader;
            c->scalar_out[2] = e->trace_id;
            c->scalar_out[3] = 0; /* options */
            c->scalar_out_cnt = 4;
            c->retcode = kIOReturnSuccess;
        } else if (c->selector == IOSURFACE_EVENT_NOTIFY && c->scalar_in_cnt == 5 && !c->scalar_out_cap) {
            c->retcode = is_arm_event(e, is_find_listener(connection, c->scalar_in[1]), c);
        }
    }
}

uint32_t iosurface_event_trap_locked(uint32_t index, mach_port_name_t port, uint64_t value, uint32_t timeout_ms) {
    struct is_event *e = is_find_event(port);
    if (!e) return kIOReturnBadArgument;
    if (index == IOSURFACE_TRAP_EVENT_SIGNAL) {
        if (value > *e->writer) {
            __atomic_store_n(e->writer, value, __ATOMIC_RELEASE);
            is_wake_waiters(e);
            for (unsigned i = 0; i < IS_MAX_NOTIFICATIONS; ++i) {
                struct is_notification *n = &g_notifications[i];
                if (n->message && n->event == e && n->target <= value) is_finish_notification(n, 1);
            }
        }
        return kIOReturnSuccess;
    }
    if (*e->writer >= value) return kIOReturnSuccess;
    if (!timeout_ms) return kIOReturnTimeout;
    struct is_timespec deadline;
    if (is_event_deadline(timeout_ms, &deadline)) return kIOReturnError;
    ++e->waiters;
    long wait = 0;
    while (e->object && *e->writer < value && (wait == 0 || wait == -11 /* EAGAIN */ || wait == -4 /* EINTR */)) {
        uint32_t generation = __atomic_load_n(&e->generation, __ATOMIC_ACQUIRE);
        ipc_unlock();
        wait = is_event_futex(&e->generation, 137 /* FUTEX_WAIT_BITSET_PRIVATE */, generation, &deadline);
        ipc_lock();
    }
    --e->waiters;
    if (!e->object) return kIOReturnNotFound;
    if (*e->writer >= value) return kIOReturnSuccess;
    return wait == -110 /* ETIMEDOUT */ ? kIOReturnTimeout : kIOReturnError;
}

/* The framework copies result[0..0x88 + max(1,plane_count)*0x98)
 * into client+0x70. The wire need not be aligned. */
static void is_write_result(iokit_method_call *call, int idx) {
    const iosurface_surface *s = &g_surfaces[idx];
    struct is_shared_state *sh = is_shared(idx);
    uint8_t *out = call->struct_out;
    is_memset(out, 0, IOSURFACE_RESULT_SIZE_23G90);
    is_wr64(out + 0x00, (uintptr_t)s->addr);
    is_wr64(out + 0x08, (uintptr_t)&sh->registry_id);
    is_wr64(out + 0x10, (uintptr_t)sh->times_and_detach);
    is_wr32(out + 0x18, s->id);
    is_wr64(out + 0x20, s->alloc_size);
    is_wr64(out + 0x28, s->width);
    is_wr64(out + 0x30, s->height);
    is_wr64(out + 0x38, s->bytes_per_row);
    is_wr64(out + 0x40, s->offset);
    is_wr32(out + 0x48, s->pixel_format);
    is_wr64(out + 0x50, s->map_size);
    is_wr32(out + 0x58, s->planar ? s->plane_count : 0);
    is_wr16(out + 0x60, s->bytes_per_element);
    out[0x62] = s->element_width;
    out[0x63] = s->element_height;
    is_wr32(out + 0x64, s->cache_mode);
    is_wr32(out + 0x68, __atomic_load_n(&sh->seed, __ATOMIC_ACQUIRE));
    is_wr32(out + 0x74, 1); /* one slice */
    for (uint32_t i = 0; i < s->plane_count; i++) {
        const iosurface_plane *p = &s->planes[i];
        uint8_t *record = out + 0x88 + i * 0x98;
        is_wr64(record + 0x00, p->width);
        is_wr64(record + 0x08, p->height);
        is_wr64(record + 0x18, p->offset);
        is_wr64(record + 0x20, p->bytes_per_row);
        is_wr64(record + 0x28, p->size);
        is_wr16(record + 0x30, p->bytes_per_element);
        record[0x32] = p->element_width;
        record[0x33] = p->element_height;
    }
    call->struct_out_len = IOSURFACE_RESULT_SIZE_23G90;
    call->retcode = kIOReturnSuccess;
}

int iosurface_returns_native_result(const iokit_method_call *call) {
    switch (call->selector) {
    case IOSURFACE_SEL_CREATE:
        return call->scalar_in_cnt || call->struct_out_cap == IOSURFACE_RESULT_SIZE_23G90;
    case IOSURFACE_SEL_LOOKUP_FROM_PORT:
        return !call->scalar_out_cap && call->struct_out_cap >= IOSURFACE_RESULT_SIZE_23G90;
    default:
        return call->selector == IOSURFACE_SEL_LOOKUP_ID_23G90;
    }
}

static int is_free_slot(void) {
    for (int i = 0; i < IOSURFACE_MAX_SURFACES; ++i)
        if (!g_surfaces[i].in_use && !g_import_ports[i]) return i;
    return -1;
}

static iosurface_surface *is_install(int slot, const is_create_args *a, int fd, void *addr,
                                     uint64_t backing_size, int native, int imported) {
    iosurface_surface *s = &g_surfaces[slot];
    is_memset(s, 0, sizeof(*s));
    do { s->id = g_next_id++; } while (!s->id || is_find(s->id) >= 0);
    g_backing_size[slot] = backing_size;
    uint64_t sh_off = is_shared_page_offset(a->alloc_size);
    if (fd >= 0 && addr && backing_size >= sh_off + 4096ULL) {
        g_shared_ptr[slot] = (struct is_shared_state *)((uint8_t *)addr + sh_off);
    } else {
        g_shared_ptr[slot] = &g_shared[slot];
    }
    if (!imported) {
        is_memset(g_shared_ptr[slot], 0, sizeof(struct is_shared_state));
        g_shared_ptr[slot]->registry_id = s->id;
    }
    s->in_use = 1;
    s->width = a->base.width;
    s->height = a->base.height;
    s->bytes_per_row = a->base.bytes_per_row;
    s->bytes_per_element = a->base.bytes_per_element;
    s->offset = a->base.offset;
    s->element_width = a->base.element_width;
    s->element_height = a->base.element_height;
    s->pixel_format = a->pixel_format;
    s->cache_mode = a->cache_mode;
    s->client_registered = s->client_refs = native;
    s->planar = a->plane_count != 0;
    s->plane_count = s->planar ? a->plane_count : 1;
    for (unsigned i = 0; i < s->plane_count; i++) s->planes[i] = a->planes[i];
    s->use_count = 1;
    s->fd = fd;
    s->addr = addr;
    s->map_size = s->alloc_size = a->alloc_size;
    (void)is_prop_set_number(s, "Width", s->width);
    (void)is_prop_set_number(s, "Height", s->height);
    (void)is_prop_set_number(s, "BytesPerRow", s->bytes_per_row);
    (void)is_prop_set_number(s, "BytesPerElement", s->bytes_per_element);
    (void)is_prop_set_number(s, "AllocSize", s->alloc_size);
    (void)is_prop_set_number(s, "PixelFormat", s->pixel_format);
    (void)is_prop_set_number(s, "CacheMode", s->cache_mode);
    (void)is_prop_set_number(s, "Offset", s->offset);
    return s;
}

static void is_h_create(iokit_method_call *call) {
    osser_pool pool;
    osser_value *root = NULL;
    is_create_args args;
    int fd = -1;
    void *addr = NULL;
    int slot = -1;
    int i;
    uint32_t id;
    uint32_t wlen;
    iosurface_surface *s;
    int native = iosurface_returns_native_result(call);
    if (native && (call->struct_out_cap < IOSURFACE_RESULT_SIZE_23G90 || call->scalar_in_cnt > 1)) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (native && call->scalar_in_cnt && call->scalar_in[0]) {
        call->retcode = kIOReturnUnsupported; /* a child sharing its parent's allocation */
        return;
    }
    if (call->struct_in_len == 0 || !call->struct_in) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    is_pool_reset(&pool);
    int rc = native ? osser_decode_iocf(call->struct_in, call->struct_in_len, &pool, &root) :
                      osser_decode_auto(call->struct_in, call->struct_in_len, &pool, &root);
    if (rc != OSSER_ERR_OK) {
        /* Not an XML/binary dict: this is the fast-struct form
         * (IOSurfaceFastCreateArgs), which v1 does not implement. */
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (is_parse_create_dict(root, &args) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    slot = is_free_slot();
    if (slot < 0) {
        call->retcode = kIOReturnNoResources;
        return;
    }
    uint64_t backing_size = is_shared_backing_size(args.alloc_size);
    if (is_alloc_backing(backing_size, &fd, &addr) != 0) {
        backing_size = args.alloc_size;
        if (is_alloc_backing(backing_size, &fd, &addr) != 0) {
            call->retcode = kIOReturnNoMemory;
            return;
        }
    }
    s = is_install(slot, &args, fd, addr, backing_size, native, 0);
    id = s->id;
    /* Copy any other dict entries that fit the fixed table.
     * PlaneInfo lives in the planes array and IOSurfaceClass is an
     * accepted no-op; both are skipped here. */
    for (i = 0; i < (int)root->count; i++) {
        char keybuf[64];
        uint32_t klen = root->keys[i].len;
        if (klen >= sizeof(keybuf)) continue;
        is_memcpy(keybuf, root->keys[i].ptr, klen);
        keybuf[klen] = '\0';
        const char *short_key = keybuf;
        if (klen > 9 &&
            keybuf[0] == 'I' && keybuf[1] == 'O' && keybuf[2] == 'S' &&
            keybuf[3] == 'u' && keybuf[4] == 'r' && keybuf[5] == 'f' &&
            keybuf[6] == 'a' && keybuf[7] == 'c' && keybuf[8] == 'e') {
            short_key = keybuf + 9;
        }
        if (is_strcmp(short_key, "Width") == 0 ||
            is_strcmp(short_key, "Height") == 0 ||
            is_strcmp(short_key, "BytesPerRow") == 0 ||
            is_strcmp(short_key, "BytesPerElement") == 0 ||
            is_strcmp(short_key, "AllocSize") == 0 ||
            is_strcmp(short_key, "PixelFormat") == 0 ||
            is_strcmp(short_key, "CacheMode") == 0 ||
            is_strcmp(short_key, "Offset") == 0 ||
            is_strcmp(short_key, "PlaneInfo") == 0 ||
            is_strcmp(keybuf, "IOSurfaceClass") == 0) {
            continue;
        }
        (void)is_prop_from_value(s, keybuf, &root->items[i]);
    }
    is_update_root_count();
    if (native) {
        is_write_result(call, slot);
        return;
    }
    /* Fixed-size output struct: id @0, alloc size @8, properties
     * blob @16, zero-filled to the offered size (capped at the
     * checkStructureOutputSize). */
    wlen = call->struct_out_cap;
    if (wlen > IOSURFACE_CREATE_OUT_SIZE) wlen = IOSURFACE_CREATE_OUT_SIZE;
    is_memset(call->struct_out, 0, wlen);
    if (wlen >= 4) is_wr32(call->struct_out + 0, id);
    if (wlen >= 16) {
        is_wr64(call->struct_out + 8, args.alloc_size);
        (void)is_surface_props_blob(s, call->struct_out + 16, wlen - 16);
    }
    call->struct_out_len = wlen;
    call->scalar_out[0] = id;
    call->scalar_out_cnt = 1;
    call->retcode = kIOReturnSuccess;
}

int iosurface_relay_export_locked(struct ipc_port *port, struct iosurface_relay *m, int *fd) {
    for (unsigned i = 0; i < IOSURFACE_MAX_SURFACES; ++i) {
        iosurface_surface *s = &g_surfaces[i];
        if (!s->in_use) continue;
        unsigned j = 0;
        while (j < s->port_count && g_surface_ports[i][j] != port) ++j;
        if (j == s->port_count && port != g_import_ports[i]) continue;
        if (s->fd < 0) return -1;
        *m = (struct iosurface_relay){ .alloc_size = s->alloc_size, .pixel_format = s->pixel_format,
            .cache_mode = s->cache_mode, .planar = s->planar, .plane_count = s->plane_count,
            .base = {.width = s->width, .height = s->height, .offset = s->offset,
                .bytes_per_element = s->bytes_per_element, .bytes_per_row = s->bytes_per_row,
                .element_width = s->element_width, .element_height = s->element_height,
                .size = s->alloc_size - s->offset} };
        for (unsigned k = 0; k < s->plane_count; ++k) m->planes[k] = s->planes[k];
        *fd = s->fd;
        return 1;
    }
    return 0;
}

static int is_valid_plane(const iosurface_plane *p, uint64_t size) {
    if (!p->width || p->width > IOSURFACE_LIMIT_MAX_WIDTH || !p->height || p->height > IOSURFACE_LIMIT_MAX_HEIGHT ||
        !p->element_width || !p->element_height || !p->bytes_per_element || p->bytes_per_row > IOSURFACE_LIMIT_MAX_BYTES_PER_ROW ||
        p->offset > size || p->size > size - p->offset) return 0;
    return ((p->width + p->element_width - 1) / p->element_width) * (uint64_t)p->bytes_per_element <= p->bytes_per_row &&
           ((p->height + p->element_height - 1) / p->element_height) * (uint64_t)p->bytes_per_row <= p->size;
}

static void is_import_released(struct ipc_port *object) {
    for (int i = 0; i < IOSURFACE_MAX_SURFACES; ++i) {
        iosurface_surface *s = &g_surfaces[i];
        if (g_import_ports[i] == object && s->in_use && s->use_count && !--s->use_count) is_destroy(i);
    }
}

struct ipc_port *iosurface_relay_import_locked(const struct iosurface_relay *m, int fd) {
    uint64_t dev, ino, size;
    if (!m->plane_count || m->plane_count > IOSURFACE_MAX_PLANES || m->planar > 1 ||
        (!m->planar && m->plane_count != 1) || m->alloc_size > UINT64_C(0x100000000) ||
        !is_valid_plane(&m->base, m->alloc_size)) return NULL;
    for (unsigned i = 0; i < m->plane_count; ++i) if (!is_valid_plane(&m->planes[i], m->alloc_size)) return NULL;
    uint64_t expected_backing = is_shared_backing_size(m->alloc_size);
    if (!relay_backing_info(fd, &dev, &ino, &size) ||
        (size != m->alloc_size && size != expected_backing)) return NULL;
    for (unsigned i = 0; i < IOSURFACE_MAX_SURFACES; ++i) {
        iosurface_surface *s = &g_surfaces[i];
        uint64_t d, n, len;
        if (!s->in_use || s->fd < 0 || !relay_backing_info(s->fd, &d, &n, &len) || dev != d || ino != n) continue;
        struct ipc_port *port = g_import_ports[i];
        for (unsigned j = 0; !port && j < s->port_count; ++j) port = g_surface_ports[i][j];
        if (!port) {
            port = ipc_iokit_import_object_locked(&g_import_ports[i]);
            if (!port) return NULL;
            s->use_count++;
            ipc_iokit_on_last_right_locked(port, is_import_released);
        } else ipc_iokit_retain_object_locked(port);
#ifdef __APPLE__
        sys1(SYS_close, fd);
#else
        close(fd);
#endif
        return port;
    }
    int slot = is_free_slot();
    if (slot < 0) return NULL;
#ifdef __APPLE__
    void *addr = sys_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
#else
    void *addr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
#endif
    if ((uintptr_t)addr >= (uintptr_t)-4095) return NULL;
    struct ipc_port *port = ipc_iokit_import_object_locked(&g_import_ports[slot]);
    if (!port) {
#ifdef __APPLE__
        sys_munmap(addr, size);
#else
        munmap(addr, size);
#endif
        return NULL;
    }
    is_create_args args = { .base = m->base, .alloc_size = m->alloc_size, .pixel_format = m->pixel_format,
        .cache_mode = m->cache_mode, .plane_count = m->planar ? m->plane_count : 0 };
    for (unsigned i = 0; i < m->plane_count; ++i) args.planes[i] = m->planes[i];
    is_install(slot, &args, fd, addr, size, 0, 1);
    ipc_iokit_on_last_right_locked(port, is_import_released);
    is_update_root_count();
    return port;
}

static uint32_t is_release(int idx, int native_client) {
    iosurface_surface *s = &g_surfaces[idx];
    if (s->lock_count) return kIOReturnBusy;
    if (native_client) {
        if (!s->client_refs) return kIOReturnNotFound;
        /* A failed constructor goes straight to trap 5. Its put must not
         * leave a cache sentinel pointing at a client that never existed. */
        if (--s->client_refs == 0) s->client_registered = 0;
    }
    if (s->use_count) s->use_count--;
    if (!s->use_count) is_destroy(idx);
    return kIOReturnSuccess;
}

static void is_h_release(iokit_method_call *call) {
    uint32_t id;
    if (is_scalar(call, 0, &id)) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    int idx = is_find(id);
    call->retcode = idx < 0 ? kIOReturnNotFound : is_release(idx, 0);
}

static uint32_t is_bump_values_seed(struct is_shared_state *sh) {
    uint32_t cur = __atomic_load_n(&sh->values_seed, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t next = (cur | 1u) + 2u;
        if (__atomic_compare_exchange_n(&sh->values_seed, &cur, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return next;
    }
}

static int is_decode_set_value_payload(const uint8_t *buf, uint32_t len, int prefer_iocf,
                                       osser_pool *pool, osser_value **root) {
    is_pool_reset(pool);
    int rc = prefer_iocf ? osser_decode_iocf(buf, len, pool, root)
                         : osser_decode_auto(buf, len, pool, root);
    if (rc == OSSER_ERR_OK) return OSSER_ERR_OK;
    is_pool_reset(pool);
    return prefer_iocf ? osser_decode_auto(buf, len, pool, root)
                       : osser_decode_iocf(buf, len, pool, root);
}

static int is_key_is_creation_props(const uint8_t *bytes, uint32_t len) {
    static const char cp[] = "CreationProperties";
    if (len != sizeof(cp) - 1) return 0;
    for (uint32_t i = 0; i < len; ++i)
        if ((char)bytes[i] != cp[i]) return 0;
    return 1;
}

/* 23G90 IOSurfaceClientSetCoreVideoBridgedKeys (0x1b2291f2c) sends a
 * serialized CFArray after 12 unused bytes, with no surface ID or output.
 * Validate the entire replacement before changing the active key set. */
static void is_h_set_cv_keys(iokit_method_call *call) {
    osser_pool pool;
    osser_value *keys = NULL;
    call->retcode = kIOReturnBadArgument;
    if (!call->struct_in || call->struct_in_len <= 12 || call->scalar_in_cnt ||
        is_decode_set_value_payload(call->struct_in + 12, call->struct_in_len - 12, 1, &pool, &keys) ||
        !keys || keys->type != OSSER_ARRAY)
        return;
    uint32_t size = 0;
    for (uint32_t i = 0; i < keys->count; ++i) {
        const osser_value *key = &keys->items[i];
        if (key->type != OSSER_STRING || !key->len || key->len >= sizeof(cv_keys) - size) return;
        for (uint32_t j = 0; j < key->len; ++j)
            if (!key->bytes[j]) return;
        size += key->len + 1;
    }
    size = 0;
    for (uint32_t i = 0; i < keys->count; ++i) {
        const osser_value *key = &keys->items[i];
        is_memcpy(cv_keys + size, key->bytes, key->len);
        size += key->len;
        cv_keys[size++] = '\0';
    }
    cv_keys_size = size;
    call->retcode = kIOReturnSuccess;
}

static int is_cv_key(const char *key) {
    for (uint32_t i = 0; i < cv_keys_size; i += (uint32_t)is_strlen(cv_keys + i) + 1) {
        if (!is_strcmp(key, cv_keys + i)) return 1;
    }
    return 0;
}

static int is_store_set_value_prop(iosurface_surface *s, const uint8_t *kbytes, uint32_t klen,
                                   const osser_value *valv) {
    char keybuf[IOSURFACE_PROP_KEY_MAX];
    if (is_key_is_creation_props(kbytes, klen)) return 0;
    if (klen >= sizeof(keybuf)) klen = (uint32_t)sizeof(keybuf) - 1;
    is_memcpy(keybuf, kbytes, klen);
    keybuf[klen] = '\0';
    return is_prop_from_value(s, keybuf, valv);
}

/* 23G90 _IOSurfaceClientSetValue (0x1b228d88c) sends a 12-byte prefix
 * ([u32 surface_id, 8 uninitialized bytes]) followed by IOCFSerialize binary
 * payload of [value, key] (count 2) or [dict] (count 1), and expects a 4-byte
 * u32 values seed back ((prev | 1) + 2). Keep 8-byte and 4-byte [key, value]
 * layouts as legacy fallbacks for older fixtures. */
static void is_h_set_value(iokit_method_call *call) {
    uint32_t id;
    uint32_t payload_off = 0;
    osser_pool pool;
    osser_value *root = NULL;
    int idx;
    const osser_value *keyv = NULL;
    const osser_value *valv = NULL;
    const osser_value *dict = NULL;
    if (call->struct_in_len < 5 || !call->struct_in) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (call->struct_out_cap > 0 && (call->struct_out_cap < 4 || !call->struct_out)) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    id = is_rd32(call->struct_in + 0);
    if (call->struct_in_len > 12 &&
        is_decode_set_value_payload(call->struct_in + 12, call->struct_in_len - 12, 1,
                                    &pool, &root) == OSSER_ERR_OK) {
        payload_off = 12;
    } else if (call->struct_in_len > 8 &&
               is_decode_set_value_payload(call->struct_in + 8, call->struct_in_len - 8, 0,
                                           &pool, &root) == OSSER_ERR_OK) {
        payload_off = 8;
    } else if (call->struct_in_len > 4 &&
               is_decode_set_value_payload(call->struct_in + 4, call->struct_in_len - 4, 0,
                                           &pool, &root) == OSSER_ERR_OK) {
        payload_off = 4;
    } else {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (!root || root->type != OSSER_ARRAY) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (root->count == 1) {
        dict = &root->items[0];
        if (dict->type != OSSER_DICT) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
        for (uint32_t i = 0; i < dict->count; ++i) {
            if (!dict->keys[i].ptr || dict->keys[i].len == 0) {
                call->retcode = kIOReturnBadArgument;
                return;
            }
        }
    } else if (root->count == 2) {
        if (payload_off == 12) {
            valv = &root->items[0];
            keyv = &root->items[1];
        } else {
            keyv = &root->items[0];
            valv = &root->items[1];
        }
        if (keyv->type != OSSER_STRING || !keyv->bytes || keyv->len == 0) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
    } else {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    if (dict) {
        for (uint32_t i = 0; i < dict->count; ++i) {
            if (is_store_set_value_prop(&g_surfaces[idx], dict->keys[i].ptr,
                                        dict->keys[i].len, &dict->items[i]) != 0) {
                call->retcode = kIOReturnNoResources;
                return;
            }
        }
    } else {
        if (is_store_set_value_prop(&g_surfaces[idx], keyv->bytes, keyv->len, valv) != 0) {
            call->retcode = kIOReturnNoResources;
            return;
        }
    }
    uint32_t new_seed = is_bump_values_seed(is_shared(idx));
    if (call->struct_out_cap >= 4) {
        is_wr32(call->struct_out, new_seed);
        call->struct_out_len = 4;
    }
    call->retcode = kIOReturnSuccess;
}

/* kIOSurfaceMethodRemoveValue (selector 11, 23G90 _IOSurfaceClientRemoveValue):
 * struct_in = u32 surface id @0, NUL-terminated key @12; struct_out = u32
 * values seed. Telegram removes attachments on every video frame surface;
 * an unsupported reply made IOSurface print "RemoveValue failed" ~100x/run. */
static void is_h_remove_value(iokit_method_call *call) {
    char keybuf[IOSURFACE_PROP_KEY_MAX];
    uint32_t klen = 0, key_off = 12;
    if (call->struct_in_len < 13 || !call->struct_in ||
        (call->struct_out_cap > 0 && (call->struct_out_cap < 4 || !call->struct_out))) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    uint32_t id = is_rd32(call->struct_in + 0);
    const uint8_t *key = call->struct_in + key_off;
    while (key_off + klen < call->struct_in_len && klen < sizeof(keybuf) - 1 && key[klen] != 0) {
        keybuf[klen] = (char)key[klen];
        klen++;
    }
    keybuf[klen] = '\0';
    int idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    iosurface_surface *sf = &g_surfaces[idx];
    int pidx = klen ? is_prop_find(sf, keybuf) : -1;
    if (pidx >= 0) {
        for (uint32_t i = (uint32_t)pidx; i + 1 < sf->prop_count; i++)
            __builtin_memcpy(&sf->props[i], &sf->props[i + 1], sizeof(sf->props[i]));
        sf->prop_count--;
    }
    uint32_t new_seed = is_bump_values_seed(is_shared(idx));
    if (call->struct_out_cap >= 4) {
        is_wr32(call->struct_out, new_seed);
        call->struct_out_len = 4;
    }
    call->retcode = kIOReturnSuccess;
}

static void is_h_get_value(iokit_method_call *call) {
    uint32_t id;
    const uint8_t *key = NULL;
    uint32_t key_off = 0;
    char keybuf[128];
    uint32_t klen = 0;
    int idx;
    int pidx;
    iosurface_prop *p;
    osser_writer w;
    uint32_t blob_len;
    if (call->struct_in_len < 5 || !call->struct_in) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    id = is_rd32(call->struct_in + 0);
    /* The key follows the id. It is at offset 8 when the id is a
     * u64 (or the prefix is 8 bytes); if the byte at 8 is NUL but
     * offset 4 holds text, the id was a u32 and the key is at 4. */
    if (call->struct_in_len > 8 && call->struct_in[8] != 0) {
        key = call->struct_in + 8;
        key_off = 8;
    } else if (call->struct_in_len > 4 && call->struct_in[4] != 0) {
        key = call->struct_in + 4;
        key_off = 4;
    } else {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    while (key_off + klen < call->struct_in_len &&
           klen < sizeof(keybuf) - 1 && key[klen] != 0) {
        keybuf[klen] = (char)key[klen];
        klen++;
    }
    keybuf[klen] = '\0';
    if (klen == 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    pidx = is_prop_find(&g_surfaces[idx], keybuf);
    if (pidx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    p = &g_surfaces[idx].props[pidx];
    /* struct_out: u32 blob length @0, binary blob @4. The caller
     * must offer room for both. */
    if (call->struct_out_cap < 4) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (osser_w_init(&w, call->struct_out + 4,
                     call->struct_out_cap - 4) != OSSER_ERR_OK) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (p->kind == IOSURFACE_PROP_NUMBER) {
        if (osser_w_u64(&w, p->num) != OSSER_ERR_OK) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
    } else if (p->kind == IOSURFACE_PROP_STRING) {
        if (osser_w_string(&w, p->str) != OSSER_ERR_OK) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
    } else {
        if (osser_w_data(&w, p->data, p->data_len) != OSSER_ERR_OK) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
    }
    blob_len = osser_w_len(&w);
    is_wr32(call->struct_out + 0, blob_len);
    call->struct_out_len = 4 + blob_len;
    call->retcode = kIOReturnSuccess;
}

static void is_h_get_limits(iokit_method_call *call) {
    uint32_t wlen = call->struct_out_cap;
    uint8_t *out = call->struct_out;
    if (wlen == IOSURFACE_LIMITS_SIZE_23G90) {
        /* The framework adds one to the offset and row alignment masks.
         * Our backing accepts byte offsets and aligns rows to 64 bytes. */
        is_memset(out, 0, IOSURFACE_LIMITS_SIZE_23G90);
        is_wr32(out + 4, IOSURFACE_ROW_ALIGN - 1);
        is_wr64(out + 8, IOSURFACE_LIMIT_MAX_BYTES_PER_ROW);
        is_wr64(out + 16, IOSURFACE_LIMIT_MAX_WIDTH);
        is_wr64(out + 24, IOSURFACE_LIMIT_MAX_HEIGHT);
        out[34] = 1; /* u16 version; a mismatch makes the client close. */
        call->struct_out_len = IOSURFACE_LIMITS_SIZE_23G90;
        call->retcode = kIOReturnSuccess;
        return;
    }
    /* Other capacities retain the original ioswine ABI: at most three
     * u64s, even if the caller provided a larger scratch buffer. */
    if (wlen > 24) wlen = 24;
    is_memset(out, 0, wlen);
    if (wlen >= 8) {
        is_wr64(out, IOSURFACE_LIMIT_MAX_WIDTH);
    }
    if (wlen >= 16) {
        is_wr64(out + 8, IOSURFACE_LIMIT_MAX_HEIGHT);
    }
    if (wlen >= 24) {
        is_wr64(out + 16, IOSURFACE_LIMIT_MAX_BYTES_PER_ROW);
    }
    call->struct_out_len = wlen;
    call->retcode = kIOReturnSuccess;
}

static void is_h_get_use_count(iokit_method_call *call) {
    uint32_t id;
    int idx;
    if (is_scalar(call, 0, &id) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    call->scalar_out[0] = g_surfaces[idx].use_count;
    call->scalar_out_cnt = 1;
    call->retcode = kIOReturnSuccess;
}

/* 23G90 IOSurfaceClient{Set,Remove}SurfaceNotify (selectors 17/18).
 * SetSurfaceNotify (0x1b2297378) calls IOConnectCallAsyncMethod(conn, 0x11,
 * wake_port, async_ref[3]={0, cb, refcon}, 3, NULL, 0, {cb, refcon, 0}, 24, ...).
 * RemoveSurfaceNotify (0x1b2297420) calls IOConnectCallMethod(conn, 0x12,
 * NULL, 0, {0, refcon, 0}, 24, ...). */
enum { IS_MAX_SURFACE_NOTIFIES = 32 };
struct is_surface_notify {
    int in_use;
    uint64_t callback;
    uint64_t refcon;
};
static struct is_surface_notify g_surface_notifies[IS_MAX_SURFACE_NOTIFIES];

static void is_h_set_notify(iokit_method_call *call) {
    if (call->wake_receive != MACH_PORT_NULL || call->struct_in_len > 0) {
        if (call->wake_receive == MACH_PORT_NULL ||
            call->async_ref_count != 3U ||
            !call->struct_in ||
            call->struct_in_len != IOSURFACE_NOTIFY_STRUCT_SIZE_23G90 ||
            call->scalar_in_cnt != 0U ||
            call->scalar_out_cap != 0U ||
            call->struct_out_cap != 0U ||
            call->ool_in_size != 0U ||
            call->ool_out_size_cap != 0U) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
        uint64_t cb = is_rd64(call->struct_in + 0);
        uint64_t refcon = is_rd64(call->struct_in + 8);
        uint64_t reserved = is_rd64(call->struct_in + 16);
        if (cb != call->async_ref[1] || refcon != call->async_ref[2] || reserved != 0ULL) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
        struct is_surface_notify *slot = NULL;
        for (unsigned i = 0; i < IS_MAX_SURFACE_NOTIFIES; ++i) {
            if (g_surface_notifies[i].in_use && g_surface_notifies[i].refcon == refcon) {
                slot = &g_surface_notifies[i];
                break;
            }
            if (!g_surface_notifies[i].in_use && !slot) {
                slot = &g_surface_notifies[i];
            }
        }
        if (!slot) {
            call->retcode = kIOReturnNoResources;
            return;
        }
        slot->in_use = 1;
        slot->callback = cb;
        slot->refcon = refcon;
        call->retcode = kIOReturnSuccess;
        return;
    }
    /* Legacy fixture form: scalar_in[0] = surface id, scalar_in[1] = type. */
    if (call->scalar_in_cnt > 0) {
        uint32_t id;
        if (is_scalar(call, 0, &id) != 0) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
        if (is_find(id) < 0) {
            call->retcode = kIOReturnNotFound;
            return;
        }
    }
    call->retcode = kIOReturnSuccess;
}

static void is_h_remove_notify(iokit_method_call *call) {
    if (!call->struct_in ||
        call->struct_in_len != IOSURFACE_NOTIFY_STRUCT_SIZE_23G90 ||
        call->scalar_in_cnt != 0U ||
        call->scalar_out_cap != 0U ||
        call->struct_out_cap != 0U ||
        call->ool_in_size != 0U ||
        call->ool_out_size_cap != 0U) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    uint64_t reserved0 = is_rd64(call->struct_in + 0);
    uint64_t refcon = is_rd64(call->struct_in + 8);
    uint64_t reserved1 = is_rd64(call->struct_in + 16);
    if (reserved0 != 0ULL || reserved1 != 0ULL) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    for (unsigned i = 0; i < IS_MAX_SURFACE_NOTIFIES; ++i) {
        if (g_surface_notifies[i].in_use && g_surface_notifies[i].refcon == refcon) {
            g_surface_notifies[i].in_use = 0;
            g_surface_notifies[i].callback = 0;
            g_surface_notifies[i].refcon = 0;
            break;
        }
    }
    call->retcode = kIOReturnSuccess;
}

static void is_h_lookup(iokit_method_call *call) {
    uint32_t name;
    if (is_scalar(call, 0, &name) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    int from_port = call->selector == IOSURFACE_SEL_LOOKUP_FROM_PORT;
    int idx = from_port ? is_find_by_port(name) : is_find(name);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    iosurface_surface *s = &g_surfaces[idx];
    if (iosurface_returns_native_result(call)) {
        if (call->struct_out_cap < IOSURFACE_RESULT_SIZE_23G90) {
            call->retcode = kIOReturnBadArgument;
            return;
        }
        is_write_result(call, idx);
        if (from_port && s->client_registered) {
            /* The framework retains its existing client for this ID. */
            is_wr64(call->struct_out, UINT64_MAX);
        } else {
            if (s->use_count == UINT32_MAX || s->client_refs == UINT32_MAX) {
                call->retcode = kIOReturnNoResources;
                call->struct_out_len = 0;
                return;
            }
            s->use_count++;
            s->client_refs++;
            s->client_registered = 1;
        }
        return;
    }
    uint32_t len = is_surface_props_blob(s, call->struct_out, call->struct_out_cap);
    if (len == 0) {
        call->retcode = kIOReturnError;
        return;
    }
    call->struct_out_len = len;
    call->scalar_out[0] = g_surfaces[idx].id;
    call->scalar_out_cnt = 1;
    call->retcode = kIOReturnSuccess;
}

/* In a relay-enabled process a sender may immediately MOVE_SEND its last
 * IOSurface right. SCM_RIGHTS then owns the backing independently. Keep the
 * sender's surface alive exactly until its last local right/client goes. */
static void is_export_released(struct ipc_port *object) {
    for (unsigned i = 0; i < IOSURFACE_MAX_SURFACES * 4; ++i) {
        if (g_export_ports[i].object != object) continue;
        int idx = is_find(g_export_ports[i].sid);
        if (idx >= 0) {
            iosurface_surface *s = &g_surfaces[idx];
            for (unsigned j = 0; j < s->port_count; ++j) {
                if (g_surface_ports[idx][j] == object) {
                    s->ports[j] = 0;
                    g_surface_ports[idx][j] = NULL;
                }
            }
            if (s->use_count && !--s->use_count) is_destroy(idx);
        }
        return;
    }
}
static mach_port_t is_create_port(uint32_t id) {
    if (!ipc_relay_active_locked()) return ipc_iokit_port_create_locked(NULL);
    for (unsigned i = 0; i < IOSURFACE_MAX_SURFACES * 4; ++i) {
        struct is_export_port *slot = &g_export_ports[i];
        if (slot->object) continue;
        mach_port_t name = ipc_iokit_port_create_locked(&slot->object);
        if (!name) return MACH_PORT_NULL;
        slot->sid = id;
        ipc_iokit_on_last_right_locked(slot->object, is_export_released);
        return name;
    }
    return MACH_PORT_NULL;
}

static void is_h_create_port(iokit_method_call *call) {
    uint32_t id;
    int idx;
    mach_port_name_t port;
    if (is_scalar(call, 0, &id) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    unsigned slot = 0;
    while (slot < g_surfaces[idx].port_count && g_surface_ports[idx][slot]) ++slot;
    if (slot >= 4 || g_surfaces[idx].use_count == UINT32_MAX) {
        call->retcode = kIOReturnNoResources;
        return;
    }
    port = is_create_port(id);
    if (port == MACH_PORT_NULL) {
        call->retcode = kIOReturnNoResources;
        return;
    }
    g_surface_ports[idx][slot] = ipc_port_from_name(port);
    g_surfaces[idx].ports[slot] = port;
    if (slot == g_surfaces[idx].port_count) ++g_surfaces[idx].port_count;
    g_surfaces[idx].use_count++;
    call->scalar_out[0] = port;
    call->scalar_out_cnt = 1;
    call->retcode = kIOReturnSuccess;
}

/* Compute the new state, then copy out before publishing it. A bad seed
 * address must not leave an extra lock or lose the caller's existing one. */
static uint32_t is_change_lock(int idx, int unlock, uint32_t options,
                               uint32_t *guest_seed) {
    iosurface_surface *s = &g_surfaces[idx];
    struct is_shared_state *sh = is_shared(idx);
    uint32_t locks = s->lock_count;
    uint32_t seed = __atomic_load_n(&sh->seed, __ATOMIC_ACQUIRE);
    int bump_seed = 0;
    if (unlock) {
        if (locks) {
            locks--;
            if (!(options & IOSURFACE_LOCK_READONLY)) {
                seed++;
                bump_seed = 1;
            }
        }
    } else {
        if (locks == UINT32_MAX) return kIOReturnNoResources;
        locks++;
    }
    if (guest_seed && lsk_copy_bytes(guest_seed, &seed, sizeof(seed))) return kIOReturnVMError;
    s->lock_count = locks;
    if (bump_seed) seed = __atomic_add_fetch(&sh->seed, 1u, __ATOMIC_ACQ_REL);
    s->seed = seed;
    return kIOReturnSuccess;
}

/* Cross-process atomic update: IOSurfaceClientIsInUse reads both halves
 * from the shared status page without a trap. */
static uint32_t is_change_category_count(int idx, uint32_t category, int increment) {
    if (category > 1) return kIOReturnBadArgument;
    unsigned shift = 32 * category;
    uint64_t *shared = &is_shared(idx)->category_counts;
    uint64_t unit = UINT64_C(1) << shift;
    uint64_t counts = __atomic_load_n(shared, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t count = (uint32_t)(counts >> shift);
        if (increment && count == UINT32_MAX) return kIOReturnNoResources;
        if (!increment && !count) return kIOReturnBadArgument;
        uint64_t next = increment ? counts + unit : counts - unit;
        if (__atomic_compare_exchange_n(shared, &counts, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return kIOReturnSuccess;
    }
}

static void is_update_bulk_fields(int idx, const uint8_t *data, uint32_t len, uint64_t mask);

/* IOSurfaceClientRemoveCoreVideoBridgedValues (0x1b2293350) uses trap 8
 * with the surface ID and a u32 seed pointer. The client also resets the
 * packed bulk metadata when recycling the buffer (trap 9 on a cache hit). */
static uint32_t is_remove_cv_values(int idx, uint32_t *seed) {
    iosurface_surface *s = &g_surfaces[idx];
    struct is_shared_state *sh = is_shared(idx);
    uint32_t value = __atomic_load_n(&sh->values_seed, __ATOMIC_ACQUIRE);
    if (!seed || lsk_copy_bytes(seed, &value, sizeof(value))) return kIOReturnVMError;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < s->prop_count; ++i) {
        if (is_cv_key(s->props[i].key)) continue;
        if (kept != i) s->props[kept] = s->props[i];
        ++kept;
    }
    if (kept != s->prop_count) {
        s->prop_count = kept;
        value = is_bump_values_seed(sh);
    }
    is_update_bulk_fields(idx, NULL, 0x84, 0x3fffff);
    return lsk_copy_bytes(seed, &value, sizeof(value)) ? kIOReturnVMError : kIOReturnSuccess;
}

uint32_t iosurface_trap_locked(uint32_t index, uint32_t id, uint32_t options, uint32_t *seed) {
    int idx = is_find(id);
    if (idx < 0) return kIOReturnNotFound;
    switch (index) {
    case IOSURFACE_TRAP_INCREMENT_USE_COUNT_FOR_CATEGORY:
    case IOSURFACE_TRAP_DECREMENT_USE_COUNT_FOR_CATEGORY:
        if (seed) return kIOReturnBadArgument;
        return is_change_category_count(idx, options, index == IOSURFACE_TRAP_INCREMENT_USE_COUNT_FOR_CATEGORY);
    case IOSURFACE_TRAP_LOCK:
    case IOSURFACE_TRAP_UNLOCK:
        return is_change_lock(idx, index == IOSURFACE_TRAP_UNLOCK, options, seed);
    case IOSURFACE_TRAP_REMOVE_CLIENT:
        g_surfaces[idx].client_registered = 0;
        return kIOReturnSuccess;
    case IOSURFACE_TRAP_RELEASE:
        return is_release(idx, 1);
    case IOSURFACE_TRAP_REMOVE_CV_VALUES:
        return is_remove_cv_values(idx, seed);
    case IOSURFACE_TRAP_REMOVE_BULK_ATTACHMENTS:
        is_update_bulk_fields(idx, NULL, 0x84, options);
        return kIOReturnSuccess;
    default: {
        char detail[32];
        iosw_gap("iokit", "IOSurfaceRoot", iosw_gap_num(detail, sizeof(detail), "trap:", index, 0), 0);
        return kIOReturnUnsupported;
    }
    }
}

static void is_h_lock(iokit_method_call *call) {
    uint32_t id, options = 0;
    if (is_scalar(call, 0, &id) || (call->scalar_in_cnt > 1 && is_scalar(call, 1, &options))) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    int idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    call->retcode = is_change_lock(idx, call->selector == IOSURFACE_SEL_UNLOCK, options, NULL);
    if (call->retcode == kIOReturnSuccess) {
        call->scalar_out[0] = __atomic_load_n(&is_shared(idx)->seed, __ATOMIC_ACQUIRE);
        call->scalar_out_cnt = 1;
    }
}

static void is_h_get_seed(iokit_method_call *call) {
    uint32_t id;
    int idx;
    if (is_scalar(call, 0, &id) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    call->scalar_out[0] = __atomic_load_n(&is_shared(idx)->seed, __ATOMIC_ACQUIRE);
    call->scalar_out_cnt = 1;
    call->retcode = kIOReturnSuccess;
}

static void is_h_get_plane_info(iokit_method_call *call) {
    uint32_t id;
    int idx;
    uint32_t j;
    uint32_t wlen;
    uint32_t need;
    if (is_scalar(call, 0, &id) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    need = g_surfaces[idx].plane_count * 20;
    wlen = call->struct_out_cap;
    if (wlen > need) wlen = need;
    wlen = (wlen / 20) * 20; /* whole records only */
    for (j = 0; j < wlen / 20; j++) {
        iosurface_plane *pl = &g_surfaces[idx].planes[j];
        uint8_t *p = call->struct_out + j * 20;
        is_wr32(p + 0, pl->offset);
        is_wr32(p + 4, pl->size > UINT32_MAX ? UINT32_MAX : (uint32_t)pl->size);
        is_wr32(p + 8, pl->bytes_per_row);
        is_wr32(p + 12, pl->width);
        is_wr32(p + 16, pl->height);
    }
    call->struct_out_len = wlen;
    call->scalar_out[0] = g_surfaces[idx].plane_count;
    call->scalar_out_cnt = 1;
    call->retcode = kIOReturnSuccess;
}

/* 23G90 IOSurfaceClientSetPurgeable (0x1b228c1d8): selector 20 (0x14),
 * scalar_in = {surface_id, new_state (0=NonVolatile, 1=Volatile, 2=Empty,
 * 3=KeepCurrent)}, scalar_out = {old_state}. Backing pages are never purged. */
enum {
    IS_SEL_SET_PURGEABLE = 20U,
    IS_SEL_SET_BULK_ATTACHMENTS = 27U,
    IS_BULK_STRUCT_SIZE_23G90 = 0xa0U,
    IS_BULK_DATA_MAX_23G90 = 0x84U,
    IS_BULK_SHARED_OFFSET_23G90 = 0x34U
};

static void is_h_set_purgeable(iokit_method_call *call) {
    uint32_t id, new_state;
    if (call->scalar_in_cnt != 2U || is_scalar(call, 0, &id) != 0 ||
        is_scalar(call, 1, &new_state) != 0 || new_state > 3U) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    int idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    struct is_shared_state *sh = is_shared(idx);
    uint32_t old_state = (new_state == 3U)
        ? __atomic_load_n(&sh->purgeable_state, __ATOMIC_ACQUIRE)
        : __atomic_exchange_n(&sh->purgeable_state, new_state, __ATOMIC_ACQ_REL);
    if (call->scalar_out_cap >= 1U) {
        call->scalar_out[0] = old_state;
        call->scalar_out_cnt = 1U;
    }
    call->retcode = kIOReturnSuccess;
}

/* 23G90 IOSurfaceClientSetBulkAttachments (0x1b228ed58) + _getDirtyMask
 * (0x1b228ee70): selector 27 (0x1b), struct_in[0xa0] = {data[0x84], pad[4],
 * u64 len (<=0x84), u64 dirty_mask, u32 surface_id, pad[4]}. Applies each
 * dirty field into shared status + 0x34 so peer processes observe color space
 * and EDR attributes immediately. */
static void is_update_bulk_fields(int idx, const uint8_t *data, uint32_t len, uint64_t mask) {
    static const struct { uint8_t off, len; } fields[22] = {
        {0x00, 32}, {0x20, 16}, {0x30,  8}, {0x38,  1},
        {0x39,  1}, {0x3a,  1}, {0x3b,  1}, {0x3c,  1},
        {0x3d,  1}, {0x3e,  1}, {0x3f,  1}, {0x40, 24},
        {0x58,  4}, {0x5c,  8}, {0x64,  1}, {0x68,  8},
        {0x70,  4}, {0x65,  1}, {0x66,  1}, {0x74, 12},
        {0x80,  2}, {0x82,  2}
    };
    uint8_t *dst = (uint8_t *)is_shared(idx) + IS_BULK_SHARED_OFFSET_23G90;
    for (unsigned bit = 0; bit < 22U; ++bit) {
        if (!(mask & (UINT64_C(1) << bit))) continue;
        uint32_t off = fields[bit].off, flen = fields[bit].len;
        if (off + flen > len) continue;
        if (data) is_memcpy(dst + off, data + off, flen);
        else is_memset(dst + off, 0, flen);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void is_h_set_bulk_attachments(iokit_method_call *call) {
    if (!call->struct_in || call->struct_in_len != IS_BULK_STRUCT_SIZE_23G90) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    uint64_t len = is_rd64(call->struct_in + 0x88);
    uint64_t mask = is_rd64(call->struct_in + 0x90);
    uint32_t id = is_rd32(call->struct_in + 0x98);
    if (len > IS_BULK_DATA_MAX_23G90) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    int idx = is_find(id);
    if (idx < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    is_update_bulk_fields(idx, call->struct_in, (uint32_t)len, mask);
    call->retcode = kIOReturnSuccess;
}

static void is_h_purge(iokit_method_call *call) {
    uint32_t id;
    if (is_scalar(call, 0, &id) != 0) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    if (is_find(id) < 0) {
        call->retcode = kIOReturnNotFound;
        return;
    }
    /* v1 no-op: the backing store stays mapped and is not zeroed. */
    call->retcode = kIOReturnSuccess;
}

/* ------------------------------------------------------------------ */
/* Entry points.                                                       */
/* ------------------------------------------------------------------ */

void iosurface_connect_method(mach_port_name_t conn_port,
                              iokit_method_call *call) {
    uint32_t kind = 0;
    mach_port_name_t svc = MACH_PORT_NULL;
    uint32_t sel;
    if (!call) return;
    sel = call->selector;
    if (iokit_connection_service(conn_port, &kind, &svc) !=
            KERN_SUCCESS ||
        kind != IOKIT_SERVICE_KIND_IOSURFACE_ROOT) {
        call->retcode = kIOReturnBadArgument;
        return;
    }
    call->retcode = kIOReturnSuccess;
    if (sel == IOSURFACE_SEL_CREATE) {
        is_h_create(call);
    } else if (sel == IOSURFACE_SEL_RELEASE) {
        is_h_release(call);
    } else if (sel == IOSURFACE_SEL_SET_VALUE) {
        is_h_set_value(call);
    } else if (sel == IOSURFACE_SEL_GET_VALUE) {
        is_h_get_value(call);
    } else if (sel == IOSURFACE_SEL_REMOVE_VALUE) {
        is_h_remove_value(call);
    } else if (sel == IOSURFACE_SEL_SET_CV_KEYS) {
        is_h_set_cv_keys(call);
    } else if (sel == IOSURFACE_SEL_GET_LIMITS) {
        is_h_get_limits(call);
    } else if (sel == IOSURFACE_SEL_GET_USE_COUNT) {
        is_h_get_use_count(call);
    } else if (sel == IOSURFACE_SEL_SET_NOTIFY) {
        is_h_set_notify(call);
    } else if (sel == IOSURFACE_SEL_REMOVE_NOTIFY) {
        is_h_remove_notify(call);
    } else if (sel == IS_SEL_SET_PURGEABLE) {
        is_h_set_purgeable(call);
    } else if (sel == IS_SEL_SET_BULK_ATTACHMENTS) {
        is_h_set_bulk_attachments(call);
    } else if (sel == IOSURFACE_SEL_LOOKUP_FROM_PORT || sel == IOSURFACE_SEL_LOOKUP_ID_23G90 ||
               sel == IOSURFACE_SEL_LOOKUP) {
        is_h_lookup(call);
    } else if (sel == IOSURFACE_SEL_CREATE_PORT) {
        is_h_create_port(call);
    } else if (sel == IOSURFACE_SEL_LOCK || sel == IOSURFACE_SEL_UNLOCK) {
        is_h_lock(call);
    } else if (sel == IOSURFACE_SEL_GET_SEED) {
        is_h_get_seed(call);
    } else if (sel == IOSURFACE_SEL_GET_PLANE_INFO) {
        is_h_get_plane_info(call);
    } else if (sel == IOSURFACE_SEL_PURGE) {
        is_h_purge(call);
    } else {
        char detail[32];
        iosw_gap("iokit", "IOSurfaceRoot", iosw_gap_num(detail, sizeof(detail), "selector:", sel, 0), 0);
        call->retcode = kIOReturnUnsupported;
    }
    int paint_method = sel == IOSURFACE_SEL_CREATE || sel == IOSURFACE_SEL_CREATE_PORT ||
                       sel == IOSURFACE_SEL_LOOKUP_FROM_PORT || call->retcode != kIOReturnSuccess;
#if !defined(__aarch64__) || defined(IOSURFACE_HOST)
    paint_method = paint_method && webkit_relay_tracing != NULL;
#endif
    if (iokit_trace_enabled() || (paint_method && webkit_relay_tracing())) {
        char line[96] = "iosurface sel ";
        size_t n = sizeof("iosurface sel ") - 1;
        n += is_u32_dec(line + n, sizeof(line) - n, sel);
        is_memcpy(line + n, " id ", 4); n += 4;
        n += is_u32_dec(line + n, sizeof(line) - n, call->scalar_in_cnt ? (uint32_t)call->scalar_in[0] : 0);
        is_memcpy(line + n, " rc=", 4); n += 4;
        n += is_u32_dec(line + n, sizeof(line) - n, call->retcode);
        is_memcpy(line + n, " pid=", 5); n += 5;
#if defined(__aarch64__) && !defined(IOSURFACE_HOST)
        n += is_u32_dec(line + n, sizeof(line) - n, sys0(SYS_getpid));
#else
        n += is_u32_dec(line + n, sizeof(line) - n, getpid());
#endif
        line[n++] = '\n';
        is_write_all(2, line, n);
    }
}

int iosurface_map_memory(mach_port_name_t conn_port, uint32_t memory_type,
                         uint64_t *addr_out, uint64_t *size_out) {
    uint32_t kind = 0;
    mach_port_name_t svc = MACH_PORT_NULL;
    int idx;
    if (!addr_out || !size_out) return KERN_INVALID_ARGUMENT;
    if (iokit_connection_service(conn_port, &kind, &svc) !=
        KERN_SUCCESS) {
        return KERN_INVALID_NAME;
    }
    if (kind != IOKIT_SERVICE_KIND_IOSURFACE_ROOT) {
        return KERN_INVALID_ARGUMENT;
    }
    /* Candidate A: memory_type is the surface id. */
    idx = is_find(memory_type);
    if (idx < 0) return KERN_INVALID_ARGUMENT;
    if (!g_surfaces[idx].addr) return KERN_FAILURE;
    *addr_out = (uint64_t)(uintptr_t)g_surfaces[idx].addr;
    *size_out = g_surfaces[idx].map_size;
    return KERN_SUCCESS;
}
