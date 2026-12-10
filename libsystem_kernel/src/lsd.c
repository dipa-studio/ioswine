/*
 * lsd.c: fake LaunchServices daemon for ioswine (task 009, S4 lane).
 *
 * Serves the running app own bundle record over the three
 * registered Mach services (xpc, mapdb, modifydb) so that
 * UIApplicationMain and the first UIKit/Foundation calls that
 * resolve the app own identity do not block. The record is built
 * fresh on every reply from the main executable's Info.plist, the
 * container paths from container.h, and the entitlements from
 * csops.h when csops info has been supplied with
 * lsd_set_csops_info. The two containers must have different UUIDs;
 * that is the container lane job, and this service never fabricates
 * a path: when a container path is unset the record omits the URL
 * fields instead.
 *
 * The request keys, operation codes and reply shape are placeholders: no published trace
 * gives the real LS wire format, and the raw-dict vs NSXPC question
 * is unresolved. The handler tries both parsings: a plain XPC dict
 * with an operation key first, then a raw-byte scan of the body for
 * the own bundle id (the NSXPC fallback). Every incoming message is
 * logged verbatim with bsxpc_log_dict when tracing is enabled, so
 * the first device trace corrects the table in lsd_names.h with a
 * small diff. The host-test-only shape is never presented as the
 * real protocol.
 *
 * The other Mach names from the macOS plist (open, openurl, plugin,
 * icons, advertisingidentifiers, diagnostics, dissemination) are
 * deliberately NOT registered: a lookup for one of them fails fast
 * at the launchd shim instead of hanging, and a request for one of
 * those functions arriving on the xpc service is logged verbatim and
 * answered with an error, never dropped. This service cannot observe
 * a bootstrap_look_up call directly; the trace shows whether
 * anything asks for those functions by whether the client asks for
 * them on the xpc service.
 *
 * Handlers are pure dict transforms: no ipc_lock takers, no
 * blocking, no allocation. The entitlements plist is parsed into a
 * static arena buffer; that is safe because handlers run serialized
 * under ipc_lock (see svchost.c). Replies are built with the
 * xpcwire builder and must fit SVCHOST_MAX_REPLY_BODY whatever
 * buffer the caller passed (the ipc.c dispatch branch only provides
 * SVCHOST_MAX_REPLY bytes total); the builders below clamp the cap
 * to it. On overflow, retry without entitlements. If the bundle's
 * own metadata still does not fit (e.g. a long URL scheme list),
 * keep the bundle identifier and installed/launchable flags.
 *
 * Style: freestanding C, same as svchost.c / fakeboard.c. No libc.
 * Wire keys live in lsd_names.h. Dispatch is if/switch chains, never a
 * function-pointer table in static data.
 *
 * No em dashes are used in this file.
 */
#include "lsd.h"
#include "lsd_names.h"
#include "bsxpc.h"
#include "bplist.h"
#include "container.h"
#include "linux.h"

/* Implemented by bsd.c on target. F_GETPATH returns up to 1024 bytes. */
extern int open(const char *path, int flags, ...);
extern int openat(int dirfd, const char *path, int flags, ...);
extern long read(int fd, void *buf, size_t len);
extern long pread(int fd, void *buf, size_t len, long offset);
extern int close(int fd);
extern int getpid(void);
extern int lsd_fcntl(int fd, int cmd, ...) __asm__("_fcntl");

/* Scratch sizes. */
#define LSD_URL_BUF 512        /* one file:// container URL */
#define LSD_BP_ARENA_BUF 4096  /* entitlements plist arena */
#define LSD_BP_MAX_DEPTH 8     /* entitlements bp to xw nesting cap */
#define LSD_TEAM_BUF 128       /* longest team ID carried in a record incl. NUL */

/* ------------------------------------------------------------------ */
/* Freestanding helpers.                                               */
/* ------------------------------------------------------------------ */

static size_t lsd_strlen(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

static int lsd_strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

static int lsd_id_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-';
}

/* Omit an unassigned or unrepresentable directory URL. */
static int lsd_add_directory_url(xw_builder *b, const char *key, const char *path) {
    static const char hex[] = "0123456789ABCDEF";
    char url[LSD_URL_BUF];
    size_t pos = sizeof(LSD_URL_FILE_PREFIX) - 1;
    if (!path || path[0] != '/') return XW_OK;
    for (size_t i = 0; i < pos; i++) url[i] = LSD_URL_FILE_PREFIX[i];
    while (*path) {
        unsigned char c = (unsigned char)*path++;
        if (c == '/' || lsd_id_char(c) || c == '_' || c == '~') {
            if (pos + 2 >= sizeof(url)) return XW_OK;
            url[pos++] = (char)c;
        } else {
            if (pos + 4 >= sizeof(url)) return XW_OK;
            url[pos++] = '%';
            url[pos++] = hex[c >> 4];
            url[pos++] = hex[c & 15];
        }
    }
    if (url[pos - 1] != '/') url[pos++] = '/';
    url[pos] = 0;
    return xw_dict_add_string(b, key, url);
}

/* ------------------------------------------------------------------ */
/* Static state.                                                       */
/* ------------------------------------------------------------------ */

static int g_lsd_inited = 0;
static mach_port_name_t g_lsd_ports[LSD_NUM_SERVICES];
static int g_lsd_ctx[LSD_NUM_SERVICES] = { 0, 1, 2 };
static const csops_info *g_lsd_csops = NULL;
static const bp_value *g_lsd_info;
static const char *g_lsd_bundle_id;
static char g_lsd_app_dir[CONTAINER_MAX_PATH];
static uint8_t g_lsd_info_arena[256 * 1024] __attribute__((aligned(8)));
/* Entitlements plist arena (see the file header: handlers run
 * serialized under ipc_lock, so one static buffer is safe). */
static uint8_t g_lsd_bp_arena_buf[LSD_BP_ARENA_BUF];
static uint8_t g_lsd_ent_xml[65536];
static uint32_t g_lsd_ent_xml_len;
static uint8_t g_lsd_ent_der[65536];
static uint32_t g_lsd_ent_der_len;
static csops_info g_lsd_self_csops;
static int g_lsd_self_csops_loaded;

static uint32_t lsd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t lsd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int lsd_pread_all(int fd, uint8_t *buf, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        long n = pread(fd, buf + done, len - done, (long)(off + done));
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static void lsd_load_exe_csops(const char *exe) {
    g_lsd_ent_xml_len = 0;
    g_lsd_ent_der_len = 0;
    g_lsd_self_csops_loaded = 0;
    if (!exe || !*exe) return;
    int fd = open(exe, 0);
    if (fd < 0) return;
    uint8_t hdr[32];
    uint64_t slice_off = 0;
    if (!lsd_pread_all(fd, hdr, sizeof(hdr), 0)) { close(fd); return; }
    uint32_t magic_le = lsd_le32(hdr);
    uint32_t magic_be = lsd_be32(hdr);
    if (magic_be == 0xcafebabeu) {
        uint32_t nfat = lsd_be32(hdr + 4);
        if (nfat > 16) nfat = 16;
        int found = 0;
        for (uint32_t i = 0; i < nfat; i++) {
            uint8_t arch[20];
            if (!lsd_pread_all(fd, arch, sizeof(arch), 8u + (uint64_t)i * 20u)) break;
            if (lsd_be32(arch) == 0x0100000cu /* CPU_TYPE_ARM64 */) {
                slice_off = lsd_be32(arch + 8);
                found = 1;
                break;
            }
        }
        if (!found || !lsd_pread_all(fd, hdr, sizeof(hdr), slice_off)) { close(fd); return; }
        magic_le = lsd_le32(hdr);
    }
    if (magic_le != 0xfeedfacfu) { close(fd); return; }
    uint32_t ncmds = lsd_le32(hdr + 16);
    uint32_t sizeofcmds = lsd_le32(hdr + 20);
    if (ncmds > 4096 || sizeofcmds > 1024u * 1024u) { close(fd); return; }
    uint64_t lc_off = slice_off + 32u;
    uint64_t lc_end = lc_off + sizeofcmds;
    uint32_t sig_off = 0, sig_size = 0;
    for (uint32_t i = 0; i < ncmds && lc_off + 8u <= lc_end; i++) {
        uint8_t lc[16];
        if (!lsd_pread_all(fd, lc, 8u, lc_off)) break;
        uint32_t cmd = lsd_le32(lc);
        uint32_t cmdsize = lsd_le32(lc + 4);
        if (cmdsize < 8u || lc_off + cmdsize > lc_end) break;
        if (cmd == 0x1du /* LC_CODE_SIGNATURE */ && cmdsize >= 16u) {
            if (lsd_pread_all(fd, lc + 8, 8u, lc_off + 8u)) {
                sig_off = lsd_le32(lc + 8);
                sig_size = lsd_le32(lc + 12);
            }
            break;
        }
        lc_off += cmdsize;
    }
    if (!sig_off || sig_size < 12u) { close(fd); return; }
    uint64_t sb_base = slice_off + (uint64_t)sig_off;
    uint8_t sb[12];
    if (!lsd_pread_all(fd, sb, sizeof(sb), sb_base)) { close(fd); return; }
    if (lsd_be32(sb) != CS_MAGIC_SUPERBLOB) { close(fd); return; }
    uint32_t sb_len = lsd_be32(sb + 4);
    uint32_t count = lsd_be32(sb + 8);
    if (sb_len < 12u || sb_len > sig_size || count > 32u) { close(fd); return; }
    for (uint32_t i = 0; i < count; i++) {
        uint8_t idx[8];
        if (!lsd_pread_all(fd, idx, sizeof(idx), sb_base + 12u + (uint64_t)i * 8u)) break;
        uint32_t stype = lsd_be32(idx);
        uint32_t soff = lsd_be32(idx + 4);
        if ((uint64_t)soff + 8u > sb_len) continue;
        uint8_t bhdr[8];
        if (!lsd_pread_all(fd, bhdr, sizeof(bhdr), sb_base + soff)) continue;
        uint32_t bmagic = lsd_be32(bhdr);
        uint32_t blen = lsd_be32(bhdr + 4);
        if (blen < 8u || (uint64_t)soff + blen > sb_len) continue;
        if (stype == CS_SLOT_ENTITLEMENTS && bmagic == CS_MAGIC_ENTITLEMENTS &&
            blen <= sizeof(g_lsd_ent_xml) && g_lsd_ent_xml_len == 0) {
            if (lsd_pread_all(fd, g_lsd_ent_xml, blen, sb_base + soff))
                g_lsd_ent_xml_len = blen;
        } else if (stype == CS_SLOT_DER_ENTITLEMENTS && bmagic == CS_MAGIC_DER_ENTITLEMENTS &&
                   blen <= sizeof(g_lsd_ent_der) && g_lsd_ent_der_len == 0) {
            if (lsd_pread_all(fd, g_lsd_ent_der, blen, sb_base + soff))
                g_lsd_ent_der_len = blen;
        }
    }
    close(fd);
    for (size_t i = 0; i < sizeof(g_lsd_self_csops); i++) ((uint8_t *)&g_lsd_self_csops)[i] = 0;
    if (g_lsd_ent_xml_len >= 8u) {
        g_lsd_self_csops.has_entitlements = 1;
        g_lsd_self_csops.entitlements_is_der = 0;
        g_lsd_self_csops.entitlements_blob = g_lsd_ent_xml;
        g_lsd_self_csops.entitlements_blob_len = g_lsd_ent_xml_len;
        g_lsd_self_csops.entitlements = g_lsd_ent_xml + 8;
        g_lsd_self_csops.entitlements_len = g_lsd_ent_xml_len - 8;
    }
    if (g_lsd_ent_der_len >= 8u) {
        g_lsd_self_csops.der_entitlements_blob = g_lsd_ent_der;
        g_lsd_self_csops.der_entitlements_blob_len = g_lsd_ent_der_len;
        if (!g_lsd_self_csops.has_entitlements) {
            g_lsd_self_csops.has_entitlements = 1;
            g_lsd_self_csops.entitlements_is_der = 1;
            g_lsd_self_csops.entitlements_blob = g_lsd_ent_der;
            g_lsd_self_csops.entitlements_blob_len = g_lsd_ent_der_len;
            g_lsd_self_csops.entitlements = g_lsd_ent_der + 8;
            g_lsd_self_csops.entitlements_len = g_lsd_ent_der_len - 8;
        }
    }
    if (g_lsd_self_csops.has_entitlements) {
        g_lsd_self_csops_loaded = 1;
        if (!g_lsd_csops) g_lsd_csops = &g_lsd_self_csops;
    }
}

int lsd_csops_self(int pid, uint32_t ops, void *useraddr, size_t usersize,
                   const void *token, int *err_out) {
    if (!g_lsd_self_csops_loaded) return 0;
    int self_pid = getpid();
    if (pid != 0 && pid != self_pid) return 0;
    if (token) {
        int32_t tok_pid = ((const int32_t *)token)[5];
        if (tok_pid != 0 && tok_pid != self_pid) return 0;
    }
    if (ops == CS_OPS_STATUS) {
        if (!useraddr || usersize < 4u) { *err_out = 34 /* ERANGE */; return 1; }
        uint32_t status = 0x00000003u; /* CS_VALID | CS_ADHOC */
        for (size_t i = 0; i < 4u; i++) ((uint8_t *)useraddr)[i] = ((const uint8_t *)&status)[i];
        *err_out = 0;
        return 1;
    }
    const uint8_t *blob = NULL;
    uint32_t blen = 0;
    if (ops == CS_OPS_ENTITLEMENTS_BLOB) {
        blob = g_lsd_ent_xml_len >= 8u ? g_lsd_ent_xml : NULL;
        blen = g_lsd_ent_xml_len;
    } else if (ops == CS_OPS_DER_ENTITLEMENTS_BLOB) {
        blob = g_lsd_ent_der_len >= 8u ? g_lsd_ent_der : NULL;
        blen = g_lsd_ent_der_len;
    } else {
        return 0;
    }
    if (!blob) {
        *err_out = 2 /* ENOENT */;
        return 1;
    }
    if (!useraddr || usersize < 8u) {
        *err_out = 34 /* ERANGE */;
        return 1;
    }
    if (usersize < blen) {
        for (size_t i = 0; i < 8u; i++) ((uint8_t *)useraddr)[i] = blob[i];
        *err_out = 34 /* ERANGE */;
        return 1;
    }
    for (uint32_t i = 0; i < blen; i++) ((uint8_t *)useraddr)[i] = blob[i];
    *err_out = 0;
    return 1;
}

void lsd_set_csops_info(const csops_info *info) {
    g_lsd_csops = info;
}

static const char *lsd_plist_string(const bp_value *value) {
    if (!value || value->type != BP_STRING || !value->s || value->len < 2)
        return NULL;
    const char *s = (const char *)value->s;
    return lsd_strlen(s) + 1 == value->len ? s : NULL;
}

static const bp_value *lsd_read_info(int dirfd) {
    /* The existing freestanding csops plist reader accepts both XML and
     * bplist dictionaries and owns no file or signing state. */
    static uint8_t bytes[64 * 1024 + 1];
    size_t len = 0;
    int fd = openat(dirfd, "Info.plist", 0);
    if (fd < 0) return NULL;
    long n;
    do {
        n = read(fd, bytes + len, sizeof(bytes) - len);
        if (n > 0) len += (size_t)n;
    } while (n > 0 && len < sizeof(bytes));
    close(fd);
    if (n != 0 || len == 0) return NULL;
    bp_arena arena;
    bp_arena_init(&arena, g_lsd_info_arena, sizeof(g_lsd_info_arena));
    const csops_info payload = { .entitlements = bytes, .entitlements_len = (uint32_t)len,
                                 .has_entitlements = 1 };
    return csops_entitlements_plist(&payload, &arena);
}

void lsd_load_main_bundle(const char *const apple[]) {
    static const char prefix[] = "executable_path=";
    const char *exe = NULL;
    if (g_lsd_inited) return;
    g_lsd_info = NULL;
    g_lsd_bundle_id = NULL;
    g_lsd_app_dir[0] = 0;
    for (; apple && *apple; apple++) {
        size_t i = 0;
        while (prefix[i] && prefix[i] == (*apple)[i]) i++;
        if (!prefix[i]) {
            exe = *apple + i;
            break;
        }
    }
    if (!exe) return;
    lsd_load_exe_csops(exe);
    const char *basename = exe;
    for (const char *p = exe; *p; p++) if (*p == '/') basename = p + 1;
    if (!*basename) return;
    size_t len = (size_t)(basename - exe);
    char dir[CONTAINER_MAX_PATH];
    if (len >= sizeof(dir)) return;
    for (size_t i = 0; i < len; i++) dir[i] = exe[i];
    if (len == 0) dir[len++] = '.';
    dir[len] = 0;
    int dirfd = open(dir, 0);
    if (dirfd < 0) return;
    const bp_value *info = NULL;
    if (lsd_fcntl(dirfd, 50 /* F_GETPATH */, g_lsd_app_dir) == 0) {
        len = lsd_strlen(g_lsd_app_dir);
        if (len >= 4 && len < sizeof(g_lsd_app_dir) - 1 &&
            lsd_strcmp(g_lsd_app_dir + len - 4, ".app") == 0)
            info = lsd_read_info(dirfd);
    }
    close(dirfd);
    const char *name = lsd_plist_string(bp_dict_get(info, "CFBundleExecutable"));
    if (!name || lsd_strcmp(name, basename) != 0) return;
    g_lsd_bundle_id = lsd_plist_string(bp_dict_get(info, "CFBundleIdentifier"));
    if (g_lsd_bundle_id) g_lsd_info = info;
}

const char *lsd_main_bundle_id(void) {
    return g_lsd_inited ? g_lsd_bundle_id : NULL;
}

const bp_value *lsd_main_info_plist(void) {
    return g_lsd_info;
}

/* ------------------------------------------------------------------ */
/* 082: WebKit helper extension registry (opt-in).                     */
/* ------------------------------------------------------------------ */

/* Filled by code on first use: no pointer relocations in static data. */
static lsd_appex_info g_lsd_wk[LSD_WEBKIT_HELPER_COUNT];
static int g_lsd_wk_ready;
static int g_lsd_wk_override = -1;

static void lsd_wk_fill(void) {
    if (g_lsd_wk_ready) return;
    g_lsd_wk[0].bundle_id = LSD_WK_WEBCONTENT_ID;
    g_lsd_wk[0].extension_point = LSD_WK_POINT_CONTENT;
    g_lsd_wk[0].executable = LSD_WK_WEBCONTENT_ID;
    g_lsd_wk[0].bundle_path = LSD_WK_XPCSERVICES_DIR LSD_WK_WEBCONTENT_ID ".xpc";
    g_lsd_wk[1].bundle_id = LSD_WK_NETWORKING_ID;
    g_lsd_wk[1].extension_point = LSD_WK_POINT_NETWORKING;
    g_lsd_wk[1].executable = LSD_WK_NETWORKING_ID;
    g_lsd_wk[1].bundle_path = LSD_WK_XPCSERVICES_DIR LSD_WK_NETWORKING_ID ".xpc";
    g_lsd_wk[2].bundle_id = LSD_WK_GPU_ID;
    g_lsd_wk[2].extension_point = LSD_WK_POINT_RENDERING;
    g_lsd_wk[2].executable = LSD_WK_GPU_ID;
    g_lsd_wk[2].bundle_path = LSD_WK_XPCSERVICES_DIR LSD_WK_GPU_ID ".xpc";
    g_lsd_wk_ready = 1;
}

int lsd_webkit_helper_enabled(void) {
    if (g_lsd_wk_override >= 0) return g_lsd_wk_override;
    const char *v = lsk_getenv(LSD_WEBKIT_HELPER_ENV);
    return v && v[0] == '1' && v[1] == 0;
}

void lsd_webkit_helper_set_override(int on) {
    g_lsd_wk_override = on < 0 ? -1 : (on > 0);
}

const lsd_appex_info *lsd_webkit_helper_at(unsigned idx) {
    if (idx >= LSD_WEBKIT_HELPER_COUNT) return NULL;
    lsd_wk_fill();
    return &g_lsd_wk[idx];
}

const lsd_appex_info *lsd_webkit_helper_lookup(const char *bundle_id) {
    if (!bundle_id) return NULL;
    for (unsigned i = 0; i < LSD_WEBKIT_HELPER_COUNT; i++) {
        const lsd_appex_info *h = lsd_webkit_helper_at(i);
        if (lsd_strcmp(bundle_id, h->bundle_id) == 0) return h;
    }
    return NULL;
}

/* Whole-identifier match of id at buf[pos]. */
static int lsd_id_at(const uint8_t *buf, size_t len, size_t pos, const char *id) {
    size_t n = lsd_strlen(id);
    if (pos + n > len) return 0;
    if (pos && lsd_id_char(buf[pos - 1])) return 0;
    if (pos + n < len && lsd_id_char(buf[pos + n])) return 0;
    for (size_t i = 0; i < n; i++)
        if (buf[pos + i] != (uint8_t)id[i]) return 0;
    return 1;
}

const lsd_appex_info *lsd_webkit_helper_find_in(const uint8_t *buf, size_t len) {
    if (!buf) return NULL;
    for (size_t pos = 0; pos < len; pos++) {
        for (unsigned i = 0; i < LSD_WEBKIT_HELPER_COUNT; i++) {
            const lsd_appex_info *h = lsd_webkit_helper_at(i);
            if (lsd_id_at(buf, len, pos, h->bundle_id)) return h;
        }
    }
    return NULL;
}

static int lsd_bytes_contain(const uint8_t *buf, size_t len, const char *needle) {
    size_t n = lsd_strlen(needle);
    for (size_t pos = 0; pos + n <= len; pos++) {
        size_t i = 0;
        while (i < n && buf[pos + i] == (uint8_t)needle[i]) i++;
        if (i == n) return 1;
    }
    return 0;
}

static void lsd_log(const char *s) {
    (void)sys_write(2, s, lsd_strlen(s));
}

/* ------------------------------------------------------------------ */
/* Reply builders.                                                     */
/* ------------------------------------------------------------------ */

/* The reply body must fit SVCHOST_MAX_REPLY_BODY whatever buffer the
 * caller passed: the ipc.c dispatch branch only provides
 * SVCHOST_MAX_REPLY bytes total, and a bigger caller buffer must
 * not let a reply grow past it. */
static uint32_t lsd_reply_cap(const xw_builder *b) {
    if (b->cap > SVCHOST_MAX_REPLY_BODY) return SVCHOST_MAX_REPLY_BODY;
    return b->cap;
}

/* Build the minimal error dict body. Returns 0 and sets *out_len,
 * or -1 when it does not fit. */
static int lsd_build_error_body(uint8_t *body, size_t cap, int64_t code,
                                uint32_t *out_len) {
    xw_builder b;
    if (xw_builder_init(&b, body, (uint32_t)cap) != XW_OK) return -1;
    if (xw_dict_begin(&b) != XW_OK) return -1;
    if (xw_dict_add_int64(&b, LSD_KEY_ERROR, code) != XW_OK) return -1;
    if (xw_dict_end(&b) != XW_OK) return -1;
    *out_len = (uint32_t)xw_builder_len(&b);
    return 0;
}

/* Parse the entitlements plist from the csops info into the static
 * arena. NULL when no info is set, the app has no entitlements, or
 * the plist does not parse (DER-only blobs included). The returned
 * tree points into the static arena and is only valid until the
 * next call. */
static bp_value *lsd_entitlements_plist(void) {
    bp_arena a;
    if (!g_lsd_csops || !g_lsd_csops->has_entitlements) return NULL;
    bp_arena_init(&a, g_lsd_bp_arena_buf, sizeof(g_lsd_bp_arena_buf));
    return csops_entitlements_plist(g_lsd_csops, &a);
}

/* Append one bp_value as a dictionary value under key. */
static int lsd_bp_add_keyed(xw_builder *b, const char *key,
                            const bp_value *v, int depth);

/* Append one bp_value as an array element. */
static int lsd_bp_add_elem(xw_builder *b, const bp_value *v, int depth) {
    int r = XW_OK;
    const bp_value *child;
    if (!v) return XW_ERR_BAD_TYPE;
    if (depth > LSD_BP_MAX_DEPTH) return XW_ERR_OVERFLOW;
    if (v->type == BP_NULL) return xw_add_null(b);
    if (v->type == BP_BOOL) return xw_add_bool(b, v->b);
    if (v->type == BP_INT) return xw_add_int64(b, v->i);
    if (v->type == BP_UINT) return xw_add_uint64(b, v->u);
    if (v->type == BP_REAL) return xw_add_double(b, v->d);
    if (v->type == BP_STRING) {
        if (!v->s) return XW_ERR_BAD_TYPE;
        return xw_add_string(b, (const char *)v->s);
    }
    if (v->type == BP_DATA) {
        if (!v->s && v->len != 0) return XW_ERR_BAD_TYPE;
        return xw_add_data(b, v->s, v->len);
    }
    if (v->type == BP_DATE) return xw_add_date(b, v->i);
    if (v->type == BP_ARRAY) {
        if (xw_array_begin(b) != XW_OK) return XW_ERR_NOSPACE;
        for (child = v->child; child && r == XW_OK; child = child->next)
            r = lsd_bp_add_elem(b, child, depth + 1);
        if (r == XW_OK) r = xw_array_end(b);
        return r;
    }
    if (v->type == BP_DICT) {
        if (xw_dict_begin(b) != XW_OK) return XW_ERR_NOSPACE;
        for (child = v->child; child && r == XW_OK; child = child->next) {
            if (!child->key) {
                r = XW_ERR_BAD_TYPE;
                break;
            }
            r = lsd_bp_add_keyed(b, child->key, child, depth + 1);
        }
        if (r == XW_OK) r = xw_dict_end(b);
        return r;
    }
    return XW_ERR_BAD_TYPE;
}

static int lsd_bp_add_keyed(xw_builder *b, const char *key,
                            const bp_value *v, int depth) {
    int r = XW_OK;
    const bp_value *child;
    if (!key || !v) return XW_ERR_BAD_TYPE;
    if (depth > LSD_BP_MAX_DEPTH) return XW_ERR_OVERFLOW;
    if (v->type == BP_NULL) return xw_dict_add_null(b, key);
    if (v->type == BP_BOOL) return xw_dict_add_bool(b, key, v->b);
    if (v->type == BP_INT) return xw_dict_add_int64(b, key, v->i);
    if (v->type == BP_UINT) return xw_dict_add_uint64(b, key, v->u);
    if (v->type == BP_REAL) return xw_dict_add_double(b, key, v->d);
    if (v->type == BP_STRING) {
        if (!v->s) return XW_ERR_BAD_TYPE;
        return xw_dict_add_string(b, key, (const char *)v->s);
    }
    if (v->type == BP_DATA) {
        if (!v->s && v->len != 0) return XW_ERR_BAD_TYPE;
        return xw_dict_add_data(b, key, v->s, v->len);
    }
    if (v->type == BP_DATE) return xw_dict_add_date(b, key, v->i);
    if (v->type == BP_ARRAY) {
        if (xw_dict_add_array_begin(b, key) != XW_OK)
            return XW_ERR_NOSPACE;
        for (child = v->child; child && r == XW_OK; child = child->next)
            r = lsd_bp_add_elem(b, child, depth + 1);
        if (r == XW_OK) r = xw_array_end(b);
        return r;
    }
    if (v->type == BP_DICT) {
        if (xw_dict_add_dict_begin(b, key) != XW_OK)
            return XW_ERR_NOSPACE;
        for (child = v->child; child && r == XW_OK; child = child->next) {
            if (!child->key) {
                r = XW_ERR_BAD_TYPE;
                break;
            }
            r = lsd_bp_add_keyed(b, child->key, child, depth + 1);
        }
        if (r == XW_OK) r = xw_dict_end(b);
        return r;
    }
    return XW_ERR_BAD_TYPE;
}

/* How much metadata fits in the caller's reply. */
enum lsd_record_detail { LSD_ID_ONLY, LSD_INFO, LSD_INFO_AND_ENTITLEMENTS };

static int lsd_add_record_fields(xw_builder *b, enum lsd_record_detail detail) {
    int r = XW_OK;
    char bundle_root[LSD_URL_BUF];

    xw_dict_add_string(b, LSD_KEY_BUNDLE_ID, g_lsd_bundle_id);
    xw_dict_add_bool(b, LSD_REC_IS_INSTALLED, 1);
    xw_dict_add_bool(b, LSD_REC_IS_LAUNCHABLE, 1);
    if (detail == LSD_ID_ONLY) return xw_builder_error(b);

    lsd_add_directory_url(b, LSD_REC_BUNDLE_URL, g_lsd_app_dir);
    if (container_bundle(bundle_root, sizeof(bundle_root)) == XW_OK)
        lsd_add_directory_url(b, LSD_REC_BUNDLE_CONTAINER_URL, bundle_root);
    lsd_add_directory_url(b, LSD_REC_DATA_CONTAINER_URL, container_home());

    const char *name = lsd_plist_string(bp_dict_get(g_lsd_info, "CFBundleDisplayName"));
    if (!name) name = lsd_plist_string(bp_dict_get(g_lsd_info, "CFBundleName"));
    if (name) xw_dict_add_string(b, LSD_REC_LOCALIZED_NAME, name);
    const char *short_version = lsd_plist_string(bp_dict_get(g_lsd_info, LSD_REC_CF_BUNDLE_SHORT_VERSION));
    if (short_version) xw_dict_add_string(b, LSD_REC_CF_BUNDLE_SHORT_VERSION, short_version);
    const char *version = lsd_plist_string(bp_dict_get(g_lsd_info, LSD_REC_CF_BUNDLE_VERSION));
    if (version) xw_dict_add_string(b, LSD_REC_CF_BUNDLE_VERSION, version);

    r = xw_builder_error(b);
    const bp_value *types = bp_dict_get(g_lsd_info, LSD_REC_URL_TYPES);
    if (r == XW_OK && types && types->type == BP_ARRAY)
        r = lsd_bp_add_keyed(b, LSD_REC_URL_TYPES, types, 0);

    if (r == XW_OK && detail == LSD_INFO_AND_ENTITLEMENTS) {
        const bp_value *ent = lsd_entitlements_plist();
        if (ent) {
            const char *team = lsd_plist_string(bp_dict_get(ent, LSD_ENT_TEAM_ID));
            if (team && lsd_strlen(team) < LSD_TEAM_BUF)
                r = xw_dict_add_string(b, LSD_KEY_TEAM_ID, team);
            if (r == XW_OK) r = xw_dict_add_dict_begin(b, LSD_KEY_ENTITLEMENTS);
            for (const bp_value *v = ent->child; v && r == XW_OK; v = v->next)
                r = lsd_bp_add_keyed(b, v->key, v, 0);
            if (r == XW_OK) r = xw_dict_end(b);
        }
    }
    return r;
}

/* Build a whole reply dict for op (LSD_OP_RECORD or
 * LSD_OP_ALL_APPLICATIONS) with or without entitlements. The
 * builder is re-initialized on the same buffer, so a retry after
 * overflow starts clean. Returns XW_OK or a negative XW_ERR_*. */
static int lsd_build_reply(xw_builder *reply, int op, enum lsd_record_detail detail) {
    int r = XW_OK;
    if (xw_builder_init(reply, reply->buf, lsd_reply_cap(reply)) != XW_OK)
        return XW_ERR_NOSPACE;
    if (xw_dict_begin(reply) != XW_OK) return XW_ERR_NOSPACE;
    if (r == XW_OK) r = xw_dict_add_int64(reply, LSD_KEY_ERROR, 0);
    if (op == LSD_OP_ALL_APPLICATIONS) {
        if (r == XW_OK) r = xw_dict_add_array_begin(reply, LSD_KEY_RECORDS);
        if (r == XW_OK) r = xw_dict_begin(reply);
        if (r == XW_OK) r = lsd_add_record_fields(reply, detail);
        if (r == XW_OK) r = xw_dict_end(reply);
        if (r == XW_OK) r = xw_array_end(reply);
    } else {
        if (r == XW_OK) r = lsd_add_record_fields(reply, detail);
    }
    if (r == XW_OK) r = xw_dict_end(reply);
    return r;
}

/* Preserve the identity even when optional metadata exceeds the reply budget. */
static int lsd_reply_with_retry(xw_builder *reply, int op) {
    int r = lsd_build_reply(reply, op, LSD_INFO_AND_ENTITLEMENTS);
    if (r != XW_OK && g_lsd_csops) r = lsd_build_reply(reply, op, LSD_INFO);
    if (r != XW_OK) r = lsd_build_reply(reply, op, LSD_ID_ONLY);
    if (r != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

/* Reply with only an error key. Returns 0 or SVCHOST_ERR_NO_MEMORY. */
static int lsd_reply_error_only(xw_builder *reply, int64_t code) {
    int r;
    if (xw_builder_init(reply, reply->buf, lsd_reply_cap(reply)) != XW_OK)
        return SVCHOST_ERR_NO_MEMORY;
    r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_int64(reply, LSD_KEY_ERROR, code);
    if (r == XW_OK) r = xw_dict_end(reply);
    if (r != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

/* Reply with an empty records list. Returns 0 or
 * SVCHOST_ERR_NO_MEMORY. */
static int lsd_reply_empty_list(xw_builder *reply) {
    int r;
    if (xw_builder_init(reply, reply->buf, lsd_reply_cap(reply)) != XW_OK)
        return SVCHOST_ERR_NO_MEMORY;
    r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_int64(reply, LSD_KEY_ERROR, 0);
    if (r == XW_OK) r = xw_dict_add_array_begin(reply, LSD_KEY_RECORDS);
    if (r == XW_OK) r = xw_array_end(reply);
    if (r == XW_OK) r = xw_dict_end(reply);
    if (r != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

/* Reply with a boolean under key. Returns 0 or
 * SVCHOST_ERR_NO_MEMORY. */
static int lsd_reply_bool(xw_builder *reply, const char *key, int v) {
    int r;
    if (xw_builder_init(reply, reply->buf, lsd_reply_cap(reply)) != XW_OK)
        return SVCHOST_ERR_NO_MEMORY;
    r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_int64(reply, LSD_KEY_ERROR, 0);
    if (r == XW_OK) r = xw_dict_add_bool(reply, key, v);
    if (r == XW_OK) r = xw_dict_end(reply);
    if (r != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Operations.                                                         */
/* ------------------------------------------------------------------ */

/* 082: an extension record for one WebKit helper (placeholder shape,
 * same envelope as the own record). Returns 0 or SVCHOST_ERR_NO_MEMORY. */
static int lsd_reply_appex(xw_builder *reply, const lsd_appex_info *h) {
    int r;
    if (xw_builder_init(reply, reply->buf, lsd_reply_cap(reply)) != XW_OK)
        return SVCHOST_ERR_NO_MEMORY;
    r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_add_int64(reply, LSD_KEY_ERROR, 0);
    if (r == XW_OK) r = xw_dict_add_string(reply, LSD_KEY_BUNDLE_ID, h->bundle_id);
    if (r == XW_OK) r = xw_dict_add_bool(reply, LSD_REC_IS_INSTALLED, 1);
    if (r == XW_OK) r = xw_dict_add_bool(reply, LSD_REC_IS_LAUNCHABLE, 0);
    if (r == XW_OK) r = xw_dict_add_bool(reply, LSD_REC_IS_APPEX, 1);
    if (r == XW_OK) r = xw_dict_add_string(reply, LSD_REC_EXTENSION_POINT, h->extension_point);
    if (r == XW_OK) r = xw_dict_add_string(reply, LSD_REC_EXECUTABLE, h->executable);
    if (r == XW_OK) r = xw_dict_add_string(reply, LSD_REC_PACKAGE_TYPE, LSD_REC_PACKAGE_TYPE_XPC);
    if (r == XW_OK) r = lsd_add_directory_url(reply, LSD_REC_BUNDLE_URL, h->bundle_path);
    if (r == XW_OK) r = xw_dict_end(reply);
    return r == XW_OK ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* Own-bundle record lookup by bundleIdentifier. */
static int lsd_op_record(xw_reader *msg, xw_builder *reply) {
    xw_value v;
    const char *bid = NULL;
    uint32_t blen = 0;
    if (xw_dict_find(msg, LSD_KEY_BUNDLE_ID, &v) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_as_string(&v, &bid, &blen) != XW_OK || bid == NULL)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (!g_lsd_bundle_id || lsd_strcmp(bid, g_lsd_bundle_id) != 0) {
        const lsd_appex_info *h = lsd_webkit_helper_lookup(bid);
        if (h && lsd_webkit_helper_enabled()) return lsd_reply_appex(reply, h);
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    }
    return lsd_reply_with_retry(reply, LSD_OP_RECORD);
}

static char lsd_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

/* Look for an exact, case-insensitive match before the first colon. */
static int lsd_handles_scheme(const char *url) {
    const bp_value *types = bp_dict_get(g_lsd_info, LSD_REC_URL_TYPES);
    if (!types || types->type != BP_ARRAY) return 0;
    size_t n = 0;
    while (url[n] && url[n] != ':') n++;
    for (const bp_value *type = types->child; type; type = type->next) {
        const bp_value *schemes = bp_dict_get(type, LSD_REC_URL_SCHEMES);
        if (!schemes || schemes->type != BP_ARRAY) continue;
        for (const bp_value *item = schemes->child; item; item = item->next) {
            const char *scheme = lsd_plist_string(item);
            if (!scheme || item->len != n + 1) continue;
            size_t i = 0;
            while (i < n && lsd_ascii_lower(url[i]) == lsd_ascii_lower(scheme[i])) i++;
            if (i == n) return 1;
        }
    }
    return 0;
}

int lsd_main_bundle_handles_url(const char *url) {
    return url && g_lsd_info && lsd_handles_scheme(url);
}

static int lsd_op_scheme(xw_reader *msg, xw_builder *reply) {
    xw_value v;
    const char *s = NULL;
    uint32_t slen = 0;
    if (xw_dict_find(msg, LSD_KEY_SCHEME, &v) != XW_OK &&
        xw_dict_find(msg, LSD_KEY_URL, &v) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_as_string(&v, &s, &slen) != XW_OK || !s)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (!lsd_handles_scheme(s))
        return LSD_ERR_NO_HANDLER;
    return lsd_reply_with_retry(reply, LSD_OP_RECORD);
}

/* NSXPC fallback (Hypothesis B): the body is a valid XPC dict but
 * carries no operation key, so it may be a serialized NSXPC
 * invocation. Scan the raw body bytes for the own bundle id; when
 * found, answer the own record (best effort). The verbatim trace
 * above already logged the whole dict for the trace correction. */
static int lsd_handle_nsxpc(xw_reader *msg, xw_builder *reply) {
    /* 082: the redacted appex lookup is the only per-bundle-id LS
     * message on the WKWebView launch path. The placeholder dict reply
     * is not an NSXPC reply; the line documents the measured request. */
    if (lsd_bytes_contain(msg->buf, msg->len, LSD_NSXPC_SEL_REDACTED_APPEX)) {
        const lsd_appex_info *h = lsd_webkit_helper_find_in(msg->buf, msg->len);
        if (h) {
            int on = lsd_webkit_helper_enabled();
            lsd_log("[webkit] lsd: redacted appex lookup \"");
            lsd_log(h->bundle_id);
            lsd_log(on ? "\" -> helper record\n" : "\" -> unknown (" LSD_WEBKIT_HELPER_ENV " off)\n");
            if (on) return lsd_reply_appex(reply, h);
        }
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    }
    if (!g_lsd_bundle_id) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    size_t n = lsd_strlen(g_lsd_bundle_id);
    for (size_t pos = 0; pos + n <= msg->len; pos++) {
        if (pos && lsd_id_char(msg->buf[pos - 1])) continue;
        if (pos + n < msg->len && lsd_id_char(msg->buf[pos + n])) continue;
        size_t i = 0;
        while (i < n && msg->buf[pos + i] == (uint8_t)g_lsd_bundle_id[i]) i++;
        if (i == n) return lsd_reply_with_retry(reply, LSD_OP_RECORD);
    }
    return SVCHOST_ERR_UNKNOWN_MESSAGE;
}

/* True when the root dictionary has no entries. */
static int lsd_dict_is_empty(xw_reader *msg) {
    xw_dict_iter it;
    const char *key = NULL;
    xw_value v;
    int rc;
    if (xw_dict_iter_init(msg, &it) != XW_OK) return 1;
    rc = xw_dict_next(&it, &key, &v);
    return rc == 0;
}

/* ------------------------------------------------------------------ */
/* Dispatch core.                                                      */
/* ------------------------------------------------------------------ */

static int lsd_handle_request(xw_reader *msg, xw_builder *reply,
                              int svc_idx) {
    xw_value root, v;
    int64_t op = 0;
    (void)svc_idx; /* all three services answer the same queries */
    if (bsxpc_trace_enabled()) {
        (void)bsxpc_log_dict(msg, LSD_TRACE_PREFIX);
    }
    if (xw_reader_root(msg, &root) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (root.type != XW_TYPE_DICTIONARY)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (xw_dict_find(msg, LSD_KEY_OPERATION, &v) != XW_OK) {
        /* No operation key: an empty dict is malformed; anything
         * else may be an NSXPC invocation. */
        if (lsd_dict_is_empty(msg)) return SVCHOST_ERR_BAD_MESSAGE;
        return lsd_handle_nsxpc(msg, reply);
    }
    if (xw_as_int64(&v, &op) != XW_OK) return SVCHOST_ERR_BAD_MESSAGE;
    if (op == LSD_OP_RECORD) return lsd_op_record(msg, reply);
    if (op == LSD_OP_ALL_APPLICATIONS)
        return g_lsd_bundle_id ? lsd_reply_with_retry(reply, LSD_OP_ALL_APPLICATIONS)
                               : lsd_reply_empty_list(reply);
    if (op == LSD_OP_HANDLER_FOR_SCHEME) return lsd_op_scheme(msg, reply);
    if (op == LSD_OP_PLUGINS) return lsd_reply_empty_list(reply);
    if (op == LSD_OP_REGISTER) return lsd_reply_error_only(reply, 0);
    if (op == LSD_OP_OPEN)
        return lsd_reply_bool(reply, LSD_KEY_SUCCESS, 0);
    if (op == LSD_OP_OBSERVE_DB) return lsd_reply_error_only(reply, 0);
    /* Functions of the unregistered services: logged verbatim above,
     * answered with an error, never implemented here. */
    if (op == LSD_OP_OPEN_URL) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    if (op == LSD_OP_ICONS) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    if (op == LSD_OP_AD_ID) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    return SVCHOST_ERR_UNKNOWN_MESSAGE;
}

int lsd_svchost_handler(xw_reader *msg, xw_builder *reply, void *ctx) {
    int svc_idx = 0;
    if (ctx != NULL) svc_idx = *(const int *)ctx;
    return lsd_handle_request(msg, reply, svc_idx);
}

int lsd_init(void) {
    int rc;
    if (g_lsd_inited) return KERN_SUCCESS;
    rc = svchost_register(LSD_SVC_XPC, lsd_svchost_handler,
                          &g_lsd_ctx[0], &g_lsd_ports[0]);
    if (rc != KERN_SUCCESS) return rc;
    rc = svchost_register(LSD_SVC_MAPDB, lsd_svchost_handler,
                          &g_lsd_ctx[1], &g_lsd_ports[1]);
    if (rc != KERN_SUCCESS) return rc;
    rc = svchost_register(LSD_SVC_MODIFYDB, lsd_svchost_handler,
                          &g_lsd_ctx[2], &g_lsd_ports[2]);
    if (rc != KERN_SUCCESS) return rc;
    g_lsd_inited = 1;
    return KERN_SUCCESS;
}

int lsd_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                    uint8_t *reply_buf, uint32_t max_reply_size,
                    uint32_t *out_reply_size) {
    mach_port_name_t reply_port;
    int one_way;
    uint8_t *body;
    uint32_t body_cap;
    int idx = -1;
    int i;
    int64_t err_code = 0;
    uint32_t body_len = 0;
    if (!hdr || send_size < sizeof(mach_msg_header_t) || !reply_buf ||
        !out_reply_size) {
        return 0;
    }
    /* The smallest reply is the 40-byte error dict. */
    if (max_reply_size < sizeof(mach_msg_header_t) + 40) return 0;
    reply_port = hdr->msgh_local_port;
    one_way = (reply_port == MACH_PORT_NULL);
    body = reply_buf + sizeof(mach_msg_header_t);
    body_cap = max_reply_size - sizeof(mach_msg_header_t);

    /* Dispatch by destination port. */
    for (i = 0; i < LSD_NUM_SERVICES; i++) {
        if (g_lsd_ports[i] != MACH_PORT_NULL &&
            g_lsd_ports[i] == hdr->msgh_remote_port) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        /* Not one of our ports. Same code launchd uses for an
         * unknown service. */
        err_code = 124;
    } else {
        xw_envelope env;
        xw_reader rd = { 0 };
        if (xw_envelope_parse(hdr, send_size, &env) != XW_OK ||
            xw_reader_init(&rd, env.payload, env.payload_len,
                           env.descs, env.ndescs) != XW_OK) {
            err_code = SVCHOST_ERR_BAD_MESSAGE;
        } else {
            xw_builder b;
            if (xw_builder_init(&b, body, body_cap) != XW_OK) {
                err_code = SVCHOST_ERR_NO_MEMORY;
            } else {
                int hr = lsd_handle_request(&rd, &b, idx);
                if (hr == 0) {
                    body_len = (uint32_t)xw_builder_len(&b);
                } else {
                    err_code = hr;
                }
            }
        }
    }

    if (err_code != 0) {
        if (lsd_build_error_body(body, body_cap, err_code,
                                 &body_len) != 0) {
            return 0;
        }
    }

    if (one_way) {
        *out_reply_size = 0;
        return 1;
    }

    {
        mach_msg_header_t *rep = (mach_msg_header_t *)reply_buf;
        rep->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
        rep->msgh_size = sizeof(mach_msg_header_t) + body_len;
        rep->msgh_remote_port = reply_port;
        rep->msgh_local_port = MACH_PORT_NULL;
        rep->msgh_voucher_port = MACH_PORT_NULL;
        rep->msgh_id = SVCHOST_REPLY_MSGH_ID;
    }
    *out_reply_size = sizeof(mach_msg_header_t) + body_len;
    return 1;
}
