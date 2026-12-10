/* Gallery import / add-only export. The Android worker never supplies an
 * absolute path, and the guest never supplies a MediaStore URI. */
#ifndef PHOTOS_WIRE_ONLY
#if defined(PHOTOS_HOST_TEST) || defined(PHOTOS_STAGING_ONLY)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include "linux.h"
#endif
#ifndef PHOTOS_STAGING_ONLY
#include "container.h"
#include "tcc_hooks.h"
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#endif
#endif
#include "photos_bridge.h"

static size_t length(const char *s, size_t cap) {
    size_t i = 0;
    if (s)
        while (i < cap && s[i])
            ++i;
    return i;
}
static int equal(const char *a, const char *b) {
    if (!a || !b)
        return 0;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + 'a' - 'A') : c;
}
static int iequal(const char *a, const char *b) {
    while (*a && lower(*a) == lower(*b)) {
        ++a;
        ++b;
    }
    return lower(*a) == lower(*b);
}
static void copy(void *dst, const void *src, size_t n) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
}
static void clear_message(photo_message *m) {
    /* A large C aggregate initializer emits a Darwin bzero import. */
    volatile uint8_t *p = (volatile uint8_t *)m;
    for (size_t i = 0; i < sizeof(*m); ++i)
        p[i] = 0;
}
const char *photos_mime(unsigned format) {
    switch (format) {
    case PHOTO_JPEG:
        return "image/jpeg";
    case PHOTO_PNG:
        return "image/png";
    case PHOTO_MP4:
        return "video/mp4";
    default:
        return NULL;
    }
}
int photos_format_for_mime(const char *mime) {
    for (int i = PHOTO_JPEG; i <= PHOTO_MP4; ++i)
        if (equal(mime, photos_mime(i)))
            return i;
    return 0;
}
static int leaf_format(const char *leaf) {
    size_t n = length(leaf, PHOTO_MAX_LEAF + 1);
    if (!n || n > PHOTO_MAX_LEAF || leaf[0] == '.')
        return 0;
    const char *ext = NULL;
    for (size_t i = 0; i < n; ++i) {
        char c = lower(leaf[i]);
        if (c == '.')
            ext = leaf + i + 1;
        else if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != ' ')
            return 0;
    }
    if (!ext)
        return 0;
    if (iequal(ext, "jpg") || iequal(ext, "jpeg"))
        return PHOTO_JPEG;
    if (iequal(ext, "png"))
        return PHOTO_PNG;
    if (iequal(ext, "mp4"))
        return PHOTO_MP4;
    return 0;
}
/* Sniff the declared family, not a decoder. HEIF/QuickTime also use ftyp;
 * only accept known MP4-family major brands, not any file with that box. */
static int prefix_ok(unsigned format, const uint8_t *p, size_t n, uint32_t size) {
    if (!p)
        return 0;
    if (format == PHOTO_JPEG)
        return n >= 3 && p[0] == 255 && p[1] == 216 && p[2] == 255;
    if (format == PHOTO_PNG) {
        const uint8_t magic[] = {137, 80, 78, 71, 13, 10, 26, 10};
        if (n < sizeof(magic))
            return 0;
        for (size_t i = 0; i < sizeof(magic); ++i)
            if (p[i] != magic[i])
                return 0;
        return 1;
    }
    if (format != PHOTO_MP4 || n < 16 || p[4] != 'f' || p[5] != 't' || p[6] != 'y' || p[7] != 'p')
        return 0;
    uint32_t box = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    char brand[5] = {0};
    copy(brand, p + 8, 4);
    return box >= 16 && box <= size &&
           (equal(brand, "isom") || equal(brand, "iso2") || equal(brand, "mp41") || equal(brand, "mp42") ||
            equal(brand, "avc1") || equal(brand, "M4V "));
}
static uint64_t get_le(const uint8_t *p, unsigned bytes) {
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static void put_le(uint8_t *p, uint64_t v, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        p[i] = (uint8_t)(v >> (8 * i));
}
static int valid_item(const photo_item *it) {
    return it && it->size && it->size <= PHOTO_MAX_BYTES && photos_mime(it->format) &&
           leaf_format(it->leaf) == it->format;
}
static size_t wire_size(const photo_message *m) {
    if (!m || !m->id || m->count > PHOTO_MAX_ITEMS || m->status > PHOTO_IO)
        return 0;
    if ((!m->bytes && m->bytes_len) || m->bytes_len > PHOTO_INLINE_MAX)
        return 0;
    if (m->type == ISWS_MSG_PHOTO_PICK_OPEN) {
        return !m->count && !m->bytes && !m->status && m->filter && m->filter <= PHOTO_BOTH && m->limit &&
                       m->limit <= PHOTO_MAX_ITEMS
                   ? 16u
                   : 0u;
    }
    if (m->filter || m->limit)
        return 0;
    switch (m->type) {
    case ISWS_MSG_PHOTO_PICK_RESULT:
        if (m->bytes || (m->status == PHOTO_OK) != (m->count != 0))
            return 0;
        break;
    case ISWS_MSG_MEDIA_SAVE:
        if (m->count != 1 || m->status)
            return 0;
        break;
    case ISWS_MSG_MEDIA_SAVE_RESULT:
        return !m->count && !m->bytes ? 16u : 0u;
    default:
        return 0;
    }
    size_t wire = 16;
    uint32_t total = 0;
    for (unsigned i = 0; i < m->count; ++i) {
        const photo_item *it = &m->items[i];
        if (!valid_item(it) || it->size > PHOTO_MAX_BYTES - total)
            return 0;
        for (unsigned j = 0; j < i; ++j)
            if (iequal(it->leaf, m->items[j].leaf))
                return 0;
        total += it->size;
        wire += 6 + length(it->leaf, PHOTO_MAX_LEAF);
    }
    if (m->bytes) {
        if (total != m->bytes_len || !prefix_ok(m->items[0].format, m->bytes, total, total))
            return 0;
        wire += total;
    }
    return wire;
}
size_t photos_encode(const photo_message *m, uint8_t *body, size_t cap) {
    size_t n = wire_size(m);
    if (!n || !body || cap < n)
        return 0;
    put_le(body, m->id, 8);
    body[8] = 1;
    body[9] = m->status;
    body[10] = m->filter;
    body[11] = m->limit;
    body[12] = m->count;
    body[13] = m->bytes != NULL;
    body[14] = body[15] = 0;
    size_t pos = 16;
    for (unsigned i = 0; i < m->count; ++i) {
        const photo_item *it = &m->items[i];
        size_t len = length(it->leaf, PHOTO_MAX_LEAF);
        body[pos++] = it->format;
        body[pos++] = (uint8_t)len;
        put_le(body + pos, it->size, 4);
        pos += 4;
        copy(body + pos, it->leaf, len);
        pos += len;
    }
    if (m->bytes)
        copy(body + pos, m->bytes, m->items[0].size);
    return n;
}
int photos_decode(uint16_t type, const uint8_t *body, size_t n, photo_message *out) {
    if (!out || !body || n < 16 || n > PHOTO_MAX_WIRE || body[8] != 1 || body[12] > PHOTO_MAX_ITEMS ||
        body[13] > 1 || body[14] || body[15])
        return 0;
    photo_message m;
    clear_message(&m);
    m.id = get_le(body, 8);
    m.type = type;
    m.status = body[9];
    m.filter = body[10];
    m.limit = body[11];
    m.count = body[12];
    size_t pos = 16;
    for (unsigned i = 0; i < m.count; ++i) {
        if (n - pos < 6)
            return 0;
        photo_item *it = &m.items[i];
        it->format = body[pos++];
        size_t len = body[pos++];
        it->size = (uint32_t)get_le(body + pos, 4);
        pos += 4;
        if (len > PHOTO_MAX_LEAF || len > n - pos || length((const char *)body + pos, len) != len)
            return 0;
        copy(it->leaf, body + pos, len);
        pos += len;
    }
    if (body[13]) {
        if (type != ISWS_MSG_MEDIA_SAVE || m.count != 1 || m.items[0].size != n - pos)
            return 0;
        m.bytes = body + pos;
        m.bytes_len = n - pos;
    }
    if (wire_size(&m) != n)
        return 0;
    *out = m;
    return 1;
}

#ifndef PHOTOS_WIRE_ONLY
/* Checked openat walk for both directions. Use the same inode for header,
 * size and data. For picked URLs the private ticket directory is kept alive
 * after delivery: NSItemProvider may load the representation much later. */
#if defined(PHOTOS_HOST_TEST) || defined(PHOTOS_STAGING_ONLY)
typedef struct stat file_stat;
#define fs_open(d, n, f, m) openat((d), (n), (f), (m))
#define fs_stat(f, s) fstat((f), (s))
#define fs_close(f) close(f)
#define fs_read(f, b, n) read((f), (b), (n))
#define fs_write(f, b, n) write((f), (b), (n))
#define fs_prefix(f, b, n) pread((f), (b), (n), 0)
#define fs_mkdir(d, n) mkdirat((d), (n), 0700)
#define fs_unlink(d, n, flags) unlinkat((d), (n), (flags))
#define fs_sync(f) fsync(f)
#define FS_INTR(v) ((v) < 0 && errno == EINTR)
#else
typedef struct {
    uint64_t st_dev, ino;
    uint32_t st_mode, st_nlink, uid, gid;
    uint64_t rdev, pad;
    int64_t st_size;
    uint64_t rest[9];
} file_stat;
_Static_assert(sizeof(file_stat) == 128, "Linux arm64 fstat layout");
#define O_DIRECTORY 040000
#define O_NOFOLLOW 0100000
#define O_CLOEXEC 02000000
#define O_NONBLOCK 04000
#define O_CREAT 0100
#define O_EXCL 0200
#define AT_REMOVEDIR 0x200
#define fs_open(d, n, f, m) ((int)sys4(SYS_openat, d, n, f, m))
#define fs_stat(f, s) sys2(SYS_fstat, f, s)
#define fs_close(f) sys1(SYS_close, f)
#define fs_read(f, b, n) sys3(SYS_read, f, b, n)
#define fs_write(f, b, n) sys3(SYS_write, f, b, n)
#define fs_prefix(f, b, n) sys4(SYS_pread64, f, b, n, 0)
#define fs_mkdir(d, n) sys3(SYS_mkdirat, d, n, 0700)
#define fs_unlink(d, n, flags) sys3(SYS_unlinkat, d, n, flags)
#define fs_sync(f) sys1(SYS_fsync, f)
#define FS_INTR(v) ((v) == -4)
#endif
#define SAFE_OPEN (O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)
static int checked_dir(int parent, const char *name, file_stat *st, uint64_t device, int root) {
    int fd = fs_open(parent, name, O_RDONLY | O_DIRECTORY | SAFE_OPEN, 0);
    if (fd >= 0 && fs_stat(fd, st) == 0 && !(st->st_mode & 0022) && (root || st->st_dev == device))
        return fd;
    if (fd >= 0)
        fs_close(fd);
    return -1;
}
static void ticket_name(uint64_t id, char name[24]) {
    copy(name, "photos-", 7);
    for (unsigned i = 0; i < 16; ++i)
        name[7 + i] = "0123456789abcdef"[(id >> (60 - 4 * i)) & 15];
    name[23] = 0;
}
static const char *bucket(uint16_t type) {
    if (type == ISWS_MSG_PHOTO_PICK_OPEN)
        return "Inbox";
    if (type == ISWS_MSG_MEDIA_SAVE)
        return "ioswine-media";
    return NULL;
}
static int open_bucket(const char *home, const char *dir, int create, uint64_t *dev) {
    file_stat st;
    if (!home || home[0] != '/' || !dir)
        return -1;
    int root = checked_dir(AT_FDCWD, home, &st, 0, 1);
    if (root < 0)
        return -1;
    *dev = st.st_dev;
    int tmp = checked_dir(root, "tmp", &st, *dev, 0);
    fs_close(root);
    if (tmp < 0)
        return -1;
    if (create)
        (void)fs_mkdir(tmp, dir);
    int fd = checked_dir(tmp, dir, &st, *dev, 0);
    fs_close(tmp);
    return fd;
}
static int media_fd(int dir, const char *leaf, uint64_t dev, file_stat *st) {
    int fd = fs_open(dir, leaf, O_RDONLY | SAFE_OPEN, 0);
    if (fd >= 0 && fs_stat(fd, st) == 0 && (st->st_mode & 0170000) == 0100000 && !(st->st_mode & 0022) &&
        st->st_dev == dev && st->st_nlink == 1 && st->st_size > 0 && st->st_size <= PHOTO_MAX_BYTES)
        return fd;
    if (fd >= 0)
        fs_close(fd);
    return -1;
}
int photos_open_staged(const char *home, uint16_t type, uint64_t id, const photo_item *it, char *path,
                       size_t cap) {
    const char *dir = bucket(type);
    if (!id || !dir || !valid_item(it))
        return -1;
    uint64_t dev;
    int outer = open_bucket(home, dir, 0, &dev);
    if (outer < 0)
        return -1;
    char name[24];
    file_stat st;
    ticket_name(id, name);
    int ticket = checked_dir(outer, name, &st, dev, 0);
    fs_close(outer);
    if (ticket < 0)
        return -1;
    int fd = media_fd(ticket, it->leaf, dev, &st);
    fs_close(ticket);
    if (fd < 0)
        return -1;
    uint8_t header[16];
    long n = fs_prefix(fd, header, sizeof(header));
    if (st.st_size != it->size || n < 0 || !prefix_ok(it->format, header, (size_t)n, it->size))
        goto fail;
    if (path) {
        const char *parts[] = {home, "/tmp/", dir, "/", name, "/", it->leaf};
        size_t pos = 0;
        for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
            size_t len = length(parts[i], cap - pos);
            if (len >= cap - pos)
                goto fail;
            copy(path + pos, parts[i], len);
            pos += len;
        }
        path[pos] = 0;
    }
    return fd;
fail:
    fs_close(fd);
    return -1;
}

static int copy_media(int out, int in, const uint8_t *bytes, const photo_item *it) {
    uint8_t buf[8192];
    uint32_t pos = 0;
    while (pos < it->size) {
        size_t n = it->size - pos;
        if (n > sizeof(buf))
            n = sizeof(buf);
        const uint8_t *data = bytes ? bytes + pos : buf;
        if (!bytes) {
            for (size_t read_count = 0; read_count < n;) {
                long got = fs_read(in, buf + read_count, n - read_count);
                if (FS_INTR(got))
                    continue;
                if (got <= 0)
                    return 0;
                read_count += (size_t)got;
            }
        }
        if (!pos && !prefix_ok(it->format, data, n, it->size))
            return 0;
        for (size_t done = 0; done < n;) {
            long put = fs_write(out, data + done, n - done);
            if (FS_INTR(put))
                continue;
            if (put <= 0)
                return 0;
            done += (size_t)put;
        }
        pos += (uint32_t)n;
    }
    if (!bytes && fs_read(in, buf, 1) != 0)
        return 0;
    return fs_sync(out) == 0;
}

static int stage_files(const char *home, uint16_t type, uint64_t id, const photo_item *items, unsigned count,
                       const int *inputs, const uint8_t *bytes) {
    uint64_t dev;
    char name[24];
    file_stat st;
    int outer = open_bucket(home, bucket(type), 1, &dev);
    if (outer < 0)
        return 0;
    ticket_name(id, name);
    if (fs_mkdir(outer, name) != 0) {
        fs_close(outer);
        return 0;
    }
    int dir = checked_dir(outer, name, &st, dev, 0);
    unsigned created = 0;
    int ok = dir >= 0;
    for (unsigned i = 0; ok && i < count; ++i) {
        int fd = fs_open(dir, items[i].leaf, O_WRONLY | O_CREAT | O_EXCL | SAFE_OPEN, 0600);
        if (fd < 0) {
            ok = 0;
            break;
        }
        ++created;
        ok = copy_media(fd, inputs[i], bytes, &items[i]);
        if (fs_close(fd) != 0)
            ok = 0;
    }
    if (!ok)
        for (unsigned i = 0; i < created; ++i)
            (void)fs_unlink(dir, items[i].leaf, 0);
    if (dir >= 0)
        fs_close(dir);
    if (!ok)
        (void)fs_unlink(outer, name, AT_REMOVEDIR);
    fs_close(outer);
    return ok;
}
int photos_stage_picked(const char *home, const photo_message *picked, const int *fds) {
    if (!fds || !picked || picked->type != ISWS_MSG_PHOTO_PICK_RESULT || picked->status || !wire_size(picked))
        return 0;
    return stage_files(home, ISWS_MSG_PHOTO_PICK_OPEN, picked->id, picked->items, picked->count, fds, NULL);
}

#ifndef PHOTOS_STAGING_ONLY
/* No direct UIKit/Foundation imports, and no fabricated Objective-C ivars.
 * Resolve real IMPs, checking selectors before invoking the typed ABI. */
typedef void (*imp_t)(void);
static struct {
    void *(*cls)(const char *), *(*sel)(const char *), *(*class_of)(void *);
    void *(*method)(void *, void *);
    imp_t (*implementation)(void *);
    void *(*new_class)(void *, const char *, size_t);
    unsigned char (*add_method)(void *, void *, imp_t, const char *);
    void (*register_class)(void *), (*dispose_class)(void *);
    photos_lookup_fn lookup, lookup_data;
    photos_send_fn send;
    const char *home;
    uint64_t epoch, now, next;
    unsigned caps;
} g;

static imp_t method(void *obj, void *sel) {
    if (!obj || !sel)
        return NULL;
    void *m = g.method(g.class_of(obj), sel);
    return m ? g.implementation(m) : NULL;
}
static void *get(void *obj, const char *name) {
    void *s = g.sel(name);
    void *(*f)(void *, void *) = (void *(*)(void *, void *))method(obj, s);
    return f ? f(obj, s) : NULL;
}
static void *one(void *obj, const char *name, void *arg) {
    void *s = g.sel(name);
    void *(*f)(void *, void *, void *) = (void *(*)(void *, void *, void *))method(obj, s);
    return f ? f(obj, s, arg) : NULL;
}
static int boolean(void *obj, const char *name, void *arg) {
    void *s = g.sel(name);
    unsigned char (*f)(void *, void *, void *) = (unsigned char (*)(void *, void *, void *))method(obj, s);
    return f && f(obj, s, arg);
}
static unsigned long number(void *obj, const char *name) {
    void *s = g.sel(name);
    unsigned long (*f)(void *, void *) = (unsigned long (*)(void *, void *))method(obj, s);
    return f ? f(obj, s) : 0;
}
static int flag(void *obj, const char *name) {
    void *s = g.sel(name);
    unsigned char (*f)(void *, void *) = (unsigned char (*)(void *, void *))method(obj, s);
    return f && f(obj, s);
}
static void release(void *obj) {
    void *s = g.sel("release");
    void (*f)(void *, void *) = (void (*)(void *, void *))method(obj, s);
    if (f)
        f(obj, s);
}
static void *string(const char *text) {
    void *cls = g.cls("NSString"), *s = g.sel("stringWithUTF8String:");
    void *(*f)(void *, void *, const char *) = (void *(*)(void *, void *, const char *))method(cls, s);
    return f ? f(cls, s, text) : NULL;
}
static void *error_for(unsigned status) {
    if (status == PHOTO_OK)
        return NULL;
    void *cls = g.cls("NSError"), *s = g.sel("errorWithDomain:code:userInfo:");
    void *(*f)(void *, void *, void *, long, void *) =
        (void *(*)(void *, void *, void *, long, void *))method(cls, s);
    return f ? f(cls, s, string("org.ioswine.PhotosBridge"), (long)status, NULL) : NULL;
}

enum operation { LEGACY_PICK, MODERN_PICK, UI_SAVE, PH_SAVE };
typedef struct {
    uint64_t id, epoch, started;
    enum operation op;
    unsigned filter, limit;
    void *object, *target, *selector, *context;
    photo_item staged; /* owned only after exclusive creation */
} request;
static request requests[8];

int photos_bind(photos_lookup_fn lookup, photos_lookup_fn lookup_data, photos_send_fn send, const char *home) {
    if (!lookup || g.lookup)
        return 0;
    g.cls = lookup("objc_getClass");
    g.sel = lookup("sel_registerName");
    g.class_of = lookup("object_getClass");
    g.method = lookup("class_getInstanceMethod");
    g.implementation = lookup("method_getImplementation");
    if (!g.cls || !g.sel || !g.class_of || !g.method || !g.implementation ||
        !get(g.cls("NSArray"), "array") || !error_for(PHOTO_UNAVAILABLE))
        return 0;
    g.new_class = lookup("objc_allocateClassPair");
    g.add_method = lookup("class_addMethod");
    g.register_class = lookup("objc_registerClassPair");
    g.dispose_class = lookup("objc_disposeClassPair");
    g.lookup = lookup;
    g.lookup_data = lookup_data;
    g.send = send;
    g.home = home;
    /* Avoid reusing a previous launch's successful Inbox. Creation still
     * requires exclusive ownership; randomness is not a permission check. */
#ifdef PHOTOS_HOST_TEST
    long n = getrandom(&g.next, sizeof(g.next), 0);
#else
    long n = sys3(SYS_getrandom, &g.next, sizeof(g.next), 0);
#endif
    if (n != (long)sizeof(g.next))
        g.send = NULL;
    return 1;
}

static int can_send(unsigned cap) {
    return g.send && g.home && g.epoch && (g.caps & cap);
}
static request *reserve(enum operation op) {
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        if (requests[i].id)
            continue;
        if (++g.next == 0)
            ++g.next;
        requests[i] = (request){.id = g.next, .epoch = g.epoch, .started = g.now, .op = op};
        return &requests[i];
    }
    return NULL;
}
static int send_message(photo_message *m) {
    uint8_t body[PHOTO_MAX_WIRE];
    size_t n = photos_encode(m, body, sizeof(body));
    return n && g.send(m->type, body, n) == 0;
}

typedef void (^data_completion)(void *data, void *error);
typedef void *(^data_loader)(data_completion completion);

/* Apple's stack Block ABI, with only value captures. libsystem_kernel is a
 * freestanding leaf: the concrete block class comes from the live runtime.
 * Blocks copies and re-signs the invoke pointer when Foundation copies this
 * handler. No Objective-C objects, borrowed paths, fds or completion blocks
 * are captured, so no copy/dispose helpers are needed. */
struct loader_descriptor {
    uintptr_t reserved, size;
    const char *signature, *layout;
};
struct picked_loader {
#if __has_feature(ptrauth_calls)
    void *__ptrauth_objc_isa_pointer isa;
#else
    void *isa;
#endif
    int32_t flags, reserved;
#if __has_feature(ptrauth_calls)
    void *(*__ptrauth(ptrauth_key_asia, 1, 0) invoke)(void *, data_completion);
#else
    void *(*invoke)(void *, data_completion);
#endif
    const struct loader_descriptor *descriptor;
    uint64_t ticket;
    photo_item item;
};

static int read_picked_bytes(int fd, const photo_item *item, uint8_t *bytes) {
    if (!bytes) return 0;
    size_t off = 0;
    while (off < item->size) {
        long n = fs_read(fd, bytes + off, item->size - off);
        if (FS_INTR(n)) continue;
        if (n <= 0) return 0;
        off += (size_t)n;
    }
    uint8_t extra;
    long n;
    do { n = fs_read(fd, &extra, 1); } while (FS_INTR(n));
    return n == 0 && prefix_ok(item->format, bytes, off, item->size);
}

static void *load_picked_data(void *context, data_completion completion) {
    const struct picked_loader *loader = context;
    if (!completion) return NULL;
    /* May run on a worker long after dismissal. Revalidate the ticket and
     * stream only the declared length from that same checked inode. */
    int fd = photos_open_staged(g.home, ISWS_MSG_PHOTO_PICK_OPEN, loader->ticket, &loader->item, NULL, 0);
    void *data = NULL;
    int ok = 0;
    if (fd >= 0) {
        void *cls = g.cls("NSMutableData"), *s = g.sel("dataWithLength:");
        void *(*allocate)(void *, void *, unsigned long) = (void *(*)(void *, void *, unsigned long))method(cls, s);
        if (allocate) data = allocate(cls, s, loader->item.size);
        if (data) ok = read_picked_bytes(fd, &loader->item, get(data, "mutableBytes"));
        fs_close(fd);
    }
    completion(ok ? data : NULL, ok ? NULL : error_for(PHOTO_IO));
    return NULL; /* synchronous completion of this load; no NSProgress */
}

static void *modern_item(uint64_t ticket, const photo_item *it) {
    static const char *const types[] = {[PHOTO_JPEG] = "public.jpeg", [PHOTO_PNG] = "public.png",
                                        [PHOTO_MP4] = "public.mpeg-4"};
    static const struct loader_descriptor desc = {0, sizeof(struct picked_loader), "@16@?0@?8", NULL};
    void *isa = g.lookup_data ? g.lookup_data("_NSConcreteStackBlock") : NULL;
    void *type = string(types[it->format]); /* format and size validated by photos_open_staged */
    if (!isa || !type) return NULL;
    void *provider = get(g.cls("NSItemProvider"), "new");
    void *s = g.sel("registerDataRepresentationForTypeIdentifier:visibility:loadHandler:");
    void (*reg)(void *, void *, void *, long, data_loader) =
        (void (*)(void *, void *, void *, long, data_loader))method(provider, s);
    if (!reg) { release(provider); return NULL; }
    struct picked_loader block = {.isa = isa, .flags = 1 << 30 /* BLOCK_HAS_SIGNATURE */,
        .invoke = load_picked_data, .descriptor = &desc, .ticket = ticket, .item = *it};
    reg(provider, s, type, 3 /* own process */, (data_loader)(void *)&block);
    void *result = get(g.cls("PHPickerResult"), "alloc");
    s = g.sel("_initWithItemProvider:itemIdentifier:isAssetResult:metadata:");
    void *(*init)(void *, void *, void *, void *, unsigned char, void *) =
        (void *(*)(void *, void *, void *, void *, unsigned char, void *))method(result, s);
    if (init)
        result = init(result, s, provider, NULL, 0, NULL);
    else {
        release(result);
        result = NULL;
    }
    release(provider);
    return result;
}
static int dict_set(void *dict, const char *key, void *value) {
    void *s = g.sel("setObject:forKey:"), *str = string(key);
    void (*f)(void *, void *, void *, void *) = (void (*)(void *, void *, void *, void *))method(dict, s);
    if (!f || !str || !value)
        return 0;
    f(dict, s, value, str);
    return 1;
}
static void *pick_payload(const request *r, const photo_message *m) {
    if (!m || m->count > r->limit)
        return NULL;
    void *payload = get(g.cls(r->op == MODERN_PICK ? "NSMutableArray" : "NSMutableDictionary"),
                        r->op == MODERN_PICK ? "array" : "dictionary");
    for (unsigned i = 0; i < m->count; ++i) {
        const photo_item *it = &m->items[i];
        int movie = it->format == PHOTO_MP4;
        if (!(r->filter & (movie ? PHOTO_VIDEOS : PHOTO_IMAGES)))
            return NULL;
        char path[CONTAINER_MAX_PATH];
        int fd = photos_open_staged(g.home, ISWS_MSG_PHOTO_PICK_OPEN, r->id, it,
                                    r->op == MODERN_PICK ? NULL : path, sizeof(path));
        if (fd < 0)
            return NULL;
        fs_close(fd);
        if (r->op == MODERN_PICK) {
            void *item = modern_item(r->id, it), *s = g.sel("addObject:");
            void (*add)(void *, void *, void *) = (void (*)(void *, void *, void *))method(payload, s);
            if (!item || !add) {
                release(item);
                return NULL;
            }
            add(payload, s, item);
            release(item);
        } else {
            void *name = string(path), *url = name ? one(g.cls("NSURL"), "fileURLWithPath:", name) : NULL;
            if (!url) return NULL;
            if (!dict_set(payload, "UIImagePickerControllerMediaType",
                          string(movie ? "public.movie" : "public.image")) ||
                !dict_set(payload,
                          movie ? "UIImagePickerControllerMediaURL" : "UIImagePickerControllerImageURL", url))
                return NULL;
            if (!movie && !dict_set(payload, "UIImagePickerControllerOriginalImage",
                                    one(g.cls("UIImage"), "imageWithContentsOfFile:", name)))
                return NULL;
        }
    }
    return payload;
}
static int finish_pick(const request *r, const photo_message *m) {
    void *picker = r->object, *payload = pick_payload(r, m), *delegate = get(picker, "delegate");
    int picked = payload != NULL;
    /* UIKit holds the delegate weakly; keep it alive if it dismisses and
     * frees itself inside the callback. */
    if (delegate)
        delegate = get(delegate, "retain");
    void *presentation = get(picker, "presentationController");
    if (r->op == MODERN_PICK) {
        void *s = g.sel("_finishPickingWithResults:action:error:");
        void (*finish)(void *, void *, void *, long, void *) =
            (void (*)(void *, void *, void *, long, void *))method(picker, s);
        if (!payload)
            payload = get(g.cls("NSArray"), "array");
        if (finish)
            finish(picker, s, payload, picked ? 1 : 2, NULL);
        else {
            s = g.sel("picker:didFinishPicking:");
            void (*f)(void *, void *, void *, void *) =
                (void (*)(void *, void *, void *, void *))method(delegate, s);
            if (f)
                f(delegate, s, picker, payload);
        }
    } else if (picked) {
        void *s = g.sel("imagePickerController:didFinishPickingMediaWithInfo:");
        void (*f)(void *, void *, void *, void *) =
            (void (*)(void *, void *, void *, void *))method(delegate, s);
        if (f)
            f(delegate, s, picker, payload);
    } else {
        void *s = g.sel("imagePickerControllerDidCancel:");
        void (*f)(void *, void *, void *) = (void (*)(void *, void *, void *))method(delegate, s);
        if (f)
            f(delegate, s, picker);
    }
    /* A delegate usually dismisses itself. Touch only this still-presented
     * modal, never a new child or a replacement presented by the delegate. */
    void *parent = get(picker, "presentingViewController");
    if (parent && get(picker, "presentationController") == presentation &&
        get(parent, "presentedViewController") == picker &&
        !get(picker, "presentedViewController") && !flag(picker, "isBeingDismissed")) {
        void *s = g.sel("dismissViewControllerAnimated:completion:");
        void (*dismiss)(void *, void *, unsigned char, void *) =
            (void (*)(void *, void *, unsigned char, void *))method(picker, s);
        if (dismiss)
            dismiss(picker, s, 1, NULL);
    }
    int delivered = picked && delegate;
    release(delegate);
    return delivered;
}

static void discard_files(uint16_t type, uint64_t id, const photo_item *items, unsigned count) {
    uint64_t dev;
    char name[24];
    file_stat st;
    int outer = open_bucket(g.home, bucket(type), 0, &dev);
    if (outer < 0)
        return;
    ticket_name(id, name);
    int dir = checked_dir(outer, name, &st, dev, 0);
    if (dir >= 0) {
        for (unsigned i = 0; i < count; ++i)
            if (valid_item(items + i))
                (void)fs_unlink(dir, items[i].leaf, 0);
        fs_close(dir);
        (void)fs_unlink(outer, name, AT_REMOVEDIR);
    }
    fs_close(outer);
}
/* PhotoKit runs a performChanges completion handler on a private serial
 * queue, never synchronously in the caller's frame and never on the main
 * thread (a handler that dispatch_sync()s to main would deadlock there). */
typedef struct {
    void *block, *error;
    unsigned char ok;
} ph_completion;
static void ph_completion_run(void *context) {
    ph_completion *c = context;
    ((void (^)(unsigned char, void *))c->block)(c->ok, c->error);
    release(c->error);
    void (*block_release)(const void *) = (void (*)(const void *))g.lookup("_Block_release");
    void (*heap_free)(void *) = (void (*)(void *))g.lookup("free");
    if (block_release)
        block_release(c->block);
    if (heap_free)
        heap_free(c);
}
static void ph_complete(void *block, unsigned status) {
    if (!block)
        return;
    void *error = error_for(status);
    if (!g.lookup) {
        ((void (^)(unsigned char, void *))block)(status == PHOTO_OK, error);
        return;
    }
    void *(*block_copy)(const void *) = (void *(*)(const void *))g.lookup("_Block_copy");
    void *(*heap_alloc)(size_t) = (void *(*)(size_t))g.lookup("malloc");
    void *(*global)(long, unsigned long) = (void *(*)(long, unsigned long))g.lookup("dispatch_get_global_queue");
    void (*async)(void *, void *, void (*)(void *)) =
        (void (*)(void *, void *, void (*)(void *)))g.lookup("dispatch_async_f");
    void *queue = global ? global(0, 0) : NULL;
    ph_completion *c = block_copy && heap_alloc && async && queue && g.lookup("free") &&
                               g.lookup("_Block_release") ? heap_alloc(sizeof(*c)) : NULL;
    if (!c) {
        ((void (^)(unsigned char, void *))block)(status == PHOTO_OK, error);
        return;
    }
    c->block = block_copy(block);
    c->error = error ? get(error, "retain") : NULL;
    c->ok = status == PHOTO_OK;
    async(queue, c, ph_completion_run);
}
static void finish_save(const request *r, unsigned status) {
    void *error;
    if (r->op == PH_SAVE) {
        ph_complete(r->target, status);
        return;
    }
    error = error_for(status);
    {
        void (*f)(void *, void *, void *, void *, void *) =
            (void (*)(void *, void *, void *, void *, void *))method(r->target, r->selector);
        if (f)
            f(r->target, r->selector, r->object, error, r->context);
    }
}
static void finish(request *slot, unsigned status, const photo_message *m) {
    request r = *slot;
    *slot = (request){0}; /* callback may synchronously start another operation */
    if (r.op == MODERN_PICK || r.op == LEGACY_PICK) {
        int delivered = finish_pick(&r, status == PHOTO_OK ? m : NULL);
        if (!delivered && m && m->count)
            discard_files(ISWS_MSG_PHOTO_PICK_OPEN, r.id, m->items, m->count);
    } else {
        if (r.staged.size)
            discard_files(ISWS_MSG_MEDIA_SAVE, r.id, &r.staged, 1);
        finish_save(&r, status);
    }
    release(r.object);
    release(r.target);
}
void photos_tick(uint64_t epoch, unsigned caps, uint64_t now) {
    g.epoch = epoch;
    g.caps = caps;
    g.now = now;
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        request *r = &requests[i];
        unsigned cap = r->op <= MODERN_PICK ? ISWS_READY_FLAG_PHOTO_PICK : ISWS_READY_FLAG_MEDIA_SAVE;
        if (r->id && (epoch != r->epoch || !(caps & cap) || now - r->started >= PHOTO_TIMEOUT_MS))
            finish(r, PHOTO_UNAVAILABLE, NULL);
    }
}
void photos_receive(uint64_t epoch, uint16_t type, const uint8_t *body, size_t n) {
    if (!epoch || epoch != g.epoch || !body || n < 8)
        return;
    uint64_t id = get_le(body, 8);
    if (!id)
        return;
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        request *r = &requests[i];
        if (r->id != id || r->epoch != epoch ||
            type != (r->op <= MODERN_PICK ? ISWS_MSG_PHOTO_PICK_RESULT : ISWS_MSG_MEDIA_SAVE_RESULT))
            continue;
        photo_message m;
        if (photos_decode(type, body, n, &m))
            finish(r, m.status, &m);
        else
            finish(r, PHOTO_INVALID, NULL);
        return;
    }
}
void photos_picker_dismissed(void *picker) {
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        request *r = &requests[i];
        if (r->id && r->op <= MODERN_PICK && r->object == picker) {
            finish(r, PHOTO_CANCEL, NULL);
            return;
        }
    }
}
static int picker_filter(void *config) {
    void *filter = get(config, "filter"), *cls = g.cls("PHPickerFilter");
    if (!filter)
        return PHOTO_BOTH;
    void *images = get(cls, "imagesFilter"), *videos = get(cls, "videosFilter");
    if (images && boolean(filter, "isEqual:", images))
        return PHOTO_IMAGES;
    if (videos && boolean(filter, "isEqual:", videos))
        return PHOTO_VIDEOS;
    if (!images || !videos)
        return 0;
    void *types[2] = {images, videos}, *arr = g.cls("NSArray"), *s = g.sel("arrayWithObjects:count:");
    void *(*array)(void *, void *, void **, unsigned long) =
        (void *(*)(void *, void *, void **, unsigned long))method(arr, s);
    if (!array)
        return 0;
    for (unsigned i = 0; i < 2; ++i) {
        void *combined = one(cls, "anyFilterMatchingSubfilters:", array(arr, s, types, 2));
        if (combined && boolean(filter, "isEqual:", combined))
            return PHOTO_BOTH;
        types[0] = videos;
        types[1] = images;
    }
    return 0; /* never widen a Live Photo, depth or compound filter */
}
int photos_gallery_source(long source_type) {
    return source_type == 0 || source_type == 2;
}
int photos_suppress_remote_setup(void *picker, void *completion) {
    if (!g.lookup || !picker)
        return 0;
    if (!boolean(picker, "isKindOfClass:", g.cls("PHPickerViewController")) &&
        !(boolean(picker, "isKindOfClass:", g.cls("UIImagePickerController")) &&
          photos_gallery_source((long)number(picker, "sourceType"))))
        return 0;
    if (completion)
        ((void (^)(void))completion)();
    return 1;
}
int photos_pick(void *picker) {
    if (!g.lookup || !picker)
        return 0;
    int modern = boolean(picker, "isKindOfClass:", g.cls("PHPickerViewController"));
    if (!modern && !boolean(picker, "isKindOfClass:", g.cls("UIImagePickerController")))
        return 0;
    unsigned long limit = 1;
    int filter = 0;
    if (modern) {
        void *cfg = get(picker, "configuration");
        limit = number(cfg, "selectionLimit");
        if (cfg && !number(get(cfg, "preselectedAssetIdentifiers"), "count"))
            filter = picker_filter(cfg);
    } else {
        unsigned long src = number(picker, "sourceType");
        if (!photos_gallery_source((long)src))
            return 0;
        void *types = get(picker, "mediaTypes");
        if (!flag(picker, "allowsEditing")) {
            if (boolean(types, "containsObject:", string("public.image")))
                filter |= PHOTO_IMAGES;
            if (boolean(types, "containsObject:", string("public.movie")))
                filter |= PHOTO_VIDEOS;
        }
    }
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        if (requests[i].id && requests[i].op <= MODERN_PICK && requests[i].object == picker)
            return 1;
    enum operation op = modern ? MODERN_PICK : LEGACY_PICK;
    request *r = (filter && can_send(ISWS_READY_FLAG_PHOTO_PICK)) ? reserve(op) : NULL;
    if (!r) {
        request local = {.object = picker, .op = op};
        finish_pick(&local, NULL);
        return 1;
    }
    r->object = get(picker, "retain");
    r->filter = (unsigned)filter;
    r->limit = limit && limit < PHOTO_MAX_ITEMS ? (unsigned)limit : PHOTO_MAX_ITEMS;
    photo_message m;
    clear_message(&m);
    m.type = ISWS_MSG_PHOTO_PICK_OPEN;
    m.id = r->id;
    m.filter = (uint8_t)filter;
    m.limit = (uint8_t)r->limit;
    if (!send_message(&m) && r->id == m.id)
        finish(r, PHOTO_UNAVAILABLE, NULL);
    return 1;
}

/* A caller-supplied file URL is never sent as-is. Pin the source beneath
 * this app's home; copy into an exclusive ticket, then notify the consumer. */
static int source_fd(const char *path, int movie, photo_item *it) {
    size_t home_len = length(g.home, CONTAINER_MAX_PATH), n = length(path, CONTAINER_MAX_PATH);
    if (!home_len || n <= home_len + 1 || n == CONTAINER_MAX_PATH || path[home_len] != '/')
        return -1;
    for (size_t i = 0; i < home_len; ++i)
        if (g.home[i] != path[i])
            return -1;
    file_stat st;
    int dir = checked_dir(AT_FDCWD, g.home, &st, 0, 1);
    if (dir < 0)
        return -1;
    uint64_t dev = st.st_dev;
    size_t pos = home_len + 1;
    int result = -1;
    while (pos < n) {
        char component[256];
        size_t start = pos;
        while (pos < n && path[pos] != '/')
            ++pos;
        size_t len = pos - start;
        if (!len || len >= sizeof(component))
            break;
        copy(component, path + start, len);
        component[len] = 0;
        if (equal(component, ".") || equal(component, ".."))
            break;
        if (pos == n) {
            /* The provider sees a generated name, not guest path components. */
            const char *suffix = NULL;
            for (size_t i = 0; i < len; ++i)
                if (component[i] == '.')
                    suffix = component + i + 1;
            if (!suffix)
                break;
            if (movie && iequal(suffix, "mp4"))
                *it = (photo_item){.format = PHOTO_MP4, .leaf = "Video.mp4"};
            else if (!movie && iequal(suffix, "png"))
                *it = (photo_item){.format = PHOTO_PNG, .leaf = "Image.png"};
            else if (!movie && (iequal(suffix, "jpeg") || iequal(suffix, "jpg")))
                *it = (photo_item){.format = PHOTO_JPEG, .leaf = "Image.jpg"};
            else
                break;
            result = media_fd(dir, component, dev, &st);
            if (result >= 0)
                it->size = (uint32_t)st.st_size;
            break;
        }
        int next = checked_dir(dir, component, &st, dev, 0);
        if (next < 0)
            break;
        fs_close(dir);
        dir = next;
        ++pos;
    }
    fs_close(dir);
    return result;
}
static int stage(request *r, const photo_item *it, const uint8_t *bytes, int in) {
    int ok = stage_files(g.home, ISWS_MSG_MEDIA_SAVE, r->id, it, 1, &in, bytes);
    if (ok)
        r->staged = *it;
    return ok;
}
/* Send encoded bytes inline or through a staged ticket file. bytes must
 * stay valid until send_message() returns (the caller's autorelease pool). */
static unsigned save_bytes(request *r, photo_message *m, unsigned format, const uint8_t *bytes, unsigned long n) {
    photo_item *it = &m->items[0];
    static const char *const leaves[] = {"", "Image.jpg", "Image.png", "Video.mp4"};
    if (!bytes || !n || n > PHOTO_MAX_BYTES || format < PHOTO_JPEG || format > PHOTO_MP4 ||
        !prefix_ok(format, bytes, n, (uint32_t)n))
        return PHOTO_INVALID;
    *it = (photo_item){.format = (uint8_t)format, .size = (uint32_t)n};
    copy(it->leaf, leaves[format], length(leaves[format], PHOTO_MAX_LEAF) + 1);
    if (n <= PHOTO_INLINE_MAX) {
        m->bytes = bytes;
        m->bytes_len = n;
        return PHOTO_OK;
    }
    return stage(r, it, bytes, -1) ? PHOTO_OK : PHOTO_IO;
}
static unsigned save_image_png(request *r, photo_message *m, void *image) {
    void *(*png)(void *) = g.lookup("UIImagePNGRepresentation");
    if (!png)
        return PHOTO_UNAVAILABLE;
    void *data = image ? png(image) : NULL;
    return save_bytes(r, m, PHOTO_PNG, get(data, "bytes"), number(data, "length"));
}
/* PHAssetCreationRequest -addResourceWithType:data:options: bytes. JPEG,
 * PNG and MP4 are sent as they are; any other still image (HEIC, GIF, WebP)
 * is decoded by UIKit and saved as PNG, as the gallery takes no other format. */
static unsigned save_data(request *r, photo_message *m) {
    const uint8_t *bytes = get(r->object, "bytes");
    unsigned long n = number(r->object, "length");
    for (unsigned format = PHOTO_JPEG; format <= PHOTO_MP4; ++format)
        if (bytes && n && n <= PHOTO_MAX_BYTES && prefix_ok(format, bytes, n, (uint32_t)n))
            return save_bytes(r, m, format, bytes, n);
    void *image = one(g.cls("UIImage"), "imageWithData:", r->object);
    return image ? save_image_png(r, m, image) : PHOTO_INVALID;
}
static int bridged_image_suffix(const char *path) {
    const char *dot = NULL;
    for (const char *p = path; p && *p; ++p)
        if (*p == '.')
            dot = p + 1;
        else if (*p == '/')
            dot = NULL;
    return dot && (iequal(dot, "jpg") || iequal(dot, "jpeg") || iequal(dot, "png"));
}
static unsigned prepare_save(request *r, unsigned source, photo_message *m) {
    photo_item *it = &m->items[0];
    if (!r->object)
        return PHOTO_INVALID;
    if (source == PHOTO_FROM_IMAGE)
        return save_image_png(r, m, r->object);
    if (source == PHOTO_FROM_DATA)
        return save_data(r, m);
    void *path = r->object;
    if (r->op == PH_SAVE) {
        if (!flag(r->object, "isFileURL"))
            return PHOTO_INVALID;
        path = get(r->object, "path");
    }
    /* A Foundation path containing an embedded NUL must not be silently
     * truncated to a different source. Check the original UTF-8 bytes. */
    const char *utf8 = get(path, "UTF8String");
    void *s = g.sel("lengthOfBytesUsingEncoding:");
    unsigned long (*len)(void *, void *, unsigned long) =
        (unsigned long (*)(void *, void *, unsigned long))method(path, s);
    if (!utf8 || !len || length(utf8, CONTAINER_MAX_PATH) != len(path, s, 4))
        return PHOTO_INVALID;
    const char *text = get(path, "fileSystemRepresentation");
    /* An image file in a format the gallery bridge does not carry (HEIC,
     * GIF, WebP): decode it with UIKit and save the pixels as PNG. */
    if (source == PHOTO_FROM_IMAGE_URL && text && !bridged_image_suffix(text))
        return save_image_png(r, m, one(g.cls("UIImage"), "imageWithContentsOfFile:", path));
    int fd = source_fd(text, source == PHOTO_FROM_VIDEO_URL, it);
    if (fd < 0)
        return PHOTO_INVALID;
    int ok = stage(r, it, NULL, fd);
    fs_close(fd);
    return ok ? PHOTO_OK : PHOTO_IO;
}
static void start_save(enum operation op, unsigned source, void *object, void *target, void *selector,
                       void *context) {
    request *r = can_send(ISWS_READY_FLAG_MEDIA_SAVE) ? reserve(op) : NULL;
    if (!r) {
        request local = {
            .op = op, .object = object, .target = target, .selector = selector, .context = context};
        finish_save(&local, PHOTO_UNAVAILABLE);
        return;
    }
    r->object = get(object, "retain");
    r->target = get(target, op == PH_SAVE ? "copy" : "retain");
    r->selector = selector;
    r->context = context;
    photo_message m;
    clear_message(&m);
    m.id = r->id;
    m.type = ISWS_MSG_MEDIA_SAVE;
    m.count = 1;
    unsigned status = prepare_save(r, source, &m);
    if (status == PHOTO_OK && !send_message(&m))
        status = PHOTO_UNAVAILABLE;
    if (status != PHOTO_OK && r->id == m.id)
        finish(r, status, NULL);
}
void photos_write_image(void *image, void *target, void *selector, void *context) {
    start_save(UI_SAVE, PHOTO_FROM_IMAGE, image, target, selector, context);
}
void photos_save_video(void *path, void *target, void *selector, void *context) {
    start_save(UI_SAVE, PHOTO_FROM_VIDEO_URL, path, target, selector, context);
}
long photos_authorization_status(long access_level);
/* Same answer for +authorizationStatus(ForAccessLevel:) and the request
 * handler: 3 (Authorized) for add-only with a live peer, else 2 (Denied). */
long photos_authorization_status(long access_level) {
    return access_level == 1 && can_send(ISWS_READY_FLAG_MEDIA_SAVE) ? 3 : 2;
}
/* Native permission prompt (tcc_hooks.c). Host tests keep the headless
 * answer unless they define the prompt functions themselves. */
#ifdef PHOTOS_HOST_TEST
extern int tcc_prompt_dialogs_enabled(void) __attribute__((weak));
extern int tcc_prompt_stored_choice(int kind) __attribute__((weak));
extern int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx) __attribute__((weak));
#define PHOTOS_PROMPT_LINKED() (tcc_prompt_dialogs_enabled && tcc_prompt_stored_choice && tcc_prompt_user_async)
#else
#define PHOTOS_PROMPT_LINKED() 1
#endif
static int photos_prompt_enabled(void) {
    return PHOTOS_PROMPT_LINKED() && tcc_prompt_dialogs_enabled();
}
/* Status as seen by the app: NotDetermined (0) until the user answered
 * the alert, Denied after Don't Allow, the honest bridge answer after
 * Allow. Without interactive prompts this is photos_authorization_status. */
static long photos_effective_status(long access_level) {
    if (photos_prompt_enabled()) {
        int c = tcc_prompt_stored_choice(TCC_PROMPT_PHOTOS);
        if (c == TCC_CHOICE_UNKNOWN)
            return 0;
        if (c == TCC_CHOICE_DENY)
            return 2;
    }
    return photos_authorization_status(access_level);
}
static void auth_finish(void *handler, long status) {
    void (*block_release)(const void *) = g.lookup ? (void (*)(const void *))g.lookup("_Block_release") : NULL;
    ((void (^)(long))handler)(status);
    if (block_release)
        block_release(handler);
}
static void auth_denied_async(void *handler) {
    auth_finish(handler, 2);
}
static void auth_authorized_async(void *handler) {
    auth_finish(handler, 3);
}
/* ctx is the copied handler; bit 0 marks the add-only access level. */
static void photos_prompt_done(void *ctx, int choice) {
    long level = ((uintptr_t)ctx & 1u) ? 1 : 2;
    void *handler = (void *)((uintptr_t)ctx & ~(uintptr_t)1);
    auth_finish(handler, choice == TCC_CHOICE_DENY ? 2 : photos_authorization_status(level));
}
/* iOS calls the handler asynchronously; never run it in the caller's frame
 * when libdispatch is available. */
void photos_request_authorization(long access_level, void *handler) {
    if (!handler)
        return;
    long status = photos_effective_status(access_level);
    void *(*block_copy)(const void *) = g.lookup ? (void *(*)(const void *))g.lookup("_Block_copy") : NULL;
    if (status == 0) {
        void (*block_release)(const void *) =
            g.lookup ? (void (*)(const void *))g.lookup("_Block_release") : NULL;
        void *copied = block_copy ? block_copy(handler) : NULL;
        if (copied && ((uintptr_t)copied & 1u) == 0 &&
            tcc_prompt_user_async(TCC_PROMPT_PHOTOS, photos_prompt_done,
                                  (void *)((uintptr_t)copied | (access_level == 1 ? 1u : 0u))) == 0)
            return;
        if (copied && block_release)
            block_release(copied);
        status = photos_authorization_status(access_level);
    }
    void (*async)(void *, void *, void (*)(void *)) =
        g.lookup ? (void (*)(void *, void *, void (*)(void *)))g.lookup("dispatch_async_f") : NULL;
    void *queue = g.lookup_data ? g.lookup_data("_dispatch_main_q") : NULL;
    if (block_copy && async && queue) {
        void *copied = block_copy(handler);
        if (copied) {
            async(queue, copied, status == 3 ? auth_authorized_async : auth_denied_async);
            return;
        }
    }
    ((void (^)(long))handler)(status);
}

/* Collect a single create-only transaction before sending anything. A second
 * creation or an unsupported mutation on its handle fails the entire batch,
 * avoiding an irreversible first insert followed by an error for the second
 * operation. Metadata setters (date, location, favorite, hidden) and album
 * requests are accepted and ignored: the Android gallery has no albums or
 * asset metadata to write, and the media itself is still saved. */
typedef struct {
    unsigned source;
    int failed, aux;
    void *object, *handle;
} change_set;
static change_set *collecting;
static void *handle_class, *noop_class;
static void *no_placeholder(void *self, void *cmd) {
    (void)self;
    (void)cmd;
    return NULL;
}
static void *handle_signature(void *self, void *cmd, void *sel) {
    (void)self;
    (void)cmd;
    void *sig = one(g.cls("PHAssetCreationRequest"), "instanceMethodSignatureForSelector:", sel);
    return sig ? sig : one(g.cls("PHAssetChangeRequest"), "instanceMethodSignatureForSelector:", sel);
}
static void zero_return(void *invocation) {
    /* Public change-request properties return void, objects or scalar
     * values. Supply a neutral value for reads of unsupported properties. */
    unsigned long n = number(get(invocation, "methodSignature"), "methodReturnLength");
    uint8_t zero[64] = {0};
    if (n && n <= sizeof(zero)) {
        void *s = g.sel("setReturnValue:");
        void (*set)(void *, void *, void *) = (void (*)(void *, void *, void *))method(invocation, s);
        if (set)
            set(invocation, s, zero);
    }
}
static void handle_invocation(void *self, void *cmd, void *invocation) {
    (void)cmd;
    if (collecting && collecting->handle == self)
        collecting->failed = 1;
    zero_return(invocation);
}
static void ignore_object(void *self, void *cmd, void *value) {
    (void)self;
    (void)cmd;
    (void)value;
}
static void ignore_flag(void *self, void *cmd, unsigned char value) {
    (void)self;
    (void)cmd;
    (void)value;
}
/* PHAssetResourceType: 1 photo, 2 video, 4 alternate photo, 5 full-size
 * photo, 6 full-size video. Paired (Live Photo) video, audio and adjustment
 * data have no gallery counterpart; the still or movie resource is kept. */
static void add_resource(void *self, long type, void *data, void *url) {
    if (!collecting || collecting->handle != self || collecting->source != PHOTO_FROM_RESOURCES)
        return;
    int photo = type == 1 || type == 4 || type == 5, video = type == 2 || type == 6;
    if ((!photo && !video) || collecting->object)
        return;
    if (data) {
        collecting->object = get(data, "retain");
        collecting->source = PHOTO_FROM_DATA;
    } else if (url) {
        collecting->object = get(url, "retain");
        collecting->source = photo ? PHOTO_FROM_IMAGE_URL : PHOTO_FROM_VIDEO_URL;
    } else
        collecting->failed = 1;
}
static void add_resource_data(void *self, void *cmd, long type, void *data, void *options) {
    (void)cmd;
    (void)options;
    add_resource(self, type, data, NULL);
}
static void add_resource_url(void *self, void *cmd, long type, void *url, void *options) {
    (void)cmd;
    (void)options;
    add_resource(self, type, NULL, url);
}
static void *noop_signature(void *self, void *cmd, void *sel) {
    (void)self;
    (void)cmd;
    static const char *const owners[] = {"PHAssetCollectionChangeRequest", "PHAssetChangeRequest",
                                         "PHCollectionListChangeRequest"};
    for (unsigned i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
        void *sig = one(g.cls(owners[i]), "instanceMethodSignatureForSelector:", sel);
        if (sig)
            return sig;
    }
    void *cls = g.cls("NSMethodSignature"), *s = g.sel("signatureWithObjCTypes:");
    void *(*f)(void *, void *, const char *) = (void *(*)(void *, void *, const char *))method(cls, s);
    return f ? f(cls, s, "v@:") : NULL;
}
static void noop_invocation(void *self, void *cmd, void *invocation) {
    (void)self;
    (void)cmd;
    zero_return(invocation);
}
static void *make_class(const char *name, int creation) {
    if (!g.new_class || !g.add_method || !g.register_class || !g.dispose_class)
        return NULL;
    void *cls = g.new_class(g.cls("NSObject"), name, 0);
    if (!cls)
        return NULL;
    int ok = creation
                 ? g.add_method(cls, g.sel("placeholderForCreatedAsset"), (imp_t)no_placeholder, "@@:") &&
                       g.add_method(cls, g.sel("methodSignatureForSelector:"), (imp_t)handle_signature, "@@::") &&
                       g.add_method(cls, g.sel("forwardInvocation:"), (imp_t)handle_invocation, "v@:@") &&
                       g.add_method(cls, g.sel("addResourceWithType:data:options:"), (imp_t)add_resource_data,
                                    "v@:q@@") &&
                       g.add_method(cls, g.sel("addResourceWithType:fileURL:options:"), (imp_t)add_resource_url,
                                    "v@:q@@") &&
                       g.add_method(cls, g.sel("setCreationDate:"), (imp_t)ignore_object, "v@:@") &&
                       g.add_method(cls, g.sel("setLocation:"), (imp_t)ignore_object, "v@:@") &&
                       g.add_method(cls, g.sel("setFavorite:"), (imp_t)ignore_flag, "v@:B") &&
                       g.add_method(cls, g.sel("setHidden:"), (imp_t)ignore_flag, "v@:B")
                 : g.add_method(cls, g.sel("placeholderForCreatedAssetCollection"), (imp_t)no_placeholder,
                                "@@:") &&
                       g.add_method(cls, g.sel("methodSignatureForSelector:"), (imp_t)noop_signature, "@@::") &&
                       g.add_method(cls, g.sel("forwardInvocation:"), (imp_t)noop_invocation, "v@:@");
    if (!ok) {
        g.dispose_class(cls);
        return NULL;
    }
    g.register_class(cls);
    return cls;
}
static void *change_handle(void) {
    if (!handle_class)
        handle_class = make_class("IOSWineMediaCreationRequest", 1);
    return handle_class ? get(handle_class, "new") : NULL;
}
void *photos_creation_request(unsigned source, void *object) {
    if (!collecting)
        return NULL;
    if (collecting->handle || source > PHOTO_FROM_RESOURCES || (source != PHOTO_FROM_RESOURCES && !object)) {
        collecting->failed = 1;
        return NULL;
    }
    collecting->source = source;
    collecting->object = object ? get(object, "retain") : NULL;
    collecting->handle = change_handle();
    if (!collecting->handle)
        collecting->failed = 1;
    return collecting->handle; /* borrowed; collector owns through changes() */
}
/* Album, existing-asset and delete requests: no gallery counterpart. Inside
 * a change block they return an inert request object (+0) instead of
 * raising for a missing photo library client. */
void *photos_auxiliary_request(void) {
    if (!collecting)
        return NULL;
    collecting->aux = 1;
    if (!noop_class)
        noop_class = make_class("IOSWinePhotosNoOpRequest", 0);
    return noop_class ? get(get(noop_class, "new"), "autorelease") : NULL;
}
/* Run the changes block and decide. Returns PHOTO_OK with *set holding the
 * media to save, PHOTO_CANCEL for a valid batch with nothing to save
 * (album or metadata only), or an error status. */
static unsigned collect_changes(void *changes, change_set *set) {
    *set = (change_set){0};
    if (!changes || collecting)
        return PHOTO_INVALID;
    if (!can_send(ISWS_READY_FLAG_MEDIA_SAVE))
        return PHOTO_UNAVAILABLE;
    collecting = set;
    ((void (^)(void))changes)();
    collecting = NULL;
    if (set->failed || (set->handle && !set->object))
        return PHOTO_INVALID;
    if (!set->object)
        return set->aux ? PHOTO_CANCEL : PHOTO_INVALID;
    return PHOTO_OK;
}
static void end_changes(change_set *set) {
    /* A creation factory returns a +0 object valid through the caller's
     * autorelease pool, including code after the changes block has returned. */
    if (set->handle)
        (void)get(set->handle, "autorelease");
    release(set->object);
}
void photos_perform_changes(void *changes, void *completion) {
    change_set set;
    unsigned status = collect_changes(changes, &set);
    if (status == PHOTO_OK)
        start_save(PH_SAVE, set.source, set.object, completion, NULL, NULL);
    else {
        request local = {.op = PH_SAVE, .target = completion};
        finish_save(&local, status == PHOTO_CANCEL ? PHOTO_OK : status);
    }
    end_changes(&set);
}
/* -performChangesAndWait:error: blocks until the save is committed. The
 * gallery answers asynchronously on this (main) thread, so the call returns
 * once the media is handed to the gallery; a refused hand-off is an error. */
int photos_perform_changes_and_wait(void *changes, void **error) {
    change_set set;
    unsigned status = collect_changes(changes, &set);
    if (status == PHOTO_OK) {
        request *r = reserve(PH_SAVE);
        if (!r)
            status = PHOTO_UNAVAILABLE;
        else {
            photo_message m;
            clear_message(&m);
            r->object = get(set.object, "retain");
            m.id = r->id;
            m.type = ISWS_MSG_MEDIA_SAVE;
            m.count = 1;
            status = prepare_save(r, set.source, &m);
            if (status == PHOTO_OK && !send_message(&m))
                status = PHOTO_UNAVAILABLE;
            if (status != PHOTO_OK && r->id == m.id)
                finish(r, status, NULL); /* no target: nothing is called */
        }
    } else if (status == PHOTO_CANCEL)
        status = PHOTO_OK;
    end_changes(&set);
    if (error)
        *error = error_for(status);
    return status == PHOTO_OK;
}
static void authorize_hook(void *self, void *cmd, long level, void *handler) {
    (void)self;
    (void)cmd;
    photos_request_authorization(level, handler);
}
static void legacy_authorize_hook(void *self, void *cmd, void *handler) {
    (void)self;
    (void)cmd;
    photos_request_authorization(2, handler);
}
static long status_hook(void *self, void *cmd) {
    (void)self;
    (void)cmd;
    return photos_effective_status(2);
}
static long status_level_hook(void *self, void *cmd, long level) {
    (void)self;
    (void)cmd;
    return photos_effective_status(level);
}
static void changes_hook(void *self, void *cmd, void *changes, void *completion) {
    (void)self;
    (void)cmd;
    photos_perform_changes(changes, completion);
}
static unsigned char changes_wait_hook(void *self, void *cmd, void *changes, void **error) {
    (void)self;
    (void)cmd;
    return (unsigned char)photos_perform_changes_and_wait(changes, error);
}
static void *creation_empty_hook(void *self, void *cmd) {
    (void)self;
    (void)cmd;
    return photos_creation_request(PHOTO_FROM_RESOURCES, NULL);
}
static void *auxiliary_hook(void *self, void *cmd, void *arg) {
    (void)self;
    (void)cmd;
    (void)arg;
    return photos_auxiliary_request();
}
static void *auxiliary_hook2(void *self, void *cmd, void *arg, void *arg2) {
    (void)self;
    (void)cmd;
    (void)arg;
    (void)arg2;
    return photos_auxiliary_request();
}
static void auxiliary_delete_hook(void *self, void *cmd, void *items) {
    (void)self;
    (void)cmd;
    (void)items;
    (void)photos_auxiliary_request();
}
static void *creation_hook(void *self, void *cmd, void *object) {
    (void)self;
    if (cmd == g.sel("creationRequestForAssetFromImage:"))
        return photos_creation_request(PHOTO_FROM_IMAGE, object);
    if (cmd == g.sel("creationRequestForAssetFromImageAtFileURL:"))
        return photos_creation_request(PHOTO_FROM_IMAGE_URL, object);
    return photos_creation_request(PHOTO_FROM_VIDEO_URL, object);
}
photos_hook_fn photos_save_hook(const char *class_name, int class_method, const char *entry) {
    if (!g.lookup)
        return NULL;
    if (!class_name) {
        if (equal(entry, "UIImageWriteToSavedPhotosAlbum"))
            return (photos_hook_fn)photos_write_image;
        if (equal(entry, "UISaveVideoAtPathToSavedPhotosAlbum"))
            return (photos_hook_fn)photos_save_video;
    } else if (equal(class_name, "PHPhotoLibrary")) {
        if (class_method && equal(entry, "requestAuthorizationForAccessLevel:handler:"))
            return (photos_hook_fn)authorize_hook;
        if (class_method && equal(entry, "requestAuthorization:"))
            return (photos_hook_fn)legacy_authorize_hook;
        if (class_method && equal(entry, "authorizationStatus"))
            return (photos_hook_fn)status_hook;
        if (class_method && equal(entry, "authorizationStatusForAccessLevel:"))
            return (photos_hook_fn)status_level_hook;
        if (!class_method && equal(entry, "performChanges:completionHandler:"))
            return (photos_hook_fn)changes_hook;
        if (!class_method && equal(entry, "performChangesAndWait:error:"))
            return (photos_hook_fn)changes_wait_hook;
    } else if (!class_method) {
        return NULL;
    } else if (equal(class_name, "PHAssetChangeRequest") || equal(class_name, "PHAssetCreationRequest")) {
        /* PHAssetCreationRequest overrides the three factories (23G90
         * Photos +[PHAssetCreationRequest creationRequestForAssetFromImage:]
         * raised for the missing library client: Reddit "download image"). */
        if (equal(entry, "creationRequestForAssetFromImage:") ||
            equal(entry, "creationRequestForAssetFromImageAtFileURL:") ||
            equal(entry, "creationRequestForAssetFromVideoAtFileURL:"))
            return (photos_hook_fn)creation_hook;
        if (equal(class_name, "PHAssetCreationRequest") && equal(entry, "creationRequestForAsset"))
            return (photos_hook_fn)creation_empty_hook;
        if (equal(entry, "changeRequestForAsset:"))
            return (photos_hook_fn)auxiliary_hook;
        if (equal(entry, "deleteAssets:"))
            return (photos_hook_fn)auxiliary_delete_hook;
    } else if (equal(class_name, "PHAssetCollectionChangeRequest") ||
               equal(class_name, "PHCollectionListChangeRequest")) {
        if (equal(entry, "creationRequestForAssetCollectionWithTitle:") ||
            equal(entry, "creationRequestForCollectionListWithTitle:") ||
            equal(entry, "changeRequestForAssetCollection:") || equal(entry, "changeRequestForCollectionList:"))
            return (photos_hook_fn)auxiliary_hook;
        if (equal(entry, "changeRequestForAssetCollection:assets:") ||
            equal(entry, "changeRequestForCollectionList:childCollections:"))
            return (photos_hook_fn)auxiliary_hook2;
        if (equal(entry, "deleteAssetCollections:") || equal(entry, "deleteCollectionLists:"))
            return (photos_hook_fn)auxiliary_delete_hook;
    }
    return NULL;
}
#endif /* !PHOTOS_STAGING_ONLY */
#endif /* !PHOTOS_WIRE_ONLY */
