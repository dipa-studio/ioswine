/* gap_log.c: uniform "[gap]" telemetry. Freestanding, no libc, no
 * allocation. Built three ways:
 *   default           libsystem_kernel (linux.h sys_write, lsk_getenv)
 *   IOSW_GAP_LOADER   the static loader (loader/gap_log.c includes this file)
 *   IOSW_GAP_HOST     host unit tests (libc write/getenv) */
#define IOSW_GAP_IMPL 1
#include "gap_log.h"

#if defined(IOSW_GAP_HOST)
#include <stdlib.h>
#include <unistd.h>
static long gap_write(const char *buf, size_t n) { return (long)write(2, buf, n); }
static const char *gap_env(void) { return getenv("IOSWINE_GAP_LOG"); }
#elif defined(IOSW_GAP_LOADER)
#include "../../loader/sys.h"
static char **g_gap_envp;
static long gap_write(const char *buf, size_t n) { return sys3(SYS_write, 2, buf, n); }
static const char *gap_env(void) {
    static const char key[] = "IOSWINE_GAP_LOG=";
    char **e = __atomic_load_n(&g_gap_envp, __ATOMIC_ACQUIRE);
    for (; e && *e; e++) {
        size_t i = 0;
        while (i < sizeof(key) - 1 && (*e)[i] == key[i]) i++;
        if (i == sizeof(key) - 1) return *e + i;
    }
    return 0;
}
#else
#include "linux.h"
extern const char *lsk_getenv(const char *name);
static long gap_write(const char *buf, size_t n) { return sys_write(2, buf, n); }
static const char *gap_env(void) { return lsk_getenv("IOSWINE_GAP_LOG"); }
#endif

void iosw_gap_set_env(char **envp) {
#ifdef IOSW_GAP_LOADER
    __atomic_store_n(&g_gap_envp, envp, __ATOMIC_RELEASE);
#else
    (void)envp;
#endif
}

#define GAP_SLOTS     1024u   /* power of two */
#define GAP_PROBE     64u
#define GAP_TEXT      144u    /* "kind=.. name=.. detail=.." without caller */
#define GAP_NAME_MAX  80u
#define GAP_DETAIL_MAX 96u
#define GAP_OVERFLOW_LINES 64u

struct gap_slot {
    uint64_t key;      /* 0 = free */
    uint32_t count;
    uint16_t len;
    uint8_t ready;     /* text published */
    uint8_t quiet;     /* allowlisted: counted, summarised at flush only */
    char text[GAP_TEXT];
};

/* Known-harmless keys ("kind=K name=N", matched as a whole-token prefix of
 * the formatted text, so a detail may follow). Each is a probe that fails
 * the same way or harmlessly on a customer iPhone, an lsk-internal lookup,
 * or telemetry whose loss nobody sees (see the gap telemetry policy, "Known
 * noise"). They are still counted; one summary line at flush replaces
 * their individual lines. IOSWINE_GAP_LOG=all prints them anyway.
 * One packed blob, no pointer array in static data. */
static const char g_gap_quiet[] =
    /* isatty()/fd-type probes on pipes, ENOTTY as on iOS */
    "kind=syscall name=ioctl.0x4004667a\0"
    "kind=syscall name=ioctl.0x40487413\0"
    /* os_variant, sandbox, AMFI and malloc-range probes with documented fallbacks */
    "kind=syscall name=sysctl.vm.malloc_ranges\0"
    "kind=syscall name=sysctl.kern.osvariant_status\0"
    "kind=syscall name=sysctl.kern.osbuildconfig\0"
    "kind=syscall name=sysctl.security.mac.sandbox.sentinel\0"
    "kind=syscall name=sysctl.security.mac.amfi.qa_root_certs_allowed\0"
    "kind=syscall name=sysctl.security.mac.amfi.developer_mode_status\0"
    "kind=syscall name=sysctl.sysctl.proc_translated\0"
    /* deliberate: no debug-control port, no hardened exception handler */
    "kind=syscall name=mach.task_get_special_port detail=flavor:10\0"
    "kind=syscall name=mach.task_register_hardened_exception_handler\0"
    /* lsk's own and SDK optional symbol probes */
    "kind=dlsym name=NSConcreteGlobalBlock\0"
    "kind=dlsym name=dispatch_get_main_queue\0"
    "kind=dlsym name=_mh_execute_header detail=RTLD_MAIN_ONLY\0"
    /* logging and telemetry daemons */
    "kind=mach-service name=com.apple.logd\0"
    "kind=mach-service name=com.apple.analyticsd\0"
    "kind=mach-service name=com.apple.hangtracermonitor\0"
    "kind=mach-service name=com.apple.hangtelemetryd\0"
    "kind=mach-service name=com.apple.metrickit.xpc\0"
    "kind=mach-service name=com.apple.powerlog.plxpclogger.xpc\0"
    "kind=mach-service name=com.apple.uiintelligencesupport.agent\0"
    "kind=mach-service name=com.apple.inputanalyticsd\0"
    "kind=mach-service name=com.apple.usymptomsd\0"
    "kind=mach-service name=com.apple.audio.toolbox.reporting.service\0"
    "kind=mach-service name=com.apple.securityuploadd\0"
    /* user-installed fonts only; system fonts load from disk */
    "kind=mach-service name=com.apple.fontservicesd\0"
    /* stock GPU/display driver discovery; ioswine's Metal plugin answers instead */
    "kind=iokit name=AGXAccelerator detail=no-match\0"
    "kind=iokit name=AppleCLCD detail=no-match\0"
    "kind=iokit name=AppleM2ScalerCSCDriver detail=no-match\0"
    "kind=iokit name=AppleM2ScalerParavirtDriver detail=no-match\0";

static int gap_quiet_key(const char *text, size_t n) {
    for (const char *p = g_gap_quiet; *p;) {
        size_t i = 0;
        while (p[i] && i < n && p[i] == text[i]) i++;
        if (!p[i] && (i == n || text[i] == ' ')) return 1;
        while (*p) p++;
        p++;
    }
    return 0;
}

static struct gap_slot g_gap[GAP_SLOTS];
static uint32_t g_gap_overflow;
static int g_gap_flushed;

/* IOSWINE_GAP_LOG=0 silences output. Checked only when a line is printed
 * (rare), never on the dedupe path, so early-boot hits before the
 * environment is known are still counted. */
static int gap_enabled(void) {
    const char *v = gap_env();
    return !(v && v[0] == '0' && !v[1]);
}

static int gap_verbose(void) {
    const char *v = gap_env();
    return v && v[0] == 'a' && v[1] == 'l' && v[2] == 'l' && !v[3];
}

static uint64_t gap_strip(uint64_t p) {
#if defined(__has_feature)
#if __has_feature(ptrauth_intrinsics)
    p = (uint64_t)(uintptr_t)__builtin_ptrauth_strip((void *)(uintptr_t)p, 0);
#endif
#endif
    return p;
}

/* Copy one value, replacing anything that would break the space-separated
 * key=value format (spaces, '=', control and non-ASCII bytes) with '_'. */
static size_t gap_put_value(char *out, size_t pos, size_t cap, const char *s, size_t len, size_t max) {
    if (!s) s = "(null)", len = 6;
    size_t n = 0;
    for (; n < max && pos + 1 < cap; n++) {
        if (len == IOSW_GAP_NOLEN ? !s[n] : n >= len) break;
        unsigned char c = (unsigned char)s[n];
        out[pos++] = (c > 0x20 && c < 0x7f && c != '=') ? (char)c : '_';
    }
    if (!n && pos + 1 < cap) out[pos++] = '-';
    return pos;
}

static size_t gap_put(char *out, size_t pos, size_t cap, const char *s) {
    while (*s && pos + 1 < cap) out[pos++] = *s++;
    return pos;
}

static size_t gap_put_hex(char *out, size_t pos, size_t cap, uint64_t v) {
    char tmp[16];
    int t = 0;
    do { tmp[t++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    pos = gap_put(out, pos, cap, "0x");
    while (t && pos + 1 < cap) out[pos++] = tmp[--t];
    return pos;
}

static size_t gap_put_dec(char *out, size_t pos, size_t cap, uint64_t v) {
    char tmp[20];
    int t = 0;
    do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (t && pos + 1 < cap) out[pos++] = tmp[--t];
    return pos;
}

/* FNV-1a over the formatted text: the key is content-based, so names in
 * stack buffers and string literals dedupe the same way. */
static uint64_t gap_hash(const char *s, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 0x100000001b3ull;
    return h ? h : 1;
}

static void gap_line(const char *text, size_t len, uint64_t caller, uint32_t count) {
    char line[GAP_TEXT + 64];
    size_t n = gap_put(line, 0, sizeof(line), "[gap] ");
    for (size_t i = 0; i < len && n + 1 < sizeof(line); i++) line[n++] = text[i];
    if (count) {
        n = gap_put(line, n, sizeof(line), " count=");
        n = gap_put_dec(line, n, sizeof(line), count);
    } else if (caller) {
        n = gap_put(line, n, sizeof(line), " caller=");
        n = gap_put_hex(line, n, sizeof(line), caller);
    }
    line[n++] = '\n';
    (void)gap_write(line, n);
}

static int gap_milestone(uint32_t c) {
    return c >= 256 && !(c & (c - 1));
}

void iosw_gap_emit(const char *kind, const char *name, size_t name_len,
                   const char *detail, size_t detail_len, uint64_t caller) {
    char text[GAP_TEXT];
    size_t n = gap_put(text, 0, sizeof(text), "kind=");
    n = gap_put_value(text, n, sizeof(text), kind, IOSW_GAP_NOLEN, 24);
    n = gap_put(text, n, sizeof(text), " name=");
    n = gap_put_value(text, n, sizeof(text), name, name_len, GAP_NAME_MAX);
    if (detail && detail_len && (detail_len != IOSW_GAP_NOLEN || detail[0])) {
        n = gap_put(text, n, sizeof(text), " detail=");
        n = gap_put_value(text, n, sizeof(text), detail, detail_len, GAP_DETAIL_MAX);
    }
    caller = gap_strip(caller);

    uint64_t key = gap_hash(text, n);
    uint32_t h = (uint32_t)(key ^ (key >> 32)) & (GAP_SLOTS - 1);
    for (uint32_t i = 0; i < GAP_PROBE; i++, h = (h + 1) & (GAP_SLOTS - 1)) {
        struct gap_slot *s = &g_gap[h];
        uint64_t cur = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if (!cur) {
            uint64_t expected = 0;
            if (__atomic_compare_exchange_n(&s->key, &expected, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                for (size_t j = 0; j < n; j++) s->text[j] = text[j];
                s->len = (uint16_t)n;
                s->quiet = (uint8_t)gap_quiet_key(text, n);
                (void)__atomic_add_fetch(&s->count, 1, __ATOMIC_RELAXED);
                __atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
                if (gap_enabled() && (!s->quiet || gap_verbose())) gap_line(text, n, caller, 0);
                return;
            }
            cur = expected;
        }
        if (cur == key) {
            uint32_t c = __atomic_add_fetch(&s->count, 1, __ATOMIC_RELAXED);
            if (gap_milestone(c) && gap_enabled() &&
                (!gap_quiet_key(text, n) || gap_verbose())) gap_line(text, n, 0, c);
            return;
        }
    }
    /* Table full in this neighbourhood: still report, but bounded. */
    if (gap_quiet_key(text, n) && !gap_verbose()) return;
    uint32_t o = __atomic_add_fetch(&g_gap_overflow, 1, __ATOMIC_RELAXED);
    if (!gap_enabled()) return;
    if (o <= GAP_OVERFLOW_LINES) gap_line(text, n, caller, 0);
    else if (o == GAP_OVERFLOW_LINES + 1) {
        static const char t[] = "kind=gap-overflow name=table-full";
        gap_line(t, sizeof(t) - 1, 0, 0);
    }
}

void iosw_gap_flush(void) {
    if (__atomic_exchange_n(&g_gap_flushed, 1, __ATOMIC_ACQ_REL)) return;
    if (!gap_enabled()) return;
    int verbose = gap_verbose();
    uint64_t quiet_hits = 0;
    uint32_t quiet_keys = 0;
    for (uint32_t i = 0; i < GAP_SLOTS; i++) {
        struct gap_slot *s = &g_gap[i];
        if (!__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE)) continue;
        uint32_t c = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
        if (s->quiet && !verbose) {
            quiet_hits += c;
            quiet_keys++;
            continue;
        }
        if (c > 1) gap_line(s->text, s->len, 0, c);
    }
    if (quiet_keys) {
        char t[64];
        size_t n = gap_put(t, 0, sizeof(t), "kind=allowlisted name=harmless detail=keys:");
        n = gap_put_dec(t, n, sizeof(t), quiet_keys);
        gap_line(t, n, 0, quiet_hits > 0xffffffffu ? 0xffffffffu : (uint32_t)quiet_hits);
    }
}

#ifdef IOSW_GAP_HOST
void iosw_gap_reset_for_test(void) {
    for (uint32_t i = 0; i < GAP_SLOTS; i++) {
        g_gap[i].key = 0;
        g_gap[i].count = 0;
        g_gap[i].len = 0;
        g_gap[i].ready = 0;
        g_gap[i].quiet = 0;
    }
    g_gap_overflow = 0;
    g_gap_flushed = 0;
}
#endif
