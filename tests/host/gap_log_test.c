/* gap_log_test.c: host test for the [gap] telemetry helper
 * (libsystem_kernel/src/gap_log.c).
 *
 * Build (plain and ASan/UBSan):
 *   cc -std=gnu11 -Wall -Wextra -Werror -DIOSW_GAP_HOST -Ilibsystem_kernel/src \
 *      tests/host/gap_log_test.c libsystem_kernel/src/gap_log.c -lpthread
 *   add -fsanitize=address,undefined -fno-omit-frame-pointer for the ASan run.
 *
 * Covers: exact line format (caller, detail, count), value sanitising and
 * truncation, length-limited names, in-process dedupe with 256/512/...
 * count milestones, idempotent flush, IOSWINE_GAP_LOG=0 (silenced but still
 * counted), concurrent emitters (exact totals), emitting from a signal
 * handler interrupting the emitter, and the bounded table-overflow path. */
#define _GNU_SOURCE
#include "gap_log.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void iosw_gap_reset_for_test(void);

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stdout, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stdout, __VA_ARGS__); fputc('\n', stdout); } } while (0)

static char g_path[] = "/tmp/opencode/gap_log_test.XXXXXX";
static int g_saved_stderr = -1;
static char *g_out;
static size_t g_out_len;

static void capture_begin(void) {
    fflush(stderr);
    int fd = mkstemp(g_path);
    if (fd < 0) {
        strcpy(g_path, "gap_log_test.XXXXXX");
        fd = mkstemp(g_path);
    }
    if (fd < 0) { perror("mkstemp"); exit(2); }
    g_saved_stderr = dup(2);
    dup2(fd, 2);
    close(fd);
}

static void capture_end(void) {
    fflush(stderr);
    dup2(g_saved_stderr, 2);
    close(g_saved_stderr);
    FILE *f = fopen(g_path, "rb");
    if (!f) { perror("fopen"); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    free(g_out);
    g_out = malloc((size_t)n + 1);
    g_out_len = fread(g_out, 1, (size_t)n, f);
    g_out[g_out_len] = '\0';
    fclose(f);
    unlink(g_path);
    strcpy(g_path + strlen(g_path) - 6, "XXXXXX");
}

static int count_sub(const char *hay, const char *needle) {
    int c = 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)); p += nl) c++;
    return c;
}

static int count_lines(void) {
    int c = 0;
    for (size_t i = 0; i < g_out_len; i++) c += g_out[i] == '\n';
    return c;
}

/* Every line starts with "[gap] kind=" and has only printable non-space
 * separated tokens: proves no interleaved/torn writes. */
static int lines_well_formed(void) {
    const char *p = g_out;
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e) return 0;
        if (strncmp(p, "[gap] kind=", 11)) return 0;
        for (const char *q = p; q < e; q++)
            if ((unsigned char)*q < 0x20 || (unsigned char)*q > 0x7e) return 0;
        p = e + 1;
    }
    return 1;
}

static void test_format(void) {
    iosw_gap_reset_for_test();
    capture_begin();
    iosw_gap("stub", "_foo_bar", NULL, 0x1234);
    iosw_gap("mach-service", "com.apple.x", "", 0);
    iosw_gap("syscall", "sysctl.kern.foo", "errno=2", 0xabcdef0123ull);
    iosw_gap("objc-exception", "NSInvalidArgumentException", "*** -[__NSArrayM objectAtIndex:]: index 5 beyond=x\n", 0);
    iosw_gap_emit("iokit", "AppleM2ScalerCSCDriverXYZ", 22, "no-match", 2, 0);
    iosw_gap("dlsym", NULL, NULL, 0);
    iosw_gap("dlopen", "", NULL, 0);
    capture_end();
    CHECK(!strcmp(g_out,
        "[gap] kind=stub name=_foo_bar caller=0x1234\n"
        "[gap] kind=mach-service name=com.apple.x\n"
        "[gap] kind=syscall name=sysctl.kern.foo detail=errno_2 caller=0xabcdef0123\n"
        "[gap] kind=objc-exception name=NSInvalidArgumentException "
        "detail=***_-[__NSArrayM_objectAtIndex:]:_index_5_beyond_x_\n"
        "[gap] kind=iokit name=AppleM2ScalerCSCDriver detail=no\n"
        "[gap] kind=dlsym name=(null)\n"
        "[gap] kind=dlopen name=-\n"), "format mismatch:\n%s", g_out);

    char b[64];
    CHECK(!strcmp(iosw_gap_num(b, sizeof(b), "bsd.", 396, 0), "bsd.396"), "num dec %s", b);
    CHECK(!strcmp(iosw_gap_num(b, sizeof(b), "ioctl.", 0xc0206921, 1), "ioctl.0xc0206921"), "num hex %s", b);
    CHECK(!strcmp(iosw_gap_num(b, sizeof(b), "x", 0, 1), "x0x0"), "num zero %s", b);
    CHECK(!strcmp(iosw_gap_snum(b, sizeof(b), "mach.", -31), "mach.-31"), "snum %s", b);
    CHECK(!strcmp(iosw_gap_num(b, 6, "abcdef", 1, 0), "abcde"), "num trunc %s", b);
}

static void test_truncation(void) {
    iosw_gap_reset_for_test();
    char longname[400];
    memset(longname, 'n', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    capture_begin();
    iosw_gap("stub", longname, longname, 0xffffffffffffffffull);
    capture_end();
    CHECK(count_lines() == 1 && lines_well_formed(), "long line torn: %s", g_out);
    CHECK(g_out_len < 220, "long line not bounded (%zu)", g_out_len);
    CHECK(strstr(g_out, "caller=0xffffffffffffffff\n") != NULL, "caller kept on truncated line: %s", g_out);
}

static void test_dedupe(void) {
    iosw_gap_reset_for_test();
    capture_begin();
    for (int i = 0; i < 1000; i++) iosw_gap("stub", "_dup", NULL, 0x10 + (uint64_t)i);
    iosw_gap("stub", "_dup", "other", 0);
    iosw_gap("syscall", "_dup", NULL, 0);
    iosw_gap("stub", "_single", NULL, 0);
    iosw_gap_flush();
    iosw_gap_flush(); /* idempotent */
    capture_end();
    CHECK(count_sub(g_out, "[gap] kind=stub name=_dup caller=0x10\n") == 1, "first line once:\n%s", g_out);
    CHECK(count_sub(g_out, "caller=") == 1, "later callers deduped:\n%s", g_out);
    CHECK(count_sub(g_out, "[gap] kind=stub name=_dup count=256\n") == 1, "256 milestone:\n%s", g_out);
    CHECK(count_sub(g_out, "[gap] kind=stub name=_dup count=512\n") == 1, "512 milestone:\n%s", g_out);
    CHECK(count_sub(g_out, "count=768") == 0, "no non-power milestone:\n%s", g_out);
    CHECK(count_sub(g_out, "[gap] kind=stub name=_dup count=1000\n") == 1, "flush total:\n%s", g_out);
    CHECK(count_sub(g_out, "[gap] kind=stub name=_dup detail=other\n") == 1, "detail is part of key:\n%s", g_out);
    CHECK(count_sub(g_out, "[gap] kind=syscall name=_dup\n") == 1, "kind is part of key:\n%s", g_out);
    CHECK(count_sub(g_out, "_single count=") == 0, "single hit has no count line:\n%s", g_out);
    CHECK(count_lines() == 7 && lines_well_formed(), "line total %d:\n%s", count_lines(), g_out);
}

static void test_silenced(void) {
    iosw_gap_reset_for_test();
    setenv("IOSWINE_GAP_LOG", "0", 1);
    capture_begin();
    for (int i = 0; i < 300; i++) iosw_gap("stub", "_quiet", NULL, 0);
    iosw_gap_flush();
    capture_end();
    CHECK(g_out_len == 0, "IOSWINE_GAP_LOG=0 printed: %s", g_out);

    /* Counting continues while silenced; any other value re-enables. */
    iosw_gap_reset_for_test();
    capture_begin();
    for (int i = 0; i < 3; i++) iosw_gap("stub", "_quiet", NULL, 0);
    setenv("IOSWINE_GAP_LOG", "1", 1);
    iosw_gap_flush();
    capture_end();
    unsetenv("IOSWINE_GAP_LOG");
    CHECK(!strcmp(g_out, "[gap] kind=stub name=_quiet count=3\n"), "silenced still counts: %s", g_out);
}

/* Allowlisted harmless probes: no first or milestone line, one summary
 * line at flush; whole-token match only; IOSWINE_GAP_LOG=all prints them. */
static void test_allowlist(void) {
    iosw_gap_reset_for_test();
    capture_begin();
    for (int i = 0; i < 600; i++) iosw_gap("mach-service", "com.apple.analyticsd", NULL, 0);
    iosw_gap("dlsym", "NSConcreteGlobalBlock", "RTLD_DEFAULT", 0);
    iosw_gap("mach-service", "com.apple.analyticsd.extra", NULL, 0);
    iosw_gap("syscall", "mach.task_get_special_port", "flavor:10", 0);
    iosw_gap("syscall", "mach.task_get_special_port", "flavor:11", 0);
    iosw_gap_flush();
    capture_end();
    CHECK(!strcmp(g_out,
                  "[gap] kind=mach-service name=com.apple.analyticsd.extra\n"
                  "[gap] kind=syscall name=mach.task_get_special_port detail=flavor:11\n"
                  "[gap] kind=allowlisted name=harmless detail=keys:3 count=602\n"),
          "allowlist summary:\n%s", g_out);

    iosw_gap_reset_for_test();
    setenv("IOSWINE_GAP_LOG", "all", 1);
    capture_begin();
    for (int i = 0; i < 256; i++) iosw_gap("mach-service", "com.apple.logd", NULL, 0);
    capture_end();
    unsetenv("IOSWINE_GAP_LOG");
    CHECK(!strcmp(g_out, "[gap] kind=mach-service name=com.apple.logd\n"
                         "[gap] kind=mach-service name=com.apple.logd count=256\n"),
          "IOSWINE_GAP_LOG=all:\n%s", g_out);
}

#define NTHREADS 8
#define PER_THREAD 20000
static void *hammer(void *arg) {
    long id = (long)arg;
    static const char *names[4] = { "_a", "_b", "_c", "_d" };
    for (int i = 0; i < PER_THREAD; i++) iosw_gap("stub", names[(i + id) & 3], NULL, (uint64_t)id + 1);
    return NULL;
}

static long parse_count(const char *name) {
    char needle[64];
    snprintf(needle, sizeof(needle), "name=%s count=", name);
    long best = 0;
    for (const char *p = g_out; (p = strstr(p, needle)); p++) {
        long v = strtol(p + strlen(needle), NULL, 10);
        if (v > best) best = v;
    }
    return best;
}

static void test_threads(void) {
    iosw_gap_reset_for_test();
    capture_begin();
    pthread_t t[NTHREADS];
    for (long i = 0; i < NTHREADS; i++) pthread_create(&t[i], NULL, hammer, (void *)i);
    for (int i = 0; i < NTHREADS; i++) pthread_join(t[i], NULL);
    iosw_gap_flush();
    capture_end();
    long total = parse_count("_a") + parse_count("_b") + parse_count("_c") + parse_count("_d");
    CHECK(total == (long)NTHREADS * PER_THREAD, "threaded total %ld", total);
    CHECK(count_sub(g_out, " caller=") == 4, "one first line per key under contention:\n%s", g_out);
    CHECK(lines_well_formed(), "torn lines under contention");
}

static volatile sig_atomic_t g_sig_hits;
static volatile int g_stop;
static void on_sig(int sig) {
    (void)sig;
    int e = errno;
    iosw_gap("stub", "_from_signal", NULL, 0);
    g_sig_hits++;
    errno = e;
}

static void *signaller(void *arg) {
    pthread_t target = *(pthread_t *)arg;
    for (int i = 0; i < 3000 && !g_stop; i++) {
        pthread_kill(target, SIGUSR1);
        if (!(i & 63)) usleep(50);
    }
    return NULL;
}

static void test_signal(void) {
    iosw_gap_reset_for_test();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    capture_begin();
    pthread_t self = pthread_self(), st;
    g_stop = 0;
    pthread_create(&st, NULL, signaller, &self);
    /* The interrupted emitter keeps claiming new slots and bumping counts. */
    char nm[32];
    for (int i = 0; i < 200000; i++) {
        snprintf(nm, sizeof(nm), "_main%d", i & 511);
        iosw_gap("stub", nm, NULL, 0);
    }
    g_stop = 1;
    pthread_join(st, NULL);
    signal(SIGUSR1, SIG_IGN);
    int hits = g_sig_hits;
    iosw_gap_flush();
    capture_end();
    CHECK(hits > 0, "no signal delivered");
    CHECK(count_sub(g_out, "[gap] kind=stub name=_from_signal\n") == 1, "signal key first line once");
    long c = parse_count("_from_signal");
    CHECK(hits == 1 ? c == 0 : c == hits, "signal count %ld vs hits %d", c, hits);
    CHECK(lines_well_formed(), "torn lines with signal emitter");
    CHECK(count_sub(g_out, "name=_main0 count=") >= 1, "main keys counted");
}

static void test_overflow(void) {
    iosw_gap_reset_for_test();
    capture_begin();
    char nm[32];
    for (int i = 0; i < 4000; i++) {
        snprintf(nm, sizeof(nm), "_ovf%d", i);
        iosw_gap("stub", nm, NULL, 0);
    }
    for (int i = 0; i < 4000; i++) {
        snprintf(nm, sizeof(nm), "_ovf%d", i);
        iosw_gap("stub", nm, NULL, 0);
    }
    capture_end();
    int lines = count_lines();
    CHECK(lines >= 1024 && lines <= 1024 + 64 + 1, "overflow lines bounded (%d)", lines);
    CHECK(count_sub(g_out, "[gap] kind=gap-overflow name=table-full\n") == 1, "overflow marker once");
    CHECK(lines_well_formed(), "overflow lines well formed");
}

int main(void) {
    test_format();
    test_truncation();
    test_dedupe();
    test_silenced();
    test_allowlist();
    test_threads();
    test_signal();
    test_overflow();
    free(g_out);
    if (g_fail) {
        printf("gap_log_test: %d/%d checks FAILED\n", g_fail, g_checks);
        return 1;
    }
    printf("gap_log_test: %d checks passed\n", g_checks);
    return 0;
}
