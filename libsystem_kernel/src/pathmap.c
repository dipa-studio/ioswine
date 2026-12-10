/*
 * pathmap.c - Remap iOS root-filesystem paths to the on-device sysroot.
 *
 * Freestanding C for libsystem_kernel.dylib (arm64e, no libc, no malloc,
 * no __thread, no static function-pointer tables).
 */
#ifdef PATHMAP_HOST_TEST
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "pathmap.h"
#include <stdint.h>
#include <stddef.h>

#ifndef PATHMAP_HOST_TEST
#include "linux.h"
#endif

extern const char *lsk_getenv(const char *name);

#define DEFAULT_SYSROOT "/data/local/tmp/ioswine/root"
#define PM_SCRATCH_MAX  1536

static size_t pm_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int pm_strcmp(const char *a, const char *b) {
    while (*a && (*a == *b)) {
        a++;
        b++;
    }
    return *(const unsigned char *)a - *(const unsigned char *)b;
}

static int pm_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (*s != *prefix) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static int pm_starts_with_len(const char *s, const char *prefix, size_t plen) {
    for (size_t i = 0; i < plen; i++) {
        if (s[i] != prefix[i]) return 0;
    }
    return 1;
}

static int pm_ends_with(const char *s, size_t slen, const char *suffix, size_t suflen) {
    if (slen < suflen) return 0;
    for (size_t i = 0; i < suflen; i++) {
        if (s[slen - suflen + i] != suffix[i]) return 0;
    }
    return 1;
}

static void pm_memcpy(char *dst, const char *src, size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = src[i];
}

static void pm_write_stderr(const char *s, size_t len) {
    if (!s || len == 0) return;
#ifdef PATHMAP_HOST_TEST
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(2, s + off, len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
#else
    sys_write(2, s, len);
#endif
}

static int pm_trace_enabled(void) {
    const char *v = lsk_getenv("IOSWINE_PATH_TRACE");
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

static void pm_trace_log(const char *in, const char *out, int is_miss) {
    if (!pm_trace_enabled()) return;
    /* Format on stack so each log line is a single write(2) call. */
    char line[LSK_PATH_MAX * 2 + 32];
    size_t pos = 0;
    const char *hdr = "[path] ";
    for (size_t i = 0; hdr[i] && pos < sizeof(line); i++) line[pos++] = hdr[i];
    for (size_t i = 0; in[i] && pos < sizeof(line) - 16; i++) line[pos++] = in[i];
    const char *arrow = " -> ";
    for (size_t i = 0; arrow[i] && pos < sizeof(line); i++) line[pos++] = arrow[i];
    for (size_t i = 0; out[i] && pos < sizeof(line) - 10; i++) line[pos++] = out[i];
    if (is_miss) {
        const char *miss = " (miss)";
        for (size_t i = 0; miss[i] && pos < sizeof(line) - 1; i++) line[pos++] = miss[i];
    }
    if (pos < sizeof(line)) line[pos++] = '\n';
    pm_write_stderr(line, pos);
}

static size_t pm_get_sysroot(const char **out_root) {
    const char *sr = lsk_getenv("IOSWINE_SYSROOT");
    if (!sr || !sr[0]) sr = DEFAULT_SYSROOT;
    size_t len = pm_strlen(sr);
    while (len > 0 && sr[len - 1] == '/') len--;
    *out_root = sr;
    return len;
}

/*
 * Lexically normalize an absolute path into `out[0..cap-1]`.
 * - Collapses redundant '/' separators and skips '.' components.
 * - Resolves '..' by popping the preceding component; if '..' tries to
 *   climb above '/', sets *escaped = 1 so sysroot traversal escapes are refused.
 * - Preserves a single trailing '/' when the input ended in '/' or '/.'
 *   (and the normalized result is not "/"), keeping POSIX ENOTDIR/symlink rules.
 * Returns normalized length (> 0), or 0 if the result does not fit in `cap`.
 */
static size_t pm_normalize_path(const char *in, char *out, size_t cap, int *escaped) {
    *escaped = 0;
    if (!in || in[0] != '/' || !out || cap < 2) return 0;

    size_t pos = 0;
    size_t depth = 0;
    int trailing_slash = 0;
    const char *p = in;

    while (*p) {
        while (*p == '/') p++;
        if (*p == '\0') {
            trailing_slash = 1;
            break;
        }
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - start);

        if (clen == 1 && start[0] == '.') {
            if (*p == '\0') trailing_slash = 1;
            continue;
        }
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            if (depth == 0) {
                *escaped = 1;
            } else {
                while (pos > 0 && out[pos - 1] != '/') pos--;
                if (pos > 0) pos--; /* remove leading '/' of popped component */
                depth--;
            }
            if (*p == '\0') trailing_slash = 1;
            continue;
        }

        if (pos >= cap - 1 || clen >= cap - 1 - pos) return 0;
        out[pos++] = '/';
        pm_memcpy(out + pos, start, clen);
        pos += clen;
        depth++;
    }

    if (pos == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 1;
    }

    if (trailing_slash) {
        if (pos >= cap - 1) return 0;
        out[pos++] = '/';
    }

    out[pos] = '\0';
    return pos;
}

static int pm_is_ios_root_prefix(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (pm_strcmp(path, "/System") == 0 || pm_starts_with(path, "/System/")) return 1;
    if (pm_strcmp(path, "/Library") == 0 || pm_starts_with(path, "/Library/")) return 1;
    if (pm_starts_with(path, "/usr/")) return 1;
    if (pm_starts_with(path, "/private/")) return 1;
    if (pm_starts_with(path, "/var/")) return 1;
    if (pm_starts_with(path, "/AppleInternal/")) return 1;
    return 0;
}

/*
 * Check whether normalized `path` is under one of the remappable iOS system
 * prefixes. Returns 1 if remappable (setting *need_reg = 1 for /usr/lib/ files
 * only), 0 if excluded/unmatched.
 */
static int pm_match_prefix(const char *path, size_t len, int *need_reg) {
    *need_reg = 0;
    if (!path || path[0] != '/') return 0;

    /* Explicit exclusions: /data/, /proc, /dev, and relative paths. */
    if (pm_starts_with(path, "/data/")) return 0;
    if (pm_strcmp(path, "/proc") == 0 || pm_starts_with(path, "/proc/")) return 0;
    if (pm_strcmp(path, "/dev") == 0 || pm_starts_with(path, "/dev/")) return 0;

    if (pm_strcmp(path, "/System") == 0 || pm_starts_with(path, "/System/")) return 1;
    if (pm_strcmp(path, "/Library") == 0 || pm_starts_with(path, "/Library/")) return 1;
    if (pm_starts_with(path, "/usr/share/")) return 1;
    if (pm_starts_with(path, "/private/var/preferences/")) return 1;
    if (pm_strcmp(path, "/var/db/timezone") == 0 || pm_starts_with(path, "/var/db/timezone/")) return 1;
    if (pm_strcmp(path, "/private/var/db/timezone") == 0 || pm_starts_with(path, "/private/var/db/timezone/")) return 1;
    if (pm_starts_with(path, "/AppleInternal/")) return 1;

    if (pm_starts_with(path, "/usr/lib/")) {
        /* Exclude /usr/lib/ itself and dylibs handled by the loader. */
        size_t tlen = len;
        while (tlen > 1 && path[tlen - 1] == '/') tlen--;
        if (tlen <= 8) return 0;
        if (pm_ends_with(path, tlen, ".dylib", 6)) return 0;
        *need_reg = 1;
        return 1;
    }

    return 0;
}

#ifndef PATHMAP_HOST_TEST
struct pm_linux_stat64 {
    unsigned long  st_dev;
    unsigned long  st_ino;
    unsigned int   st_mode;
    unsigned int   st_nlink;
    unsigned int   st_uid;
    unsigned int   st_gid;
    unsigned long  st_rdev;
    unsigned long  __pad1;
    long           st_size;
    int            st_blksize;
    int            __pad2;
    long           st_blocks;
    long           st_atime;
    unsigned long  st_atimensec;
    long           st_mtime;
    unsigned long  st_mtimensec;
    long           st_ctime;
    unsigned long  st_ctimensec;
    unsigned int   __pad3[2];
};
#endif

static int pm_path_exists(const char *candidate, int need_reg, int follow) {
#ifdef PATHMAP_HOST_TEST
    struct stat st;
    int r = (need_reg || follow) ? stat(candidate, &st) : lstat(candidate, &st);
    if (r != 0) return 0;
    if (need_reg && !S_ISREG(st.st_mode)) return 0;
    return 1;
#else
    struct pm_linux_stat64 st;
    int flags = (need_reg || follow) ? 0 : 0x100 /* AT_SYMLINK_NOFOLLOW */;
    long r = sys4(SYS_newfstatat, AT_FDCWD, (long)candidate, (long)&st, flags);
    if (r != 0) return 0;
    if (need_reg && ((st.st_mode & 0170000) != 0100000)) return 0;
    return 1;
#endif
}

static long pm_readlink(const char *path, char *buf, size_t cap) {
#ifdef PATHMAP_HOST_TEST
    return (long)readlink(path, buf, cap);
#else
    return sys4(SYS_readlinkat, AT_FDCWD, (long)path, (long)buf, (long)cap);
#endif
}

/*
 * Check whether a symlink target starting at `start_depth` inside sysroot
 * climbs above depth 0 (escaping sysroot). Stores the resulting depth in
 * *end_depth so chained relative symlinks cannot escape on a later hop.
 */
static int pm_rel_target_stays_inside(const char *target, int start_depth, int *end_depth) {
    int d = start_depth;
    const char *p = target;
    while (*p) {
        while (*p == '/') p++;
        if (*p == '\0') break;
        const char *s = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - s);
        if (clen == 1 && s[0] == '.') continue;
        if (clen == 2 && s[0] == '.' && s[1] == '.') {
            d--;
            if (d < 0) return 0;
        } else {
            d++;
        }
    }
    if (end_depth) *end_depth = d;
    return 1;
}

/*
 * Verify that walking `norm_rel` inside `sysroot` does not traverse any
 * symlink that escapes `sysroot`.
 * - Relative symlinks at any component must stay at depth >= 0 within sysroot.
 * - Absolute symlinks at intermediate components (or final components when
 *   `follow_final` is set, e.g. trailing slash / stat) must point inside sysroot.
 * - Absolute symlinks at an unfollowed final component are allowed only if
 *   they target sysroot or an iOS system root prefix (so lstat/readlink on
 *   in-sysroot iOS symlinks still work, while links to /etc or /data are refused).
 */
static int pm_symlink_safe(const char *sysroot, size_t sr_len,
                           const char *norm_rel, size_t rel_len,
                           int follow_final) {
    char probe[PM_SCRATCH_MAX];
    char linkbuf[PM_SCRATCH_MAX];
    if (sr_len >= sizeof(probe) - 1 || rel_len >= sizeof(probe) - 1 - sr_len) {
        return 0;
    }

    int has_trailing_slash = (rel_len > 1 && norm_rel[rel_len - 1] == '/');
    size_t walk_len = has_trailing_slash ? rel_len - 1 : rel_len;
    if (has_trailing_slash) follow_final = 1;

    pm_memcpy(probe, sysroot, sr_len);
    size_t cur_sr_len = sr_len;
    size_t ppos = sr_len;
    int depth = 0;
    size_t i = 0;

    while (i < walk_len) {
        while (i < walk_len && norm_rel[i] == '/') i++;
        if (i >= walk_len) break;
        size_t start = i;
        while (i < walk_len && norm_rel[i] != '/') i++;
        size_t clen = i - start;
        int is_last = (i >= walk_len);

        if (ppos + 1 + clen >= sizeof(probe)) return 0;
        probe[ppos++] = '/';
        pm_memcpy(probe + ppos, norm_rel + start, clen);
        ppos += clen;
        probe[ppos] = '\0';

        long n = pm_readlink(probe, linkbuf, sizeof(linkbuf) - 1);
        if (n >= 0) {
            if ((size_t)n >= sizeof(linkbuf) - 1) return 0;
            linkbuf[n] = '\0';
            if (linkbuf[0] != '/') {
                int next_depth = 0;
                if (!pm_rel_target_stays_inside(linkbuf, depth, &next_depth)) return 0;
                depth = next_depth;
            } else {
                int inside_sr = (probe[0] == '/' &&
                                 (size_t)n >= cur_sr_len &&
                                 pm_starts_with_len(linkbuf, probe, cur_sr_len) &&
                                 (linkbuf[cur_sr_len] == '/' || linkbuf[cur_sr_len] == '\0'));
                size_t pref_len = ppos - cur_sr_len;
                int overlay_sr = 0;
                if (!inside_sr && (size_t)n > pref_len && pref_len > 1 &&
                    pm_starts_with_len(linkbuf + (size_t)n - pref_len, probe + cur_sr_len, pref_len)) {
                    /* Launcher overlay symlink: <run>/root<ios_rel> -> <base>/root<ios_rel>. */
                    int dummy_depth = 0;
                    if (pm_rel_target_stays_inside(linkbuf + 1, 0, &dummy_depth)) {
                        overlay_sr = 1;
                    }
                }
                if (inside_sr) {
                    int next_depth = 0;
                    if (!pm_rel_target_stays_inside(linkbuf + cur_sr_len, 0, &next_depth)) return 0;
                    depth = next_depth;
                } else if (overlay_sr) {
                    pm_memcpy(probe, linkbuf, (size_t)n);
                    ppos = (size_t)n;
                    probe[ppos] = '\0';
                    cur_sr_len = (size_t)n - pref_len;
                    depth++;
                } else if (!is_last || follow_final) {
                    return 0;
                } else if (!pm_is_ios_root_prefix(linkbuf)) {
                    return 0;
                } else {
                    depth++;
                }
            }
        } else {
            depth++;
        }
    }
    return 1;
}

/*
 * Test whether <sysroot><cand_rel> is safe, exists, and fits in buf[0..cap-1].
 * Leaves `buf` completely untouched on any failure or insufficient capacity.
 * Returns 1 on hit (with result written to `buf`), 0 on miss, -1 on cap too small.
 */
static int pm_try_candidate(const char *sysroot, size_t sr_len,
                            const char *cand_rel, size_t cand_len,
                            int need_reg, int follow,
                            char *buf, size_t cap) {
    if (!buf || cap == 0 || cand_len >= cap || sr_len >= cap - cand_len) {
        return -1;
    }
    if (sr_len >= PM_SCRATCH_MAX - 1 || cand_len >= PM_SCRATCH_MAX - 1 - sr_len) {
        return -1;
    }
    if (!pm_symlink_safe(sysroot, sr_len, cand_rel, cand_len, need_reg || follow)) {
        return 0;
    }

    char tmp[PM_SCRATCH_MAX];
    pm_memcpy(tmp, sysroot, sr_len);
    pm_memcpy(tmp + sr_len, cand_rel, cand_len);
    tmp[sr_len + cand_len] = '\0';

    if (!pm_path_exists(tmp, need_reg, follow)) {
        return 0;
    }

    pm_memcpy(buf, tmp, sr_len + cand_len + 1);
    return 1;
}

static int pm_build_rel(char *dst, size_t cap, const char *prefix,
                        const char *suffix, size_t suflen, size_t *out_len) {
    size_t plen = pm_strlen(prefix);
    if (plen >= cap || suflen >= cap - plen) return 0;
    pm_memcpy(dst, prefix, plen);
    pm_memcpy(dst + plen, suffix, suflen);
    dst[plen + suflen] = '\0';
    *out_len = plen + suflen;
    return 1;
}

/*
 * Handle iOS timezone path lookups:
 *   /var/db/timezone/zoneinfo[/...]
 *   /private/var/db/timezone/zoneinfo[/...]
 *   /usr/share/zoneinfo[/...]
 *   /var/db/timezone/localtime
 *   /private/var/db/timezone/localtime
 *
 * On extracted iOS 26 sysroots, /usr/share/zoneinfo is often a dangling
 * symlink into /var/db/timezone/zoneinfo while /usr/share/zoneinfo.default
 * holds the complete IANA TZif tree. Fall back through those locations so
 * Foundation/CoreFoundation/tzset lookups succeed on Android.
 *
 * Returns 1 on hit (buf populated), 0 on miss, -1 if not a timezone special path.
 */
static int pm_try_timezone(const char *sysroot, size_t sr_len,
                           const char *norm, size_t norm_len,
                           char *buf, size_t cap) {
    char alt[PM_SCRATCH_MAX];
    size_t alt_len = 0;

    /* 1. zoneinfo paths */
    const char *sub = NULL;
    size_t sub_len = 0;
    int is_var_db = 0;
    int is_private_var_db = 0;

    if (pm_strcmp(norm, "/var/db/timezone/zoneinfo") == 0 ||
        pm_starts_with(norm, "/var/db/timezone/zoneinfo/")) {
        sub = norm + 25;
        sub_len = norm_len - 25;
        is_var_db = 1;
    } else if (pm_strcmp(norm, "/private/var/db/timezone/zoneinfo") == 0 ||
               pm_starts_with(norm, "/private/var/db/timezone/zoneinfo/")) {
        sub = norm + 33;
        sub_len = norm_len - 33;
        is_private_var_db = 1;
    } else if (pm_strcmp(norm, "/usr/share/zoneinfo") == 0 ||
               pm_starts_with(norm, "/usr/share/zoneinfo/")) {
        sub = norm + 19;
        sub_len = norm_len - 19;
    }

    if (sub != NULL) {
        if (is_var_db || is_private_var_db) {
            if (pm_try_candidate(sysroot, sr_len, norm, norm_len, 0, 1, buf, cap) == 1)
                return 1;
            const char *other_prefix = is_var_db ? "/private/var/db/timezone/zoneinfo"
                                                 : "/var/db/timezone/zoneinfo";
            if (pm_build_rel(alt, sizeof(alt), other_prefix, sub, sub_len, &alt_len) &&
                pm_try_candidate(sysroot, sr_len, alt, alt_len, 0, 1, buf, cap) == 1)
                return 1;
            if (pm_build_rel(alt, sizeof(alt), "/usr/share/zoneinfo", sub, sub_len, &alt_len) &&
                pm_try_candidate(sysroot, sr_len, alt, alt_len, 0, 1, buf, cap) == 1)
                return 1;
        } else {
            if (pm_try_candidate(sysroot, sr_len, norm, norm_len, 0, 1, buf, cap) == 1)
                return 1;
        }

        if (pm_build_rel(alt, sizeof(alt), "/usr/share/zoneinfo.default", sub, sub_len, &alt_len) &&
            pm_try_candidate(sysroot, sr_len, alt, alt_len, 0, 1, buf, cap) == 1)
            return 1;

        return 0;
    }

    /* 2. localtime paths (use lstat so CFTimeZoneCopySystem readlink works) */
    if (pm_strcmp(norm, "/var/db/timezone/localtime") == 0 ||
        pm_strcmp(norm, "/private/var/db/timezone/localtime") == 0) {
        if (pm_try_candidate(sysroot, sr_len, norm, norm_len, 0, 0, buf, cap) == 1)
            return 1;
        const char *other = (norm[1] == 'v') ? "/private/var/db/timezone/localtime"
                                             : "/var/db/timezone/localtime";
        size_t olen = pm_strlen(other);
        if (pm_try_candidate(sysroot, sr_len, other, olen, 0, 0, buf, cap) == 1)
            return 1;
        return 0;
    }

    return -1;
}

const char *lsk_path_remap(const char *in, char *buf, size_t cap) {
    if (!in) return NULL;
    if (in[0] != '/') return in;

    const char *sysroot = NULL;
    size_t sr_len = pm_get_sysroot(&sysroot);
    if (sr_len == 0) return in;

    /* Never double-remap if input already starts with sysroot. */
    size_t raw_len = pm_strlen(in);
    if (raw_len >= sr_len && pm_starts_with_len(in, sysroot, sr_len) &&
        (in[sr_len] == '/' || in[sr_len] == '\0')) {
        return in;
    }

    char norm[PM_SCRATCH_MAX];
    int escaped = 0;
    size_t norm_len = pm_normalize_path(in, norm, sizeof(norm), &escaped);
    if (norm_len == 0 || escaped) {
        return in;
    }

    /* Also guard against normalized input starting with sysroot. */
    if (norm_len >= sr_len && pm_starts_with_len(norm, sysroot, sr_len) &&
        (norm[sr_len] == '/' || norm[sr_len] == '\0')) {
        return in;
    }

    int need_reg = 0;
    if (!pm_match_prefix(norm, norm_len, &need_reg)) {
        return in;
    }

    int tz_rc = pm_try_timezone(sysroot, sr_len, norm, norm_len, buf, cap);
    if (tz_rc == 1) {
        pm_trace_log(in, buf, 0);
        return buf;
    }
    if (tz_rc == 0) {
        pm_trace_log(in, in, 1);
        return in;
    }

    if (pm_try_candidate(sysroot, sr_len, norm, norm_len, need_reg, 0, buf, cap) == 1) {
        pm_trace_log(in, buf, 0);
        return buf;
    }

    pm_trace_log(in, in, 1);
    return in;
}

void lsk_path_unmap_inplace(char *path) {
    if (!path) return;
    const char *sysroot = NULL;
    size_t sr_len = pm_get_sysroot(&sysroot);
    if (sr_len == 0) return;

    size_t plen = pm_strlen(path);
    if (plen <= sr_len) return;
    if (!pm_starts_with_len(path, sysroot, sr_len) || path[sr_len] != '/') return;

    const char *rest = path + sr_len;
    size_t rlen = plen - sr_len;
    int dummy = 0;
    if (!pm_match_prefix(rest, rlen, &dummy)) return;

    for (size_t i = 0; i <= rlen; i++) {
        path[i] = rest[i];
    }
}
