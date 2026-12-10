/*
 * fs_locale_test.c - Host test suite for pathmap.{c,h}, container.c, and time.c.
 *
 * Build & run (from repo root):
 *   Plain:
 *     /usr/bin/clang -std=c11 -Wall -Wextra -Werror -O1 -g \
 *       -DPATHMAP_HOST_TEST -DTIME_HOST_TEST -iquote libsystem_kernel/src \
 *       tests/host/fs_locale_test.c libsystem_kernel/src/pathmap.c \
 *       libsystem_kernel/src/time.c libsystem_kernel/src/container.c \
 *       -o build/tests/host/fs_locale_test-plain
 *   ASan + UBSan:
 *     /usr/bin/clang -std=c11 -Wall -Wextra -Werror -O1 -g \
 *       -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -DPATHMAP_HOST_TEST -DTIME_HOST_TEST -iquote libsystem_kernel/src \
 *       tests/host/fs_locale_test.c libsystem_kernel/src/pathmap.c \
 *       libsystem_kernel/src/time.c libsystem_kernel/src/container.c \
 *       -o build/tests/host/fs_locale_test-asan
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "pathmap.h"
#include "container.h"

/* ------------------------------------------------------------------ */
/* Minimal harness                                                     */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Stubs required by pathmap.c, container.c, and time.c                */
/* ------------------------------------------------------------------ */

const char *lsk_getenv(const char *name) {
    if (!name) return NULL;
    return getenv(name);
}

uint32_t _getuid(void) {
    return CONTAINER_UID_MOBILE;
}

static int g_guest_errno = 0;

void set_errno(int err) {
    g_guest_errno = err;
}

int linux_to_darwin_errno(long ret) {
    if (ret >= 0) return 0;
    long e = -ret;
    if (e == 11) return 35;  /* EAGAIN */
    if (e == 36) return 63;  /* ENAMETOOLONG */
    if (e == 75) return 84;  /* EOVERFLOW */
    return (int)e;
}

/* Match struct definitions from time.c (host-test ABI). */
struct lsk_mach_timebase_info {
    uint32_t numer;
    uint32_t denom;
};
struct lsk_timeval {
    int64_t tv_sec;
    int32_t tv_usec;
    int32_t _pad;
};
struct lsk_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
struct lsk_mach_timespec {
    uint32_t tv_sec;
    uint32_t tv_nsec;
};

/* Declarations of functions under test from time.c (TIME_HOST_TEST). */
extern uint64_t lsk_mach_absolute_time(void);
extern uint64_t lsk_mach_continuous_time(void);
extern uint64_t lsk_mach_approximate_time(void);
extern uint64_t lsk_mach_continuous_approximate_time(void);
extern uint64_t lsk_mach_boottime_usec(void);
extern int lsk_mach_timebase_info(struct lsk_mach_timebase_info *info);
extern int lsk_mach_timebase_info_trap(struct lsk_mach_timebase_info *info);
extern int lsk_mach_wait_until(uint64_t deadline);
extern int lsk_mach_get_times(uint64_t *abs_t, uint64_t *cont_t, struct lsk_timespec *tp);
extern int lsk_gettimeofday(struct lsk_timeval *tv, void *tz);
extern int lsk_gettimeofday_m(struct lsk_timeval *tv, void *tz);
extern int lsk_commpage_gettimeofday(struct lsk_timeval *tv);
extern int lsk_clock_gettime(int clk_id, struct lsk_timespec *tp);
extern uint64_t lsk_clock_gettime_nsec_np(int clk_id);
extern int lsk_host_get_clock_service(uint32_t host, int clock_id, uint32_t *clock_serv);
extern int lsk_clock_get_time(uint32_t clock_serv, struct lsk_mach_timespec *cur_time);
extern int lsk_clock_get_attributes(uint32_t clock_serv, int flavor, void *attr, uint32_t *cnt);
extern int lsk_clock_sleep_trap(uint32_t clock_serv, int sleep_type, int sec, int nsec,
                                struct lsk_mach_timespec *remain);
extern int lsk_clock_sleep(uint32_t clock_serv, int sleep_type, int sec, int nsec,
                           struct lsk_mach_timespec *remain);
extern int lsk_nanosleep(const struct lsk_timespec *req, struct lsk_timespec *rem);
extern int lsk_nanosleep_nocancel(const struct lsk_timespec *req, struct lsk_timespec *rem);

/* ------------------------------------------------------------------ */
/* Configurable clock/syscall hooks for time.c                         */
/* ------------------------------------------------------------------ */

static int g_use_fake_clocks = 0;
static uint64_t g_fake_cntvct = 1000000ULL;
static uint64_t g_fake_cntfrq = 19200000ULL;
static uint64_t g_fake_boottime_usec = 1700000000123456ULL;
static int64_t g_fake_realtime_sec = 1765000000LL;
static int64_t g_fake_realtime_nsec = 123456789LL;
static int64_t g_fake_mono_sec = 4200LL;
static int64_t g_fake_mono_nsec = 555000111LL;
static int g_fail_boottime_einval = 0;

static int g_last_linux_clk_id = -1;
static int g_sleep_calls = 0;
static int g_sleep_last_clk = -1;
static int g_sleep_last_flags = -1;
static struct lsk_timespec g_sleep_last_req = {0, 0};
static long g_sleep_fake_ret = 0;
static struct lsk_timespec g_sleep_fake_rem = {0, 0};
static int g_use_fake_sleep = 0;

uint64_t time_test_cntvct(void) {
    if (g_use_fake_clocks) return g_fake_cntvct;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t time_test_cntfrq(void) {
    return g_use_fake_clocks ? g_fake_cntfrq : 1000000000ULL;
}

uint64_t time_test_boottime_usec(void) {
    return g_fake_boottime_usec;
}

long time_test_sys_clock_gettime(int linux_clk_id, struct lsk_timespec *tp) {
    g_last_linux_clk_id = linux_clk_id;
    if (g_fail_boottime_einval && linux_clk_id == 7 /* CLOCK_BOOTTIME */) {
        return -EINVAL;
    }
    if (g_use_fake_clocks) {
        if (!tp) return -EFAULT;
        if (linux_clk_id == 0) {
            tp->tv_sec = g_fake_realtime_sec;
            tp->tv_nsec = g_fake_realtime_nsec;
            return 0;
        }
        if (linux_clk_id == 1 || linux_clk_id == 4 || linux_clk_id == 7) {
            tp->tv_sec = g_fake_mono_sec;
            tp->tv_nsec = g_fake_mono_nsec;
            return 0;
        }
        if (linux_clk_id == 2 || linux_clk_id == 3) {
            tp->tv_sec = 1;
            tp->tv_nsec = 250000000;
            return 0;
        }
        return -EINVAL;
    }
    long r = syscall(SYS_clock_gettime, linux_clk_id, tp);
    return r < 0 ? -(long)errno : 0;
}

long time_test_sys_gettimeofday(void *tv, void *tz) {
    if (g_use_fake_clocks) {
        if (tv) {
            struct lsk_timeval *dtv = (struct lsk_timeval *)tv;
            dtv->tv_sec = g_fake_realtime_sec;
            dtv->tv_usec = (int32_t)(g_fake_realtime_nsec / 1000);
            dtv->_pad = 0;
        }
        if (tz) {
            int32_t *dtz = (int32_t *)tz;
            dtz[0] = 0;
            dtz[1] = 0;
        }
        return 0;
    }
    long r = syscall(SYS_gettimeofday, tv, tz);
    return r < 0 ? -(long)errno : 0;
}

long time_test_sys_nanosleep(const struct lsk_timespec *req, struct lsk_timespec *rem) {
    g_sleep_calls++;
    if (req) g_sleep_last_req = *req;
    if (g_use_fake_sleep) {
        if (g_sleep_fake_ret == -EINTR && rem) *rem = g_sleep_fake_rem;
        return g_sleep_fake_ret;
    }
    long r = syscall(SYS_nanosleep, req, rem);
    return r < 0 ? -(long)errno : 0;
}

long time_test_sys_clock_nanosleep(int linux_clk_id, int flags,
                                   const struct lsk_timespec *req, struct lsk_timespec *rem) {
    g_sleep_calls++;
    g_sleep_last_clk = linux_clk_id;
    g_sleep_last_flags = flags;
    if (req) g_sleep_last_req = *req;
    if (g_use_fake_sleep) {
        if (g_sleep_fake_ret == -EINTR && rem) *rem = g_sleep_fake_rem;
        return g_sleep_fake_ret;
    }
    long r = syscall(SYS_clock_nanosleep, linux_clk_id, flags, req, rem);
    return r < 0 ? -(long)errno : 0;
}

/* ------------------------------------------------------------------ */
/* Filesystem helpers                                                  */
/* ------------------------------------------------------------------ */

static void mkdir_p(const char *path) {
    char tmp[2048];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) abort();
    memcpy(tmp, path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            struct stat st;
            if (stat(tmp, &st) != 0 && mkdir(tmp, 0755) != 0) abort();
            tmp[i] = '/';
        }
    }
    struct stat st;
    if (stat(tmp, &st) != 0 && mkdir(tmp, 0755) != 0) abort();
}

static void write_file(const char *path, const char *data) {
    char dir[2048];
    const char *slash = strrchr(path, '/');
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen >= sizeof(dir)) abort();
        memcpy(dir, path, dlen);
        dir[dlen] = '\0';
        mkdir_p(dir);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) abort();
    size_t n = strlen(data);
    if (n > 0 && write(fd, data, n) != (ssize_t)n) abort();
    close(fd);
}

static void rm_rf(const char *path) {
    char cmd[2200];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
    if (system(cmd) != 0) {
        /* ignore cleanup errors */
    }
}

static void join2(char *out, size_t cap, const char *a, const char *b) {
    int n = snprintf(out, cap, "%s%s", a, b);
    if (n < 0 || (size_t)n >= cap) abort();
}

/* ------------------------------------------------------------------ */
/* Section 1..5: Path mapping, Unicode, traversal, symlinks, timezone  */
/* ------------------------------------------------------------------ */

static void test_pathmap_and_container(void) {
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !tmpdir[0]) tmpdir = "build/tmp";
    mkdir_p(tmpdir);
    char abs_tmpdir[512];
    CHECK(realpath(tmpdir, abs_tmpdir) != NULL);

    char base_tmpl[600];
    snprintf(base_tmpl, sizeof(base_tmpl), "%s/fs_locale_082_XXXXXX", abs_tmpdir);
    char *sandbox = mkdtemp(base_tmpl);
    CHECK(sandbox != NULL);
    if (!sandbox) return;

    char root[1024];
    join2(root, sizeof(root), sandbox, "/sysroot");
    mkdir_p(root);

    /* Outside-sysroot secret sibling file for traversal/symlink escape tests. */
    char outside[1024];
    join2(outside, sizeof(outside), sandbox, "/outside_secret.txt");
    write_file(outside, "TOP_SECRET");

    char p[2048];
    /* Core iOS files */
    join2(p, sizeof(p), root, "/System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist");
    write_file(p, "plist");
    join2(p, sizeof(p), root, "/System/Library/Frameworks/Foundation.framework/Info.plist");
    write_file(p, "foundation");
    join2(p, sizeof(p), root, "/private/var/preferences/com.apple.networkd.plist");
    write_file(p, "net");
    join2(p, sizeof(p), root, "/Library");
    mkdir_p(p);
    join2(p, sizeof(p), root, "/Library/Preferences");
    CHECK(symlink("../private/var/preferences", p) == 0);

    /* Unicode: Hungarian pangram (NFC & NFD), emoji, CJK, RTL, spaces, dots */
    const char *uni_paths[] = {
        "/System/Library/CoreServices/\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91 t\xc3\xbck\xc3\xb6rf\xc3\xbar\xc3\xb3g\xc3\xa9p.plist",
        "/System/Library/CoreServices/a\xcc\x81rvi\xcc\x81z.txt",
        "/System/Library/CoreServices/\xf0\x9f\x8e\x89_emoji_\xf0\x9f\x87\xad\xf0\x9f\x87\xba.dat",
        "/System/Library/CoreServices/\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e/\xe6\xbc\xa2\xe5\xad\x97\xe3\x83\x95\xe3\x82\xa1\xe3\x82\xa4\xe3\x83\xab.strings",
        "/System/Library/CoreServices/\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7/\xd9\x85\xd9\x84\xd9\x81.plist",
        "/System/Library/CoreServices/My Folder (v2) [ok]/.hidden/..leading/trailing../triple.../file.txt"
    };
    for (size_t i = 0; i < sizeof(uni_paths) / sizeof(uni_paths[0]); i++) {
        join2(p, sizeof(p), root, uni_paths[i]);
        write_file(p, "unicode-ok");
    }

    /* /usr/lib non-dylib vs dylib */
    join2(p, sizeof(p), root, "/usr/lib/charset.alias");
    write_file(p, "alias");
    join2(p, sizeof(p), root, "/usr/lib/libSystem.B.dylib");
    write_file(p, "dylib");
    join2(p, sizeof(p), root, "/usr/lib/sub");
    mkdir_p(p);

    /* Symlink escape fixtures */
    join2(p, sizeof(p), root, "/System/Library/RelEscape");
    CHECK(symlink("../../../outside_secret.txt", p) == 0);
    join2(p, sizeof(p), root, "/System/Library/BackToRoot");
    CHECK(symlink("../..", p) == 0);
    join2(p, sizeof(p), root, "/HopOut");
    CHECK(symlink("../outside_secret.txt", p) == 0);
    join2(p, sizeof(p), root, "/System/Library/AbsDirEscape");
    CHECK(symlink(sandbox, p) == 0);
    join2(p, sizeof(p), root, "/System/Library/AbsLeafEscape");
    CHECK(symlink("/etc/passwd", p) == 0);
    join2(p, sizeof(p), root, "/System/Library/Frameworks/BrokenLink");
    CHECK(symlink("/System/Library/DoesNotExistOnHost", p) == 0);

    /* Timezone fixture mirroring real extracted 23G90 sysroot:
     * /usr/share/zoneinfo is a dangling symlink; /usr/share/zoneinfo.default
     * has the real TZif files; /var/db/timezone does not exist yet. */
    join2(p, sizeof(p), root, "/usr/share/zoneinfo.default/UTC");
    write_file(p, "TZif2-UTC");
    join2(p, sizeof(p), root, "/usr/share/zoneinfo.default/Europe/Budapest");
    write_file(p, "TZif2-Budapest");
    join2(p, sizeof(p), root, "/usr/share/zoneinfo.default/America/New_York");
    write_file(p, "TZif2-NewYork");
    join2(p, sizeof(p), root, "/usr/share/zoneinfo");
    CHECK(symlink("/nonexistent/build/sysroot-23G90/var/db/timezone/zoneinfo", p) == 0);

    setenv("IOSWINE_SYSROOT", root, 1);
    unsetenv("IOSWINE_PATH_TRACE");

    char buf[1536];
    char expected[1536];
    const char *out;

    /* 1. Unicode remap + unmap round-trip */
    for (size_t i = 0; i < sizeof(uni_paths) / sizeof(uni_paths[0]); i++) {
        out = lsk_path_remap(uni_paths[i], buf, sizeof(buf));
        join2(expected, sizeof(expected), root, uni_paths[i]);
        CHECK(out == buf && strcmp(out, expected) == 0);

        /* Verify NFC and NFD remain distinct files on disk. */
        struct stat st;
        CHECK(stat(out, &st) == 0 && S_ISREG(st.st_mode));

        lsk_path_unmap_inplace(buf);
        CHECK(strcmp(buf, uni_paths[i]) == 0);
    }

    /* 2. Empty / NULL / root / relative / non-sysroot container paths */
    CHECK(lsk_path_remap(NULL, buf, sizeof(buf)) == NULL);
    const char *passthrough[] = {
        "",
        "/",
        "////",
        "System/Library/CoreServices",
        "./System/Library",
        "../System/Library",
        "/usr/share",
        "/var/mobile/Containers/Data/Application/11111111-2222-3333-4444-555555555555/Documents/book.cbz",
        "/private/var/mobile/Containers/Data/Application/UUID/Library/Caches/img.png",
        "/var/containers/Bundle/Application/UUID/Aidoku.app/Info.plist",
        "/tmp/com.apple.SwiftUI/Benchmarks/run.log",
        "/private/tmp/scratch",
        "/data/local/tmp/ioswine/home/aidoku/Documents/x",
        "/proc/self/stat",
        "/dev/null",
        "/etc/hosts"
    };
    for (size_t i = 0; i < sizeof(passthrough) / sizeof(passthrough[0]); i++) {
        memset(buf, 0x5A, sizeof(buf));
        out = lsk_path_remap(passthrough[i], buf, sizeof(buf));
        CHECK(out == passthrough[i]);
        CHECK((unsigned char)buf[0] == 0x5A);
    }
    lsk_path_unmap_inplace(NULL);
    buf[0] = '\0';
    lsk_path_unmap_inplace(buf);
    CHECK(buf[0] == '\0');
    strcpy(buf, root);
    lsk_path_unmap_inplace(buf);
    CHECK(strcmp(buf, root) == 0);

    /* 3. Redundant slashes, '.'/'..' normalization, and trailing slashes */
    const char *in_norm1 = "///System//./Library///Frameworks/../PrivateFrameworks/CoreEmoji.framework/Info.plist";
    out = lsk_path_remap(in_norm1, buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist");
    CHECK(out == buf && strcmp(out, expected) == 0);

    const char *in_norm2 = "/System/../Library/Preferences/com.apple.networkd.plist";
    out = lsk_path_remap(in_norm2, buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/Library/Preferences/com.apple.networkd.plist");
    CHECK(out == buf && strcmp(out, expected) == 0);

    /* Trailing slash on directory succeeds; trailing slash on regular file fails ENOTDIR. */
    out = lsk_path_remap("/System/Library/Frameworks///", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/System/Library/Frameworks/");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/System/Library/Frameworks/.", buf, sizeof(buf));
    CHECK(out == buf && strcmp(out, expected) == 0);

    const char *file_slash = "/System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist/";
    memset(buf, 0xA5, sizeof(buf));
    out = lsk_path_remap(file_slash, buf, sizeof(buf));
    CHECK(out == file_slash && (unsigned char)buf[0] == 0xA5);

    /* Legitimate in-sysroot relative symlink (Library/Preferences -> ../private/var/preferences). */
    out = lsk_path_remap("/Library/Preferences", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/Library/Preferences");
    CHECK(out == buf && strcmp(out, expected) == 0);

    /* Legitimate iOS-target broken symlink works for lstat, refused with trailing slash. */
    out = lsk_path_remap("/System/Library/Frameworks/BrokenLink", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/System/Library/Frameworks/BrokenLink");
    CHECK(out == buf && strcmp(out, expected) == 0);

    const char *broken_slash = "/System/Library/Frameworks/BrokenLink/";
    out = lsk_path_remap(broken_slash, buf, sizeof(buf));
    CHECK(out == broken_slash);

    /* 4. Traversal & symlink chroot escape refusal */
    const char *escapes[] = {
        "/System/../../outside_secret.txt",
        "/System/../outside_secret.txt",
        "/System/../../../etc/passwd",
        "/System/../../System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist",
        "/Library/../../outside_secret.txt",
        "/usr/share/../../../outside_secret.txt",
        "/var/db/timezone/zoneinfo/../../../../../outside_secret.txt",
        "/System/Library/RelEscape",
        "/System/Library/BackToRoot/HopOut",
        "/System/Library/AbsDirEscape/outside_secret.txt",
        "/System/Library/AbsLeafEscape",
        "/usr/lib/libSystem.B.dylib",
        "/usr/lib/libSystem.B.dylib/",
        "/usr/lib/./libSystem.B.dylib",
        "/usr/lib/sub/../libSystem.B.dylib",
        "/usr/lib///"
    };
    for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
        memset(buf, 0xCC, sizeof(buf));
        out = lsk_path_remap(escapes[i], buf, sizeof(buf));
        CHECK(out == escapes[i]);
        CHECK((unsigned char)buf[0] == 0xCC);
    }

    /* Non-dylib file in /usr/lib normalized via /usr/lib/sub/../charset.alias works. */
    out = lsk_path_remap("/usr/lib/sub/../charset.alias", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/lib/charset.alias");
    CHECK(out == buf && strcmp(out, expected) == 0);

    /* 5. Long paths & exact buffer boundary safety */
    /* 5a. Over-1024-byte input of redundant slashes collapses cleanly. */
    char slashy[1300];
    memset(slashy, '/', 1150);
    strcpy(slashy + 1150, "System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist");
    out = lsk_path_remap(slashy, buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist");
    CHECK(out == buf && strcmp(out, expected) == 0);

    /* 5b. Deep Unicode path near LSK_PATH_MAX (~800 bytes). */
    char deep_rel[1024];
    strcpy(deep_rel, "/System/Library");
    for (int i = 0; i < 18; i++) {
        strcat(deep_rel, "/\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91_0123456789_abcdefghij");
    }
    strcat(deep_rel, "/leaf.plist");
    join2(p, sizeof(p), root, deep_rel);
    write_file(p, "deep");
    size_t deep_need = strlen(root) + strlen(deep_rel) + 1;
    CHECK(deep_need > 700 && deep_need < sizeof(buf));

    memset(buf, 0xA5, sizeof(buf));
    out = lsk_path_remap(deep_rel, buf, deep_need - 1);
    CHECK(out == deep_rel);
    for (size_t i = 0; i < sizeof(buf); i++) {
        if ((unsigned char)buf[i] != 0xA5) {
            CHECK(0);
            break;
        }
    }

    memset(buf, 0xA5, sizeof(buf));
    out = lsk_path_remap(deep_rel, buf, deep_need);
    CHECK(out == buf && strcmp(out, p) == 0 && (unsigned char)buf[deep_need] == 0xA5);

    /* 5c. Overlong path (> PM_SCRATCH_MAX) fails closed without touching buf. */
    char huge[2400];
    strcpy(huge, "/System/Library/");
    memset(huge + 16, 'x', sizeof(huge) - 17);
    huge[sizeof(huge) - 1] = '\0';
    memset(buf, 0x77, sizeof(buf));
    out = lsk_path_remap(huge, buf, sizeof(buf));
    CHECK(out == huge && (unsigned char)buf[0] == 0x77);
    CHECK(lsk_path_remap("/System", NULL, 64) != NULL);
    CHECK(lsk_path_remap("/System", buf, 0) != buf);
    CHECK(lsk_path_remap("/System", buf, 1) != buf);

    /* 6. iOS Timezone resolution (23G90 dangling /usr/share/zoneinfo -> zoneinfo.default) */
    out = lsk_path_remap("/var/db/timezone/zoneinfo/Europe/Budapest", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default/Europe/Budapest");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/private/var/db/timezone/zoneinfo/America/New_York", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default/America/New_York");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/usr/share/zoneinfo/UTC", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default/UTC");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/var/db/timezone/zoneinfo", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/var/db/timezone/zoneinfo/", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default/");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/usr/share/zoneinfo", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default");
    CHECK(out == buf && strcmp(out, expected) == 0);

    /* Exact buffer boundary when zoneinfo.default fallback is longer than input! */
    const char *tz_in = "/usr/share/zoneinfo/UTC";
    join2(expected, sizeof(expected), root, "/usr/share/zoneinfo.default/UTC");
    size_t tz_need = strlen(expected) + 1;
    memset(buf, 0xEE, sizeof(buf));
    out = lsk_path_remap(tz_in, buf, tz_need - 1);
    CHECK(out == tz_in && (unsigned char)buf[0] == 0xEE);
    out = lsk_path_remap(tz_in, buf, tz_need);
    CHECK(out == buf && strcmp(out, expected) == 0 && (unsigned char)buf[tz_need] == 0xEE);

    /* Missing zone misses cleanly. */
    const char *bad_tz = "/var/db/timezone/zoneinfo/Mars/Olympus_Mons";
    out = lsk_path_remap(bad_tz, buf, sizeof(buf));
    CHECK(out == bad_tz);

    /* Staged /var/db/timezone/localtime symlink (CFTimeZoneCopySystem readlink path). */
    join2(p, sizeof(p), root, "/var/db/timezone");
    mkdir_p(p);
    join2(p, sizeof(p), root, "/var/db/timezone/localtime");
    CHECK(symlink("/var/db/timezone/zoneinfo/Europe/Budapest", p) == 0);

    out = lsk_path_remap("/var/db/timezone/localtime", buf, sizeof(buf));
    join2(expected, sizeof(expected), root, "/var/db/timezone/localtime");
    CHECK(out == buf && strcmp(out, expected) == 0);

    out = lsk_path_remap("/private/var/db/timezone/localtime", buf, sizeof(buf));
    CHECK(out == buf && strcmp(out, expected) == 0);

    /* Verify readlink on the remapped localtime yields the iOS timezone path. */
    char lt_target[256];
    ssize_t ltn = readlink(out, lt_target, sizeof(lt_target) - 1);
    CHECK(ltn > 0);
    if (ltn > 0) {
        lt_target[ltn] = '\0';
        CHECK(strcmp(lt_target, "/var/db/timezone/zoneinfo/Europe/Budapest") == 0);
    }

    /* Unmap timezone paths cleanly. */
    join2(buf, sizeof(buf), root, "/var/db/timezone/localtime");
    lsk_path_unmap_inplace(buf);
    CHECK(strcmp(buf, "/var/db/timezone/localtime") == 0);

    join2(buf, sizeof(buf), root, "/private/var/db/timezone/zoneinfo/UTC");
    lsk_path_unmap_inplace(buf);
    CHECK(strcmp(buf, "/private/var/db/timezone/zoneinfo/UTC") == 0);

    join2(buf, sizeof(buf), root, "/usr/share/zoneinfo.default/Europe/Budapest");
    lsk_path_unmap_inplace(buf);
    CHECK(strcmp(buf, "/usr/share/zoneinfo.default/Europe/Budapest") == 0);

    /* 7. Container path Unicode & traversal bounds */
    char app_home[1024];
    join2(app_home, sizeof(app_home), sandbox, "/home/aidoku");
    CHECK(container_set_home(app_home) == XW_OK);

    char cbuf[1024];
    CHECK(container_join("Documents/\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91/\xf0\x9f\x93\x96 Chapter 1.cbz", cbuf, sizeof(cbuf)) == XW_OK);
    join2(expected, sizeof(expected), app_home, "/Documents/\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91/\xf0\x9f\x93\x96 Chapter 1.cbz");
    CHECK(strcmp(cbuf, expected) == 0);

    /* Dot-prefixed/suffixed filenames are valid; '..' traversal is rejected. */
    CHECK(container_join("Documents/..leading/trailing../.../.hidden", cbuf, sizeof(cbuf)) == XW_OK);
    CHECK(container_join("Documents/../outside", cbuf, sizeof(cbuf)) == XW_ERR_BAD_TYPE);
    CHECK(container_join("../other_app/Documents/db", cbuf, sizeof(cbuf)) == XW_ERR_BAD_TYPE);
    CHECK(container_join("/etc/passwd", cbuf, sizeof(cbuf)) == XW_ERR_BAD_TYPE);

    /* container_tmp always returns <HOME>/tmp even if TMPDIR points elsewhere. */
    setenv("TMPDIR", "/tmp/evil_escape", 1);
    CHECK(container_tmp(cbuf, sizeof(cbuf)) == XW_OK);
    join2(expected, sizeof(expected), app_home, "/tmp");
    CHECK(strcmp(cbuf, expected) == 0);

    rm_rf(sandbox);
}

/* ------------------------------------------------------------------ */
/* Section 6: Clock, timebase, monotonic vs wall-clock invariants      */
/* ------------------------------------------------------------------ */

static void test_time_clocks(void) {
    /* 1. Real Linux kernel clocks via Darwin clockid_t translation */
    g_use_fake_clocks = 0;
    g_use_fake_sleep = 0;
    g_fail_boottime_einval = 0;

    struct lsk_timespec rt = {0, 0}, mono = {0, 0}, mraw = {0, 0}, mraw_approx = {0, 0};
    struct lsk_timespec up = {0, 0}, up_approx = {0, 0}, pcpu = {0, 0}, tcpu = {0, 0};

    CHECK(lsk_clock_gettime(0 /* DARWIN_CLOCK_REALTIME */, &rt) == 0);
    CHECK(g_last_linux_clk_id == 0);
    CHECK(rt.tv_sec > 1700000000LL && rt.tv_nsec >= 0 && rt.tv_nsec < 1000000000LL);

    CHECK(lsk_clock_gettime(6 /* DARWIN_CLOCK_MONOTONIC */, &mono) == 0);
    CHECK(g_last_linux_clk_id == 7 /* LINUX_CLOCK_BOOTTIME */);
    CHECK(mono.tv_sec >= 0 && mono.tv_sec < 1000000000LL);

    /* Apple Libc: 4/5 are mach_continuous_time, 8/9 mach_absolute_time. */
    CHECK(lsk_clock_gettime(4 /* DARWIN_CLOCK_MONOTONIC_RAW */, &mraw) == 0);
    CHECK(mraw.tv_sec >= 0 && mraw.tv_sec < 1000000000LL);

    /* Previously bug: Darwin 5 hit Linux CLOCK_REALTIME_COARSE (wall clock!). */
    CHECK(lsk_clock_gettime(5 /* DARWIN_CLOCK_MONOTONIC_RAW_APPROX */, &mraw_approx) == 0);
    CHECK(mraw_approx.tv_sec >= 0 && mraw_approx.tv_sec < 1000000000LL);

    /* Previously bug: Darwin 8/9 hit Linux REALTIME_ALARM / BOOTTIME_ALARM! */
    CHECK(lsk_clock_gettime(8 /* DARWIN_CLOCK_UPTIME_RAW */, &up) == 0);
    CHECK(up.tv_sec >= 0 && up.tv_sec < 1000000000LL);

    CHECK(lsk_clock_gettime(9 /* DARWIN_CLOCK_UPTIME_RAW_APPROX */, &up_approx) == 0);
    CHECK(up_approx.tv_sec >= 0 && up_approx.tv_sec < 1000000000LL);

    /* Previously bug: Darwin 12/16 failed EINVAL on Linux! */
    CHECK(lsk_clock_gettime(12 /* DARWIN_CLOCK_PROCESS_CPUTIME_ID */, &pcpu) == 0);
    CHECK(g_last_linux_clk_id == 2);
    CHECK(pcpu.tv_sec >= 0 && pcpu.tv_nsec >= 0 && pcpu.tv_nsec < 1000000000LL);

    CHECK(lsk_clock_gettime(16 /* DARWIN_CLOCK_THREAD_CPUTIME_ID */, &tcpu) == 0);
    CHECK(g_last_linux_clk_id == 3);
    CHECK(tcpu.tv_sec >= 0 && tcpu.tv_nsec >= 0 && tcpu.tv_nsec < 1000000000LL);

    /* Internal cadisplay.c compat: clk_id 1 -> Linux CLOCK_MONOTONIC (1). */
    struct lsk_timespec compat = {0, 0};
    CHECK(lsk_clock_gettime(1, &compat) == 0);
    CHECK(g_last_linux_clk_id == 1);

    /* Monotonic non-decreasing invariant across repeated clock_gettime_nsec_np reads. */
    uint64_t prev_m = lsk_clock_gettime_nsec_np(6);
    uint64_t prev_u = lsk_clock_gettime_nsec_np(8);
    uint64_t prev_a = lsk_clock_gettime_nsec_np(5);
    CHECK(prev_m > 0 && prev_u > 0 && prev_a > 0);
    for (int i = 0; i < 500; i++) {
        uint64_t cur_m = lsk_clock_gettime_nsec_np(6);
        uint64_t cur_u = lsk_clock_gettime_nsec_np(8);
        uint64_t cur_a = lsk_clock_gettime_nsec_np(5);
        CHECK(cur_m >= prev_m);
        CHECK(cur_u >= prev_u);
        CHECK(cur_a >= prev_a);
        prev_m = cur_m;
        prev_u = cur_u;
        prev_a = cur_a;
    }

    /* Invalid clock IDs must fail with EINVAL and return 0 from nsec_np (never garbage!). */
    const int invalid_clks[] = { -1, 2, 3, 7, 10, 11, 13, 99 };
    for (size_t i = 0; i < sizeof(invalid_clks) / sizeof(invalid_clks[0]); i++) {
        struct lsk_timespec dummy = { 123, 456 };
        g_guest_errno = 0;
        CHECK(lsk_clock_gettime(invalid_clks[i], &dummy) == -1);
        CHECK(g_guest_errno == 22 /* EINVAL */);
        CHECK(dummy.tv_sec == 123 && dummy.tv_nsec == 456);

        g_guest_errno = 0;
        CHECK(lsk_clock_gettime_nsec_np(invalid_clks[i]) == 0);
        CHECK(g_guest_errno == 22 /* EINVAL */);
    }

    /* CLOCK_BOOTTIME -EINVAL fallback to CLOCK_MONOTONIC (1). */
    g_fail_boottime_einval = 1;
    CHECK(lsk_clock_gettime(6, &mono) == 0);
    CHECK(g_last_linux_clk_id == 1);
    g_fail_boottime_einval = 0;

    /* Real gettimeofday matches CLOCK_REALTIME within 2 seconds. */
    struct lsk_timeval tv = {0, 0, 0};
    int32_t tz[2] = { 99, 99 };
    CHECK(lsk_gettimeofday(&tv, tz) == 0);
    CHECK(tv.tv_sec >= rt.tv_sec - 1 && tv.tv_sec <= rt.tv_sec + 2);
    CHECK(tv.tv_usec >= 0 && tv.tv_usec < 1000000);
    CHECK(lsk_commpage_gettimeofday(&tv) == 0);
    CHECK(lsk_gettimeofday_m(&tv, NULL) == 0);

    /* Real nanosleep advances monotonic clock by >= 1 ms; invalid nsec fails EINVAL. */
    uint64_t t0 = lsk_clock_gettime_nsec_np(6);
    struct lsk_timespec req = { 0, 2000000 }; /* 2 ms */
    CHECK(lsk_nanosleep(&req, NULL) == 0);
    uint64_t t1 = lsk_clock_gettime_nsec_np(6);
    CHECK(t1 >= t0 + 1000000ULL);

    struct lsk_timespec bad_req = { 0, 1000000000 };
    g_guest_errno = 0;
    CHECK(lsk_nanosleep_nocancel(&bad_req, NULL) == -1 && g_guest_errno == 22);

    /* 2. Wall-clock backward step vs monotonic immunity (injected clocks) */
    g_use_fake_clocks = 1;
    g_use_fake_sleep = 1;

    uint64_t w0 = lsk_clock_gettime_nsec_np(0);
    uint64_t m0 = lsk_clock_gettime_nsec_np(6);
    uint64_t u0 = lsk_clock_gettime_nsec_np(8);
    uint64_t a0 = lsk_clock_gettime_nsec_np(5);
    uint64_t ma0 = lsk_mach_absolute_time();
    uint64_t mc0 = lsk_mach_continuous_time();
    CHECK(ma0 == mc0 && ma0 == lsk_mach_approximate_time() && ma0 == lsk_mach_continuous_approximate_time());
    CHECK(lsk_mach_boottime_usec() == g_fake_boottime_usec);

    /* Simulate wall-clock jumping backwards by 1 hour (DST / NTP step),
     * while monotonic and cntvct advance by 10 ms. */
    g_fake_realtime_sec -= 3600;
    g_fake_mono_nsec += 10000000;
    g_fake_cntvct += 192000; /* 10 ms at 19.2 MHz */

    uint64_t w1 = lsk_clock_gettime_nsec_np(0);
    uint64_t m1 = lsk_clock_gettime_nsec_np(6);
    uint64_t u1 = lsk_clock_gettime_nsec_np(8);
    uint64_t a1 = lsk_clock_gettime_nsec_np(5);
    uint64_t ma1 = lsk_mach_absolute_time();
    uint64_t mc1 = lsk_mach_continuous_time();
    CHECK(w1 < w0);
    CHECK(m1 == m0 + 10000000ULL);
    CHECK(u1 == u0 + 10000000ULL);
    CHECK(a1 == a0 + 10000000ULL);
    CHECK(ma1 == ma0 + 192000ULL && mc1 == mc0 + 192000ULL);

    /* mach_get_times preserves full nanosecond precision from CLOCK_REALTIME. */
    uint64_t gt_abs = 0, gt_cont = 0;
    struct lsk_timespec gt_ts = {0, 0};
    CHECK(lsk_mach_get_times(&gt_abs, &gt_cont, &gt_ts) == 0);
    CHECK(gt_abs == g_fake_cntvct && gt_cont == g_fake_cntvct);
    CHECK(gt_ts.tv_sec == g_fake_realtime_sec && gt_ts.tv_nsec == g_fake_realtime_nsec);
    CHECK(lsk_mach_get_times(NULL, NULL, NULL) == 0);

    /* 3. mach_timebase_info across real arm64 frequencies + fallback + huge frq */
    struct lsk_mach_timebase_info tb;
    CHECK(lsk_mach_timebase_info(NULL) == 4 /* KERN_INVALID_ARGUMENT */);

    g_fake_cntfrq = 19200000ULL; /* Snapdragon 8 Gen 1 (zeus) */
    CHECK(lsk_mach_timebase_info(&tb) == 0 && tb.numer == 625 && tb.denom == 12);

    g_fake_cntfrq = 24000000ULL; /* Apple Silicon */
    CHECK(lsk_mach_timebase_info_trap(&tb) == 0 && tb.numer == 125 && tb.denom == 3);

    g_fake_cntfrq = 62500000ULL; /* QEMU */
    CHECK(lsk_mach_timebase_info(&tb) == 0 && tb.numer == 16 && tb.denom == 1);

    g_fake_cntfrq = 0ULL; /* 0 -> 24 MHz fallback */
    CHECK(lsk_mach_timebase_info(&tb) == 0 && tb.numer == 125 && tb.denom == 3);

    g_fake_cntfrq = 5000000001ULL; /* > UINT32_MAX, coprime with 1e9 */
    CHECK(lsk_mach_timebase_info(&tb) == 0 && tb.numer >= 1 && tb.denom >= 1);

    /* 4. mach_wait_until: past deadline, exact 19.2 MHz delta, UINT64_MAX saturation, EINTR */
    g_fake_cntfrq = 19200000ULL;
    g_fake_cntvct = 1000000ULL;
    g_sleep_calls = 0;
    g_sleep_fake_ret = 0;

    CHECK(lsk_mach_wait_until(1000000ULL) == 0 && g_sleep_calls == 0);
    CHECK(lsk_mach_wait_until(500ULL) == 0 && g_sleep_calls == 0);

    CHECK(lsk_mach_wait_until(1000000ULL + 19200000ULL + 12000ULL) == 0);
    CHECK(g_sleep_calls == 1);
    CHECK(g_sleep_last_req.tv_sec == 1 && g_sleep_last_req.tv_nsec == 625000);

    /* UINT64_MAX deadline must saturate instead of overflowing delta_ticks * numer! */
    CHECK(lsk_mach_wait_until(UINT64_MAX) == 0);
    CHECK(g_sleep_calls == 2);
    CHECK(g_sleep_last_req.tv_sec == (int64_t)(UINT64_MAX / 1000000000ULL));
    CHECK(g_sleep_last_req.tv_nsec == (int64_t)(UINT64_MAX % 1000000000ULL));

    g_sleep_fake_ret = -EINTR;
    CHECK(lsk_mach_wait_until(1000000ULL + 19200ULL) == 14 /* KERN_ABORTED */);
    g_sleep_fake_ret = 0;

    /* 5. Mach clock services: SYSTEM_CLOCK (monotonic) vs CALENDAR_CLOCK (realtime) */
    uint32_t sys_port = 0, cal_port = 0;
    CHECK(lsk_host_get_clock_service(0x104, 0 /* SYSTEM_CLOCK */, &sys_port) == 0);
    CHECK(lsk_host_get_clock_service(0x104, 1 /* CALENDAR_CLOCK */, &cal_port) == 0);
    CHECK(sys_port != 0 && cal_port != 0 && sys_port != cal_port);
    CHECK(sys_port != 0x403 && cal_port != 0x403); /* never collide with ipc.c ports */
    CHECK(lsk_host_get_clock_service(0x104, 2, &sys_port) == 4);
    CHECK(lsk_host_get_clock_service(0x104, 0, NULL) == 4);

    struct lsk_mach_timespec mts = {0, 0};
    CHECK(lsk_clock_get_time(sys_port, &mts) == 0);
    CHECK(g_last_linux_clk_id == 1 /* LINUX_CLOCK_MONOTONIC */);
    CHECK(mts.tv_sec == (uint32_t)g_fake_mono_sec && mts.tv_nsec == (uint32_t)g_fake_mono_nsec);

    CHECK(lsk_clock_get_time(cal_port, &mts) == 0);
    CHECK(g_last_linux_clk_id == 0 /* LINUX_CLOCK_REALTIME */);
    CHECK(mts.tv_sec == (uint32_t)g_fake_realtime_sec && mts.tv_nsec == (uint32_t)g_fake_realtime_nsec);

    CHECK(lsk_clock_get_time(0xdeadbeefU, &mts) == 4);
    CHECK(lsk_clock_get_time(sys_port, NULL) == 4);

    int res = 0;
    uint32_t cnt = 1;
    CHECK(lsk_clock_get_attributes(sys_port, 1 /* CLOCK_GET_TIME_RES */, &res, &cnt) == 0);
    CHECK(res == 1 && cnt == 1);
    CHECK(lsk_clock_get_attributes(0xdeadbeefU, 1, &res, &cnt) == 4);

    /* clock_sleep_trap: TIME_RELATIVE vs TIME_ABSOLUTE + EINTR remain + invalid args */
    struct lsk_mach_timespec rem_out = { 77, 88 };
    CHECK(lsk_clock_sleep_trap(sys_port, 0 /* TIME_RELATIVE */, 2, 500000, &rem_out) == 0);
    CHECK(g_sleep_last_clk == 1 && g_sleep_last_flags == 0);
    CHECK(g_sleep_last_req.tv_sec == 2 && g_sleep_last_req.tv_nsec == 500000);
    CHECK(rem_out.tv_sec == 0 && rem_out.tv_nsec == 0);

    CHECK(lsk_clock_sleep(cal_port, 1 /* TIME_ABSOLUTE */, 1765000100, 123, NULL) == 0);
    CHECK(g_sleep_last_clk == 0 && g_sleep_last_flags == 1 /* TIMER_ABSTIME */);
    CHECK(g_sleep_last_req.tv_sec == 1765000100 && g_sleep_last_req.tv_nsec == 123);

    g_sleep_fake_ret = -EINTR;
    g_sleep_fake_rem.tv_sec = 1;
    g_sleep_fake_rem.tv_nsec = 250000;
    CHECK(lsk_clock_sleep_trap(sys_port, 0, 2, 0, &rem_out) == 14 /* KERN_ABORTED */);
    CHECK(rem_out.tv_sec == 1 && rem_out.tv_nsec == 250000);
    g_sleep_fake_ret = 0;

    CHECK(lsk_clock_sleep_trap(sys_port, 0, -1, 0, NULL) == 4);
    CHECK(lsk_clock_sleep_trap(sys_port, 0, 0, -1, NULL) == 4);
    CHECK(lsk_clock_sleep_trap(sys_port, 0, 0, 1000000000, NULL) == 4);
    CHECK(lsk_clock_sleep_trap(sys_port, 2, 0, 100, NULL) == 4);
    CHECK(lsk_clock_sleep_trap(0xdeadbeefU, 0, 0, 100, NULL) == 4);
}

int main(void) {
    test_pathmap_and_container();
    test_time_clocks();
    printf("TOTAL: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
