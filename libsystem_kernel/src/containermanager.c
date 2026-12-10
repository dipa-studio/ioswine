/*
 * containermanager.c: in-process fake containermanagerd XPC service for ioswine.
 *
 * Answers libsystem_containermanager.dylib XPC requests on:
 *   - com.apple.containermanagerd
 *   - com.apple.containermanagerd.system
 *
 * Style: freestanding C, no libc, no heap allocation, no static function-pointer
 * tables. Uses private raw Linux syscalls (SYS_openat / SYS_mkdirat / SYS_close /
 * SYS_getuid / SYS_write) and never calls guest BSD file descriptors because
 * svchost handlers execute under ipc_lock.
 *
 * No em dashes are used in this file.
 */
#include "containermanager.h"
#include "container.h"
#include "lsd.h"
#include "linux.h"

#if !defined(__APPLE__)
#pragma weak lsd_csops_self
#endif

extern int g_ipc_trace;

/* Private Linux openat flags (arch-specific on Linux: arm64 vs x86_64 host). */
#if defined(__aarch64__)
#define CM_O_DIRECTORY 040000
#define CM_O_NOFOLLOW  0100000
#else
#define CM_O_DIRECTORY 0200000
#define CM_O_NOFOLLOW  0400000
#endif
#define CM_O_CLOEXEC   02000000
#define CM_O_PATH      010000000

/* Linux errno values (negated syscall return values). */
#define CM_LINUX_ENOENT  2
#define CM_LINUX_EACCES  13
#define CM_LINUX_EEXIST  17
#define CM_LINUX_ENOTDIR 20
#define CM_LINUX_EINVAL  22
#define CM_LINUX_ELOOP   40
#define CM_LINUX_ENOTSUP 45

/* Relative path prefixes inside container_home() for isolated shared roots. */
#define CM_DIR_LIBRARY           "Library"
#define CM_DIR_SHARED_RESOURCES  "SharedResources"
#define CM_DIR_APP_GROUPS        "AppGroups"
#define CM_DIR_SYSTEM_GROUPS     "SystemGroups"
#define CM_DIR_SYSTEM_CONTAINERS "SystemContainers"
#define CM_DIR_CACHES            "Caches"
#define CM_DIR_PREFERENCES       "Preferences"
#define CM_DIR_APP_SUPPORT       "Application Support"
#define CM_DIR_TMP               "tmp"

/* Frozenset / string ROM wire limits (must comfortably fit SVCHOST_MAX_REPLY_BODY). */
#define CM_FROZENSET_CAP 896u
#define CM_ENT_BUF_CAP   16384u
#define CM_MAX_ENT_GROUPS 16u

static uint8_t g_cm_ent_buf[CM_ENT_BUF_CAP];

/* ------------------------------------------------------------------ */
/* Freestanding helpers.                                               */
/* ------------------------------------------------------------------ */

static size_t cm_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n] != '\0') n++;
    return n;
}

static int cm_strcmp(const char *a, const char *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && (*a == *b)) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void cm_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void cm_memset(void *dst, int val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)val;
}

static void cm_put_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void cm_put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void cm_put_u64le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
    }
}

/* ------------------------------------------------------------------ */
/* Tracing (gated on IOSWINE_CONTAINERMANAGER_TRACE=1 or g_ipc_trace). */
/* ------------------------------------------------------------------ */

static int cm_trace_enabled(void) {
    if (g_ipc_trace) return 1;
    const char *v = lsk_getenv(CM_ENV_TRACE);
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

static void cm_buf_str(char *buf, size_t cap, size_t *pos, const char *s) {
    if (!s) s = "(null)";
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
}

static void cm_buf_u64(char *buf, size_t cap, size_t *pos, uint64_t v) {
    char tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
}

static void cm_trace_log(uint64_t cmd, uint64_t cls, const char *id,
                         const char *result) {
    if (!cm_trace_enabled()) return;
    char line[512];
    size_t pos = 0;
    cm_buf_str(line, sizeof(line), &pos, "[containermanager] cmd=");
    cm_buf_u64(line, sizeof(line), &pos, cmd);
    cm_buf_str(line, sizeof(line), &pos, " class=");
    cm_buf_u64(line, sizeof(line), &pos, cls);
    if (id && id[0]) {
        cm_buf_str(line, sizeof(line), &pos, " id=");
        cm_buf_str(line, sizeof(line), &pos, id);
    }
    cm_buf_str(line, sizeof(line), &pos, " -> ");
    cm_buf_str(line, sizeof(line), &pos, result ? result : "ok");
    if (pos < sizeof(line)) line[pos++] = '\n';
    (void)sys_write(2, line, pos);
}

/* ------------------------------------------------------------------ */
/* Identifier validation and deterministic UUID derivation.            */
/* ------------------------------------------------------------------ */

static int cm_is_ident_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '-' || c == '_';
}

int containermanager_valid_identifier(const char *id) {
    size_t i = 0;
    if (!id || id[0] == '\0') return 0;
    /* Reject leading '.' (blocks ".", "..", dotfiles) and leading '-'. */
    if (id[0] == '.' || id[0] == '-') return 0;
    while (id[i] != '\0') {
        if (i + 1 >= CM_MAX_IDENT) return 0;
        unsigned char c = (unsigned char)id[i];
        if (!cm_is_ident_char(c)) return 0;
        if (c == '.' && id[i + 1] == '.') return 0;
        i++;
    }
    /* Reject trailing '.'. */
    if (id[i - 1] == '.') return 0;
    return 1;
}

/* Deterministic RFC 4122 UUIDv5-shaped 16-byte UUID from (class, id).
 * Always non-null because the version (0x5x) and variant (0x8x..0xbf)
 * bits are always non-zero. */
static void cm_derive_uuid(uint64_t container_class, const char *id,
                           uint8_t out[16]) {
    uint64_t h1 = 0xcbf29ce484222325ULL ^ (container_class * 0x9e3779b97f4a7c15ULL);
    uint64_t h2 = 0x84222325cbf29ce4ULL ^ ((container_class + 17ULL) * 0xbf58476d1ce4e5b9ULL);
    if (id) {
        for (size_t i = 0; id[i] != '\0'; i++) {
            uint64_t b = (uint64_t)(unsigned char)id[i];
            h1 ^= b;
            h1 *= 0x100000001b3ULL;
            h2 ^= b + (uint64_t)(i * 31u);
            h2 *= 0x94d049bb133111ebULL;
            h2 ^= (h2 >> 29);
        }
    }
    h1 ^= (h1 >> 33);
    h1 *= 0xff51afd7ed558ccdULL;
    h1 ^= (h1 >> 33);
    h2 ^= (h2 >> 30);
    h2 *= 0xc4ceb9fe1a85ec53ULL;
    h2 ^= (h2 >> 31);

    cm_put_u64le(out, h1);
    cm_put_u64le(out + 8, h2);
    /* Set RFC 4122 version 5 and variant 10xx (guarantees !uuid_is_null). */
    out[6] = (uint8_t)((out[6] & 0x0fu) | 0x50u);
    out[8] = (uint8_t)((out[8] & 0x3fu) | 0x80u);
}

static const char *cm_basename(const char *path) {
    if (!path || path[0] == '\0') return "container";
    const char *last = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' && p[1] != '\0') last = p + 1;
    }
    return (last[0] != '\0' && last[0] != '/') ? last : "container";
}

static int cm_valid_root(const char *path) {
    const char *p = path;
    int has_component = 0;
    if (*p != '/') return 0;
    while (*p != '\0') {
        while (*p == '/') p++;
        if (*p == '\0') break;
        const char *q = p;
        while (*q != '/' && *q != '\0') q++;
        if ((size_t)(q - p) == 2 && p[0] == '.' && p[1] == '.') return 0;
        if (q - p != 1 || p[0] != '.') has_component = 1;
        p = q;
    }
    return has_component;
}

static uint32_t cm_current_uid(void) {
    long u = sys0(SYS_getuid);
    if (u < 0) return CONTAINER_UID_MOBILE;
    return (uint32_t)u;
}

/* ------------------------------------------------------------------ */
/* Private raw-syscall directory helpers (O_NOFOLLOW, no guest fds).   */
/* ------------------------------------------------------------------ */

static int cm_open_dir_nofollow(int dirfd, const char *name) {
    /* Directory fds are only anchors for *at calls. Android ancestors
     * such as /data may be searchable without being readable. */
    return (int)sys4(SYS_openat, dirfd, name,
                     CM_O_PATH | CM_O_DIRECTORY | CM_O_NOFOLLOW | CM_O_CLOEXEC,
                     0);
}

static void cm_close_fd(int fd) {
    if (fd >= 0) (void)sys1(SYS_close, fd);
}

/* Step into child directory `name` under `parent`. When `create` is non-zero,
 * creates it first with mode 0700 (ignoring EEXIST). Always opens with
 * O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC so symlinks are rejected (-ELOOP).
 * Sets *existed_out (if non-NULL) to 1 if it already existed, 0 if created. */
static int cm_step_dir(int parent, const char *name, int create,
                       int *existed_out) {
    int existed = 1;
    if (create) {
        long mrc = sys3(SYS_mkdirat, parent, name, 0700);
        if (mrc == 0) {
            existed = 0;
        } else if (mrc == -CM_LINUX_EEXIST) {
            existed = 1;
        } else {
            return (int)mrc;
        }
    }
    int fd = cm_open_dir_nofollow(parent, name);
    if (fd < 0) return fd;
    if (existed_out) *existed_out = existed;
    return fd;
}

/* O_NOFOLLOW applies only to the last component passed to openat. Hold
 * each parent while opening the next one, including launcher-set roots. */
static int cm_open_root(const char *path, int create_leaf, int *existed) {
    char copy[CONTAINER_MAX_PATH];
    size_t len = cm_strlen(path);
    if (len < 2 || len >= sizeof(copy) || !cm_valid_root(path))
        return -CM_LINUX_EINVAL;
    cm_memcpy(copy, path, len + 1);
    int fd = cm_open_dir_nofollow(AT_FDCWD, "/");
    char *p = copy + 1;
    while (fd >= 0 && *p) {
        char *name = p;
        while (*p && *p != '/') ++p;
        while (*p == '/') *p++ = '\0';
        if (!*name) continue;
        int next = cm_step_dir(fd, name, create_leaf && !*p, existed);
        cm_close_fd(fd);
        fd = next;
    }
    return fd;
}

/* Best-effort creation of standard subdirectories inside an app/system group
 * container root fd. Every step uses O_NOFOLLOW so symlinks are never followed. */
static void cm_seed_group_subdirs(int root_fd) {
    int tmp_fd = cm_step_dir(root_fd, CM_DIR_TMP, 1, NULL);
    cm_close_fd(tmp_fd);

    int lib_fd = cm_step_dir(root_fd, CM_DIR_LIBRARY, 1, NULL);
    if (lib_fd < 0) return;

    static const char *const subdirs[] = {
        CM_DIR_CACHES,
        CM_DIR_PREFERENCES,
        CM_DIR_APP_SUPPORT
    };
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        int sfd = cm_step_dir(lib_fd, subdirs[i], 1, NULL);
        cm_close_fd(sfd);
    }
    cm_close_fd(lib_fd);
}

/* ------------------------------------------------------------------ */
/* Signed entitlements reader for com.apple.security.application-groups */
/* ------------------------------------------------------------------ */

static void cm_xml_skip_misc(const uint8_t **pp, const uint8_t *end) {
    const uint8_t *p = *pp;
    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
        if (end - p >= 4 && p[0] == '<' && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            p += 4;
            while (end - p >= 3 && !(p[0] == '-' && p[1] == '-' && p[2] == '>')) ++p;
            p = (end - p >= 3) ? p + 3 : end;
            continue;
        }
        if (end - p >= 2 && p[0] == '<' && (p[1] == '?' || p[1] == '!')) {
            p += 2;
            while (p < end && *p != '>') ++p;
            if (p < end) ++p;
            continue;
        }
        break;
    }
    *pp = p;
}

static int cm_xml_next_tag(const uint8_t **pp, const uint8_t *end,
                           char *name, size_t cap, int *is_close, int *self_close) {
    const uint8_t *p = *pp;
    *is_close = 0;
    *self_close = 0;
    if (p >= end || *p != '<') return 0;
    ++p;
    if (p < end && *p == '/') { *is_close = 1; ++p; }
    size_t n = 0;
    while (p < end && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                       (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == ':')) {
        if (n + 1 < cap) name[n++] = (char)*p;
        ++p;
    }
    if (!n) return 0;
    name[n] = '\0';
    while (p < end && *p != '>') {
        if (*p == '"' || *p == '\'') {
            uint8_t q = *p++;
            while (p < end && *p != q) ++p;
            if (p < end) ++p;
            continue;
        }
        if (*p == '/' && p + 1 < end && p[1] == '>') {
            *self_close = 1;
            *pp = p + 2;
            return 1;
        }
        ++p;
    }
    if (p >= end) return 0;
    *pp = p + 1;
    return 1;
}

static int cm_xml_read_text(const uint8_t **pp, const uint8_t *end,
                            const char *expected_close, char *out, size_t cap) {
    const uint8_t *p = *pp;
    size_t n = 0;
    int overflow = 0;
    while (p < end && *p != '<') {
        uint8_t c = *p++;
        if (n + 1 < cap) out[n++] = (char)c;
        else overflow = 1;
    }
    out[n] = '\0';
    char close_name[16];
    int is_close = 0, self_close = 0;
    if (!cm_xml_next_tag(&p, end, close_name, sizeof(close_name), &is_close, &self_close) ||
        !is_close || cm_strcmp(close_name, expected_close) != 0) return 0;
    *pp = p;
    return overflow ? 0 : 1;
}

/* Extract validated, deduplicated com.apple.security.application-groups IDs
 * from the process's signed XML entitlements blob. Returns count (0..max_out). */
static uint32_t cm_entitled_app_groups(char out[][CM_MAX_IDENT], uint32_t max_out) {
#if !defined(__APPLE__)
    if (!lsd_csops_self) return 0;
#endif
    int err = 0;
    if (!lsd_csops_self(0, CS_OPS_ENTITLEMENTS_BLOB, g_cm_ent_buf, sizeof(g_cm_ent_buf),
                        NULL, &err) || err != 0) {
        return 0;
    }
    uint32_t magic = ((uint32_t)g_cm_ent_buf[0] << 24) | ((uint32_t)g_cm_ent_buf[1] << 16) |
                     ((uint32_t)g_cm_ent_buf[2] << 8) | g_cm_ent_buf[3];
    uint32_t blen = ((uint32_t)g_cm_ent_buf[4] << 24) | ((uint32_t)g_cm_ent_buf[5] << 16) |
                    ((uint32_t)g_cm_ent_buf[6] << 8) | g_cm_ent_buf[7];
    if (magic != CS_MAGIC_ENTITLEMENTS || blen <= 8u || blen > sizeof(g_cm_ent_buf)) return 0;

    const uint8_t *p = g_cm_ent_buf + 8;
    const uint8_t *end = g_cm_ent_buf + blen;
    if (end - p >= 3 && p[0] == 0xef && p[1] == 0xbb && p[2] == 0xbf) p += 3;

    uint32_t count = 0;
    unsigned dict_depth = 0;
    while (p < end && count < max_out) {
        cm_xml_skip_misc(&p, end);
        if (p >= end) break;
        if (*p != '<') { while (p < end && *p != '<') ++p; continue; }
        char tag[24];
        int is_close = 0, self_close = 0;
        if (!cm_xml_next_tag(&p, end, tag, sizeof(tag), &is_close, &self_close)) break;
        if (cm_strcmp(tag, "dict") == 0) {
            if (!self_close) {
                if (is_close) { if (dict_depth) --dict_depth; }
                else ++dict_depth;
            }
            continue;
        }
        if (dict_depth != 1 || is_close || self_close || cm_strcmp(tag, "key") != 0) continue;
        char key[64];
        if (!cm_xml_read_text(&p, end, "key", key, sizeof(key))) continue;
        if (cm_strcmp(key, CSOPS_ENT_APPLICATION_GROUPS) != 0) continue;

        cm_xml_skip_misc(&p, end);
        if (p >= end || *p != '<') continue;
        char vtag[24];
        if (!cm_xml_next_tag(&p, end, vtag, sizeof(vtag), &is_close, &self_close)) break;
        if (is_close) continue;
        if (cm_strcmp(vtag, "dict") == 0) { if (!self_close) ++dict_depth; continue; }
        if (self_close || cm_strcmp(vtag, "array") != 0) continue;

        unsigned arr_depth = 1;
        while (p < end && arr_depth) {
            cm_xml_skip_misc(&p, end);
            if (p >= end) break;
            if (*p != '<') { while (p < end && *p != '<') ++p; continue; }
            char itag[24];
            if (!cm_xml_next_tag(&p, end, itag, sizeof(itag), &is_close, &self_close)) break;
            if (cm_strcmp(itag, "array") == 0) {
                if (!self_close) arr_depth = is_close ? arr_depth - 1 : arr_depth + 1;
                continue;
            }
            if (arr_depth == 1 && !is_close && !self_close && cm_strcmp(itag, "string") == 0) {
                char gid[CM_MAX_IDENT];
                if (!cm_xml_read_text(&p, end, "string", gid, sizeof(gid))) continue;
                if (!containermanager_valid_identifier(gid)) continue;
                int dup = 0;
                for (uint32_t j = 0; j < count; ++j) {
                    if (cm_strcmp(out[j], gid) == 0) { dup = 1; break; }
                }
                if (!dup && count < max_out) {
                    cm_memcpy(out[count], gid, cm_strlen(gid) + 1);
                    count++;
                }
            }
        }
        break;
    }
    return count;
}

static int cm_is_entitled_app_group(const char *id) {
    if (!id || !containermanager_valid_identifier(id)) return 0;
    char groups[CM_MAX_ENT_GROUPS][CM_MAX_IDENT];
    uint32_t n = cm_entitled_app_groups(groups, CM_MAX_ENT_GROUPS);
    for (uint32_t i = 0; i < n; ++i) {
        if (cm_strcmp(groups[i], id) == 0) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Container resolution.                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t container_class;
    uint32_t uid;
    int existed;
    int transient;
    uint8_t uuid[16];
    char identifier[CM_MAX_IDENT];
    char unique_comp[CM_MAX_IDENT];
    char path[CONTAINER_MAX_PATH];
} cm_resolved_t;

/* Return codes from cm_resolve_one:
 *   0  : resolved into *out
 *   1  : container not found (lookup-only miss or foreign bundle id)
 *  <0  : hard error; *err_type_out / *posix_errno_out populated
 */
static int cm_resolve_isolated_subdir(const char *bucket, uint64_t cls,
                                      const char *id, uint32_t uid,
                                      int create, int seed_subdirs,
                                      cm_resolved_t *out,
                                      uint64_t *err_type_out,
                                      uint64_t *posix_errno_out) {
    const char *home = container_home();
    if (!home) {
        (void)container_setup();
        home = container_home();
    }
    if (!home || home[0] != '/' || home[1] == '\0') {
        *err_type_out = CM_ERR_PATH_NOT_FOUND;
        *posix_errno_out = CM_LINUX_ENOENT;
        return -1;
    }

    /* Check the returned path fits before creating anything. Both bucket
     * and id are validated single path components. */
    char rel[sizeof(CM_DIR_LIBRARY "/" CM_DIR_SHARED_RESOURCES "/") +
             sizeof(CM_DIR_SYSTEM_CONTAINERS) + CM_MAX_IDENT];
    size_t pos = 0;
    cm_buf_str(rel, sizeof(rel), &pos, CM_DIR_LIBRARY "/" CM_DIR_SHARED_RESOURCES "/");
    cm_buf_str(rel, sizeof(rel), &pos, bucket);
    cm_buf_str(rel, sizeof(rel), &pos, "/");
    cm_buf_str(rel, sizeof(rel), &pos, id);
    rel[pos] = '\0';
    if (container_join(rel, out->path, sizeof(out->path)) != XW_OK) {
        *err_type_out = CM_ERR_INVALID_PARAMS;
        *posix_errno_out = CM_LINUX_EINVAL;
        return -1;
    }

    int home_fd = cm_open_root(home, 0, NULL);
    if (home_fd < 0) {
        *err_type_out = CM_ERR_PATH_NOT_FOUND;
        *posix_errno_out = (uint64_t)(-home_fd);
        return -1;
    }

    int lib_fd = cm_step_dir(home_fd, CM_DIR_LIBRARY, create, NULL);
    cm_close_fd(home_fd);
    if (lib_fd < 0) {
        if (!create && lib_fd == -CM_LINUX_ENOENT) return 1;
        *err_type_out = CM_ERR_CREATE_CLASS_DIR;
        *posix_errno_out = (uint64_t)(-lib_fd);
        return -1;
    }

    int sr_fd = cm_step_dir(lib_fd, CM_DIR_SHARED_RESOURCES, create, NULL);
    cm_close_fd(lib_fd);
    if (sr_fd < 0) {
        if (!create && sr_fd == -CM_LINUX_ENOENT) return 1;
        *err_type_out = CM_ERR_CREATE_CLASS_DIR;
        *posix_errno_out = (uint64_t)(-sr_fd);
        return -1;
    }

    int bucket_fd = cm_step_dir(sr_fd, bucket, create, NULL);
    cm_close_fd(sr_fd);
    if (bucket_fd < 0) {
        if (!create && bucket_fd == -CM_LINUX_ENOENT) return 1;
        *err_type_out = CM_ERR_CREATE_CLASS_DIR;
        *posix_errno_out = (uint64_t)(-bucket_fd);
        return -1;
    }

    int existed = 1;
    int leaf_fd = cm_step_dir(bucket_fd, id, create, &existed);
    cm_close_fd(bucket_fd);
    if (leaf_fd < 0) {
        if (!create && leaf_fd == -CM_LINUX_ENOENT) return 1;
        *err_type_out = CM_ERR_CREATE_CLASS_DIR;
        *posix_errno_out = (uint64_t)(-leaf_fd);
        return -1;
    }

    if (create && seed_subdirs) {
        cm_seed_group_subdirs(leaf_fd);
    }
    cm_close_fd(leaf_fd);

    size_t id_len = cm_strlen(id);
    out->container_class = cls;
    out->uid = uid;
    out->existed = existed;
    out->transient = 0;
    cm_derive_uuid(cls, id, out->uuid);
    cm_memcpy(out->identifier, id, id_len + 1);
    cm_memcpy(out->unique_comp, id, id_len + 1);
    return 0;
}

static int cm_resolve_preregistered_group(uint64_t cls, const char *id,
                                          uint32_t uid, int create,
                                          cm_resolved_t *out,
                                          uint64_t *err_type_out,
                                          uint64_t *posix_errno_out) {
    char gpath[CONTAINER_MAX_PATH];
    if (container_group(id, gpath, sizeof(gpath)) != XW_OK) {
        return 2; /* not pre-registered; caller falls back */
    }
    int existed = 1;
    int fd = cm_open_root(gpath, create, &existed);
    if (fd < 0) {
        if (!create && fd == -CM_LINUX_ENOENT) return 1;
        *err_type_out = CM_ERR_PATH_NOT_FOUND;
        *posix_errno_out = (uint64_t)(-fd);
        return -1;
    }
    if (create) cm_seed_group_subdirs(fd);
    cm_close_fd(fd);

    size_t plen = cm_strlen(gpath);
    size_t id_len = cm_strlen(id);
    const char *leaf = cm_basename(gpath);
    size_t llen = cm_strlen(leaf);
    if (llen >= sizeof(out->unique_comp)) {
        leaf = id;
        llen = id_len;
    }
    out->container_class = cls;
    out->uid = uid;
    out->existed = existed;
    out->transient = 0;
    cm_derive_uuid(cls, id, out->uuid);
    cm_memcpy(out->identifier, id, id_len + 1);
    cm_memcpy(out->unique_comp, leaf, llen + 1);
    cm_memcpy(out->path, gpath, plen + 1);
    return 0;
}

static int cm_resolve_one(uint64_t cls, const char *id, uint32_t uid,
                          int create, cm_resolved_t *out,
                          uint64_t *err_type_out, uint64_t *posix_errno_out) {
    cm_memset(out, 0, sizeof(*out));
    *err_type_out = CM_ERR_NOT_FOUND;
    *posix_errno_out = CM_LINUX_ENOENT;

    if (cls == CM_CLASS_APP_GROUP) {
        if (!containermanager_valid_identifier(id)) {
            *err_type_out = CM_ERR_INVALID_IDENT;
            *posix_errno_out = CM_LINUX_EINVAL;
            return -1;
        }
        int prc = cm_resolve_preregistered_group(cls, id, uid, create, out,
                                                 err_type_out, posix_errno_out);
        if (prc != 2) return prc;
        return cm_resolve_isolated_subdir(CM_DIR_APP_GROUPS, cls, id, uid,
                                          create, 1, out,
                                          err_type_out, posix_errno_out);
    }

    if (cls == CM_CLASS_SYSTEM_GROUP) {
        if (!containermanager_valid_identifier(id)) {
            *err_type_out = CM_ERR_INVALID_IDENT;
            *posix_errno_out = CM_LINUX_EINVAL;
            return -1;
        }
        int prc = cm_resolve_preregistered_group(cls, id, uid, create, out,
                                                 err_type_out, posix_errno_out);
        if (prc != 2) return prc;
        return cm_resolve_isolated_subdir(CM_DIR_SYSTEM_GROUPS, cls, id, uid,
                                          create, 1, out,
                                          err_type_out, posix_errno_out);
    }

    if (cls == CM_CLASS_SYSTEM) {
        if (!containermanager_valid_identifier(id)) {
            *err_type_out = CM_ERR_INVALID_IDENT;
            *posix_errno_out = CM_LINUX_EINVAL;
            return -1;
        }
        return cm_resolve_isolated_subdir(CM_DIR_SYSTEM_CONTAINERS, cls, id, uid,
                                          create, 0, out,
                                          err_type_out, posix_errno_out);
    }

    if (cls == CM_CLASS_APP_DATA) {
        const char *main_id = lsd_main_bundle_id();
        const char *eff_id = id;
        if (eff_id && eff_id[0] != '\0') {
            if (!containermanager_valid_identifier(eff_id)) {
                *err_type_out = CM_ERR_INVALID_IDENT;
                *posix_errno_out = CM_LINUX_EINVAL;
                return -1;
            }
            if (cm_strcmp(eff_id, main_id) != 0) {
                return 1; /* another app's container: not found */
            }
        } else {
            eff_id = main_id ? main_id : "com.ioswine.app";
        }
        const char *home = container_home();
        if (!home) {
            (void)container_setup();
            home = container_home();
        }
        if (!home || home[0] != '/' || home[1] == '\0') return 1;
        int fd = cm_open_root(home, 0, NULL);
        if (fd < 0) return 1;
        cm_close_fd(fd);

        size_t hlen = cm_strlen(home);
        size_t elen = cm_strlen(eff_id);
        const char *leaf = cm_basename(home);
        size_t llen = cm_strlen(leaf);
        if (hlen >= sizeof(out->path) || elen >= sizeof(out->identifier)) return 1;
        if (llen >= sizeof(out->unique_comp)) {
            leaf = eff_id;
            llen = elen;
        }
        out->container_class = cls;
        out->uid = uid;
        out->existed = 1;
        out->transient = 0;
        cm_derive_uuid(cls, eff_id, out->uuid);
        cm_memcpy(out->identifier, eff_id, elen + 1);
        cm_memcpy(out->unique_comp, leaf, llen + 1);
        cm_memcpy(out->path, home, hlen + 1);
        return 0;
    }

    if (cls == CM_CLASS_APP_BUNDLE) {
        const char *main_id = lsd_main_bundle_id();
        const char *eff_id = id;
        if (eff_id && eff_id[0] != '\0') {
            if (!containermanager_valid_identifier(eff_id)) {
                *err_type_out = CM_ERR_INVALID_IDENT;
                *posix_errno_out = CM_LINUX_EINVAL;
                return -1;
            }
            if (cm_strcmp(eff_id, main_id) != 0) {
                return 1;
            }
        } else {
            eff_id = main_id ? main_id : "com.ioswine.app";
        }
        char bpath[CONTAINER_MAX_PATH];
        if (container_bundle(bpath, sizeof(bpath)) != XW_OK) return 1;
        int fd = cm_open_root(bpath, 0, NULL);
        if (fd < 0) return 1;
        cm_close_fd(fd);

        size_t blen = cm_strlen(bpath);
        size_t elen = cm_strlen(eff_id);
        const char *leaf = cm_basename(bpath);
        size_t llen = cm_strlen(leaf);
        if (elen >= sizeof(out->identifier)) return 1;
        if (llen >= sizeof(out->unique_comp)) {
            leaf = eff_id;
            llen = elen;
        }
        out->container_class = cls;
        out->uid = uid;
        out->existed = 1;
        out->transient = 0;
        cm_derive_uuid(cls, eff_id, out->uuid);
        cm_memcpy(out->identifier, eff_id, elen + 1);
        cm_memcpy(out->unique_comp, leaf, llen + 1);
        cm_memcpy(out->path, bpath, blen + 1);
        return 0;
    }

    return 1; /* other classes: not found */
}

/* ------------------------------------------------------------------ */
/* Binary container_frozenset + container_string_rom encoder.          */
/*                                                                     */
/* Exact 23G90 binary layout verified from libsystem_containermanager: */
/*   frozenset header (24 bytes):                                      */
/*     [0..3]   "CSet"                                                 */
/*     [4]      version = 1                                            */
/*     [5]      external = 1                                           */
/*     [6..7]   0, 0                                                   */
/*     [8..11]  count (u32 LE)                                         */
/*     [12..15] flags = 0 (u32 LE)                                     */
/*     [16..23] total_size (u64 LE)                                    */
/*   entries (24 bytes * count, at offset 24):                         */
/*     [0..15]  uuid[16]                                               */
/*     [16..19] flags_and_class (u32 LE):                              */
/*              bits 0..5: class; bit 6: transient; bit 7: is_new;     */
/*              bit 8..13: null flags for the 6 string slots           */
/*              (0=id, 1=persona, 2=unique_comp, 3=path, 4=uma, 5=cre) */
/*     [20..23] uid (u32 LE)                                           */
/*   string_rom (at offset 24 + 24 * count):                           */
/*     [0..3]   "SROM"                                                 */
/*     [4]      version = 1                                            */
/*     [5]      external = 1                                           */
/*     [6]      has_perfect_hash = 0                                   */
/*     [7]      bits_per_offset = 16                                   */
/*     [8..11]  num_strings = 6 * count (u32 LE)                       */
/*     [12..15] 0                                                      */
/*     [16..23] rom_size (u64 LE)                                      */
/*     [24..]   bitvec: 16-bit offsets packed MSB-first in u64 LE      */
/*              words (4 offsets per u64: shifts 48, 32, 16, 0),       */
/*              size = ((num_strings * 16 + 63) >> 3) & ~7             */
/*     [24+bv..] NUL-terminated string table                           */
/* ------------------------------------------------------------------ */

static int cm_encode_frozenset(const cm_resolved_t *items, uint32_t count,
                               uint8_t *out, uint32_t cap,
                               uint32_t *out_len) {
    uint32_t num_strings = count * 6u;
    uint32_t bitvec_bytes = 0;
    if (num_strings > 0) {
        bitvec_bytes = ((num_strings * 16u + 63u) >> 3) & ~7u;
    }

    /* Measure string table: offset 0 holds empty string "" for NULL slots. */
    uint32_t strtab_len = (count > 0) ? 1u : 0u;
    for (uint32_t i = 0; i < count; i++) {
        size_t id_sz = cm_strlen(items[i].identifier) + 1u;
        size_t uc_sz = cm_strlen(items[i].unique_comp) + 1u;
        size_t pa_sz = cm_strlen(items[i].path) + 1u;
        if (strtab_len + id_sz + uc_sz + pa_sz > 0xffffu) return -1;
        strtab_len += (uint32_t)(id_sz + uc_sz + pa_sz);
    }

    uint32_t entries_bytes = count * 24u;
    uint32_t rom_off = 24u + entries_bytes;
    uint32_t rom_size = 24u + bitvec_bytes + strtab_len;
    uint32_t total_size = rom_off + rom_size;
    if (total_size > cap) return -1;

    cm_memset(out, 0, total_size);

    /* Frozenset header. */
    out[0] = 'C';
    out[1] = 'S';
    out[2] = 'e';
    out[3] = 't';
    out[4] = 1u;
    out[5] = 1u;
    cm_put_u32le(out + 8, count);
    cm_put_u32le(out + 12, 0u);
    cm_put_u64le(out + 16, (uint64_t)total_size);

    /* String ROM header. */
    uint8_t *rom = out + rom_off;
    rom[0] = 'S';
    rom[1] = 'R';
    rom[2] = 'O';
    rom[3] = 'M';
    rom[4] = 1u;
    rom[5] = 1u;
    rom[6] = 0u;  /* has_perfect_hash = 0 */
    rom[7] = 16u; /* bits_per_offset = 16 */
    cm_put_u32le(rom + 8, num_strings);
    cm_put_u16le(rom + 12, 0u);
    cm_put_u64le(rom + 16, (uint64_t)rom_size);

    uint8_t *bv = rom + 24u;
    uint8_t *strtab = bv + bitvec_bytes;
    uint32_t str_pos = (count > 0) ? 1u : 0u; /* strtab[0] == '\0' */

    /* Helper macro-like inline logic: pack 16-bit offset at string index k. */
    uint64_t bv_words[(CM_MAX_QUERY_RESULTS * 6u + 3u) / 4u];
    cm_memset(bv_words, 0, sizeof(bv_words));

    for (uint32_t i = 0; i < count; i++) {
        uint8_t *ent = out + 24u + i * 24u;
        cm_memcpy(ent, items[i].uuid, 16u);

        uint32_t flags_word = (uint32_t)(items[i].container_class & 0x3fu);
        if (items[i].transient) flags_word |= 0x40u;
        if (!items[i].existed) flags_word |= 0x80u; /* is_new */
        /* Null flags: persona (bit 9), uma_rel_path (bit 12), creator (bit 13) are NULL. */
        flags_word |= 0x200u | 0x1000u | 0x2000u;
        cm_put_u32le(ent + 16, flags_word);
        cm_put_u32le(ent + 20, items[i].uid);

        uint16_t offs[6];
        size_t id_sz = cm_strlen(items[i].identifier) + 1u;
        offs[0] = (uint16_t)str_pos;
        cm_memcpy(strtab + str_pos, items[i].identifier, id_sz);
        str_pos += (uint32_t)id_sz;

        offs[1] = 0u; /* persona = NULL */

        size_t uc_sz = cm_strlen(items[i].unique_comp) + 1u;
        offs[2] = (uint16_t)str_pos;
        cm_memcpy(strtab + str_pos, items[i].unique_comp, uc_sz);
        str_pos += (uint32_t)uc_sz;

        size_t pa_sz = cm_strlen(items[i].path) + 1u;
        offs[3] = (uint16_t)str_pos;
        cm_memcpy(strtab + str_pos, items[i].path, pa_sz);
        str_pos += (uint32_t)pa_sz;

        offs[4] = 0u; /* uma_relative_path = NULL */
        offs[5] = 0u; /* creator = NULL */

        for (uint32_t slot = 0; slot < 6u; slot++) {
            uint32_t k = i * 6u + slot;
            uint32_t widx = k >> 2;
            uint32_t shift = 48u - (k & 3u) * 16u;
            bv_words[widx] |= ((uint64_t)offs[slot]) << shift;
        }
    }

    for (uint32_t w = 0; w < bitvec_bytes / 8u; w++) {
        cm_put_u64le(bv + w * 8u, bv_words[w]);
    }

    *out_len = total_size;
    return 0;
}

/* ------------------------------------------------------------------ */
/* XPC reply builders.                                                 */
/* ------------------------------------------------------------------ */

static int cm_build_error_reply(xw_builder *reply, uint64_t err_type,
                                uint64_t err_cat, uint64_t posix_errno,
                                const char *message) {
    int r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_dict_begin(reply, "ReplyErrorExtended");
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ErrorType", err_type);
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ErrorCategory", err_cat);
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ErrorPOSIXErrno", posix_errno);
    if (r == XW_OK && message && message[0]) {
        r = xw_dict_add_string(reply, "ErrorMessage", message);
    }
    if (r == XW_OK) r = xw_dict_end(reply);
    if (r == XW_OK) r = xw_dict_end(reply);
    return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

static int cm_build_container_object_reply(xw_builder *reply,
                                           const cm_resolved_t *res,
                                           int cacheable) {
    int r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_uuid(reply, "ContainerUUID", res->uuid);
    if (r == XW_OK) r = xw_dict_add_string(reply, "ContainerUniquePathComponent",
                                           res->unique_comp);
    if (r == XW_OK) r = xw_dict_add_string(reply, "ContainerIdentifier",
                                           res->identifier);
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ContainerClass",
                                           res->container_class);
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ContainerUID",
                                           (uint64_t)res->uid);
    if (r == XW_OK) r = xw_dict_add_bool(reply, "ReplyCacheable", cacheable ? 1 : 0);
    if (r == XW_OK) r = xw_dict_add_dict_begin(reply, "ContainerMetadata");
    if (r == XW_OK) r = xw_dict_add_string(reply, "ContainerMetadataPath",
                                           res->path);
    if (r == XW_OK) r = xw_dict_add_bool(reply, "ContainerMetadataExisted",
                                         res->existed ? 1 : 0);
    if (r == XW_OK) r = xw_dict_add_bool(reply, "ContainerMetadataTransient",
                                         res->transient ? 1 : 0);
    if (r == XW_OK) r = xw_dict_end(reply);
    if (r == XW_OK) r = xw_dict_end(reply);
    return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* ------------------------------------------------------------------ */
/* Command handlers.                                                   */
/* ------------------------------------------------------------------ */

static int cm_handle_app_group_path(xw_reader *msg, xw_builder *reply) {
    xw_value v;
    const char *id = NULL;
    uint32_t id_len = 0;

    if (xw_dict_find(msg, "Identifier", &v) != XW_OK ||
        xw_as_string(&v, &id, &id_len) != XW_OK ||
        !id || id_len <= 1 || cm_strlen(id) + 1u != id_len) {
        cm_trace_log(CM_CMD_APP_GROUP_PATH, CM_CLASS_APP_GROUP, NULL,
                     "err=INVALID_IDENTIFIER");
        return cm_build_error_reply(reply, CM_ERR_INVALID_IDENT,
                                    CM_ERR_CAT_CLIENT, CM_LINUX_EINVAL,
                                    "missing or empty app group identifier");
    }

    if (!containermanager_valid_identifier(id)) {
        cm_trace_log(CM_CMD_APP_GROUP_PATH, CM_CLASS_APP_GROUP, id,
                     "err=INVALID_IDENTIFIER");
        return cm_build_error_reply(reply, CM_ERR_INVALID_IDENT,
                                    CM_ERR_CAT_CLIENT, CM_LINUX_EINVAL,
                                    "invalid app group identifier");
    }

    cm_resolved_t res;
    uint64_t err_type = CM_ERR_NOT_FOUND;
    uint64_t posix_errno = CM_LINUX_ENOENT;
    int rc = cm_resolve_one(CM_CLASS_APP_GROUP, id, cm_current_uid(), 1,
                            &res, &err_type, &posix_errno);
    if (rc != 0) {
        cm_trace_log(CM_CMD_APP_GROUP_PATH, CM_CLASS_APP_GROUP, id,
                     "err=resolve_failed");
        uint64_t cat = (err_type == CM_ERR_INVALID_IDENT ||
                        err_type == CM_ERR_INVALID_PARAMS)
                           ? CM_ERR_CAT_CLIENT
                           : CM_ERR_CAT_POSIX;
        return cm_build_error_reply(reply, err_type, cat, posix_errno,
                                    "failed to resolve app group container");
    }

    cm_trace_log(CM_CMD_APP_GROUP_PATH, CM_CLASS_APP_GROUP, id, res.path);
    return cm_build_container_object_reply(reply, &res, 1);
}

static const char *cm_query_identifier(const xw_value *array, uint32_t index) {
    xw_value elem;
    const char *id;
    uint32_t len;
    if (xw_array_at_v(array, index, &elem) != XW_OK ||
        xw_as_string(&elem, &id, &len) != XW_OK ||
        !id || len <= 1 || cm_strlen(id) + 1u != len ||
        !containermanager_valid_identifier(id)) return NULL;
    return id;
}

static int cm_handle_query(xw_reader *msg, xw_builder *reply) {
    xw_value v;
    uint64_t cls = 0;
    uint64_t flags = 0;
    uint32_t uid = cm_current_uid();

    if (xw_dict_find(msg, "ContainerClass", &v) != XW_OK ||
        xw_as_uint64(&v, &cls) != XW_OK) {
        cm_trace_log(CM_CMD_QUERY, 0, NULL, "err=INVALID_PARAMETERS");
        return cm_build_error_reply(reply, CM_ERR_INVALID_PARAMS,
                                    CM_ERR_CAT_CLIENT, CM_LINUX_EINVAL,
                                    "missing ContainerClass");
    }
    if (cls < CM_CLASS_MIN || cls > CM_CLASS_MAX) {
        cm_trace_log(CM_CMD_QUERY, cls, NULL, "err=UNDEFINED_CLASS");
        return cm_build_error_reply(reply, CM_ERR_UNDEFINED_CLASS,
                                    CM_ERR_CAT_CLIENT, CM_LINUX_EINVAL,
                                    "undefined container class");
    }

    if (xw_dict_find(msg, "Flags", &v) == XW_OK) {
        (void)xw_as_uint64(&v, &flags);
    }
    if (xw_dict_find(msg, "UID", &v) == XW_OK) {
        uint64_t req_uid = 0;
        if (xw_as_uint64(&v, &req_uid) == XW_OK && req_uid <= 0xffffffffULL) {
            uid = (uint32_t)req_uid;
        }
    }

    int create = (flags & CM_QUERY_FLAG_CREATE) ? 1 : 0;

    /* Extract identifier list. For class 7 (AppGroup) and class 13 (SystemGroup),
     * libsystem_containermanager puts IDs in "GroupIdentifiers"; other classes use
     * "IdentifiersArray". */
    xw_value id_arr;
    int has_group_arr = (cls == CM_CLASS_APP_GROUP || cls == CM_CLASS_SYSTEM_GROUP) &&
                        xw_dict_find(msg, "GroupIdentifiers", &id_arr) == XW_OK;
    int has_arr = has_group_arr || xw_dict_find(msg, "IdentifiersArray", &id_arr) == XW_OK;

    /* One scratch slot lets lookup-only batches skip misses even after
     * the last result slot is filled. Never encode a partial set. */
    cm_resolved_t results[CM_MAX_QUERY_RESULTS + 1];
    uint32_t result_count = 0;
    int auto_entitled = 0;

    /* 23G90 _container_create_or_lookup_app_group_paths_for_current_user(bundle_id)
     * sends ContainerClass=7 with IdentifiersArray=[bundle_id] and no GroupIdentifiers.
     * Expand to the app's entitled com.apple.security.application-groups when present. */
    int expand_entitled_groups = 0;
    if (cls == CM_CLASS_APP_GROUP && has_arr && !has_group_arr) {
        uint32_t n = 0;
        const char *main_id = lsd_main_bundle_id();
        if (main_id && xw_array_len_v(&id_arr, &n) == XW_OK && n == 1u) {
            const char *only = cm_query_identifier(&id_arr, 0);
            if (only && cm_strcmp(only, main_id) == 0) {
                char probe[CM_MAX_QUERY_RESULTS][CM_MAX_IDENT];
                if (cm_entitled_app_groups(probe, CM_MAX_QUERY_RESULTS) > 0) {
                    expand_entitled_groups = 1;
                }
            }
        }
    }

    if (expand_entitled_groups || (cls == CM_CLASS_APP_GROUP && !has_arr)) {
        /* Check for an explicit single-string Identifier / GroupIdentifier first. */
        const char *single_id = NULL;
        uint32_t single_len = 0;
        if (!expand_entitled_groups &&
            (xw_dict_find(msg, "GroupIdentifier", &v) == XW_OK ||
             xw_dict_find(msg, "Identifier", &v) == XW_OK)) {
            if (xw_as_string(&v, &single_id, &single_len) != XW_OK ||
                !single_id || single_len <= 1 || cm_strlen(single_id) + 1u != single_len ||
                !containermanager_valid_identifier(single_id)) {
                return cm_build_error_reply(reply, CM_ERR_INVALID_IDENT, CM_ERR_CAT_CLIENT,
                                            CM_LINUX_EINVAL, "invalid identifier in query");
            }
            uint64_t err_type = CM_ERR_NOT_FOUND;
            uint64_t posix_errno = CM_LINUX_ENOENT;
            int eff_create = create || cm_is_entitled_app_group(single_id);
            int rc = cm_resolve_one(cls, single_id, uid, eff_create,
                                    &results[0], &err_type, &posix_errno);
            if (rc < 0) {
                cm_trace_log(CM_CMD_QUERY, cls, single_id, "err=resolve_failed");
                return cm_build_error_reply(reply, err_type, CM_ERR_CAT_POSIX,
                                            posix_errno,
                                            "failed to resolve queried container");
            }
            if (rc == 0) {
                cm_trace_log(CM_CMD_QUERY, cls, single_id, results[0].path);
                result_count = 1;
            }
        } else {
            /* Unfiltered AppGroup query or self-bundle AppGroup enumeration: resolve
             * the app's entitled com.apple.security.application-groups. */
            char groups[CM_MAX_QUERY_RESULTS][CM_MAX_IDENT];
            uint32_t ng = cm_entitled_app_groups(groups, CM_MAX_QUERY_RESULTS);
            auto_entitled = 1;
            for (uint32_t i = 0; i < ng && result_count < CM_MAX_QUERY_RESULTS; ++i) {
                uint64_t err_type = CM_ERR_NOT_FOUND;
                uint64_t posix_errno = CM_LINUX_ENOENT;
                int rc = cm_resolve_one(cls, groups[i], uid, 1,
                                        &results[result_count],
                                        &err_type, &posix_errno);
                if (rc == 0) {
                    cm_trace_log(CM_CMD_QUERY, cls, groups[i], results[result_count].path);
                    result_count++;
                } else {
                    cm_trace_log(CM_CMD_QUERY, cls, groups[i], "err=entitled_resolve_failed");
                }
            }
        }
    } else if (has_arr) {
        uint32_t n = 0;
        if (xw_array_len_v(&id_arr, &n) != XW_OK || (create && n > CM_MAX_QUERY_RESULTS)) {
            return cm_build_error_reply(reply, CM_ERR_INVALID_PARAMS,
                                        CM_ERR_CAT_CLIENT, CM_LINUX_EINVAL,
                                        "invalid or oversized identifiers array");
        }
        /* Preflight creates so a malformed final element leaves no directories. */
        for (uint32_t i = 0; create && i < n; ++i)
            if (!cm_query_identifier(&id_arr, i))
                return cm_build_error_reply(reply, CM_ERR_INVALID_IDENT, CM_ERR_CAT_CLIENT,
                                            CM_LINUX_EINVAL, "invalid identifier in query");
        for (uint32_t i = 0; i < n; ++i) {
            const char *s = cm_query_identifier(&id_arr, i);
            if (!s) return cm_build_error_reply(reply, CM_ERR_INVALID_IDENT, CM_ERR_CAT_CLIENT,
                                                CM_LINUX_EINVAL, "invalid identifier in query");
            uint64_t err_type = CM_ERR_NOT_FOUND;
            uint64_t posix_errno = CM_LINUX_ENOENT;
            int eff_create = create || (cls == CM_CLASS_APP_GROUP && cm_is_entitled_app_group(s));
            int rc = cm_resolve_one(cls, s, uid, eff_create,
                                    &results[result_count],
                                    &err_type, &posix_errno);
            if (rc < 0) {
                cm_trace_log(CM_CMD_QUERY, cls, s, "err=resolve_failed");
                return cm_build_error_reply(reply, err_type, CM_ERR_CAT_POSIX,
                                            posix_errno,
                                            "failed to resolve queried container");
            }
            if (rc == 0) {
                if (result_count == CM_MAX_QUERY_RESULTS) return SVCHOST_ERR_NO_MEMORY;
                cm_trace_log(CM_CMD_QUERY, cls, s, results[result_count].path);
                result_count++;
            } else {
                cm_trace_log(CM_CMD_QUERY, cls, s, "miss");
            }
        }
    } else if (cls == CM_CLASS_APP_DATA || cls == CM_CLASS_APP_BUNDLE) {
        /* Self-container lookup with no explicit identifier array. */
        uint64_t err_type = CM_ERR_NOT_FOUND;
        uint64_t posix_errno = CM_LINUX_ENOENT;
        int rc = cm_resolve_one(cls, NULL, uid, create,
                                &results[0], &err_type, &posix_errno);
        if (rc == 0) {
            cm_trace_log(CM_CMD_QUERY, cls, results[0].identifier, results[0].path);
            result_count = 1;
        }
    }

    uint8_t fset[CM_FROZENSET_CAP];
    uint32_t fset_len = 0;
    while (cm_encode_frozenset(results, result_count, fset, sizeof(fset),
                               &fset_len) != 0) {
        if (auto_entitled && result_count > 1u) {
            result_count--;
            continue;
        }
        return SVCHOST_ERR_NO_MEMORY;
    }

    int r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_data(reply, "ReplyContainerSet",
                                         fset, fset_len);
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ReplyFlags", 0ULL);
    if (r == XW_OK) r = xw_dict_add_uint64(reply, "ReplyGeneration", 1ULL);
    if (r == XW_OK) r = xw_dict_end(reply);
    return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* ------------------------------------------------------------------ */
/* svchost dispatch and registration.                                  */
/* ------------------------------------------------------------------ */

static int g_cm_inited = 0;

int containermanager_svchost_handler(xw_reader *msg, xw_builder *reply,
                                     void *ctx) {
    (void)ctx;
    if (!msg || !reply) return SVCHOST_ERR_BAD_MESSAGE;

    xw_value v;
    uint64_t cmd = 0;
    if (xw_dict_find(msg, "Command", &v) != XW_OK ||
        xw_as_uint64(&v, &cmd) != XW_OK) {
        cm_trace_log(0, 0, NULL, "err=missing_command");
        return cm_build_error_reply(reply, CM_ERR_INVALID_PARAMS,
                                    CM_ERR_CAT_CLIENT, CM_LINUX_EINVAL,
                                    "missing Command");
    }

    if (cmd == CM_CMD_APP_GROUP_PATH) {
        return cm_handle_app_group_path(msg, reply);
    }
    if (cmd == CM_CMD_QUERY) {
        return cm_handle_query(msg, reply);
    }
    if (cmd == CM_CMD_INIT) {
        cm_trace_log(cmd, 0, NULL, "not_containerized");
        return cm_build_error_reply(reply, CM_ERR_NOT_CONTAINERIZED,
                                    CM_ERR_CAT_DAEMON, 0ULL,
                                    "launcher manages process container");
    }

    cm_trace_log(cmd, 0, NULL, "err=INVALID_COMMAND");
    return cm_build_error_reply(reply, CM_ERR_INVALID_COMMAND,
                                CM_ERR_CAT_CLIENT, CM_LINUX_ENOTSUP,
                                "unsupported containermanager command");
}

int containermanager_init(void) {
    const char *en = lsk_getenv(CM_ENV_ENABLE);
    if (en && en[0] == '0' && en[1] == '\0') return KERN_SUCCESS;
    if (g_cm_inited) return KERN_SUCCESS;

    if (!container_home()) (void)container_setup();

    int rc = svchost_register(CM_SVC_USER, containermanager_svchost_handler,
                              NULL, NULL);
    if (rc != KERN_SUCCESS) return rc;

    rc = svchost_register(CM_SVC_SYSTEM, containermanager_svchost_handler,
                          NULL, NULL);
    if (rc != KERN_SUCCESS) return rc;

    g_cm_inited = 1;
    return KERN_SUCCESS;
}

void containermanager_reset(void) {
    g_cm_inited = 0;
}
