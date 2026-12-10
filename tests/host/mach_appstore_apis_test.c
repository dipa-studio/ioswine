/* Host unit test for libsystem_kernel/src/mach.c wave-9 App Store APIs:
 *   - _task_get_exception_ports / _task_set_exception_ports / _task_swap_exception_ports
 *   - _task_policy_get / _task_policy_set
 *   - _proc_pid_rusage (RUSAGE_INFO_V0..V6)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
    exit(1); \
} } while (0)

#define EXPECT(expr, want) do { long rc_ = (long)(expr); if (rc_ != (long)(want)) { \
    fprintf(stderr, "%s:%d: %s returned %ld, expected %ld\n", \
            __FILE__, __LINE__, #expr, rc_, (long)(want)); \
    exit(1); \
} } while (0)

/* Minimal syscall shim routed to real host Linux syscalls. */
#define MACH_HOST_TEST 1
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#define FUTEX_PRIVATE_FLAG 128

static long host_mach_sys6(long n, long a, long b, long c, long d, long e, long f) {
    (void)e; (void)f;
    switch (n) {
    case SYS_getpid: return (long)getpid();
    case SYS_getuid: return (long)getuid();
    case SYS_geteuid: return (long)geteuid();
    case SYS_getgid: return (long)getgid();
    case SYS_getegid: return (long)getegid();
    case SYS_openat: {
        int dirfd = (a == -100) ? AT_FDCWD : (int)a;
        int flags = O_RDONLY | ((c & 0x80000) ? O_CLOEXEC : 0);
        int fd = openat(dirfd, (const char *)(uintptr_t)b, flags, (mode_t)d);
        return fd < 0 ? -errno : fd;
    }
    case SYS_read: {
        ssize_t r = read((int)a, (void *)(uintptr_t)b, (size_t)c);
        return r < 0 ? -errno : (long)r;
    }
    case SYS_close: {
        int r = close((int)a);
        return r < 0 ? -errno : 0;
    }
    case SYS_getrusage: {
        struct rusage ru;
        int who = (int)a;
        if (getrusage(who, &ru) != 0) return -errno;
        struct {
            int64_t ut_sec, ut_usec;
            int64_t st_sec, st_usec;
            long rest[14];
        } *out = (void *)(uintptr_t)b;
        out->ut_sec = ru.ru_utime.tv_sec;
        out->ut_usec = ru.ru_utime.tv_usec;
        out->st_sec = ru.ru_stime.tv_sec;
        out->st_usec = ru.ru_stime.tv_usec;
        out->rest[0] = ru.ru_maxrss;
        out->rest[1] = ru.ru_ixrss;
        out->rest[2] = ru.ru_idrss;
        out->rest[3] = ru.ru_isrss;
        out->rest[4] = ru.ru_minflt;
        out->rest[5] = ru.ru_majflt;
        out->rest[6] = ru.ru_nswap;
        out->rest[7] = ru.ru_inblock;
        out->rest[8] = ru.ru_oublock;
        out->rest[9] = ru.ru_msgsnd;
        out->rest[10] = ru.ru_msgrcv;
        out->rest[11] = ru.ru_nsignals;
        out->rest[12] = ru.ru_nvcsw;
        out->rest[13] = ru.ru_nivcsw;
        return 0;
    }
    default:
        return -ENOSYS;
    }
}

#define sys6(n,a,b,c,d,e,f) host_mach_sys6((n),(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
#define sys0(n)             sys6(n,0,0,0,0,0,0)
#define sys1(n,a)           sys6(n,a,0,0,0,0,0)
#define sys2(n,a,b)         sys6(n,a,b,0,0,0,0)
#define sys3(n,a,b,c)       sys6(n,a,b,c,0,0,0)
#define sys4(n,a,b,c,d)     sys6(n,a,b,c,d,0,0)
#define sys5(n,a,b,c,d,e)   sys6(n,a,b,c,d,e,0)

static int g_test_errno;
void set_errno(int err) { g_test_errno = err; }

#include "../../libsystem_kernel/src/mach.c"

/* Mock Mach port refcount table for exception port tests. */
#define MOCK_PORTS 8
static struct {
    uint32_t name;
    int send_refs;
} g_mock_ports[MOCK_PORTS];

static void mock_port_register(uint32_t name, int refs) {
    for (int i = 0; i < MOCK_PORTS; i++) {
        if (g_mock_ports[i].name == 0 || g_mock_ports[i].name == name) {
            g_mock_ports[i].name = name;
            g_mock_ports[i].send_refs = refs;
            return;
        }
    }
    CHECK(0);
}

static int mock_port_refs(uint32_t name) {
    for (int i = 0; i < MOCK_PORTS; i++)
        if (g_mock_ports[i].name == name) return g_mock_ports[i].send_refs;
    return -1;
}

uint32_t *iosw_ref_mach_task_self_;
uintptr_t mach_host_tsd(void) { return 0; }

int ipc_port_mod_refs(uint32_t task, uint32_t name, int right, int delta) {
    CHECK(task == 0x103 && right == MACH_PORT_RIGHT_SEND);
    for (int i = 0; i < MOCK_PORTS; i++) {
        if (g_mock_ports[i].name == name) {
            if (g_mock_ports[i].send_refs <= 0) return KERN_INVALID_NAME;
            g_mock_ports[i].send_refs += delta;
            return KERN_SUCCESS;
        }
    }
    return KERN_INVALID_NAME;
}

int ipc_port_deallocate(uint32_t task, uint32_t name) {
    CHECK(task == 0x103);
    for (int i = 0; i < MOCK_PORTS; i++) {
        if (g_mock_ports[i].name == name) {
            CHECK(g_mock_ports[i].send_refs > 0);
            g_mock_ports[i].send_refs--;
            return KERN_SUCCESS;
        }
    }
    return KERN_INVALID_NAME;
}

static void test_exception_ports(void) {
    uint32_t masks[15], ports[15];
    int behaviors[15], flavors[15];
    uint32_t cnt = 99;

    /* Invalid args */
    EXPECT(lsk_task_get_exception_ports(0, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_get_exception_ports(0x999, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_get_exception_ports(0x103, 0x7ffe, masks, NULL, ports, behaviors, flavors), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_set_exception_ports(0x999, 0x7ffe, 0, 0, 0), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_set_exception_ports(0x103, 0x7ffe, MACH_PORT_DEAD, 1, 6), 17 /* KERN_INVALID_RIGHT */);
    EXPECT(lsk_task_swap_exception_ports(0x999, 0x7ffe, 0, 0, 0, masks, &cnt, ports, behaviors, flavors), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_swap_exception_ports(0x103, 0x7ffe, MACH_PORT_DEAD, 1, 6, masks, &cnt, ports, behaviors, flavors), 17);

    /* Initial empty table */
    EXPECT(lsk_task_get_exception_ports(0x103, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_SUCCESS);
    EXPECT(cnt, 0);

    /* Unknown port fails cleanly without mutating state */
    EXPECT(lsk_task_set_exception_ports(0x103, (1u << 1), 0x7777, 1, 6), KERN_INVALID_NAME);
    EXPECT(lsk_task_get_exception_ports(0x103, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_SUCCESS);
    EXPECT(cnt, 0);

    /* Set p1 on bits 1 & 2, verify coalescing + refcounts */
    mock_port_register(0x501, 1);
    mock_port_register(0x502, 1);
    mock_port_register(0x503, 1);
    EXPECT(lsk_task_set_exception_ports(0x103, (1u << 1) | (1u << 2), 0x501, (int)0x80000001u, 6), KERN_SUCCESS);
    EXPECT(mock_port_refs(0x501), 3); /* 1 caller + 2 slots */

    cnt = 0; /* MIG out param: 0 on input must still succeed */
    EXPECT(lsk_task_get_exception_ports(0x103, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_SUCCESS);
    EXPECT(cnt, 1);
    EXPECT(masks[0], (1u << 1) | (1u << 2));
    EXPECT(ports[0], 0x501);
    EXPECT(behaviors[0], (int)0x80000001u);
    EXPECT(flavors[0], 6);
    EXPECT(mock_port_refs(0x501), 4); /* +1 returned to caller */
    EXPECT(ipc_port_deallocate(0x103, ports[0]), KERN_SUCCESS);
    EXPECT(mock_port_refs(0x501), 3);

    /* Add p2 on bit 3 */
    EXPECT(lsk_task_set_exception_ports(0x103, (1u << 3), 0x502, 2, 7), KERN_SUCCESS);
    EXPECT(lsk_task_get_exception_ports(0x103, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_SUCCESS);
    EXPECT(cnt, 2);
    EXPECT(masks[0], (1u << 1) | (1u << 2));
    EXPECT(ports[0], 0x501);
    EXPECT(masks[1], (1u << 3));
    EXPECT(ports[1], 0x502);
    EXPECT(ipc_port_deallocate(0x103, ports[0]), KERN_SUCCESS);
    EXPECT(ipc_port_deallocate(0x103, ports[1]), KERN_SUCCESS);

    /* Swap bit 1 to p3 */
    EXPECT(lsk_task_swap_exception_ports(0x103, (1u << 1), 0x503, 3, 8, masks, &cnt, ports, behaviors, flavors), KERN_SUCCESS);
    EXPECT(cnt, 1);
    EXPECT(masks[0], (1u << 1));
    EXPECT(ports[0], 0x501);
    EXPECT(behaviors[0], (int)0x80000001u);
    EXPECT(flavors[0], 6);
    EXPECT(ipc_port_deallocate(0x103, ports[0]), KERN_SUCCESS);
    EXPECT(mock_port_refs(0x501), 2); /* 1 caller + slot 2 */
    EXPECT(mock_port_refs(0x503), 2); /* 1 caller + slot 1 */

    /* Clear all with MACH_PORT_NULL and verify refs return to baseline */
    EXPECT(lsk_task_set_exception_ports(0x103, 0x7ffe, MACH_PORT_NULL, 0, 0), KERN_SUCCESS);
    EXPECT(mock_port_refs(0x501), 1);
    EXPECT(mock_port_refs(0x502), 1);
    EXPECT(mock_port_refs(0x503), 1);
    EXPECT(lsk_task_get_exception_ports(0x103, 0x7ffe, masks, &cnt, ports, behaviors, flavors), KERN_SUCCESS);
    EXPECT(cnt, 0);

    puts("test_exception_ports: PASS");
}

static void test_task_policy(void) {
    int32_t buf[16];
    uint32_t cnt;
    int get_def;

    /* Invalid arguments */
    cnt = 16; get_def = 0;
    EXPECT(lsk_task_policy_get(0, 1, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_policy_get(0x999, 1, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_policy_get(0x103, 1, NULL, &cnt, &get_def), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_policy_get(0x103, 1, buf, NULL, &get_def), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_policy_get(0x103, 1, buf, &cnt, NULL), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_policy_get(0x103, 99, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);

    /* TASK_CATEGORY_POLICY (1) */
    cnt = 0; get_def = 0;
    EXPECT(lsk_task_policy_get(0x103, 1, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);
    cnt = 1; get_def = 0; buf[0] = -99;
    EXPECT(lsk_task_policy_get(0x103, 1, buf, &cnt, &get_def), KERN_SUCCESS);
    EXPECT(cnt, 1);
    EXPECT(buf[0], 1); /* TASK_FOREGROUND_APPLICATION */
    EXPECT(get_def, 0);

    cnt = 1; get_def = 1; buf[0] = -99;
    EXPECT(lsk_task_policy_get(0x103, 1, buf, &cnt, &get_def), KERN_SUCCESS);
    EXPECT(buf[0], 0); /* TASK_UNSPECIFIED */
    EXPECT(get_def, 1);

    /* Round-trip set -> get */
    int32_t role = 2; /* TASK_BACKGROUND_APPLICATION */
    EXPECT(lsk_task_policy_set(0x103, 1, &role, 1), KERN_SUCCESS);
    cnt = 1; get_def = 0;
    EXPECT(lsk_task_policy_get(0x103, 1, buf, &cnt, &get_def), KERN_SUCCESS);
    EXPECT(buf[0], 2);
    role = 99;
    EXPECT(lsk_task_policy_set(0x103, 1, &role, 1), KERN_INVALID_ARGUMENT);
    role = 1;
    EXPECT(lsk_task_policy_set(0x103, 1, &role, 1), KERN_SUCCESS);

    /* TASK_SUPPRESSION_POLICY (3) & TASK_POLICY_STATE (4) */
    for (uint32_t fl = 3; fl <= 4; fl++) {
        cnt = 15; get_def = 0;
        EXPECT(lsk_task_policy_get(0x103, fl, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);
        memset(buf, 0xaa, sizeof(buf));
        cnt = 16; get_def = 0;
        EXPECT(lsk_task_policy_get(0x103, fl, buf, &cnt, &get_def), KERN_SUCCESS);
        EXPECT(cnt, 16);
        EXPECT(get_def, 1);
        for (int i = 0; i < 16; i++) EXPECT(buf[i], 0);
    }

    /* TASK_BASE_QOS_POLICY (8) & TASK_OVERRIDE_QOS_POLICY (9) */
    for (uint32_t fl = 8; fl <= 9; fl++) {
        cnt = 1; get_def = 0;
        EXPECT(lsk_task_policy_get(0x103, fl, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);
        buf[0] = 7; buf[1] = 8; cnt = 2; get_def = 0;
        EXPECT(lsk_task_policy_get(0x103, fl, buf, &cnt, &get_def), KERN_SUCCESS);
        EXPECT(cnt, 2);
        EXPECT(buf[0], 0);
        EXPECT(buf[1], 0);
        EXPECT(get_def, 1);
    }

    /* TASK_BASE_LATENCY_QOS_POLICY (10) & TASK_BASE_THROUGHPUT_QOS_POLICY (11) */
    for (uint32_t fl = 10; fl <= 11; fl++) {
        cnt = 0; get_def = 0;
        EXPECT(lsk_task_policy_get(0x103, fl, buf, &cnt, &get_def), KERN_INVALID_ARGUMENT);
        buf[0] = 7; cnt = 1; get_def = 0;
        EXPECT(lsk_task_policy_get(0x103, fl, buf, &cnt, &get_def), KERN_SUCCESS);
        EXPECT(cnt, 1);
        EXPECT(buf[0], 0);
        EXPECT(get_def, 1);
    }

    puts("test_task_policy: PASS");
}

static void test_proc_pid_rusage(void) {
    /* Synthetic Mach-O header with LC_UUID for UUID extraction test */
    struct {
        uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
        uint32_t cmd, cmdsize;
        uint8_t  uuid[16];
    } fake_mh = {
        .magic = 0xfeedfacfu,
        .ncmds = 1,
        .sizeofcmds = 24,
        .cmd = 0x1bu,
        .cmdsize = 24,
        .uuid = {0x01,0x23,0x45,0x67,0x89,0xab,0xcd,0xef,0x10,0x32,0x54,0x76,0x98,0xba,0xdc,0xfe},
    };
    struct iosw_dyld_image_info img = { .load_address = (uint64_t)(uintptr_t)&fake_mh };
    struct iosw_dyld_all_image_infos infos = { .version = 2, .image_count = 1, .images = &img };
    ioswine_task_dyld_infos = &infos;

    /* Error cases */
    g_test_errno = 0;
    EXPECT(lsk_proc_pid_rusage(0, 0, NULL), -1);
    EXPECT(g_test_errno, 14 /* EFAULT */);

    uint8_t raw[512];
    g_test_errno = 0;
    EXPECT(lsk_proc_pid_rusage(0, -1, raw), -1);
    EXPECT(g_test_errno, 22 /* EINVAL */);

    g_test_errno = 0;
    EXPECT(lsk_proc_pid_rusage(0, 7, raw), -1);
    EXPECT(g_test_errno, 22 /* EINVAL */);

    g_test_errno = 0;
    EXPECT(lsk_proc_pid_rusage(getpid() + 123456, 4, raw), -1);
    EXPECT(g_test_errno, 3 /* ESRCH */);

    /* Burn a tiny amount of CPU so getrusage user time is exercised */
    volatile uint64_t spin = 0;
    for (uint64_t i = 0; i < 2000000; i++) spin += i;
    (void)spin;

    /* Exact flavor sizes + canary guard bytes */
    static const size_t k_sizes[7] = { 96, 144, 160, 232, 296, 304, 464 };
    int pids[2] = { 0, getpid() };
    for (int p = 0; p < 2; p++) {
        for (int fl = 0; fl <= 6; fl++) {
            memset(raw, 0x5a, sizeof(raw));
            EXPECT(lsk_proc_pid_rusage(pids[p], fl, raw), 0);
            /* Verify no overwrite past k_sizes[fl] */
            for (size_t i = k_sizes[fl]; i < sizeof(raw); i++)
                CHECK(raw[i] == 0x5a);
            struct darwin_rusage_info_v6 ri;
            memset(&ri, 0, sizeof(ri));
            memcpy(&ri, raw, k_sizes[fl]);
            CHECK(memcmp(ri.ri_uuid, fake_mh.uuid, 16) == 0);
            CHECK(ri.ri_resident_size > 0);
            CHECK(ri.ri_phys_footprint > 0);
            if (fl >= 4) {
                CHECK(ri.ri_lifetime_max_phys_footprint >= ri.ri_phys_footprint);
                CHECK(ri.ri_interval_max_phys_footprint == ri.ri_phys_footprint);
            }
        }
    }

    ioswine_task_dyld_infos = NULL;
    puts("test_proc_pid_rusage: PASS");
}

static void test_task_info_usage(void) {
    uint32_t buf[128];
    uint32_t cnt;
    volatile uint64_t spin = 0;
    for (uint64_t i = 0; i < 3000000; i++) spin += i;
    (void)spin;

    /* TASK_DYLD_INFO (Crashpad/KSCrash): address, full v17 size, format 64. */
    static struct iosw_dyld_all_image_infos v17 = { .version = 17 };
    ioswine_task_dyld_infos = &v17;
    cnt = 5;
    EXPECT(lsk_task_info(0x103, 17, buf, &cnt), KERN_SUCCESS);
    uint64_t dyld_addr, dyld_size;
    memcpy(&dyld_addr, buf, 8);
    memcpy(&dyld_size, buf + 2, 8);
    EXPECT(cnt, 5u);
    EXPECT(dyld_addr == (uintptr_t)&v17 && dyld_size == 352 && buf[4] == 1, 1);
    ioswine_task_dyld_infos = NULL;

    /* Crashpad WriteProcessInfo: MACH_TASK_BASIC_INFO and TASK_THREAD_TIMES_INFO. */
    cnt = 12;
    EXPECT(lsk_task_info(0x103, 20, buf, &cnt), KERN_SUCCESS);
    cnt = 4;
    EXPECT(lsk_task_info(0x103, 3, buf, &cnt), KERN_SUCCESS);

    /* TASK_VM_INFO: full count -> REV7 (93 words), phys_footprint and limit set. */
    memset(buf, 0x5a, sizeof(buf));
    cnt = 93;
    EXPECT(lsk_task_info(0x103, 22, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 93);
    for (unsigned i = 93; i < 128; i++) CHECK(buf[i] == 0x5a5a5a5au);
    uint64_t virt, res, peak, foot, internal, external, limit;
    memcpy(&virt, buf + 0, 8);
    memcpy(&res, buf + 4, 8);
    memcpy(&peak, buf + 6, 8);
    memcpy(&internal, buf + 12, 8);
    memcpy(&external, buf + 16, 8);
    memcpy(&foot, buf + 36, 8);
    memcpy(&limit, buf + 84, 8);
    CHECK(buf[3] == 16384);
    CHECK(virt >= res && res > 0);
    CHECK(foot > 0 && foot <= res);
    CHECK(internal == foot && internal + external == res);
    CHECK(peak >= res);
    CHECK(limit > 0 && limit <= (uint64_t)2 << 30 && limit + res <= ((uint64_t)2 << 30) + 4096);

    /* Older SDK counts: REV1 (38) has phys_footprint, REV0 (36) does not. */
    memset(buf, 0x5a, sizeof(buf));
    cnt = 40;
    EXPECT(lsk_task_info(0x103, 22, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 38);
    CHECK(buf[38] == 0x5a5a5a5au);
    memcpy(&foot, buf + 36, 8);
    CHECK(foot > 0);
    memset(buf, 0x5a, sizeof(buf));
    cnt = 36;
    EXPECT(lsk_task_info(0x103, 23, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 36);
    CHECK(buf[36] == 0x5a5a5a5au);
    cnt = 35;
    EXPECT(lsk_task_info(0x103, 22, buf, &cnt), KERN_INVALID_ARGUMENT);

    /* MACH_TASK_BASIC_INFO (12 words). */
    memset(buf, 0x5a, sizeof(buf));
    cnt = 12;
    EXPECT(lsk_task_info(0x103, 20, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 12);
    CHECK(buf[12] == 0x5a5a5a5au);
    memcpy(&res, buf + 2, 8);
    memcpy(&peak, buf + 4, 8);
    CHECK(res > 0 && peak >= res);
    CHECK(buf[6] + buf[8] > 0 || buf[7] + buf[9] > 0); /* user+system time */
    CHECK(buf[10] == 1 && buf[11] == 0);
    cnt = 11;
    EXPECT(lsk_task_info(0x103, 20, buf, &cnt), KERN_INVALID_ARGUMENT);

    /* TASK_BASIC_INFO_64 (5 and arm64's 18, 10 words) and _32 (8 words). */
    for (int fl = 5; fl <= 18; fl += 13) {
        memset(buf, 0x5a, sizeof(buf));
        cnt = 10;
        EXPECT(lsk_task_info(0x103, fl, buf, &cnt), KERN_SUCCESS);
        EXPECT(cnt, 10);
        CHECK(buf[10] == 0x5a5a5a5au);
        CHECK(buf[0] == 0);
        memcpy(&res, buf + 3, 8);
        CHECK(res > 0);
        CHECK(buf[9] == 1);
    }
    memset(buf, 0x5a, sizeof(buf));
    cnt = 8;
    EXPECT(lsk_task_info(0x103, 4, buf, &cnt), KERN_SUCCESS);
    CHECK(buf[2] > 0 && buf[7] == 1 && buf[8] == 0x5a5a5a5au);

    /* TASK_THREAD_TIMES_INFO, TASK_ABSOLUTETIME_INFO, TASK_POWER_INFO. */
    cnt = 4;
    EXPECT(lsk_task_info(0x103, 3, buf, &cnt), KERN_SUCCESS);
    CHECK(buf[1] < 1000000 && buf[3] < 1000000);
    cnt = 8;
    EXPECT(lsk_task_info(0x103, 1, buf, &cnt), KERN_SUCCESS);
    uint64_t tu, tu2;
    memcpy(&tu, buf, 8);
    memcpy(&tu2, buf + 4, 8);
    CHECK(tu == tu2);
    cnt = 12;
    EXPECT(lsk_task_info(0x103, 21, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 12);

    /* TASK_POWER_INFO_V2: 26 words on arm64, 22 for the old count. */
    memset(buf, 0x5a, sizeof(buf));
    cnt = 40;
    EXPECT(lsk_task_info(0x103, 26, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 26);
    CHECK(buf[26] == 0x5a5a5a5au);
    uint64_t pu, ps, ptime, switches;
    memcpy(&pu, buf, 8);
    memcpy(&ps, buf + 2, 8);
    memcpy(&ptime, buf + 22, 8);
    memcpy(&switches, buf + 24, 8);
    CHECK(pu + ps > 0 && ptime == pu + ps && switches == 0);
    for (unsigned i = 4; i < 22; i++) CHECK(buf[i] == 0);
    memset(buf, 0x5a, sizeof(buf));
    cnt = 22;
    EXPECT(lsk_task_info(0x103, 26, buf, &cnt), KERN_SUCCESS);
    EXPECT(cnt, 22);
    CHECK(buf[22] == 0x5a5a5a5au);
    cnt = 21;
    EXPECT(lsk_task_info(0x103, 26, buf, &cnt), KERN_INVALID_ARGUMENT);

    /* Another task or a NULL count is still rejected. */
    cnt = 93;
    EXPECT(lsk_task_info(0x999, 22, buf, &cnt), KERN_INVALID_ARGUMENT);
    EXPECT(lsk_task_info(0x103, 22, buf, NULL), KERN_INVALID_ARGUMENT);
    puts("test_task_info_usage: PASS");
}

int main(void) {
    test_exception_ports();
    test_task_policy();
    test_proc_pid_rusage();
    test_task_info_usage();
    puts("mach_appstore_apis_test: ALL PASS");
    return 0;
}
