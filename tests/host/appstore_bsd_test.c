/* Darwin entry points with Linux arm64 calls routed to host equivalents.
 * Auxv fixtures are arm64 words; never interpret x86 capability bits. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#undef st_atime
#undef st_mtime
#undef st_ctime
#undef AT_FDCWD
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR
#define __asm__(label)
#include "../../libsystem_kernel/src/linux.h"
static long host_call(long, long, long, long, long, long);
#define sys6(n,a,b,c,d,e,f) host_call(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e))
#include "../../libsystem_kernel/src/bsd.c"
#define memcpy test_memcpy
#define memset test_memset
#define bzero test_bzero
#define memcmp test_memcmp
#include "../../libsystem_kernel/src/lsk_mem.c"
#undef memcpy
#undef memset
#undef bzero
#undef memcmp
#undef __asm__

static int guest_errno, fixtures;
static const char *meminfo, *status;
static uint64_t auxv[] = {16, 0, 26, 0, 0, 0};
void set_errno(int e) { guest_errno = e; }
int linux_to_darwin_errno(long r) { return r == -36 ? 63 : (int)-r; }
const char *lsk_getenv(const char *key) { return getenv(key); }
uint64_t lsk_mach_boottime_usec(void) { return UINT64_C(1700000012000000); }
int lsk_net_sysctl(const int *n, uint32_t count, void *out, size_t *len,
                   const void *input, size_t input_len) { abort(); }
int webkit_relay_control(void *out, size_t *len, const void *input, size_t input_len) { abort(); }

static long host_call(long n, long a, long b, long c, long d, long e) {
    long r;
    switch (n) {
    case SYS_getpid: return getpid();
    case SYS_getppid: return getppid();
    case SYS_getcwd: return getcwd((char *)a, b) ? (long)strlen((char *)a)+1 : -errno;
    case SYS_getresuid: *(uint32_t *)a = 501; *(uint32_t *)b = 502; *(uint32_t *)c = 503; return 0;
    case SYS_getresgid: *(uint32_t *)a = 20; *(uint32_t *)b = 21; *(uint32_t *)c = 22; return 0;
    case SYS_readlinkat: r = readlinkat(a, (char *)b, (char *)c, d); break;
    case SYS_linkat: r = linkat(a, (char *)b, c, (char *)d, e); break;
    case SYS_symlinkat: r = symlinkat((char *)a, b, (char *)c); break;
    case SYS_openat:
        if (fixtures) {
            if (!strcmp((char *)b, "/proc/self/auxv")) return 40000;
            if (!strcmp((char *)b, "/proc/meminfo") && meminfo) return 40001;
            if (!strcmp((char *)b, "/proc/self/status") && status) return 40002;
            return -ENOENT;
        }
        r = openat(a, (char *)b, c, d); break;
    case SYS_read:
        if (fixtures) {
            const void *data = a == 40000 ? (void *)auxv : (void *)(a == 40001 ? meminfo : status);
            size_t len = a == 40000 ? sizeof(auxv) : strlen(data);
            if (len > (size_t)c) len = c;
            memcpy((void *)b, data, len);
            return len;
        }
        r = read(a, (void *)b, c); break;
    case SYS_close: r = fixtures ? 0 : close(a); break;
    default: abort();
    }
    return r < 0 ? -errno : r;
}

static void check_memory(void) {
    assert(lsk_os_proc_available_memory() <= (size_t)2<<30);
    fixtures = 1;
    assert(lsk_os_proc_available_memory() == (size_t)512<<20);
    status = "VmRSS:\t1048576 kB\n";
    meminfo = "NotMemAvailable: 999 kB\nMemAvailable:  12 kB\n";
    assert(lsk_os_proc_available_memory() == 12288);
    meminfo = "MemAvailable: 9999999 kB\n";
    assert(lsk_os_proc_available_memory() == (size_t)1<<30);
    status = "VmRSS: 3097152 kB\n";
    assert(!lsk_os_proc_available_memory());
    status = NULL;
    meminfo = "MemAvailable: 0 kB\n";
    assert(!lsk_os_proc_available_memory());
    meminfo = "MemAvailable: 99999999999999999999999 kB\n";
    assert(lsk_os_proc_available_memory() == (size_t)512<<20);
    meminfo = "MemAvailable: 12 MB\n";
    assert(lsk_os_proc_available_memory() == (size_t)512<<20);
    assert(lsk_memorystatus_available_memory() == (size_t)512<<20);

    /* memorystatus_control GET_MEMLIMIT_PROPERTIES (8): the 2 GiB budget,
     * or resident + MemAvailable when that is lower. bmalloc reads word 0. */
    int pid = getpid();
    uint32_t props[7];
    meminfo = "MemAvailable: 9999999 kB\n";
    memset(props, 0x55, sizeof(props));
    assert(lsk_memorystatus_control(8, pid, 0, props, 16) == 0);
    assert(props[0] == 2048 && props[1] == 1 && props[2] == 2048 && props[3] == 1 && props[4] == 0x55555555);
    status = "VmRSS:\t1048576 kB\n";
    meminfo = "MemAvailable: 524288 kB\n";
    memset(props, 0x55, sizeof(props));
    assert(lsk_memorystatus_control(8, pid, 0, props, 24) == 0);
    assert(props[0] == 1536 && props[2] == 1536 && props[4] == 0 && props[5] == 0 && props[6] == 0x55555555);
    guest_errno = 0;
    assert(lsk_memorystatus_control(8, pid, 0, props, 20) == -1 && guest_errno == EINVAL);
    assert(lsk_memorystatus_control(8, 0, 0, props, 16) == -1 && guest_errno == EINVAL);
    assert(lsk_memorystatus_control(8, pid, 0, NULL, 16) == -1 && guest_errno == EINVAL);
    assert(lsk_memorystatus_control(8, pid + 1, 0, props, 16) == -1 && guest_errno == EPERM);
    assert(lsk_memorystatus_control(8, pid, 0, (void *)1, 16) == -1 && guest_errno == EFAULT);
    /* GET_MEMLIMIT_EXCESS (13): footprint above the limit, in bytes. */
    uint64_t excess = 77;
    assert(lsk_memorystatus_control(13, pid, 0, &excess, 8) == 0 && excess == 0);
    status = "VmRSS: 3097152 kB\n";
    assert(lsk_memorystatus_control(13, pid, 0, &excess, 8) == 0);
    assert(excess == 3097152ULL * 1024 - ((uint64_t)2 << 30));
    assert(lsk_memorystatus_control(13, pid, 1, &excess, 8) == -1 && guest_errno == EINVAL);
    status = NULL;
    /* Freezable state (18/19) and frozen (24) for this process only. */
    assert(lsk_memorystatus_control(19, pid, 0, NULL, 0) == 1);
    assert(lsk_memorystatus_control(18, pid, 0, NULL, 0) == 0);
    assert(lsk_memorystatus_control(19, pid, 0, NULL, 0) == 0);
    assert(lsk_memorystatus_control(18, pid, 1, NULL, 0) == 0);
    assert(lsk_memorystatus_control(19, pid, 0, NULL, 0) == 1);
    assert(lsk_memorystatus_control(24, pid, 0, NULL, 0) == 0);
    assert(lsk_memorystatus_control(24, pid + 1, 0, NULL, 0) == -1 && guest_errno == EPERM);
    /* Privileged and unknown commands fail instead of faking success. */
    assert(lsk_memorystatus_control(1, pid, 0, props, 16) == -1 && guest_errno == EPERM);
    assert(lsk_memorystatus_control(7, pid, 0, props, 16) == -1 && guest_errno == EPERM);
    assert(lsk_memorystatus_control(1000, pid, 0, NULL, 0) == -1 && guest_errno == EINVAL);
    fixtures = 0;
}

static void check_named(const char *key, const void *expected, size_t len) {
    char data[80];
    size_t n = 0;
    assert(!lsk_sysctlbyname(key, strlen(key), NULL, &n, NULL, 0) && n == len);
    assert(!lsk_sysctlbyname(key, strlen(key), data, &n, NULL, 0));
    assert(n == len && !memcmp(data, expected, n));
}

static uint32_t word(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void check_sysctl(void) {
    int oid[] = {1,14,1,getpid()};
    unsigned char proc[649];
    size_t n = 0;
    assert(!lsk_sysctl(oid, 4, NULL, &n, NULL, 0) && n == 648);
    memset(proc, 0xcc, sizeof(proc));
    assert(!lsk_sysctl(oid, 4, proc, &n, NULL, 0) && proc[n] == 0xcc);
    assert(!(word(proc+32) & 0x800) && word(proc+40) == getpid() && word(proc+560) == getppid());
    assert(!memcmp(proc+243, "appstore_bsd_tes", 16) && !proc[259]);
    assert(word(proc+392) == 501 && word(proc+400) == 20 && word(proc+420) == 502 && word(proc+428) == 21);
    assert(word(proc+396) == 503 && word(proc+404) == 22);
    n = 16;
    assert(lsk_sysctl(oid, 4, proc, &n, NULL, 0) == -1 && guest_errno == ENOMEM && n == 0);
    assert(lsk_sysctl(oid, 3, proc, &n, NULL, 0) == -1 && guest_errno == EINVAL);
    assert(lsk_sysctl(oid, 4, NULL, NULL, proc, 1) == -1 && guest_errno == EPERM);
    oid[3] = -1;
    assert(!lsk_sysctl(oid, 4, proc, &n, NULL, 0) && !n);
    check_named("kern.osproductversion", "26.6.2", 7);
    check_named("kern.iossupportversion", "26.6.2", 7);
    check_named("machdep.cpu.brand_string", "Apple A18", 10);
    check_named("hw.cpufamily", &(uint32_t){0x204526d0}, 4);
    char uuid[37];
    n = sizeof(uuid);
    assert(!lsk_sysctlbyname("kern.bootsessionuuid", 0, uuid, &n, NULL, 0));
    assert(n == 37 && uuid[8] == '-' && uuid[36] == 0);
    check_named("kern.bootsessionuuid", uuid, 37);
    assert(!lsk_sysctlbyname("hw.tbfrequency", 0, NULL, &n, NULL, 0) && n == 8);
    assert(lsk_sysctlbyname("hw.cpufamily", 0, (void *)1, &n, NULL, 0) == -1 && guest_errno == EFAULT);
    assert(lsk_sysctlbyname("hw.arm.unknown", 0, NULL, &n, NULL, 0) == -1 && guest_errno == ENOENT);
    fixtures = 1;
    check_named("kern.bootsessionuuid", "00000000-0000-4000-8000-00006553F10C", 37);
    auxv[1] = (1ULL<<1) | (1ULL<<7) | (1ULL<<35);
    auxv[3] = (1ULL<<14) | (1ULL<<51) | (1ULL<<53) | (1ULL<<55);
    check_named("hw.optional.arm64", &(int){1}, 4);
    check_named("hw.optional.neon", &(int){1}, 4);
    check_named("hw.optional.arm.FEAT_CRC32", &(int){1}, 4);
    check_named("hw.optional.armv8_crc32", &(int){1}, 4);
    check_named("hw.optional.arm.FEAT_BF16", &(int){1}, 4);
    check_named("hw.optional.arm.FEAT_FP16", &(int){0}, 4);
    check_named("hw.optional.arm.FEAT_FP8", &(int){0}, 4); /* E5M2 missing */
    check_named("hw.optional.arm.FEAT_F8F32MM", &(int){1}, 4);
    check_named("hw.optional.arm.FEAT_FP8DOT4", &(int){1}, 4);
    /* Libc also reaches keys using NAME2OID followed by a numeric read.
     * Exercise every feature, including the last slots after 64 lookups. */
    for (size_t i = 0; i < sizeof(arm_features)/sizeof(arm_features[0]); i++) {
        char key[64];
        snprintf(key, sizeof(key), "hw.optional.%s", arm_features[i].name);
        int resolve[] = {0, 3}, mib[2], value = -1;
        n = sizeof(mib);
        assert(!lsk_sysctl(resolve, 2, mib, &n, key, strlen(key)) && n == sizeof(mib));
        n = sizeof(value);
        assert(!lsk_sysctl(mib, 2, &value, &n, NULL, 0) && n == 4);
        int bit = arm_features[i].bit;
        assert(value == (bit == -1 || bit == 1 || bit == 7 || bit == 35 || bit == 78 || bit == 117));
    }
    fixtures = 0;
    uint32_t why = 123;
    assert(lsk_proc_can_use_foreground_hw(getpid(), &why) == 1 && !why);
    assert(lsk_proc_can_use_foreground_hw(getpid(), NULL) == 1);
    assert(lsk_proc_can_use_foreground_hw(-1, &why) == -1 && why == 99 && guest_errno == EINVAL);
    assert(lsk_proc_can_use_foreground_hw(getpid()+1, &why) == -1 && guest_errno == ESRCH);
}

static void check_links(void) {
    char dir[] = "build/appstore-bsd-XXXXXX", root[1024];
    assert(mkdtemp(dir) && realpath(dir, root) && !chdir(root));
    assert(!setenv("IOSWINE_SYSROOT", root, 1) && !mkdir("Library",0700));
    int parent = open("Library", O_RDONLY | O_DIRECTORY);
    int fd = openat(parent, "file", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !close(fd));
    assert(!lsk_symlink("/Library/file", "/Library/sym"));
    assert(!lsk_symlinkat("missing", parent, "dangling"));
    char buf[64] = {0};
    assert(lsk_readlink("/Library/sym", buf, 5) == 5 && !strcmp(buf, "/Libr"));
    assert(lsk_readlinkat(parent, "dangling", buf, 7) == 7 && !memcmp(buf, "missing", 7));
    assert(!lsk_link("/Library/sym", "/Library/hard"));
    assert(!lsk_linkat(parent, "sym", -2, "Library/link-to-symlink", 0));
    assert(!lsk_linkat(parent, "sym", parent, "followed", 0x40));
    struct stat orig, sym, st;
    assert(!fstatat(parent,"file",&orig,0) && !fstatat(parent,"sym",&sym,AT_SYMLINK_NOFOLLOW));
    assert(!lstat("Library/hard", &st) && st.st_ino == orig.st_ino);
    assert(!lstat("Library/followed", &st) && st.st_ino == orig.st_ino);
    assert(!lstat("Library/link-to-symlink", &st) && st.st_ino == sym.st_ino);
    assert(lsk_linkat(parent,"sym",parent,"rejected",0x20) == -1 && guest_errno == EINVAL);
    assert(lsk_link("no-such", "no-link") == -1 && guest_errno == ENOENT);
    assert(lsk_symlinkat("a", -1, "b") == -1 && guest_errno == EBADF);
    assert(lsk_symlinkat("a", -100, "b") == -1 && guest_errno == EBADF);
    assert(lsk_symlink("a", "/Library/sym") == -1 && guest_errno == EEXIST);
    assert(lsk_link((void *)1, "no-link") == -1 && guest_errno == EFAULT);
    char too_long[LSK_PATH_MAX + 1];
    memset(too_long, 'x', sizeof(too_long)-1);
    too_long[sizeof(too_long)-1] = 0;
    assert(lsk_symlink(too_long, "b") == -1 && guest_errno == 63);
    assert(!setenv("IOSWINE_SYSROOT", ".", 1));
    assert(!lsk_symlinkat("/Library/file", parent, "/Library/relative-root"));
    assert(!fstatat(parent, "relative-root", &st, 0) && st.st_ino == orig.st_ino);
    assert(lsk_readlinkat(parent, "relative-root", buf, sizeof(buf)) == 13);
    assert(!memcmp(buf, "/Library/file", 13));
    const char *files[] = {"file","sym","hard","followed","link-to-symlink","dangling","relative-root"};
    for (size_t i = 0; i < sizeof(files)/sizeof(files[0]); i++) assert(!unlinkat(parent,files[i],0));
    assert(!close(parent) && !rmdir("Library") && !chdir("..") && !rmdir(root));
}

static void check_sandbox_issue(void) {
    /* Construct the request as seven 64-bit words, independently of the
     * shim's struct. libsandbox returns the buffer at word 4 on success. */
    char out[9];
    memset(out, 0x55, sizeof(out));
    uintptr_t args[] = {(uintptr_t)"com.apple.app-sandbox.read-write", 0,
                        (uintptr_t)"/app/tmp/com.apple.WebKit.Networking", 0, (uintptr_t)out, 0, 0};
    assert(!setenv("TMPDIR", "/app/tmp/", 1));
    assert(!lsk_sandbox_ms("Sandbox", 5, args));
    assert(!strcmp(out, "invalid") && out[8] == 0x55);
    args[2] = (uintptr_t)"/app/tmp/";
    assert(!lsk_mac_syscall("Sandbox", 5, args));
    args[2] = (uintptr_t)"/app/tmp2";
    assert(lsk_mac_syscall("Sandbox", 5, args) == -1 && guest_errno == 45);
    args[2] = (uintptr_t)"/app/tmp/../other";
    assert(lsk_mac_syscall("Sandbox", 5, args) == -1 && guest_errno == 45);
    /* WebKit website data, ContentRuleLists and caches in the app's own
     * container, and anything under TMPDIR. */
    assert(!setenv("HOME", "/app/home", 1));
    args[2] = (uintptr_t)"/app/home/Library/WebKit/com.example/ContentRuleLists";
    assert(!lsk_mac_syscall("Sandbox", 5, args));
    args[2] = (uintptr_t)"/app/tmp/WebKit/downloads/x";
    assert(!lsk_mac_syscall("Sandbox", 5, args));
    args[2] = (uintptr_t)"/app/homex/Library";
    assert(lsk_mac_syscall("Sandbox", 5, args) == -1 && guest_errno == 45);
    args[2] = (uintptr_t)"relative/path";
    assert(lsk_mac_syscall("Sandbox", 5, args) == -1 && guest_errno == 45);
    args[0] = (uintptr_t)"com.apple.app-sandbox.read";
    args[2] = (uintptr_t)"/app/home/..";
    assert(lsk_mac_syscall("Sandbox", 5, args) == -1 && guest_errno == 45);
    args[0] = (uintptr_t)"com.apple.app-sandbox.read-write";
    /* The main bundle (WebKit loadFileURL / assumeReadAccessToBaseURL) is read-only. */
    const char *exe = "/data/ioswine/DuckDuckGo.app/DuckDuckGo";
    assert(sandbox_file_allowed("/data/ioswine/DuckDuckGo.app", 1, exe));
    assert(sandbox_file_allowed("/data/ioswine/DuckDuckGo.app/", 1, exe));
    assert(sandbox_file_allowed("/data/ioswine/DuckDuckGo.app/web/index.html", 1, exe));
    assert(!sandbox_file_allowed("/data/ioswine/DuckDuckGo.app", 0, exe));
    assert(!sandbox_file_allowed("/data/ioswine/DuckDuckGo.appx", 1, exe));
    assert(!sandbox_file_allowed("/data/ioswine/DuckDuckGo.app/../Other.app", 1, exe));
    assert(!sandbox_file_allowed("/data/ioswine", 1, exe));
    assert(!sandbox_file_allowed("/data/ioswine/bin", 1, "/data/ioswine/bin/tool"));
    assert(!sandbox_file_allowed("/data/ioswine/DuckDuckGo.app", 1, NULL));
    assert(!setenv("HOME", "/", 1));
    assert(!sandbox_file_allowed("/etc/passwd", 0, NULL));
    args[0] = (uintptr_t)"com.apple.webkit.extension.mach";
    args[1] = 1;
    args[2] = (uintptr_t)"com.apple.mobilegestalt.xpc";
    out[0] = 0;
    assert(!lsk_sandbox_ms("Sandbox", 5, args) && !strcmp(out, "invalid"));
    args[4] = 1;
    assert(lsk_sandbox_ms("Sandbox", 5, args) == -1 && guest_errno == EFAULT);
    assert(lsk_sandbox_ms("Sandbox", 5, NULL) == -1 && guest_errno == EFAULT);
    args[2] = (uintptr_t)"com.apple.other.xpc";
    args[4] = (uintptr_t)out;
    memset(out, 0x55, sizeof(out));
    assert(lsk_sandbox_ms("Sandbox", 5, args) == -1 && guest_errno == 45 && out[0] == 0x55);
    assert(lsk_sandbox_ms("Sandbox", 6, args) == -1 && guest_errno == 45);
    assert(!lsk_mac_syscall("other", 5, NULL));
}

static void check_ptrace(void) {
    guest_errno = 77;
    assert(lsk_ptrace(31 /* PT_DENY_ATTACH */, 0, NULL, 0) == 0 && guest_errno == 0);
    assert(lsk_ptrace_2(31, 0, NULL, 0) == 0);
    assert(lsk_ptrace(0 /* PT_TRACE_ME */, 0, NULL, 0) == -1 && guest_errno == EPERM);
    assert(lsk_ptrace_2(10 /* PT_ATTACH */, getppid(), NULL, 0) == -1 && guest_errno == EPERM);
}

int main(void) {
    /* Unaligned words, byte tails, and the first differing byte even when
     * a later mismatch in the same word has the opposite sign. */
    unsigned char a[35] = {0}, b[37] = {0};
    for (size_t n = 0; n <= 34; ++n) {
        unsigned char *x = a + sizeof(a) - n, *y = b + sizeof(b) - n;
        assert(!test_memcmp(x, y, n));
        for (size_t i = 0; i < n; ++i) {
            x[i] = 0x80;
            if (i + 1 < n) y[i + 1] = 0xff;
            assert(test_memcmp(x, y, n) == 128 && test_memcmp(y, x, n) == -128);
            x[i] = 0;
            if (i + 1 < n) y[i + 1] = 0;
        }
    }
    check_ptrace();
    check_sandbox_issue();
    check_memory();
    check_sysctl();
    check_links();
    puts("sandbox extension output, available memory, kinfo_proc, named sysctls, foreground HW and link semantics passed");
}
