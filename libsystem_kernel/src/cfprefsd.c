/*
 * cfprefsd.c: fake CFPreferences daemon (XPC service) for ioswine (task 009, S1).
 *
 * See cfprefsd.h for the design decisions, the operation table and
 * the known limitations.
 *
 * Style: freestanding C, same as svchost.c / fakeboard.c. No libc.
 * No allocation: all state lives in static tables and static
 * buffers. Handlers run under ipc_lock held by the dispatching
 * thread (see svchost.c), so the static file/arena buffers below
 * are never used re-entrantly on target; the host test is
 * single-threaded.
 *
 * No em dashes are used in this file.
 */
#include "cfprefsd.h"
#include "bplist.h"
#include "bsxpc.h"
#include "cfprefs_names.h"
#include "linux.h"
#include "lsd.h"

/* Private daemon descriptors, never registered with guest kqueue. Handlers
 * run under ipc_lock; guest close takes kq_lock in the opposite order to
 * EVFILT_MACHPORT registration. Do not enter the guest BSD API here. */
#define CFP_CREATE_TRUNC (0100 | 01000) /* Linux O_CREAT | O_TRUNC */
#define CFP_O_RDONLY 0
#define CFP_O_WRONLY 1
#define CFP_O_RDWR   2
#if defined(__aarch64__)
#define CFP_DIRECTORY 040000
#define CFP_NOFOLLOW 0100000
#else /* x86_64 Linux host tests */
#define CFP_DIRECTORY 0200000
#define CFP_NOFOLLOW 0400000
#endif
static int cfp_openat(int dir, const char *name, int flags, int mode) {
    return (int)sys4(SYS_openat, dir, name, flags | 02000000 /* O_CLOEXEC */, mode);
}

static int cfp_close(int fd) {
    return (int)sys1(SYS_close, fd);
}

static long cfp_unlinkat(int dirfd, const char *file) {
#ifdef SYS_unlinkat
    return sys3(SYS_unlinkat, dirfd, file, 0);
#else
    /* The Linux host shim runs the same file operations using libc. */
    int rc = unlinkat(dirfd, file, 0);
    return rc == 0 ? 0 : -(long)errno;
#endif
}

/* container.h (S5 lane) provides the path translation; the
 * signature is fixed by the service contract. */
#include "container.h"

/* Walk from the launcher-selected data root. A request cannot provide a
 * container path, or redirect Library, Preferences or ByHost via symlinks. */
static int cfp_open_preferences(int by_host) {
    const int flags = CFP_O_RDONLY | CFP_DIRECTORY | CFP_NOFOLLOW;
    const char *home = container_home();
    if (!home) return -1;
    int fd = cfp_openat(AT_FDCWD, home, flags, 0);
    const char *parts[] = { CONTAINER_REL_LIBRARY, "Preferences", CFP_DIR_BYHOST };
    for (unsigned i = 0; fd >= 0 && i < (by_host ? 3u : 2u); i++) {
        int next = cfp_openat(fd, parts[i], flags, 0);
        cfp_close(fd);
        fd = next;
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* Freestanding string / memory helpers.                               */
/* ------------------------------------------------------------------ */

static size_t cf_strlen(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

static int cf_strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

static int cf_memcmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *p1 = (const uint8_t *)s1;
    const uint8_t *p2 = (const uint8_t *)s2;
    for (size_t i = 0; i < n; i++) {
        if (p1[i] != p2[i]) return (int)p1[i] - (int)p2[i];
    }
    return 0;
}

static void cf_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void cf_memset(void *dst, int val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)val;
}

/* Append s to buf (NUL terminated, cap bytes total). Returns 0 or
 * -1 when the result would not fit. */
static int cf_strappend(char *buf, size_t cap, const char *s) {
    size_t bl = cf_strlen(buf);
    size_t sl = cf_strlen(s);
    if (bl + sl + 1 > cap) return -1;
    cf_memcpy(buf + bl, s, sl + 1);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Static buffers (see the file header comment).                       */
/* ------------------------------------------------------------------ */

/* One lookahead byte distinguishes a file exactly at the cap from overflow. */
static uint8_t g_cfp_file_buf[CFP_MAX_PLIST_BYTES + 1];
static uint8_t g_cfp_arena_buf[CFP_ARENA_BYTES];
static int g_cfp_inited = 0;

/* ------------------------------------------------------------------ */
/* Shared-memory generation page.                  */
/* ------------------------------------------------------------------ */

#if defined(__aarch64__)
#define CFP_SYS_MEMFD_CREATE 279
#elif defined(__x86_64__)
#define CFP_SYS_MEMFD_CREATE 319
#else
#define CFP_SYS_MEMFD_CREATE (-1)
#endif

#define CFP_FILE_CAP (CFP_MAX_DOMAIN + 32)

typedef struct {
    char file[CFP_FILE_CAP];
} cfp_shmem_slot_entry_t;

static volatile uint32_t *g_cfp_shmem = NULL;
static uint32_t g_cfp_shmem_fallback[CFP_SHMEM_SLOTS];
static char g_cfp_shmem_name[16];
static int g_cfp_shmem_fd = -1;
static int g_cfp_shmem_backed = 0;
static int g_cfp_shmem_inited = 0;
static cfp_shmem_slot_entry_t g_cfp_slots[CFP_MAX_SHMEM_DOMAINS];
static uint32_t g_cfp_slot_count = 0;

static void cfp_build_shmem_name(void) {
    static const char hex[] = CFP_HEX_DIGITS;
    long pid = sys0(SYS_getpid);
    uint32_t v = (pid > 0) ? (uint32_t)pid : 1u;
    char rev[12];
    size_t rlen = 0;
    size_t pos = 0;
    const char *pfx = CFP_SHMEM_PREFIX;
    while (pfx[pos] && pos + 1 < sizeof(g_cfp_shmem_name)) {
        g_cfp_shmem_name[pos] = pfx[pos];
        pos++;
    }
    while (v != 0 && rlen < sizeof(rev)) {
        rev[rlen++] = hex[v & 0xfu];
        v >>= 4;
    }
    if (rlen == 0) rev[rlen++] = hex[0];
    while (rlen > 0 && pos + 1 < sizeof(g_cfp_shmem_name)) {
        g_cfp_shmem_name[pos++] = rev[--rlen];
    }
    g_cfp_shmem_name[pos] = '\0';
}

/* Write CFP_SHMEM_SIZE bytes of initial generation value 1u to fd.
 * Returns 0 on full write, -1 on failure. */
static int cfp_write_initial_shmem(int fd) {
    uint32_t chunk[256];
    uint32_t total = 0;
    for (size_t i = 0; i < 256; i++) chunk[i] = 1u;
    while (total < CFP_SHMEM_SIZE) {
        uint32_t rem = CFP_SHMEM_SIZE - total;
        uint32_t want = (rem < sizeof(chunk)) ? rem : (uint32_t)sizeof(chunk);
        uint32_t done = 0;
        while (done < want) {
            long n = sys_write(fd, (const uint8_t *)chunk + done,
                               (unsigned long)(want - done));
            if (n <= 0) return -1;
            done += (uint32_t)n;
        }
        total += want;
    }
    return 0;
}

static void cfp_shmem_init(void) {
    char shm_path[64];
    int fd = -1;
    void *mapped = NULL;
    if (g_cfp_shmem_inited) return;
    cfp_build_shmem_name();

    /* Prefer /dev/shm/<name> so CoreFoundation's shm_open() in bsd.c
     * maps the exact same physical page. */
    shm_path[0] = '\0';
    if (cf_strappend(shm_path, sizeof(shm_path), CFP_DEV_SHM_DIR) == 0 &&
        cf_strappend(shm_path, sizeof(shm_path), g_cfp_shmem_name) == 0) {
        fd = cfp_openat(AT_FDCWD, shm_path, CFP_O_RDWR | CFP_CREATE_TRUNC, 0600);
        if (fd >= 0) {
            if (cfp_write_initial_shmem(fd) == 0) {
                mapped = sys_mmap(NULL, CFP_SHMEM_SIZE,
                                  PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if ((uintptr_t)mapped < (uintptr_t)-4095L) {
                    g_cfp_shmem = (volatile uint32_t *)mapped;
                    g_cfp_shmem_backed = 1;
                }
            }
            cfp_close(fd);
        }
    }

    /* Fallback when /dev/shm is unavailable (e.g. stock Android):
     * create a memfd-backed shared page (or anonymous mmap) and expose
     * its fd via cfprefsd_shm_fd(). Leave g_cfp_shmem_backed = 0 so
     * replies do not advertise a name that lsk_shm_open would turn
     * into a 0-byte memfd (which would SIGBUS on ldar). */
    if (g_cfp_shmem == NULL && CFP_SYS_MEMFD_CREATE >= 0) {
        int mfd = (int)sys2(CFP_SYS_MEMFD_CREATE, (long)g_cfp_shmem_name, 0);
        if (mfd >= 0) {
            if (cfp_write_initial_shmem(mfd) == 0) {
                mapped = sys_mmap(NULL, CFP_SHMEM_SIZE,
                                  PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
                if ((uintptr_t)mapped < (uintptr_t)-4095L) {
                    g_cfp_shmem = (volatile uint32_t *)mapped;
                    g_cfp_shmem_fd = mfd;
                    /* bsd.c lsk_shm_open hands out a dup of this fd for our name. */
                    g_cfp_shmem_backed = 1;
                }
            }
            if (g_cfp_shmem == NULL) cfp_close(mfd);
        }
    }

    if (g_cfp_shmem == NULL) {
        mapped = sys_mmap(NULL, CFP_SHMEM_SIZE, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if ((uintptr_t)mapped < (uintptr_t)-4095L) {
            g_cfp_shmem = (volatile uint32_t *)mapped;
        } else {
            g_cfp_shmem = g_cfp_shmem_fallback;
        }
        for (uint32_t i = 0; i < CFP_SHMEM_SLOTS; i++) {
            g_cfp_shmem[i] = 1u;
        }
    }

    g_cfp_shmem_inited = 1;
}

static uint32_t cfp_shmem_slot_for(const char *file) {
    uint32_t i = 0;
    uint32_t h = 2166136261u;
    const unsigned char *p = (const unsigned char *)file;
    if (!g_cfp_shmem_inited) cfp_shmem_init();
    for (i = 0; i < g_cfp_slot_count; i++) {
        if (cf_strcmp(g_cfp_slots[i].file, file) == 0) return i + 1u;
    }
    if (g_cfp_slot_count < CFP_MAX_SHMEM_DOMAINS) {
        size_t flen = cf_strlen(file);
        if (flen + 1 <= sizeof(g_cfp_slots[0].file)) {
            cf_memcpy(g_cfp_slots[g_cfp_slot_count].file, file, flen + 1);
            g_cfp_slot_count++;
            return g_cfp_slot_count;
        }
    }
    while (*p) {
        h ^= (uint32_t)*p++;
        h *= 16777619u;
    }
    return (uint32_t)(CFP_MAX_SHMEM_DOMAINS + 1u +
                      (h % (CFP_SHMEM_SLOTS - CFP_MAX_SHMEM_DOMAINS - 1u)));
}

static uint32_t cfp_shmem_state(uint32_t slot) {
    return __atomic_load_n(&g_cfp_shmem[slot], __ATOMIC_ACQUIRE);
}

/* Increment the domain's generation counter, skipping 0 and 0xffffffff
 * (the client treats 0xffffffff as invalid sentinel and skips 0 on
 * write-reply optimization). Mirrors 0x18356b208 / 0x18356a3b4. */
static void cfp_shmem_bump(const char *file) {
    uint32_t slot = cfp_shmem_slot_for(file);
    uint32_t prev = __atomic_fetch_add(&g_cfp_shmem[slot], 1u, __ATOMIC_ACQ_REL);
    uint32_t next = prev + 1u;
    if (next == 0u || next == 0xffffffffu) {
        __atomic_store_n(&g_cfp_shmem[slot], 1u, __ATOMIC_RELEASE);
    }
}

const char *cfprefsd_shm_name(void) {
    return g_cfp_shmem_name;
}

int cfprefsd_shm_fd(const char *name) {
    if (!g_cfp_shmem_inited || g_cfp_shmem_fd < 0 || name == NULL)
        return -1;
    if (cf_strcmp(name, g_cfp_shmem_name) != 0) return -1;
    return g_cfp_shmem_fd;
}

/* ------------------------------------------------------------------ */
/* Domain and path handling.                                           */
/* ------------------------------------------------------------------ */

/* A domain is a file stem, never a path: non-empty, at most
 * CFP_MAX_DOMAIN bytes, no '/' anywhere, not "." or "..". */
static int cfp_domain_ok(const char *domain, uint32_t len) {
    uint32_t i;
    if (len < 2 || len - 1 > CFP_MAX_DOMAIN) return 0;
    for (i = 0; i + 1 < len; i++) {
        if (domain[i] == '/') return 0;
    }
    if (cf_strcmp(domain, ".") == 0 || cf_strcmp(domain, "..") == 0)
        return 0;
    return 1;
}

/* Build the relative filename and token validation path for a domain.
 * NSGlobalDomain maps to .GlobalPreferences[.hostid].plist, every
 * other domain to <domain>[.hostid].plist [src: the preferences protocol].
 * Returns 0 or -1 (container lookup failed or a buffer too small). */
static int cfp_domain_paths(const char *domain, int by_host,
                            char *file_out, size_t file_cap,
                            char *path_out, size_t path_cap) {
    if (container_preferences(path_out, path_cap) != 0) return -1;
    if (by_host && cf_strappend(path_out, path_cap, "/" CFP_DIR_BYHOST) != 0) return -1;
    file_out[0] = '\0';
    if (cf_strcmp(domain, CFP_DOMAIN_GLOBAL) == 0 ||
        cf_strcmp(domain, CFP_DOMAIN_ANY_APP) == 0) {
        if (cf_strappend(file_out, file_cap, CFP_FILE_GLOBAL) != 0)
            return -1;
    } else {
        if (cf_strappend(file_out, file_cap, domain) != 0) return -1;
    }
    if (by_host) {
        if (cf_strappend(file_out, file_cap, ".") != 0) return -1;
        if (cf_strappend(file_out, file_cap, CFP_HOST_ID) != 0)
            return -1;
    }
    if (cf_strappend(file_out, file_cap, CFP_FILE_SUFFIX) != 0)
        return -1;
    if (cf_strappend(path_out, path_cap, "/") != 0) return -1;
    if (cf_strappend(path_out, path_cap, file_out) != 0) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Access-token validation.                  */
/* ------------------------------------------------------------------ */

/* Validate the CFPreferencesAccessToken fd carried by dict against
 * the target plist path: the fd must be opened O_RDWR on exactly
 * that path (F_GETFL access mode 2, F_GETPATH equal). Returns 0
 * when the token is present and valid, -1 otherwise. The fd number
 * comes from the Mach message descriptor (the XPC fd value consumes
 * one port descriptor, in wire order). Target descriptors carry fileports. */
#if defined(__aarch64__)
extern int ipc_fileport_fd_locked(uint32_t port);
#endif

static int cfp_fd_path(int fd, char *path, size_t cap) {
    char proc[sizeof("/proc/self/fd/") + 10] = "/proc/self/fd/";
    unsigned number = (unsigned)fd;
    size_t first = sizeof("/proc/self/fd/") - 1, end = first;
    do {
        proc[end++] = (char)('0' + number % 10);
        number /= 10;
    } while (number != 0);
    for (size_t left = first, right = end - 1; left < right; left++, right--) {
        char c = proc[left];
        proc[left] = proc[right];
        proc[right] = c;
    }
    long len = sys4(SYS_readlinkat, AT_FDCWD, proc, path, cap);
    if (len <= 0 || (size_t)len >= cap) return -1;
    path[len] = '\0';
    return 0;
}

static int cfp_validate_token(xw_reader *r, const xw_value *dict, int dirfd, const char *file) {
    xw_value v;
    uint32_t desc_idx;
    if (xw_dict_find_v(dict, CFP_KEY_ACCESS_TOKEN, &v) != XW_OK ||
        xw_as_fd(&v, &desc_idx) != XW_OK || desc_idx >= r->ndescs) return -1;
#if defined(__aarch64__)
    int fd = ipc_fileport_fd_locked((uint32_t)r->descs[desc_idx].obj);
#else
    int fd = (int)r->descs[desc_idx].obj;
#endif
    if (fd < 0) return -1;
    long flags = sys3(SYS_fcntl, fd, 3 /* F_GETFL */, 0);
    if (flags < 0 || (flags & 3) != CFP_O_RDWR) return -1;
    /* Compare paths in the same Linux namespace. /proc resolves intermediate
     * aliases and dot components in HOME; the launcher spelling need not. */
    char fdpath[CFP_MAX_PATH], plist_path[CFP_MAX_PATH];
    if (cfp_fd_path(fd, fdpath, sizeof(fdpath)) || cfp_fd_path(dirfd, plist_path, sizeof(plist_path)) ||
        cf_strappend(plist_path, sizeof(plist_path), "/") || cf_strappend(plist_path, sizeof(plist_path), file))
        return -1;
    /* Linux /proc readlink appends " (deleted)" when the file has
     * been replaced since the fd was opened. Our own temp-file plus
     * rename does exactly that between the sub-messages of a multi,
     * so a token fd opened before the first sub-message reports the
     * suffixed path for the second. Darwin's F_GETPATH has no such
     * suffix, so strip it before comparing: the fd still proves the
     * client could open the file at that path for writing. */
    {
        static const char deleted_suffix[] = " (deleted)";
        size_t flen = cf_strlen(fdpath);
        size_t slen = cf_strlen(deleted_suffix);
        if (flen >= slen &&
            cf_strcmp(fdpath + flen - slen, deleted_suffix) == 0)
            fdpath[flen - slen] = '\0';
    }
    if (cf_strcmp(fdpath, plist_path) != 0) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Domain plist read / write.                                          */
/*                                                                     */
/* Return convention for the helpers below: 0 on success, else the    */
/* SVCHOST_ERR_* value to answer with.                                 */
/* ------------------------------------------------------------------ */

/* Read a domain plist into the arena. On success *root_out is a
 * BP_DICT (fresh and empty when the file is missing or zero-length)
 * and *existed_out is 1 when the file was present, 0 when it was
 * not. A missing directory fails with SVCHOST_ERR_BAD_MESSAGE (the
 * fake never creates directories); a
 * non-empty file that is not a bplist00 dict fails the same way; a
 * file over CFP_MAX_PLIST_BYTES fails with SVCHOST_ERR_NO_MEMORY. */
static int cfp_read_bytes(int fd, uint32_t *len) {
    *len = 0;
    for (;;) {
        long n = sys3(SYS_read, fd, g_cfp_file_buf + *len, sizeof(g_cfp_file_buf) - *len);
        if (n == -4 /* EINTR */) continue;
        if (n < 0) return SVCHOST_ERR_BAD_MESSAGE;
        if (!n) return 0;
        *len += (uint32_t)n;
        if (*len > CFP_MAX_PLIST_BYTES) return SVCHOST_ERR_NO_MEMORY;
    }
}

static int cfp_read_domain(int dirfd, const char *file, int read_write,
                           bp_arena *arena, bp_value **root_out,
                           int *existed_out) {
    int fd = -1;
    uint32_t len = 0;
    bp_value *root = NULL;
    *root_out = NULL;
    *existed_out = 0;
    bp_arena_init(arena, g_cfp_arena_buf, sizeof(g_cfp_arena_buf));
    fd = cfp_openat(dirfd, file, (read_write ? CFP_O_RDWR : CFP_O_RDONLY) | CFP_NOFOLLOW | 04000 /* O_NONBLOCK */, 0);
    if (fd < 0) {
        /* No file yet, but the directory exists: fresh empty dict. */
        if (fd != -2 /* ENOENT */) return SVCHOST_ERR_BAD_MESSAGE;
        root = bp_new(arena, BP_DICT);
        if (root == NULL) return SVCHOST_ERR_NO_MEMORY;
        *root_out = root;
        return 0;
    }
    *existed_out = 1;
    int rc = cfp_read_bytes(fd, &len);
    cfp_close(fd);
    if (rc) return rc;
    if (len == 0) {
        root = bp_new(arena, BP_DICT);
        if (root == NULL) return SVCHOST_ERR_NO_MEMORY;
        *root_out = root;
        return 0;
    }
    if (bp_parse(g_cfp_file_buf, len, arena, &root) != 0)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (root == NULL || root->type != BP_DICT)
        return SVCHOST_ERR_BAD_MESSAGE;
    *root_out = root;
    return 0;
}

/* Write a domain dict: serialize to bplist00, write a temp file in
 * the same directory, rename it onto the target (never write the
 * target in place). Returns 0,
 * SVCHOST_ERR_NO_MEMORY (serialized dict over the cap) or
 * SVCHOST_ERR_BAD_MESSAGE (any I/O failure). A failed write may
 * leave the temp name behind; a retry removes it before creating a file. */
static int cfp_write_domain(int dirfd, const char *file,
                            const bp_value *root) {
    uint32_t wlen = 0;
    int tmpfd = -1;
    char tmp[CFP_FILE_CAP];
    uint32_t done = 0;
    if (bp_write(root, g_cfp_file_buf, CFP_MAX_PLIST_BYTES,
                 &wlen) != 0)
        return SVCHOST_ERR_NO_MEMORY;
    tmp[0] = '\0';
    if (cf_strappend(tmp, sizeof(tmp), file) != 0 ||
        cf_strappend(tmp, sizeof(tmp), CFP_TMP_SUFFIX) != 0) {
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    /* A .cfptmp left over from an interrupted write is not a trusted
     * inode. Unlink its name, then exclusively create a fresh file; never
     * truncate a hard/symbolic link or anything outside this directory. */
    long unlinked = cfp_unlinkat(dirfd, tmp);
    if (unlinked < 0 && unlinked != -2 /* ENOENT */) return SVCHOST_ERR_BAD_MESSAGE;
    tmpfd = cfp_openat(dirfd, tmp, CFP_O_WRONLY | 0100 /* O_CREAT */ | 0200 /* O_EXCL */, 0644);
    if (tmpfd < 0) {
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    while (done < wlen) {
        long n = sys_write(tmpfd, g_cfp_file_buf + done,
                           (unsigned long)(wlen - done));
        if (n == -4 /* EINTR */) continue;
        if (n <= 0) {
            cfp_close(tmpfd);
            return SVCHOST_ERR_BAD_MESSAGE;
        }
        done += (uint32_t)n;
    }
    if (cfp_close(tmpfd) != 0) {
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    if (sys4(SYS_renameat, dirfd, tmp, dirfd, file) != 0 &&
        sys5(SYS_renameat2, dirfd, tmp, dirfd, file, 0) != 0) {
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Message field helpers.                                              */
/* ------------------------------------------------------------------ */

/* Read the domain, user scope and ByHost flag out of a message dict.
 * domain_out points into the message buffer (NUL terminated).
 * Missing CFPreferencesUser means CurrentUser. Returns 0 or
 * SVCHOST_ERR_BAD_MESSAGE. */
static int cfp_read_scope(const xw_value *dict, const char **domain_out,
                          uint32_t *domain_len_out, int *by_host_out) {
    xw_value v;
    const char *domain = NULL;
    uint32_t dlen = 0;
    int by_host = 0;
    if (xw_dict_find_v(dict, CFP_KEY_DOMAIN, &v) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_as_string(&v, &domain, &dlen) != XW_OK || domain == NULL)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (!cfp_domain_ok(domain, dlen)) return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_dict_find_v(dict, CFP_KEY_USER, &v) == XW_OK) {
        const char *user = NULL;
        uint32_t ulen = 0;
        if (xw_as_string(&v, &user, &ulen) != XW_OK || user == NULL)
            return SVCHOST_ERR_BAD_MESSAGE;
        if (cf_strcmp(user, CFP_USER_CURRENT) != 0 &&
            cf_strcmp(user, CFP_USER_ANY) != 0)
            return SVCHOST_ERR_BAD_MESSAGE;
    }
    if (xw_dict_find_v(dict, CFP_KEY_BY_HOST, &v) == XW_OK) {
        if (xw_as_bool(&v, &by_host) != XW_OK)
            return SVCHOST_ERR_BAD_MESSAGE;
    }
    *domain_out = domain;
    *domain_len_out = dlen;
    *by_host_out = by_host;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Operation implementations.                                          */
/* ------------------------------------------------------------------ */

/* Grant only the ordinary current-user application source. The host bundle
 * string is never an identity credential. lsd publishes the launcher's
 * main executable's checked bundle record before the guest app runs. */
static int cfp_own_source(const xw_value *dict, const char *domain, int by_host) {
    const char *identity = lsd_main_bundle_id();
    xw_value v;
    const char *user;
    uint32_t len;
    int flag;
    if (by_host || !identity || cf_strcmp(domain, identity) != 0 ||
        cf_strcmp(domain, CFP_DOMAIN_GLOBAL) == 0 || cf_strcmp(domain, CFP_DOMAIN_ANY_APP) == 0)
        return 0;
    if (xw_dict_find_v(dict, CFP_KEY_CURRENT_APP_DOMAIN, &v) != XW_OK ||
        xw_as_bool(&v, &flag) != XW_OK || !flag) return 0;
    if (xw_dict_find_v(dict, CFP_KEY_USER, &v) != XW_OK ||
        xw_as_string(&v, &user, &len) != XW_OK || cf_strcmp(user, CFP_USER_CURRENT) != 0) return 0;
    /* A claimed host cannot grant access; a conflicting host is not the
     * ordinary main-app source either. */
    int host = xw_dict_find_v(dict, CFP_KEY_HOST_BUNDLE_ID, &v);
    if (host != XW_ERR_NOT_FOUND) {
        const char *name;
        if (host != XW_OK || xw_as_string(&v, &name, &len) != XW_OK || cf_strcmp(name, identity) != 0) return 0;
    }
    int rc = xw_dict_find_v(dict, CFP_KEY_IS_MANAGED, &v);
    return rc == XW_ERR_NOT_FOUND || (rc == XW_OK && xw_as_bool(&v, &flag) == XW_OK && !flag);
}

/* On success the caller owns one pinned Preferences directory fd through
 * the write and rename. An explicit invalid token never becomes implicit
 * authorization, including in nested requests. */
static int cfp_prepare_write(xw_reader *r, const xw_value *dict, const xw_value *token_dict,
                             const char *domain, int by_host, const char *file,
                             int *dirfd, bp_arena *arena, bp_value **root) {
    xw_value v;
    if (dict != token_dict && xw_dict_find_v(dict, CFP_KEY_ACCESS_TOKEN, &v) != XW_ERR_NOT_FOUND)
        return SVCHOST_ERR_BAD_MESSAGE;
    int token = xw_dict_find_v(token_dict, CFP_KEY_ACCESS_TOKEN, &v);
    int own = token == XW_ERR_NOT_FOUND && cfp_own_source(dict, domain, by_host);
    *dirfd = cfp_open_preferences(by_host);
    if (*dirfd < 0) return SVCHOST_ERR_BAD_MESSAGE;
    if (token != XW_ERR_NOT_FOUND && (token != XW_OK || cfp_validate_token(r, token_dict, *dirfd, file) != 0)) {
        cfp_close(*dirfd);
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    int existed = 0;
    int rc = cfp_read_domain(*dirfd, file, own, arena, root, &existed);
    if (rc == 0 && existed && token != XW_OK && !own) rc = SVCHOST_ERR_BAD_MESSAGE;
    if (rc != 0) cfp_close(*dirfd);
    return rc;
}

/* 23G90 sends strings and Booleans directly and other plist objects as
 * serialized bplist00. Unframed data retains the older opaque-data semantics. */
static int cfp_decode_set_value(bp_arena *arena, const xw_value *wire, bp_value **out) {
    if (wire->type == XW_TYPE_STRING) {
        const char *s;
        uint32_t len;
        if (xw_as_string(wire, &s, &len) != XW_OK) return SVCHOST_ERR_BAD_MESSAGE;
        *out = bp_new_string(arena, s);
    } else if (wire->type == XW_TYPE_BOOL) {
        int value;
        if (xw_as_bool(wire, &value) != XW_OK) return SVCHOST_ERR_BAD_MESSAGE;
        *out = bp_new_bool(arena, value);
    } else {
        const uint8_t *bytes;
        uint32_t len, desc;
        if (xw_as_data(wire, &bytes, &len, &desc) != XW_OK || !bytes)
            return SVCHOST_ERR_BAD_MESSAGE;
        if (len >= 8 && cf_memcmp(bytes, CFP_BPLIST_MAGIC, 8) == 0) {
            int rc = bp_parse(bytes, len, arena, out);
            if (rc == XW_ERR_NOSPACE) return SVCHOST_ERR_NO_MEMORY;
            return rc == XW_OK ? 0 : SVCHOST_ERR_BAD_MESSAGE;
        }
        *out = bp_new_data(arena, bytes, len);
    }
    return *out ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* A null XPC value is the 23G90 deletion marker. A missing Value is not. */
static int cfp_update_key(bp_arena *arena, bp_value *root, const char *key, const xw_value *value) {
    size_t len = cf_strlen(key);
    if (!len || len > CFP_MAX_KEY) return SVCHOST_ERR_BAD_MESSAGE;
    if (value->type == XW_TYPE_NULL) {
        bp_value **link = &root->child;
        while (*link && cf_strcmp((*link)->key, key)) link = &(*link)->next;
        if (*link) *link = (*link)->next;
        return 0;
    }
    bp_value *decoded = NULL;
    int rc = cfp_decode_set_value(arena, value, &decoded);
    if (rc) return rc;
    return bp_dict_set(arena, root, key, decoded) ? SVCHOST_ERR_NO_MEMORY : 0;
}

/* Op 1 set. A NULL key denotes the MultiKeySet dictionary carried in Value.
 * Decode the entire change set before publishing one replacement inode. */
static int cfp_apply_set(xw_reader *r, const xw_value *dict,
                         const xw_value *token_dict, const char *key) {
    const char *domain = NULL;
    uint32_t dlen = 0;
    int by_host = 0;
    xw_value v;
    char file[CFP_FILE_CAP];
    char path[CFP_MAX_PATH];
    bp_arena arena;
    bp_value *root = NULL;
    int dirfd;
    int rc = 0;
    if (cfp_read_scope(dict, &domain, &dlen, &by_host) != 0)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_dict_find_v(dict, CFP_KEY_VALUE, &v) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (cfp_domain_paths(domain, by_host, file, sizeof(file), path, sizeof(path)) != 0)
        return SVCHOST_ERR_BAD_MESSAGE;
    rc = cfp_prepare_write(r, dict, token_dict, domain, by_host, file, &dirfd, &arena, &root);
    if (rc != 0) return rc;
    if (key) {
        rc = cfp_update_key(&arena, root, key, &v);
    } else {
        xw_dict_iter it;
        if (xw_dict_iter_init_v(&v, &it) != XW_OK) rc = SVCHOST_ERR_BAD_MESSAGE;
        while (!rc) {
            xw_value change;
            const char *name;
            int next = xw_dict_next(&it, &name, &change);
            if (!next) break;
            rc = next < 0 ? SVCHOST_ERR_BAD_MESSAGE : cfp_update_key(&arena, root, name, &change);
        }
    }
    if (rc == 0) rc = cfp_write_domain(dirfd, file, root);
    cfp_close(dirfd);
    if (rc == 0) cfp_shmem_bump(file);
    return rc;
}

/* Op 8 [guess]: set multiple values from inline key/value pairs.
 * Every entry of the dict other than the ten known message keys is
 * one pair. String, int, uint, bool, double and inline data values
 * are converted to the matching bplist node; any other type fails
 * the whole operation with SVCHOST_ERR_BAD_MESSAGE. */
static int cfp_merge_pairs(bp_arena *arena, bp_value *root, const xw_value *dict) {
    int pairs = 0;
    xw_dict_iter it;
    const char *key = NULL;
    xw_value v;
    if (xw_dict_iter_init_v(dict, &it) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    for (;;) {
        int next = xw_dict_next(&it, &key, &v);
        bp_value *val = NULL;
        if (next == 0) break;
        if (next < 0) return SVCHOST_ERR_BAD_MESSAGE;
        if (key == NULL) return SVCHOST_ERR_BAD_MESSAGE;
        /* Skip the known message keys: the rest are pairs. */
        if (cf_strcmp(key, CFP_KEY_OPERATION) == 0 ||
            cf_strcmp(key, CFP_KEY_DOMAIN) == 0 ||
            cf_strcmp(key, CFP_KEY_USER) == 0 ||
            cf_strcmp(key, CFP_KEY_MESSAGES) == 0 ||
            cf_strcmp(key, CFP_KEY_KEY) == 0 ||
            cf_strcmp(key, CFP_KEY_VALUE) == 0 ||
            cf_strcmp(key, CFP_KEY_CURRENT_APP_DOMAIN) == 0 ||
            cf_strcmp(key, CFP_KEY_SYNC_WRITE) == 0 ||
            cf_strcmp(key, CFP_KEY_BY_HOST) == 0 ||
            cf_strcmp(key, CFP_KEY_ACCESS_TOKEN) == 0 ||
            cf_strcmp(key, CFP_KEY_IS_MANAGED) == 0 ||
            cf_strcmp(key, CFP_KEY_HOST_BUNDLE_ID) == 0)
            continue;
        if (cf_strlen(key) == 0 || cf_strlen(key) > CFP_MAX_KEY)
            return SVCHOST_ERR_BAD_MESSAGE;
        if (v.type == XW_TYPE_STRING) {
            const char *s = NULL;
            uint32_t slen = 0;
            if (xw_as_string(&v, &s, &slen) != XW_OK || s == NULL)
                return SVCHOST_ERR_BAD_MESSAGE;
            val = bp_new_string(arena, s);
        } else if (v.type == XW_TYPE_INT64) {
            int64_t n = 0;
            if (xw_as_int64(&v, &n) != XW_OK)
                return SVCHOST_ERR_BAD_MESSAGE;
            val = bp_new_int(arena, n);
        } else if (v.type == XW_TYPE_UINT64) {
            uint64_t n = 0;
            if (xw_as_uint64(&v, &n) != XW_OK)
                return SVCHOST_ERR_BAD_MESSAGE;
            val = bp_new_uint(arena, n);
        } else if (v.type == XW_TYPE_BOOL) {
            int b = 0;
            if (xw_as_bool(&v, &b) != XW_OK)
                return SVCHOST_ERR_BAD_MESSAGE;
            val = bp_new_bool(arena, b);
        } else if (v.type == XW_TYPE_DOUBLE) {
            double d = 0;
            if (xw_as_double(&v, &d) != XW_OK)
                return SVCHOST_ERR_BAD_MESSAGE;
            val = bp_new_real(arena, d);
        } else if (v.type == XW_TYPE_DATA) {
            const uint8_t *p = NULL;
            uint32_t dl = 0;
            uint32_t dd = XW_NO_DESC;
            if (xw_as_data(&v, &p, &dl, &dd) != XW_OK || p == NULL)
                return SVCHOST_ERR_BAD_MESSAGE;
            val = bp_new_data(arena, p, dl);
        } else {
            return SVCHOST_ERR_BAD_MESSAGE;
        }
        if (val == NULL) return SVCHOST_ERR_NO_MEMORY;
        if (bp_dict_set(arena, root, key, val) != 0)
            return SVCHOST_ERR_NO_MEMORY;
        pairs++;
    }
    return pairs ? 0 : SVCHOST_ERR_BAD_MESSAGE;
}

static int cfp_apply_set_multiple(xw_reader *r, const xw_value *dict, const xw_value *token_dict) {
    const char *domain;
    uint32_t dlen;
    int by_host, dirfd;
    char file[CFP_FILE_CAP], path[CFP_MAX_PATH];
    bp_arena arena;
    bp_value *root;
    if (cfp_read_scope(dict, &domain, &dlen, &by_host) != 0 ||
        cfp_domain_paths(domain, by_host, file, sizeof(file), path, sizeof(path)) != 0)
        return SVCHOST_ERR_BAD_MESSAGE;
    int rc = cfp_prepare_write(r, dict, token_dict, domain, by_host, file, &dirfd, &arena, &root);
    if (rc != 0) return rc;
    rc = cfp_merge_pairs(&arena, root, dict);
    if (rc == 0) rc = cfp_write_domain(dirfd, file, root);
    cfp_close(dirfd);
    if (rc == 0) cfp_shmem_bump(file);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Op 1 read: raw bplist loading and reply generation.                 */
/* ------------------------------------------------------------------ */

/* Per-batch read context for Op 5 multi messages (runs atomically under
 * ipc_lock, never persisted across separate IPC calls). Caches the opened
 * Preferences / ByHost directory fds, the most recently read raw plist in
 * g_cfp_file_buf, and up to CFP_BATCH_MISS_CAP absent (by_host, file) pairs
 * so launch-time batches (which repeat the same domains/absent ByHost files)
 * avoid redundant directory walks and disk reads while preserving full
 * external-change visibility across IPC calls. */
#define CFP_BATCH_MISS_CAP 8u

typedef struct {
    int prefs_dirfd;   /* -4096 = unopened, negative errno = failed */
    int byhost_dirfd;
    int last_valid;
    int last_by_host;
    char last_file[CFP_FILE_CAP];
    uint32_t last_raw_len;
    uint32_t miss_count;
    int miss_by_host[CFP_BATCH_MISS_CAP];
    char miss_file[CFP_BATCH_MISS_CAP][CFP_FILE_CAP];
} cfp_batch_ctx;

static void cfp_batch_init(cfp_batch_ctx *b) {
    b->prefs_dirfd = b->byhost_dirfd = -4096;
    b->last_valid = 0;
    b->last_by_host = 0;
    b->last_file[0] = '\0';
    b->last_raw_len = 0;
    b->miss_count = 0;
}

static void cfp_batch_invalidate(cfp_batch_ctx *b) {
    b->last_valid = 0;
    b->miss_count = 0;
}

static void cfp_batch_close(cfp_batch_ctx *b) {
    if (b->prefs_dirfd >= 0) {
        cfp_close(b->prefs_dirfd);
        b->prefs_dirfd = -4096;
    }
    if (b->byhost_dirfd >= 0) {
        cfp_close(b->byhost_dirfd);
        b->byhost_dirfd = -4096;
    }
}

static int cfp_batch_dirfd(cfp_batch_ctx *b, int by_host) {
    int *slot = by_host ? &b->byhost_dirfd : &b->prefs_dirfd;
    if (*slot == -4096) *slot = cfp_open_preferences(by_host);
    return *slot;
}

/* Read the raw bplist bytes of a domain plist file into g_cfp_file_buf.
 * Absent and empty domains succeed with zero bytes. Preserve I/O and size
 * failures so the caller does not cache them as an empty domain. */
static int cfp_read_domain_raw(cfp_batch_ctx *bctx, int by_host,
                               const char *file, uint32_t *out_len) {
    int dirfd = -1;
    int own_dirfd = 0;
    int fd = -1;
    uint32_t len = 0;
    *out_len = 0;
    if (bctx != NULL) {
        if (bctx->last_valid && bctx->last_by_host == by_host &&
            cf_strcmp(bctx->last_file, file) == 0) {
            *out_len = bctx->last_raw_len;
            return 0;
        }
        for (uint32_t i = 0; i < bctx->miss_count; i++) {
            if (bctx->miss_by_host[i] == by_host &&
                cf_strcmp(bctx->miss_file[i], file) == 0) {
                return 0; /* cached missing file */
            }
        }
        dirfd = cfp_batch_dirfd(bctx, by_host);
    } else {
        dirfd = cfp_open_preferences(by_host);
        own_dirfd = 1;
    }
    if (dirfd < 0) return dirfd == -2 ? 0 : SVCHOST_ERR_BAD_MESSAGE;
    fd = cfp_openat(dirfd, file, CFP_O_RDONLY | CFP_NOFOLLOW | 04000 /* O_NONBLOCK */, 0);
    if (fd < 0) {
        if (own_dirfd) cfp_close(dirfd);
        if (fd != -2 /* ENOENT */) return SVCHOST_ERR_BAD_MESSAGE;
        if (bctx != NULL && bctx->miss_count < CFP_BATCH_MISS_CAP) {
            size_t flen = cf_strlen(file);
            if (flen + 1 <= CFP_FILE_CAP) {
                bctx->miss_by_host[bctx->miss_count] = by_host;
                cf_memcpy(bctx->miss_file[bctx->miss_count], file, flen + 1);
                bctx->miss_count++;
            }
        }
        return 0;
    }
    if (bctx) bctx->last_valid = 0;
    int rc = cfp_read_bytes(fd, &len);
    cfp_close(fd);
    if (own_dirfd) cfp_close(dirfd);
    if (rc || !len) return rc;
    if (len < 8 || cf_memcmp(g_cfp_file_buf, CFP_BPLIST_MAGIC, 8) != 0) {
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    *out_len = len;
    if (bctx != NULL) {
        size_t flen = cf_strlen(file);
        if (flen + 1 <= CFP_FILE_CAP) {
            bctx->last_valid = 1;
            bctx->last_by_host = by_host;
            cf_memcpy(bctx->last_file, file, flen + 1);
            bctx->last_raw_len = len;
        } else {
            bctx->last_valid = 0;
        }
    }
    return 0;
}

static int cfp_launch_flag(const char *name) {
    const char *value = lsk_getenv(name);
    return value && cf_strcmp(value, "1") == 0;
}

/* UIKit snapshots this suite before UIApplication starts its update scheduler,
 * potentially even before the 50th Mach send installs the display-link IMPs.
 * Supply the software display's default in the ordinary suite read, without
 * writing the container or changing managed, ByHost or explicit preferences. */
static int cfp_software_clock_source(const xw_value *dict, const char *domain, int by_host) {
    if (by_host || cf_strcmp(domain, "com.apple.UIKit") != 0) return 0;
    if (cfp_launch_flag("IOSWINE_NO_CADISPLAYLINK") ||
        !(cfp_launch_flag("IOSWINE_SNAPSHOT") || cfp_launch_flag("IOSWINE_CARENDER") ||
          cfp_launch_flag("IOSWINE_CA_LAYERS"))) return 0;
    xw_value field;
    int managed = 0;
    if (xw_dict_find_v(dict, CFP_KEY_IS_MANAGED, &field) == XW_OK &&
        (xw_as_bool(&field, &managed) != XW_OK || managed)) return 0;
    if (xw_dict_find_v(dict, CFP_KEY_USER, &field) == XW_ERR_NOT_FOUND) return 1;
    const char *user;
    uint32_t len;
    return xw_as_string(&field, &user, &len) == XW_OK && cf_strcmp(user, CFP_USER_CURRENT) == 0;
}

/* Keep the original bytes if the key exists or parsing/serialization fails.
 * Only a successful overlay replaces the read reply. */
static uint32_t cfp_add_clock_default(uint32_t raw_len, uint8_t *out, uint32_t cap) {
    const char *key = "UpdateCycleEnabled";
    bp_arena arena;
    bp_value *root;
    uint32_t len;
    bp_arena_init(&arena, g_cfp_arena_buf, sizeof(g_cfp_arena_buf));
    if (raw_len == 0) root = bp_new(&arena, BP_DICT);
    else if (bp_parse(g_cfp_file_buf, raw_len, &arena, &root) != 0) return 0;
    if (!root || root->type != BP_DICT || bp_dict_get(root, key)) return 0;
    if (bp_dict_set(&arena, root, key, bp_new_bool(&arena, 0)) != 0 ||
        bp_write(root, out, cap, &len) != 0) return 0;
    return len;
}

/* Op 1 read: reply with domain plist data if present, or an empty dict.
 * [src: 0x183569874, 0x18357d12c, 0x18357d4d4].
 * Builds a dictionary in reply. Missing domain file or directory
 * succeeds with an empty dictionary {} (never error 22).
 * Returns 0 on success, or SVCHOST_ERR_BAD_MESSAGE if scope is invalid. */
static int cfp_apply_read(xw_reader *r, const xw_value *dict,
                          xw_builder *reply, cfp_batch_ctx *bctx) {
    const char *domain = NULL;
    uint32_t dlen = 0;
    int by_host = 0;
    char file[CFP_FILE_CAP];
    char path[CFP_MAX_PATH];
    uint32_t raw_len = 0;
    uint32_t slot = 0;
    uint32_t state = 0;
    (void)r;
    if (cfp_read_scope(dict, &domain, &dlen, &by_host) != 0)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (cfp_domain_paths(domain, by_host, file, sizeof(file), path, sizeof(path)) != 0)
        return SVCHOST_ERR_BAD_MESSAGE;
    slot = cfp_shmem_slot_for(file);
    state = cfp_shmem_state(slot);
    if (xw_dict_begin(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    int read_error = cfp_read_domain_raw(bctx, by_host, file, &raw_len);
    if (read_error) return read_error;
    const uint8_t *data = g_cfp_file_buf;
    uint8_t overlay[SVCHOST_MAX_REPLY_BODY];
    if (raw_len < sizeof(overlay) && cfp_software_clock_source(dict, domain, by_host)) {
        /* xpcwire pads the key and data to four bytes, with two u32s for
         * the data type and size. Don't displace a user's otherwise-fitting plist. */
        const uint32_t framing = ((sizeof(CFP_KEY_PLIST_DATA) + 3u) & ~3u) + 8u;
        uint32_t space = (reply->cap - reply->len) & ~3u;
        if (space > framing) {
            space -= framing;
            if (space > sizeof(overlay)) space = sizeof(overlay);
            uint32_t len = cfp_add_clock_default(raw_len, overlay, space);
            if (len) {
                data = overlay;
                raw_len = len;
            }
        }
    }
    if (raw_len) {
        if (xw_dict_add_data(reply, CFP_KEY_PLIST_DATA,
                             data, raw_len) != XW_OK) {
            return SVCHOST_ERR_NO_MEMORY;
        }
    }
    /* Emit shmem cache-validation fields when the backing /dev/shm page is
     * available and there is enough reply budget (keeps Op 5 multi batches
     * within SVCHOST_MAX_REPLY). */
    if (g_cfp_shmem_backed && reply->err == XW_OK &&
        reply->cap >= reply->len && (reply->cap - reply->len) >= 136u) {
        if (xw_dict_add_string(reply, CFP_KEY_SHMEM_NAME,
                               g_cfp_shmem_name) != XW_OK ||
            xw_dict_add_int64(reply, CFP_KEY_SHMEM_INDEX,
                              (int64_t)slot) != XW_OK ||
            xw_dict_add_uint64(reply, CFP_KEY_SHMEM_STATE,
                               (uint64_t)state) != XW_OK) {
            return SVCHOST_ERR_NO_MEMORY;
        }
    }
    if (xw_dict_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

static int cfp_op_one(xw_reader *r, const xw_value *dict, const xw_value *token_dict,
                      xw_builder *reply, cfp_batch_ctx *batch) {
    xw_value marker, k;
    const char *key = NULL;
    uint32_t len;
    int multi = 0;
    int m = xw_dict_find_v(dict, "MultiKeySet", &marker);
    if (m != XW_ERR_NOT_FOUND && (m != XW_OK || xw_as_bool(&marker, &multi))) return SVCHOST_ERR_BAD_MESSAGE;
    int found = xw_dict_find_v(dict, CFP_KEY_KEY, &k);
    if (found != XW_ERR_NOT_FOUND && (found != XW_OK || multi || xw_as_string(&k, &key, &len)))
        return SVCHOST_ERR_BAD_MESSAGE;
    if (!multi && !key) return cfp_apply_read(r, dict, reply, batch);
    int rc = cfp_apply_set(r, dict, token_dict, key);
    if (rc) return rc;
    if (batch) cfp_batch_invalidate(batch);
    return xw_dict_begin(reply) || xw_dict_end(reply) ? SVCHOST_ERR_NO_MEMORY : 0;
}

/* Op 5: multi-message batch. Applies each element of
 * CFPreferencesMessages in order, with the access token taken from the
 * outer message, and builds a reply dictionary containing a
 * CFPreferencesMessages array of per-message replies in order
 * [src: 0x183570fd8, 0x183571220, 0x18357127c, 0x18357cd8c].
 * Null entries in the request are answered with null [src: 0x183571228];
 * Op 1 read entries are answered with domain plist data or an empty dict
 * [src: 0x183569874, 0x18357d4d4]; Op 1 set entries and sync no-ops are
 * answered with an empty dict. */
static int cfp_handle_multi(xw_reader *r, const xw_value *root,
                            xw_builder *reply) {
    xw_value arr;
    uint32_t n = 0;
    uint32_t i = 0;
    cfp_batch_ctx bctx;
    int out_rc = 0;
    if (xw_dict_find_v(root, CFP_KEY_MESSAGES, &arr) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (arr.type != XW_TYPE_ARRAY) return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_array_len_v(&arr, &n) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_dict_begin(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    if (xw_dict_add_array_begin(reply, CFP_KEY_MESSAGES) != XW_OK)
        return SVCHOST_ERR_NO_MEMORY;
    cfp_batch_init(&bctx);
    for (i = 0; i < n; i++) {
        xw_value elem;
        if (xw_array_at_v(&arr, i, &elem) != XW_OK) {
            out_rc = SVCHOST_ERR_BAD_MESSAGE;
            break;
        }
        if (elem.type == XW_TYPE_NULL) {
            /* [src: 0x183571228] xpc_null_create */
            if (xw_add_null(reply) != XW_OK) {
                out_rc = SVCHOST_ERR_NO_MEMORY;
                break;
            }
        } else if (elem.type == XW_TYPE_DICTIONARY) {
            xw_value opv;
            int64_t sub_op = 0;
            if (xw_dict_find_v(&elem, CFP_KEY_OPERATION, &opv) != XW_OK ||
                xw_as_int64(&opv, &sub_op) != XW_OK) {
                if (xw_add_null(reply) != XW_OK) {
                    out_rc = SVCHOST_ERR_NO_MEMORY;
                    break;
                }
            } else if (sub_op == CFP_OP_SET) {
                out_rc = cfp_op_one(r, &elem, root, reply, &bctx);
                if (out_rc) break;
            } else if (sub_op == CFP_OP_SET_MULTIPLE) {
                int rc = cfp_apply_set_multiple(r, &elem, root);
                cfp_batch_invalidate(&bctx);
                if (rc != 0) {
                    out_rc = rc;
                    break;
                }
                if (xw_dict_begin(reply) != XW_OK ||
                    xw_dict_end(reply) != XW_OK) {
                    out_rc = SVCHOST_ERR_NO_MEMORY;
                    break;
                }
            } else if (sub_op == CFP_OP_NO_REPLY_A || sub_op == CFP_OP_NO_REPLY_B) {
                if (xw_dict_begin(reply) != XW_OK ||
                    xw_dict_end(reply) != XW_OK) {
                    out_rc = SVCHOST_ERR_NO_MEMORY;
                    break;
                }
            } else {
                if (xw_dict_begin(reply) != XW_OK ||
                    xw_dict_end(reply) != XW_OK) {
                    out_rc = SVCHOST_ERR_NO_MEMORY;
                    break;
                }
            }
        } else {
            if (xw_add_null(reply) != XW_OK) {
                out_rc = SVCHOST_ERR_NO_MEMORY;
                break;
            }
        }
    }
    cfp_batch_close(&bctx);
    if (out_rc != 0) return out_rc;
    if (xw_array_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    if (xw_dict_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

/* ------------------------------------------------------------------ */
/* svchost handler.                                                    */
/* ------------------------------------------------------------------ */

static int cfp_dispatch(xw_reader *msg, xw_builder *reply) {
    xw_value root;
    xw_value opv;
    int64_t op = 0;
    int rc = 0;
    /* Verbatim trace (no-op when tracing is off). */
    (void)bsxpc_log_dict(msg, CFP_TRACE_PREFIX);
    if (xw_reader_root(msg, &root) != XW_OK ||
        root.type != XW_TYPE_DICTIONARY)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_dict_find_v(&root, CFP_KEY_OPERATION, &opv) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_as_int64(&opv, &op) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    switch (op) {
    case CFP_OP_SET:
        return cfp_op_one(msg, &root, &root, reply, NULL);
    case CFP_OP_SET_MULTIPLE:
        rc = cfp_apply_set_multiple(msg, &root, &root);
        if (rc != 0) return rc;
        if (xw_dict_begin(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
        if (xw_dict_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
        return 0;
    case CFP_OP_MULTI:
        return cfp_handle_multi(msg, &root, reply);
    case CFP_OP_NO_REPLY_A:
    case CFP_OP_NO_REPLY_B:
        /* [guess] synchronize-style no-op. */
        if (xw_dict_begin(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
        if (xw_dict_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
        return 0;
    default:
        /* Covers the unknown-number ops (get, copy-values, sync,
         * list): CFP_OP_GET etc. are -1 and can never match a real
         * operation number, so they land here until the first
         * device trace supplies the numbers. */
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    }
}

int cfprefsd_svchost_handler(xw_reader *msg, xw_builder *reply, void *ctx) {
    (void)ctx;
    int rc = cfp_dispatch(msg, reply);
    if (!rc) return 0;
    /* CFPrefsPlistSource tests this key before interpreting a missing plist
     * as an empty domain. Preserve the numeric error for raw XPC callers. */
    if (xw_builder_init(reply, reply->buf, reply->cap) || xw_dict_begin(reply) ||
        xw_dict_add_int64(reply, CFP_KEY_ERROR, rc) ||
        xw_dict_add_string(reply, "CFPreferencesErrorDescription", "Preference request failed") ||
        xw_dict_end(reply)) return rc;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Kobject entry point (svchost_process_msg shape).                    */
/* ------------------------------------------------------------------ */

/* Build the minimal {"error": code} reply body. Returns 0 and sets
 * *out_len, or -1 if it does not fit. */
static int cf_build_error_body(uint8_t *body, size_t cap, int64_t code,
                               uint32_t *out_len) {
    xw_builder b;
    if (xw_builder_init(&b, body, cap) != XW_OK) return -1;
    if (xw_dict_begin(&b) != XW_OK) return -1;
    if (xw_dict_add_int64(&b, CFP_KEY_ERROR, code) != XW_OK)
        return -1;
    if (xw_dict_end(&b) != XW_OK) return -1;
    *out_len = (uint32_t)xw_builder_len(&b);
    return 0;
}

/* Fill a reply header in reply_buf for a body of body_len bytes. */
static void cf_fill_reply_header(uint8_t *reply_buf, uint32_t body_len,
                                 mach_port_name_t reply_port) {
    mach_msg_header_t *rep = (mach_msg_header_t *)reply_buf;
    rep->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep->msgh_size = sizeof(mach_msg_header_t) + body_len;
    rep->msgh_remote_port = reply_port;
    rep->msgh_local_port = MACH_PORT_NULL;
    rep->msgh_voucher_port = MACH_PORT_NULL;
    rep->msgh_id = SVCHOST_REPLY_MSGH_ID;
}

int cfprefsd_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                         uint8_t *reply_buf, uint32_t max_reply_size,
                         uint32_t *out_reply_size) {
    if (!hdr || send_size < sizeof(mach_msg_header_t) || !reply_buf ||
        !out_reply_size) {
        return 0;
    }
    /* The smallest reply we can ever build is the 40-byte error dict,
     * so a smaller buffer cannot satisfy the never-drop-a-reply rule. */
    if (max_reply_size < sizeof(mach_msg_header_t) + 40) return 0;

    mach_port_name_t reply_port = hdr->msgh_local_port;
    uint8_t *body = reply_buf + sizeof(mach_msg_header_t);
    uint32_t body_cap = max_reply_size - sizeof(mach_msg_header_t);
    int one_way = (reply_port == MACH_PORT_NULL);
    int64_t err_code = 0;
    uint32_t body_len = 0;

    {
        xw_envelope env;
        xw_reader rd;
        int parse_ok = 0;
        /* Zero the reader first: bsxpc_log_dict needs a defined
         * state from a failed init (see bsxpc.h). */
        cf_memset(&rd, 0, sizeof(rd));
        if (xw_envelope_parse(hdr, send_size, &env) == XW_OK &&
            xw_reader_init(&rd, env.payload, env.payload_len,
                           env.descs, env.ndescs) == XW_OK) {
            parse_ok = 1;
        }
        if (!parse_ok) {
            err_code = SVCHOST_ERR_BAD_MESSAGE;
        } else {
            xw_builder b;
            if (xw_builder_init(&b, body, body_cap) != XW_OK) {
                err_code = SVCHOST_ERR_NO_MEMORY;
            } else {
                int hr = cfprefsd_svchost_handler(&rd, &b, NULL);
                if (hr == 0) {
                    body_len = (uint32_t)xw_builder_len(&b);
                } else {
                    err_code = hr;
                }
            }
        }
    }

    if (err_code != 0) {
        if (cf_build_error_body(body, body_cap, err_code,
                                &body_len) != 0) {
            return 0;
        }
    }

    if (one_way) {
        *out_reply_size = 0;
        return 1;
    }

    cf_fill_reply_header(reply_buf, body_len, reply_port);
    *out_reply_size = sizeof(mach_msg_header_t) + body_len;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Init.                                                               */
/* ------------------------------------------------------------------ */

int cfprefsd_init(void) {
    int rc = 0;
    if (g_cfp_inited) return KERN_SUCCESS;
    /* The guest launcher supplies CFFIXED_USER_HOME/HOME in the environment.
     * Resolve that root before serving requests unless already configured.
     * A bad home still fails domain I/O without disabling other services. */
    if (!container_home()) (void)container_setup();
    cfp_shmem_init();
    rc = svchost_register(CFP_SVC_AGENT, cfprefsd_svchost_handler,
                          NULL, NULL);
    if (rc != KERN_SUCCESS) return rc;
    rc = svchost_register(CFP_SVC_DAEMON, cfprefsd_svchost_handler,
                          NULL, NULL);
    if (rc != KERN_SUCCESS) return rc;
    g_cfp_inited = 1;
    return KERN_SUCCESS;
}
