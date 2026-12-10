#ifndef MACH_HOST_TEST /* The host harness supplies the raw syscall interface. */
#include "linux.h"
#include "errno.h"
#else
extern void set_errno(int err);
#endif
#include "ipc.h"
#include "lsk_klock.h"
#include "gap_log.h"
#include "hangwd.h"
#include "thread_suspend.h"
#ifndef MACH_INSPECTION_HOST_TEST
#include "../../loader/image_infos.h"
#endif
#include <stdint.h>
#include <stddef.h>

extern uint32_t *iosw_ref_mach_task_self_;
extern uint32_t *iosw_ref_bootstrap_port;
extern int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("_mach_vm_allocate");
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");

/* mach_task_self */
uint32_t lsk_mach_task_self(void) __asm__("_mach_task_self");
uint32_t lsk_mach_task_self(void) {
    return iosw_ref_mach_task_self_ ? *iosw_ref_mach_task_self_ : 0x103;
}

uint32_t lsk_task_self_trap(void) __asm__("_task_self_trap");
uint32_t lsk_task_self_trap(void) {
    return 0x103;
}

/* [gap] kind=syscall name=mach.<call> detail=flavor:<n>; returns kr. */
static int mach_gap_flavor(const char *call, int64_t flavor, int kr) {
    char detail[32];
    iosw_gap("syscall", call, iosw_gap_snum(detail, sizeof(detail), "flavor:", flavor), 0);
    return kr;
}

int lsk_mach_task_is_self(uint32_t task) __asm__("_mach_task_is_self");
int lsk_mach_task_is_self(uint32_t task) {
    uint32_t self = iosw_ref_mach_task_self_ ? *iosw_ref_mach_task_self_ : 0x103;
    return (task == self || task == 0x103);
}

/* Linux signals do not implement Mach hardened exception delivery or its
 * signed-PC checks. JSC uses this return value to decide whether threads
 * can adopt the handler; never acknowledge a registration we cannot deliver. */
int lsk_task_register_hardened_exception_handler(uint32_t task, uint32_t key, uint32_t mask,
        int behavior, int flavor, uint32_t port) __asm__("_task_register_hardened_exception_handler");
int lsk_task_register_hardened_exception_handler(uint32_t task, uint32_t key, uint32_t mask,
        int behavior, int flavor, uint32_t port) {
    (void)task; (void)key; (void)mask; (void)behavior; (void)flavor; (void)port;
    iosw_gap("syscall", "mach.task_register_hardened_exception_handler", NULL, IOSW_GAP_CALLER());
    return KERN_NOT_SUPPORTED;
}

int lsk_thread_adopt_exception_handler(uint32_t thread, uint32_t port, uint32_t mask,
        int behavior, int flavor) __asm__("_thread_adopt_exception_handler");
int lsk_thread_adopt_exception_handler(uint32_t thread, uint32_t port, uint32_t mask,
        int behavior, int flavor) {
    (void)thread; (void)port; (void)mask; (void)behavior; (void)flavor;
    iosw_gap("syscall", "mach.thread_adopt_exception_handler", NULL, IOSW_GAP_CALLER());
    return KERN_NOT_SUPPORTED;
}

int lsk_task_threads(uint32_t task, uint32_t **list, uint32_t *count) {
    if (!task || !lsk_mach_task_is_self(task) || !list || !count) return KERN_INVALID_ARGUMENT;
    *list = NULL;
    *count = 0;
    struct lsk_thread_name names[LSK_MAX_THREAD_RECS];
    uint32_t n;
    int kr = lsk_thread_names(names, &n);
    if (kr || !n) return kr;
    uint64_t address = 0, bytes = n * sizeof(uint32_t);
    kr = mach_vm_allocate(task, &address, bytes, 1 /* VM_FLAGS_ANYWHERE */);
    if (kr) return kr;
    uint32_t *ports = (uint32_t *)(uintptr_t)address;
    uint32_t held = 0;
    for (; held < n; held++) {
        kr = ipc_port_mod_refs(task, names[held].port, MACH_PORT_RIGHT_SEND, 1);
        if (kr) break;
        ports[held] = names[held].port;
    }
    if (!kr && !lsk_thread_names_valid(names, n)) kr = KERN_INVALID_NAME;
    if (kr) {
        while (held) ipc_port_deallocate(task, ports[--held]);
        mach_vm_deallocate(task, address, bytes);
        return kr;
    }
    *list = ports;
    *count = n;
    return KERN_SUCCESS;
}

/* task_create_identity_token: WebCore::ProcessIdentity takes a token for its
 * own task. The token is a fresh port (receive + one send right) that names
 * this task; foreign tasks are rejected. */
#define LSK_ID_TOKENS 32
static uint32_t g_id_tokens[LSK_ID_TOKENS];
static int g_id_token_lock;

int lsk_task_create_identity_token(uint32_t task, uint32_t *token) __asm__("_task_create_identity_token");
int lsk_task_create_identity_token(uint32_t task, uint32_t *token) {
    if (!token) return KERN_INVALID_ARGUMENT;
    *token = MACH_PORT_NULL;
    if (!task || !lsk_mach_task_is_self(task)) return KERN_INVALID_ARGUMENT;
    mach_port_options_t opts = { .flags = MPO_INSERT_SEND_RIGHT };
    uint32_t name = MACH_PORT_NULL;
    int kr = ipc_port_construct(ipc_task_self(), &opts, 0, &name);
    if (kr) return kr;
    lsk_kenter();
    while (__atomic_exchange_n(&g_id_token_lock, 1, __ATOMIC_ACQUIRE)) {}
    int i = 0;
    while (i < LSK_ID_TOKENS && g_id_tokens[i] && ipc_port_has_receive_right(g_id_tokens[i])) i++;
    if (i < LSK_ID_TOKENS) g_id_tokens[i] = name;
    __atomic_store_n(&g_id_token_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
    if (i == LSK_ID_TOKENS) {
        ipc_port_destroy(ipc_task_self(), name);
        return KERN_RESOURCE_SHORTAGE;
    }
    *token = name;
    return KERN_SUCCESS;
}

/* task_identity_token_get_task_port(token, flavor, &port): our tokens only
 * ever name this task, so return a new send reference to the task self port. */
int lsk_task_identity_token_get_task_port(uint32_t token, int flavor, uint32_t *port) __asm__("_task_identity_token_get_task_port");
int lsk_task_identity_token_get_task_port(uint32_t token, int flavor, uint32_t *port) {
    if (!port) return KERN_INVALID_ARGUMENT;
    *port = MACH_PORT_NULL;
    if (flavor < 0 || flavor > 3 /* TASK_FLAVOR_NAME */ || !token) return KERN_INVALID_ARGUMENT;
    int found = 0;
    lsk_kenter();
    while (__atomic_exchange_n(&g_id_token_lock, 1, __ATOMIC_ACQUIRE)) {}
    for (int i = 0; i < LSK_ID_TOKENS; i++)
        if (g_id_tokens[i] == token) found = ipc_port_has_receive_right(token);
    __atomic_store_n(&g_id_token_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
    if (!found) return KERN_INVALID_ARGUMENT;
    uint32_t self = lsk_mach_task_self();
    int kr = ipc_port_mod_refs(self, self, MACH_PORT_RIGHT_SEND, 1);
    if (kr) return kr;
    *port = self;
    return KERN_SUCCESS;
}

/* mach_host_self */
uint32_t lsk_mach_host_self(void) __asm__("_mach_host_self");
uint32_t lsk_mach_host_self(void) {
    return 0x104;
}

#ifndef MACH_INSPECTION_HOST_TEST /* standalone registry/VM host test */
int lsk_krpc_mach_task_is_self(uint32_t task, int *is_self) __asm__("__kernelrpc_mach_task_is_self");
int lsk_krpc_mach_task_is_self(uint32_t task, int *is_self) {
    if (is_self) *is_self = lsk_mach_task_is_self(task);
    return KERN_SUCCESS;
}

int lsk_task_restartable_ranges_register(uint32_t task, void *ranges, uint32_t count) __asm__("_task_restartable_ranges_register");
int lsk_task_restartable_ranges_register(uint32_t task, void *ranges, uint32_t count) {
    (void)task; (void)ranges; (void)count;
    return KERN_SUCCESS;
}

int lsk_task_restartable_ranges_synchronize(uint32_t task) __asm__("_task_restartable_ranges_synchronize");
int lsk_task_restartable_ranges_synchronize(uint32_t task) {
    (void)task;
    return KERN_SUCCESS;
}

static inline uintptr_t mach_tsd(void) {
#ifdef MACH_HOST_TEST
    extern uintptr_t mach_host_tsd(void);
    return mach_host_tsd();
#else
    uintptr_t tsd;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    return tsd;
#endif
}

uint32_t lsk_mach_thread_self(void) __asm__("_mach_thread_self");
uint32_t lsk_mach_thread_self(void) {
    uintptr_t tsd = mach_tsd();
    if (tsd) {
        uint32_t port = *(uint32_t *)(tsd + 24); /* TSD[3] */
        if (port != 0 && port != MACH_PORT_DEAD) return port;
    }
    return 0x303;
}

uint32_t lsk_thread_self_trap(void) __asm__("_thread_self_trap");
uint32_t lsk_thread_self_trap(void) {
    return lsk_mach_thread_self();
}

uint32_t lsk_host_self_trap(void) __asm__("_host_self_trap");
uint32_t lsk_host_self_trap(void) {
    return 0x104;
}

/* mach_reply_port */
uint32_t lsk_mach_reply_port(void) __asm__("_mach_reply_port");
uint32_t lsk_mach_reply_port(void) {
    return ipc_mach_reply_port();
}

/* thread_get_special_reply_port */
uint32_t lsk_thread_get_special_reply_port(void) __asm__("_thread_get_special_reply_port");
uint32_t lsk_thread_get_special_reply_port(void) {
    uintptr_t tsd = mach_tsd();
    uintptr_t *cache = tsd ? (uintptr_t *)(tsd + 64) : NULL; /* TSD[8] */
    if (cache && *cache && *cache != MACH_PORT_DEAD && ipc_port_has_receive_right((uint32_t)*cache))
        return (uint32_t)*cache;
    uint32_t port = ipc_mach_special_reply_port();
    if (port && ipc_port_insert_right(lsk_mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND)) {
        ipc_port_destroy(lsk_mach_task_self(), port);
        port = MACH_PORT_NULL;
    }
    if (cache) *cache = port;
    return port;
}

/* mig_get_special_reply_port */
uint32_t lsk_mig_get_special_reply_port(void) __asm__("_mig_get_special_reply_port");
uint32_t lsk_mig_get_special_reply_port(void) {
    return lsk_thread_get_special_reply_port();
}

/* mig_get_reply_port */
uint32_t lsk_mig_get_reply_port(void) __asm__("_mig_get_reply_port");
uint32_t lsk_mig_get_reply_port(void) {
    uintptr_t tsd = mach_tsd();
    if (tsd) {
        uintptr_t *p = (uintptr_t *)(tsd + 16); /* TSD[2] */
        if (*p != 0 && *p != MACH_PORT_DEAD && ipc_port_has_receive_right(*p)) return *p;
        *p = ipc_mach_reply_port();
        return *p;
    }
    return ipc_mach_reply_port();
}

/* mig_dealloc_reply_port */
void lsk_mig_dealloc_reply_port(uint32_t port) __asm__("_mig_dealloc_reply_port");
void lsk_mig_dealloc_reply_port(uint32_t port) {
    uintptr_t tsd = mach_tsd();
    if (tsd) {
        uintptr_t *p = (uintptr_t *)(tsd + 16); /* TSD[2] */
        if (*p != 0 && *p != MACH_PORT_DEAD) {
            uint32_t cached = *p;
            *p = 0;
            ipc_port_mod_refs(lsk_mach_task_self(), cached, MACH_PORT_RIGHT_RECEIVE, -1);
            if (port != cached && port != 0 && port != MACH_PORT_DEAD)
                ipc_port_deallocate(lsk_mach_task_self(), port);
        }
        return;
    }
    if (port != 0 && port != MACH_PORT_DEAD) {
        ipc_port_destroy(lsk_mach_task_self(), port);
    }
}

/* mig_put_reply_port */
void lsk_mig_put_reply_port(uint32_t port) __asm__("_mig_put_reply_port");
void lsk_mig_put_reply_port(uint32_t port) {
    (void)port;
}

int lsk_thread_destruct_special_reply_port(uint32_t port, int rights) __asm__("_thread_destruct_special_reply_port");
int lsk_thread_destruct_special_reply_port(uint32_t port, int rights) {
    switch (rights) {
    case 0: /* ALL: 23G90 libsyscall calls mach_port_destruct(port, -1, 0). */
        return ipc_port_destruct(lsk_mach_task_self(), port, -1, 0);
    case 1: /* RECEIVE_ONLY */
        return ipc_port_destruct(lsk_mach_task_self(), port, 0, 0);
    case 2: /* SEND_ONLY */
        return ipc_port_deallocate(lsk_mach_task_self(), port);
    default:
        return KERN_INVALID_ARGUMENT;
    }
}

/* mig_dealloc_special_reply_port */
void lsk_mig_dealloc_special_reply_port(uint32_t port) __asm__("_mig_dealloc_special_reply_port");
void lsk_mig_dealloc_special_reply_port(uint32_t port) {
    uintptr_t tsd = mach_tsd();
    if (tsd) {
        uintptr_t *p = (uintptr_t *)(tsd + 64); /* TSD[8] */
        if (*p != 0 && *p != MACH_PORT_DEAD) {
            uint32_t cached = *p;
            *p = 0;
            lsk_thread_destruct_special_reply_port(cached, 0);
            if (port != cached && port != 0 && port != MACH_PORT_DEAD)
                ipc_port_deallocate(lsk_mach_task_self(), port);
        }
        return;
    }
    if (port != 0 && port != MACH_PORT_DEAD) {
        lsk_thread_destruct_special_reply_port(port, 0);
    }
}

/* host_info */
#pragma pack(push, 4) /* mach/host_info.h: integer_t-aligned MIG output */
struct host_basic_info {
    int32_t  max_cpus;
    int32_t  avail_cpus;
    uint32_t memory_size;
    int32_t  cpu_type;
    int32_t  cpu_subtype;
    int32_t  cpu_threadtype;
    int32_t  physical_cpu;
    int32_t  physical_cpu_max;
    int32_t  logical_cpu;
    int32_t  logical_cpu_max;
    uint64_t max_mem;
};
#pragma pack(pop)
_Static_assert(sizeof(struct host_basic_info) == 48, "HOST_BASIC_INFO_COUNT is 12 words");

struct host_priority_info {
    int32_t kernel_priority;
    int32_t system_priority;
    int32_t server_priority;
    int32_t user_priority;
    int32_t depress_priority;
    int32_t idle_priority;
    int32_t minimum_priority;
    int32_t maximum_priority;
};

int lsk_host_info(uint32_t host, int flavor, void *info, uint32_t *cnt) __asm__("_host_info");
int lsk_host_info(uint32_t host, int flavor, void *info, uint32_t *cnt) {
    (void)host;
    if (!cnt) return KERN_INVALID_ARGUMENT;
    if (flavor == 7 || flavor == 8) { /* HOST_SEMAPHORE_TRAPS / HOST_MACH_MSG_TRAP */
        *cnt = 0;
        return KERN_SUCCESS;
    }
    if (!info) return KERN_INVALID_ARGUMENT;
    if (flavor == 1) { /* HOST_BASIC_INFO */
        if (*cnt < 5) return KERN_FAILURE;
        struct host_basic_info *b = (struct host_basic_info *)info;
        b->max_cpus = 8;
        b->avail_cpus = 8;
        b->memory_size = 2U * 1024 * 1024 * 1024; /* legacy 2 GiB cap */
        b->cpu_type = 0x0100000c; /* CPU_TYPE_ARM64 */
        b->cpu_subtype = 2;       /* CPU_SUBTYPE_ARM64E */
        if (*cnt < 12) {
            *cnt = 5; /* HOST_BASIC_INFO_OLD_COUNT */
            return KERN_SUCCESS;
        }
        b->cpu_threadtype = 1;
        b->physical_cpu = 8;
        b->physical_cpu_max = 8;
        b->logical_cpu = 8;
        b->logical_cpu_max = 8;
        b->max_mem = 8ULL * 1024 * 1024 * 1024;
        *cnt = 12;
        return KERN_SUCCESS;
    }
    if (flavor == 5) { /* HOST_PRIORITY_INFO */
        if (*cnt < 8) return KERN_FAILURE;
        struct host_priority_info *p = (struct host_priority_info *)info;
        p->kernel_priority = 80;
        p->system_priority = 80;
        p->server_priority = 32;
        p->user_priority = 31;
        p->depress_priority = 0;
        p->idle_priority = 0;
        p->minimum_priority = 0;
        p->maximum_priority = 63;
        *cnt = 8;
        return KERN_SUCCESS;
    }
    return mach_gap_flavor("mach.host_info", flavor, KERN_INVALID_ARGUMENT);
}

#endif

/* host_statistics / host_statistics64 */
#pragma pack(push, 4)
struct darwin_vm_statistics {
    uint32_t free_count;
    uint32_t active_count;
    uint32_t inactive_count;
    uint32_t wire_count;
    uint32_t zero_fill_count;
    uint32_t reactivations;
    uint32_t pageins;
    uint32_t pageouts;
    uint32_t faults;
    uint32_t cow_faults;
    uint32_t lookups;
    uint32_t hits;
    uint32_t purgeable_count;
    uint32_t purges;
    uint32_t speculative_count;
};
struct darwin_vm_statistics64 {
    uint32_t free_count;
    uint32_t active_count;
    uint32_t inactive_count;
    uint32_t wire_count;
    uint64_t zero_fill_count;
    uint64_t reactivations;
    uint64_t pageins;
    uint64_t pageouts;
    uint64_t faults;
    uint64_t cow_faults;
    uint64_t lookups;
    uint64_t hits;
    uint64_t purges;
    uint32_t purgeable_count;
    uint32_t speculative_count;
    uint64_t decompressions;
    uint64_t compressions;
    uint64_t swapins;
    uint64_t swapouts;
    uint32_t compressor_page_count;
    uint32_t throttled_count;
    uint32_t external_page_count;
    uint32_t internal_page_count;
    uint64_t total_uncompressed_pages_in_compressor;
    uint64_t swapped_count;
};
#pragma pack(pop)
_Static_assert(sizeof(struct darwin_vm_statistics) == 15 * 4, "HOST_VM_INFO_COUNT is 15 words");
_Static_assert(offsetof(struct darwin_vm_statistics64, decompressions) == 24 * 4, "VM_INFO64 rev0");
_Static_assert(offsetof(struct darwin_vm_statistics64, swapped_count) == 38 * 4, "VM_INFO64 rev1");
_Static_assert(sizeof(struct darwin_vm_statistics64) == 40 * 4, "VM_INFO64 rev2");

struct linux_sysinfo {
    long uptime;
    unsigned long loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    unsigned short procs, pad;
    unsigned long totalhigh, freehigh;
    unsigned int mem_unit;
};

static int mach_sysinfo(struct linux_sysinfo *si) {
#ifdef SYS_sysinfo
    return sys1(SYS_sysinfo, (long)si) == 0;
#else
    (void)si;
    return 0;
#endif
}

static long mach_read_proc(const char *path, char *buf, size_t capacity) {
    long fd = sys4(SYS_openat, -100, path, 0x80000 /* O_CLOEXEC */, 0);
    if (fd < 0) return fd;
    long n;
    do { n = sys3(SYS_read, fd, buf, capacity - 1); } while (n == -4 /* EINTR */);
    sys1(SYS_close, fd);
    if (n >= 0) buf[n] = 0;
    return n;
}

/* /proc/self/statm: size resident shared (pages). The footprint is the
 * resident memory not backed by a shared file mapping (the cache, fonts),
 * the closest Linux analogue of the XNU phys_footprint ledger. Returns 0
 * when the file is unreadable; outputs are untouched then. */
static int mach_read_statm(uint64_t *virt, uint64_t *resident, uint64_t *footprint) {
    char buf[128];
    long n = mach_read_proc("/proc/self/statm", buf, sizeof(buf));
    if (n <= 0) return 0;
    uint64_t vals[3] = {0, 0, 0};
    const char *p = buf;
    unsigned i = 0;
    for (; i < 3; i++) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') break;
        while (*p >= '0' && *p <= '9') vals[i] = vals[i] * 10ULL + (uint64_t)(*p++ - '0');
    }
    if (i < 2) return 0;
    uint64_t res = vals[1] * 4096ULL;
    uint64_t shr = (i >= 3) ? vals[2] * 4096ULL : 0ULL;
    if (virt) *virt = vals[0] * 4096ULL;
    if (resident) *resident = res;
    if (footprint) *footprint = (res > shr) ? (res - shr) : res;
    return 1;
}

/* Linux reports KiB. Only use complete lines, and report unsupported Darwin
 * lifetime counters as zero. Unevictable is the Linux analogue of wired. */
static int mach_query_mem_pages(struct darwin_vm_statistics64 *st) {
    char buf[2048];
    static const char *const keys[] = {"MemFree:", "Active:", "Inactive:", "Unevictable:",
        "Active(file):", "Inactive(file):", "Active(anon):", "Inactive(anon):"};
    uint64_t kb[8] = {0};
    unsigned found = 0;
    if (mach_read_proc("/proc/meminfo", buf, sizeof(buf)) > 0) {
        for (const char *line = buf; *line;) {
            const char *end = line;
            while (*end && *end != '\n') end++;
            if (!*end) break;
            for (unsigned i = 0; i < 8; i++) {
                const char *key = keys[i], *p = line;
                while (*key && *key == *p) { key++; p++; }
                if (*key) continue;
                while (*p == ' ') p++;
                while (*p >= '0' && *p <= '9') kb[i] = 10 * kb[i] + (*p++ - '0');
                found |= 1u << i;
                break;
            }
            line = end + 1;
        }
    }
    if (!(found & 1)) {
        struct linux_sysinfo si = {0};
        if (!mach_sysinfo(&si)) return KERN_FAILURE;
        st->free_count = (si.freeram * (uint64_t)si.mem_unit) / 16384;
        return KERN_SUCCESS;
    }
    st->free_count = kb[0] / 16;
    st->active_count = kb[1] / 16;
    st->inactive_count = kb[2] / 16;
    st->wire_count = kb[3] / 16;
    st->external_page_count = (kb[4] + kb[5]) / 16;
    st->internal_page_count = (kb[6] + kb[7]) / 16;
    return KERN_SUCCESS;
}

/* /proc/stat's aggregate cpu line is in USER_HZ. Darwin reports four
 * wrapping natural_t counters in user, system, idle, nice order. */
static int mach_cpu_ticks(uint32_t ticks[4]) {
    char buf[256];
    long n = mach_read_proc("/proc/stat", buf, sizeof(buf));
    if (n < 5 || buf[0] != 'c' || buf[1] != 'p' || buf[2] != 'u' || buf[3] != ' ') return KERN_FAILURE;
    uint32_t fields[8] = {0};
    const char *p = buf + 3;
    unsigned i = 0;
    for (; i < 8; i++) {
        while (*p == ' ') p++;
        if (*p < '0' || *p > '9') break;
        do { fields[i] = fields[i] * 10u + (uint32_t)(*p++ - '0'); } while (*p >= '0' && *p <= '9');
    }
    if (i < 4) return KERN_FAILURE;
    ticks[0] = fields[0];
    ticks[1] = fields[2] + fields[5] + fields[6];
    ticks[2] = fields[3] + fields[4];
    ticks[3] = fields[1];
    return KERN_SUCCESS;
}

int lsk_host_statistics(uint32_t host, int flavor, void *info, uint32_t *cnt) __asm__("_host_statistics");
int lsk_host_statistics(uint32_t host, int flavor, void *info, uint32_t *cnt) {
    if (host != lsk_mach_host_self()) return KERN_INVALID_HOST;
    if (!info || !cnt) return KERN_INVALID_ARGUMENT;
    if (flavor == 1) { /* HOST_LOAD_INFO */
        if (*cnt < 6) return KERN_FAILURE;
        uint32_t *w = (uint32_t *)info;
        struct linux_sysinfo si = {0};
        if (!mach_sysinfo(&si)) return KERN_FAILURE;
        for (int i = 0; i < 3; i++) {
            w[i] = (uint32_t)((si.loads[i] * 1000ULL) >> 16);
            w[i + 3] = 0; /* Linux has no historical Mach factor. */
        }
        *cnt = 6;
        return KERN_SUCCESS;
    }
    if (flavor == 2) { /* HOST_VM_INFO */
        if (*cnt < 12) return KERN_FAILURE;
        struct darwin_vm_statistics64 mem = {0};
        int kr = mach_query_mem_pages(&mem);
        if (kr) return kr;
        struct darwin_vm_statistics st = {.free_count = mem.free_count, .active_count = mem.active_count,
            .inactive_count = mem.inactive_count, .wire_count = mem.wire_count};
        uint32_t words = *cnt >= 15 ? 15 : *cnt >= 14 ? 14 : 12;
        uint8_t *dst = (uint8_t *)info;
        const uint8_t *src = (const uint8_t *)&st;
        for (uint32_t i = 0; i < words * 4; i++) dst[i] = src[i];
        *cnt = words;
        return KERN_SUCCESS;
    }
    if (flavor == 3) { /* HOST_CPU_LOAD_INFO */
        if (*cnt < 4) return KERN_FAILURE;
        int kr = mach_cpu_ticks(info);
        if (kr) return kr;
        *cnt = 4;
        return KERN_SUCCESS;
    }
    return mach_gap_flavor("mach.host_statistics", flavor, KERN_INVALID_ARGUMENT);
}

int lsk_host_statistics64(uint32_t host, int flavor, void *info, uint32_t *cnt) __asm__("_host_statistics64");
int lsk_host_statistics64(uint32_t host, int flavor, void *info, uint32_t *cnt) {
    if (flavor != 4) /* HOST_VM_INFO64 */
        return lsk_host_statistics(host, flavor, info, cnt);
    if (host != lsk_mach_host_self()) return KERN_INVALID_HOST;
    if (!info || !cnt) return KERN_INVALID_ARGUMENT;
    if (*cnt < 24) return KERN_FAILURE;
    struct darwin_vm_statistics64 st = {0};
    int kr = mach_query_mem_pages(&st);
    if (kr) return kr;
    uint32_t words = *cnt >= 40 ? 40 : *cnt >= 38 ? 38 : 24;
    uint8_t *dst = (uint8_t *)info;
    const uint8_t *src = (const uint8_t *)&st;
    for (uint32_t i = 0; i < words * 4; i++) dst[i] = src[i];
    *cnt = words;
    return KERN_SUCCESS;
}

#ifndef MACH_INSPECTION_HOST_TEST
/* host_page_size */
int lsk_host_page_size(uint32_t host, size_t *out_page_size) __asm__("_host_page_size");
int lsk_host_page_size(uint32_t host, size_t *out_page_size) {
    (void)host;
    if (out_page_size) *out_page_size = 16384;
    return KERN_SUCCESS;
}

int lsk_host_page_size_2(uint32_t host, size_t *out_page_size) __asm__("__host_page_size");
int lsk_host_page_size_2(uint32_t host, size_t *out_page_size) {
    return lsk_host_page_size(host, out_page_size);
}

/* host_check_multiuser_mode */
int lsk_host_check_multiuser_mode(uint32_t host, uint32_t *mode) __asm__("_host_check_multiuser_mode");
int lsk_host_check_multiuser_mode(uint32_t host, uint32_t *mode) {
    (void)host;
    if (mode) *mode = 0;
    return KERN_SUCCESS;
}

/* host_get_multiuser_config_flags */
int lsk_host_get_multiuser_config_flags(uint32_t host, uint32_t *flags) __asm__("_host_get_multiuser_config_flags");
int lsk_host_get_multiuser_config_flags(uint32_t host, uint32_t *flags) {
    (void)host;
    if (flags) *flags = 0;
    return KERN_SUCCESS;
}

/* task_info */
static uint64_t mach_timeval_to_abstime(int64_t sec, int64_t usec);

#ifndef SYS_getrusage
#define SYS_getrusage 165 /* arm64 Linux */
#endif

struct mach_lrusage {
    int64_t ut_sec, ut_usec;
    int64_t st_sec, st_usec;
    long rest[14]; /* maxrss ixrss idrss isrss minflt majflt nswap inblock oublock msgsnd msgrcv nsignals nvcsw nivcsw */
};

/* Same budget as os_proc_available_memory (lsk_mem.c): the emulated
 * foreground jetsam limit of 2 GiB, bounded by the system's MemAvailable. */
static uint64_t mach_limit_bytes_remaining(uint64_t resident) {
    const uint64_t budget = (uint64_t)2 << 30;
    uint64_t left = resident < budget ? budget - resident : 0;
    char buf[512];
    if (mach_read_proc("/proc/meminfo", buf, sizeof(buf)) > 0) {
        for (const char *line = buf; *line;) {
            static const char key[] = "MemAvailable:";
            const char *p = line;
            unsigned i = 0;
            while (key[i] && p[i] == key[i]) i++;
            if (!key[i]) {
                uint64_t kb = 0;
                p += i;
                while (*p == ' ') p++;
                while (*p >= '0' && *p <= '9') kb = kb * 10 + (uint64_t)(*p++ - '0');
                if (kb * 1024 < left) left = kb * 1024;
                break;
            }
            while (*line && *line != '\n') line++;
            if (*line) line++;
        }
    }
    return left;
}

static void mach_put32(void *info, uint32_t word, uint32_t v) { ((uint32_t *)info)[word] = v; }
static void mach_put64(void *info, uint32_t word, uint64_t v) { __builtin_memcpy((uint32_t *)info + word, &v, 8); }

/* Usage flavors answered from /proc/self/statm and getrusage (XNU
 * osfmk/mach/task_info.h, packed to 4 bytes; counts are in natural_t
 * words). Returns a kern_return_t, or -1 for a flavor not handled here.
 * WebKit's memoryFootprint(), malloc/SDK memory monitors and CPU meters
 * poll these; DuckDuckGo issued thousands of TASK_VM_INFO calls per run. */
static int mach_task_info_usage(int flavor, void *info, uint32_t *cnt) {
    uint32_t need;
    switch (flavor) {
    case 1: need = 8; break;   /* TASK_ABSOLUTETIME_INFO */
    case 3: need = 4; break;   /* TASK_THREAD_TIMES_INFO */
    case 4: need = 8; break;   /* TASK_BASIC_INFO_32 */
    case 5: case 18: need = 10; break; /* TASK_BASIC_INFO_64 / TASK_BASIC_INFO_64_2 */
    case 20: need = 12; break; /* MACH_TASK_BASIC_INFO */
    case 21: need = 12; break; /* TASK_POWER_INFO */
    case 26: need = 22; break; /* TASK_POWER_INFO_V2, COUNT_OLD (no ptime/pset_switches) */
    case 22: case 23: need = 36; break; /* TASK_VM_INFO(_PURGEABLE), REV0 minimum */
    default: return -1;
    }
    if (*cnt < need) return KERN_INVALID_ARGUMENT;

    struct mach_lrusage ru;
    __builtin_memset(&ru, 0, sizeof(ru));
    (void)sys2(SYS_getrusage, 0 /* RUSAGE_SELF */, (long)&ru);
    uint64_t maxrss = ru.rest[0] > 0 ? (uint64_t)ru.rest[0] * 1024ULL : 0; /* KiB */
    uint64_t virt = 0, res = 0, foot = 0;
    if (!mach_read_statm(&virt, &res, &foot)) res = foot = maxrss;
    if (maxrss < res) maxrss = res;
    uint64_t ut = mach_timeval_to_abstime(ru.ut_sec, ru.ut_usec);
    uint64_t st = mach_timeval_to_abstime(ru.st_sec, ru.st_usec);

    if (flavor == 1 || flavor == 21 || flavor == 26) {
        /* TASK_POWER_INFO_V2 on arm64: task_power_info (12 words), gpu_energy
         * (8), task_energy (2) | task_ptime (2), task_pset_switches (2). */
        uint32_t out = flavor == 26 && *cnt >= 26 ? 26 : need;
        __builtin_memset(info, 0, out * 4);
        mach_put64(info, 0, ut);
        mach_put64(info, 2, st);
        if (flavor == 1) { mach_put64(info, 4, ut); mach_put64(info, 6, st); }
        if (out == 26) mach_put64(info, 22, ut + st); /* task_ptime: all on P-cores */
        *cnt = out;
        return KERN_SUCCESS;
    }
    if (flavor == 3) {
        mach_put32(info, 0, (uint32_t)ru.ut_sec);
        mach_put32(info, 1, (uint32_t)ru.ut_usec);
        mach_put32(info, 2, (uint32_t)ru.st_sec);
        mach_put32(info, 3, (uint32_t)ru.st_usec);
        *cnt = need;
        return KERN_SUCCESS;
    }
    if (flavor == 4 || flavor == 5 || flavor == 18) {
        uint32_t w = 0;
        mach_put32(info, w++, 0); /* suspend_count */
        if (flavor == 4) {
            mach_put32(info, w++, virt > 0xffffffffULL ? 0xffffffffU : (uint32_t)virt);
            mach_put32(info, w++, res > 0xffffffffULL ? 0xffffffffU : (uint32_t)res);
        } else {
            mach_put64(info, w, virt); w += 2;
            mach_put64(info, w, res); w += 2;
        }
        mach_put32(info, w++, (uint32_t)ru.ut_sec);
        mach_put32(info, w++, (uint32_t)ru.ut_usec);
        mach_put32(info, w++, (uint32_t)ru.st_sec);
        mach_put32(info, w++, (uint32_t)ru.st_usec);
        mach_put32(info, w++, 1); /* POLICY_TIMESHARE */
        *cnt = need;
        return KERN_SUCCESS;
    }
    if (flavor == 20) {
        mach_put64(info, 0, virt);
        mach_put64(info, 2, res);
        mach_put64(info, 4, maxrss);
        mach_put32(info, 6, (uint32_t)ru.ut_sec);
        mach_put32(info, 7, (uint32_t)ru.ut_usec);
        mach_put32(info, 8, (uint32_t)ru.st_sec);
        mach_put32(info, 9, (uint32_t)ru.st_usec);
        mach_put32(info, 10, 1); /* POLICY_TIMESHARE */
        mach_put32(info, 11, 0); /* suspend_count */
        *cnt = need;
        return KERN_SUCCESS;
    }
    /* TASK_VM_INFO: fill as many revisions as the caller's count holds
     * (REV0 36, REV1 38 phys_footprint, REV2 42 min/max address, REV3 84
     * ledgers, REV4 86 limit_bytes_remaining, REV5 87, REV6 89, REV7 93). */
    static const uint32_t revs[] = { 93, 89, 87, 86, 84, 42, 38, 36 };
    uint32_t out = 36;
    for (unsigned i = 0; i < sizeof(revs) / sizeof(revs[0]); i++)
        if (*cnt >= revs[i]) { out = revs[i]; break; }
    __builtin_memset(info, 0, out * 4);
    mach_put64(info, 0, virt);                 /* virtual_size */
    mach_put32(info, 2, 0);                    /* region_count */
    mach_put32(info, 3, 16384);                /* page_size (iOS) */
    mach_put64(info, 4, res);                  /* resident_size */
    mach_put64(info, 6, maxrss);               /* resident_size_peak */
    mach_put64(info, 12, foot);                /* internal */
    mach_put64(info, 14, maxrss > foot ? maxrss : foot); /* internal_peak */
    mach_put64(info, 16, res - foot);          /* external */
    mach_put64(info, 18, res - foot);          /* external_peak */
    if (out >= 38) mach_put64(info, 36, foot); /* phys_footprint */
    if (out >= 42) {
        mach_put64(info, 38, 0x100000000ULL);  /* min_address */
        mach_put64(info, 40, 0x8000000000ULL); /* max_address: 39-bit Linux user range */
    }
    if (out >= 84) mach_put64(info, 42, maxrss > foot ? maxrss : foot); /* ledger_phys_footprint_peak */
    if (out >= 86) mach_put64(info, 84, mach_limit_bytes_remaining(res)); /* limit_bytes_remaining */
    *cnt = out;
    return KERN_SUCCESS;
}

const struct iosw_dyld_all_image_infos *ioswine_task_dyld_infos;
int lsk_task_info(uint32_t task, int flavor, void *info, uint32_t *cnt) __asm__("_task_info");
int lsk_task_info(uint32_t task, int flavor, void *info, uint32_t *cnt) {
    if (flavor == 17) { /* TASK_DYLD_INFO: 4-byte packed, 4 legacy or 5 current words. */
        if (task != lsk_mach_task_self() || !info || !cnt || *cnt < 4) return KERN_INVALID_ARGUMENT;
        const uint64_t pair[] = { (uintptr_t)ioswine_task_dyld_infos,
                                  ioswine_task_dyld_infos ? sizeof(*ioswine_task_dyld_infos) : 0 };
        __builtin_memcpy(info, pair, sizeof(pair));
        if (*cnt >= 5) {
            ((uint32_t *)info)[4] = 1; /* TASK_DYLD_ALL_IMAGE_INFO_64 */
            *cnt = 5;
        } else {
            *cnt = 4;
        }
        return KERN_SUCCESS;
    }
    if (flavor == 15 && info && cnt && *cnt >= 8) { /* TASK_AUDIT_TOKEN */
        uint32_t *tok = (uint32_t *)info;
        tok[0] = (uint32_t)sys0(SYS_getuid);
        tok[1] = (uint32_t)sys0(SYS_geteuid);
        tok[2] = (uint32_t)sys0(SYS_getegid);
        tok[3] = (uint32_t)sys0(SYS_getuid);
        tok[4] = (uint32_t)sys0(SYS_getgid);
        tok[5] = (uint32_t)sys0(SYS_getpid);
        tok[6] = 0;
        tok[7] = 1; /* pidversion / execcnt */
        *cnt = 8;
        return KERN_SUCCESS;
    }
    if (flavor == 2 && task == lsk_mach_task_self() && info && cnt && *cnt >= 8) { /* TASK_EVENTS_INFO */
        /* Linux struct rusage: two timevals, then longs maxrss ixrss idrss isrss minflt majflt
         * nswap inblock oublock msgsnd msgrcv nsignals nvcsw nivcsw. */
        long ru[18] = {0};
        int32_t *ev = (int32_t *)info;
        if (sys2(165 /* getrusage */, 0 /* RUSAGE_SELF */, (long)ru) < 0) return KERN_FAILURE;
        ev[0] = (int32_t)(ru[8] + ru[9]); /* faults */
        ev[1] = (int32_t)ru[9];           /* pageins */
        ev[2] = 0;                        /* cow_faults */
        ev[3] = ev[4] = 0;                /* messages_sent / received */
        ev[5] = ev[6] = 0;                /* syscalls_mach / unix */
        ev[7] = (int32_t)(ru[16] + ru[17]); /* csw */
        *cnt = 8;
        return KERN_SUCCESS;
    }
    if (task == lsk_mach_task_self() && info && cnt) {
        int kr = mach_task_info_usage(flavor, info, cnt);
        if (kr != -1) return kr;
    }
    if (flavor != 17 && flavor != 15) return mach_gap_flavor("mach.task_info", flavor, KERN_INVALID_ARGUMENT);
    return KERN_INVALID_ARGUMENT;
}

/* task_get_special_port */
int lsk_task_get_special_port(uint32_t task, int which_port, uint32_t *port) __asm__("_task_get_special_port");
int lsk_task_get_special_port(uint32_t task, int which_port, uint32_t *port) {
    (void)task;
    if (!port) return KERN_INVALID_ARGUMENT;
    /* XNU task_special_ports.h: 1 KERNEL, 2 HOST, 3 NAME, 4 BOOTSTRAP, 5 INSPECT, 6 READ, 9 ACCESS,
     * 10 DEBUG_CONTROL, 11 RESOURCE_NOTIFY. Returning the bootstrap port for 10 (DEBUG_CONTROL) made libdispatch
     * (0x1be034958) open a receive channel on 0x203 -> EINVAL in EVFILT_MACHPORT -> libxpc crash (task 023). */
    switch (which_port) {
    case 1: case 3: *port = 0x103; break;      /* task self / name */
    case 2: *port = lsk_mach_host_self(); break;
    case 4: *port = 0x203; break;              /* bootstrap */
    default: *port = 0; mach_gap_flavor("mach.task_get_special_port", which_port, 0); break;
    }
    return KERN_SUCCESS;
}

int lsk_task_set_special_port(uint32_t task, int which_port, uint32_t port) __asm__("_task_set_special_port");
int lsk_task_set_special_port(uint32_t task, int which_port, uint32_t port) {
    (void)task;
    (void)which_port;
    (void)port;
    return KERN_SUCCESS;
}

/* Exception ports (task_get/set/swap_exception_ports): track per-exception-type
 * handlers for this task (slots 1..14, matching EXC_TYPES_COUNT = 15) and
 * maintain Mach send-right refcounts so Crashpad / KSCrash can query, swap,
 * and release returned ports safely. */
#define LSK_EXC_TYPES_MAX 15
#define LSK_EXC_MASK_VALID 0x7ffeu /* bits 1..14 */
#define LSK_KERN_INVALID_RIGHT 17

struct lsk_exc_port_entry {
    uint32_t port;
    int      behavior;
    int      flavor;
};

static struct lsk_exc_port_entry g_exc_ports[LSK_EXC_TYPES_MAX];
static struct lsk_exc_port_entry g_host_exc_ports[LSK_EXC_TYPES_MAX];
static int g_exc_ports_lock;

static inline void mach_exc_ports_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_exc_ports_lock, 1, __ATOMIC_ACQUIRE)) {}
}

static inline void mach_exc_ports_unlock(void) {
    __atomic_store_n(&g_exc_ports_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

static uint32_t mach_exc_collect_locked(const struct lsk_exc_port_entry table[LSK_EXC_TYPES_MAX],
                                        uint32_t mask, uint32_t out_masks[LSK_EXC_TYPES_MAX],
                                        uint32_t out_ports[LSK_EXC_TYPES_MAX],
                                        int out_behaviors[LSK_EXC_TYPES_MAX],
                                        int out_flavors[LSK_EXC_TYPES_MAX]) {
    uint32_t n = 0;
    uint32_t m = mask & LSK_EXC_MASK_VALID;
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++) {
        uint32_t bit = 1u << i;
        if (!(m & bit)) continue;
        struct lsk_exc_port_entry e = table[i];
        if (e.port == MACH_PORT_NULL) continue;
        uint32_t j = 0;
        for (; j < n; j++) {
            if (out_ports[j] == e.port && out_behaviors[j] == e.behavior && out_flavors[j] == e.flavor) {
                out_masks[j] |= bit;
                break;
            }
        }
        if (j == n) {
            out_masks[n] = bit;
            out_ports[n] = e.port;
            out_behaviors[n] = e.behavior;
            out_flavors[n] = e.flavor;
            n++;
        }
    }
    return n;
}

static void mach_exc_emit_old(uint32_t self, uint32_t n,
                              const uint32_t tmp_masks[LSK_EXC_TYPES_MAX],
                              const uint32_t tmp_ports[LSK_EXC_TYPES_MAX],
                              const int tmp_behaviors[LSK_EXC_TYPES_MAX],
                              const int tmp_flavors[LSK_EXC_TYPES_MAX],
                              uint32_t *old_masks, uint32_t *old_count,
                              uint32_t *old_ports, int *old_behaviors, int *old_flavors) {
    uint32_t out_n = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (ipc_port_mod_refs(self, tmp_ports[i], MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
            continue;
        if (old_masks) old_masks[out_n] = tmp_masks[i];
        if (old_ports) old_ports[out_n] = tmp_ports[i];
        if (old_behaviors) old_behaviors[out_n] = tmp_behaviors[i];
        if (old_flavors) old_flavors[out_n] = tmp_flavors[i];
        out_n++;
    }
    if (old_count) *old_count = out_n;
}

int lsk_task_get_exception_ports(uint32_t task, uint32_t mask,
                                 uint32_t *masks, uint32_t *count,
                                 uint32_t *ports, int *behaviors, int *flavors) __asm__("_task_get_exception_ports");
int lsk_task_get_exception_ports(uint32_t task, uint32_t mask,
                                 uint32_t *masks, uint32_t *count,
                                 uint32_t *ports, int *behaviors, int *flavors) {
    if (!task || !lsk_mach_task_is_self(task) || !count) return KERN_INVALID_ARGUMENT;
    uint32_t tmp_masks[LSK_EXC_TYPES_MAX];
    uint32_t tmp_ports[LSK_EXC_TYPES_MAX];
    int tmp_behaviors[LSK_EXC_TYPES_MAX];
    int tmp_flavors[LSK_EXC_TYPES_MAX];
    mach_exc_ports_lock();
    uint32_t n = mach_exc_collect_locked(g_exc_ports, mask, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors);
    mach_exc_ports_unlock();
    mach_exc_emit_old(lsk_mach_task_self(), n, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors,
                      masks, count, ports, behaviors, flavors);
    return KERN_SUCCESS;
}

int lsk_task_set_exception_ports(uint32_t task, uint32_t mask, uint32_t new_port,
                                 int behavior, int flavor) __asm__("_task_set_exception_ports");
int lsk_task_set_exception_ports(uint32_t task, uint32_t mask, uint32_t new_port,
                                 int behavior, int flavor) {
    if (!task || !lsk_mach_task_is_self(task)) return KERN_INVALID_ARGUMENT;
    if (new_port == MACH_PORT_DEAD) return LSK_KERN_INVALID_RIGHT;
    uint32_t m = mask & LSK_EXC_MASK_VALID;
    int slots = 0;
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++)
        if (m & (1u << i)) slots++;
    uint32_t self = lsk_mach_task_self();
    if (new_port != MACH_PORT_NULL && slots > 0) {
        int kr = ipc_port_mod_refs(self, new_port, MACH_PORT_RIGHT_SEND, slots);
        if (kr != KERN_SUCCESS) return kr;
    }
    uint32_t drop_ports[LSK_EXC_TYPES_MAX];
    uint32_t drop_n = 0;
    mach_exc_ports_lock();
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++) {
        if (!(m & (1u << i))) continue;
        if (g_exc_ports[i].port != MACH_PORT_NULL)
            drop_ports[drop_n++] = g_exc_ports[i].port;
        g_exc_ports[i].port = new_port;
        g_exc_ports[i].behavior = new_port != MACH_PORT_NULL ? behavior : 0;
        g_exc_ports[i].flavor = new_port != MACH_PORT_NULL ? flavor : 0;
    }
    mach_exc_ports_unlock();
    for (uint32_t i = 0; i < drop_n; i++)
        ipc_port_deallocate(self, drop_ports[i]);
    return KERN_SUCCESS;
}

int lsk_task_swap_exception_ports(uint32_t task, uint32_t mask, uint32_t new_port,
                                  int behavior, int flavor, uint32_t *old_masks,
                                  uint32_t *old_count, uint32_t *old_ports,
                                  int *old_behaviors, int *old_flavors) __asm__("_task_swap_exception_ports");
int lsk_task_swap_exception_ports(uint32_t task, uint32_t mask, uint32_t new_port,
                                  int behavior, int flavor, uint32_t *old_masks,
                                  uint32_t *old_count, uint32_t *old_ports,
                                  int *old_behaviors, int *old_flavors) {
    if (!task || !lsk_mach_task_is_self(task)) return KERN_INVALID_ARGUMENT;
    if (new_port == MACH_PORT_DEAD) return LSK_KERN_INVALID_RIGHT;
    uint32_t m = mask & LSK_EXC_MASK_VALID;
    int slots = 0;
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++)
        if (m & (1u << i)) slots++;
    uint32_t self = lsk_mach_task_self();
    if (new_port != MACH_PORT_NULL && slots > 0) {
        int kr = ipc_port_mod_refs(self, new_port, MACH_PORT_RIGHT_SEND, slots);
        if (kr != KERN_SUCCESS) return kr;
    }
    uint32_t tmp_masks[LSK_EXC_TYPES_MAX];
    uint32_t tmp_ports[LSK_EXC_TYPES_MAX];
    int tmp_behaviors[LSK_EXC_TYPES_MAX];
    int tmp_flavors[LSK_EXC_TYPES_MAX];
    uint32_t drop_ports[LSK_EXC_TYPES_MAX];
    uint32_t drop_n = 0;
    mach_exc_ports_lock();
    uint32_t n = mach_exc_collect_locked(g_exc_ports, mask, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors);
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++) {
        if (!(m & (1u << i))) continue;
        if (g_exc_ports[i].port != MACH_PORT_NULL)
            drop_ports[drop_n++] = g_exc_ports[i].port;
        g_exc_ports[i].port = new_port;
        g_exc_ports[i].behavior = new_port != MACH_PORT_NULL ? behavior : 0;
        g_exc_ports[i].flavor = new_port != MACH_PORT_NULL ? flavor : 0;
    }
    mach_exc_ports_unlock();
    if (old_count) {
        mach_exc_emit_old(self, n, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors,
                          old_masks, old_count, old_ports, old_behaviors, old_flavors);
    }
    for (uint32_t i = 0; i < drop_n; i++)
        ipc_port_deallocate(self, drop_ports[i]);
    return KERN_SUCCESS;
}

int lsk_host_get_exception_ports(uint32_t host, uint32_t mask,
                                 uint32_t *masks, uint32_t *count,
                                 uint32_t *ports, int *behaviors, int *flavors) __asm__("_host_get_exception_ports");
int lsk_host_get_exception_ports(uint32_t host, uint32_t mask,
                                 uint32_t *masks, uint32_t *count,
                                 uint32_t *ports, int *behaviors, int *flavors) {
    if (host != lsk_mach_host_self()) return KERN_INVALID_HOST;
    if (!count) return KERN_INVALID_ARGUMENT;
    uint32_t tmp_masks[LSK_EXC_TYPES_MAX];
    uint32_t tmp_ports[LSK_EXC_TYPES_MAX];
    int tmp_behaviors[LSK_EXC_TYPES_MAX];
    int tmp_flavors[LSK_EXC_TYPES_MAX];
    mach_exc_ports_lock();
    uint32_t n = mach_exc_collect_locked(g_host_exc_ports, mask, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors);
    mach_exc_ports_unlock();
    mach_exc_emit_old(lsk_mach_task_self(), n, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors,
                      masks, count, ports, behaviors, flavors);
    return KERN_SUCCESS;
}

int lsk_host_set_exception_ports(uint32_t host, uint32_t mask, uint32_t new_port,
                                 int behavior, int flavor) __asm__("_host_set_exception_ports");
int lsk_host_set_exception_ports(uint32_t host, uint32_t mask, uint32_t new_port,
                                 int behavior, int flavor) {
    if (host != lsk_mach_host_self()) return KERN_INVALID_HOST;
    if (new_port == MACH_PORT_DEAD) return LSK_KERN_INVALID_RIGHT;
    uint32_t m = mask & LSK_EXC_MASK_VALID;
    int slots = 0;
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++)
        if (m & (1u << i)) slots++;
    uint32_t self = lsk_mach_task_self();
    if (new_port != MACH_PORT_NULL && slots > 0) {
        int kr = ipc_port_mod_refs(self, new_port, MACH_PORT_RIGHT_SEND, slots);
        if (kr != KERN_SUCCESS) return kr;
    }
    uint32_t drop_ports[LSK_EXC_TYPES_MAX];
    uint32_t drop_n = 0;
    mach_exc_ports_lock();
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++) {
        if (!(m & (1u << i))) continue;
        if (g_host_exc_ports[i].port != MACH_PORT_NULL)
            drop_ports[drop_n++] = g_host_exc_ports[i].port;
        g_host_exc_ports[i].port = new_port;
        g_host_exc_ports[i].behavior = new_port != MACH_PORT_NULL ? behavior : 0;
        g_host_exc_ports[i].flavor = new_port != MACH_PORT_NULL ? flavor : 0;
    }
    mach_exc_ports_unlock();
    for (uint32_t i = 0; i < drop_n; i++)
        ipc_port_deallocate(self, drop_ports[i]);
    return KERN_SUCCESS;
}

int lsk_host_swap_exception_ports(uint32_t host, uint32_t mask, uint32_t new_port,
                                  int behavior, int flavor, uint32_t *old_masks,
                                  uint32_t *old_count, uint32_t *old_ports,
                                  int *old_behaviors, int *old_flavors) __asm__("_host_swap_exception_ports");
int lsk_host_swap_exception_ports(uint32_t host, uint32_t mask, uint32_t new_port,
                                  int behavior, int flavor, uint32_t *old_masks,
                                  uint32_t *old_count, uint32_t *old_ports,
                                  int *old_behaviors, int *old_flavors) {
    if (host != lsk_mach_host_self()) return KERN_INVALID_HOST;
    if (new_port == MACH_PORT_DEAD) return LSK_KERN_INVALID_RIGHT;
    uint32_t m = mask & LSK_EXC_MASK_VALID;
    int slots = 0;
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++)
        if (m & (1u << i)) slots++;
    uint32_t self = lsk_mach_task_self();
    if (new_port != MACH_PORT_NULL && slots > 0) {
        int kr = ipc_port_mod_refs(self, new_port, MACH_PORT_RIGHT_SEND, slots);
        if (kr != KERN_SUCCESS) return kr;
    }
    uint32_t tmp_masks[LSK_EXC_TYPES_MAX];
    uint32_t tmp_ports[LSK_EXC_TYPES_MAX];
    int tmp_behaviors[LSK_EXC_TYPES_MAX];
    int tmp_flavors[LSK_EXC_TYPES_MAX];
    uint32_t drop_ports[LSK_EXC_TYPES_MAX];
    uint32_t drop_n = 0;
    mach_exc_ports_lock();
    uint32_t n = mach_exc_collect_locked(g_host_exc_ports, mask, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors);
    for (uint32_t i = 1; i < LSK_EXC_TYPES_MAX; i++) {
        if (!(m & (1u << i))) continue;
        if (g_host_exc_ports[i].port != MACH_PORT_NULL)
            drop_ports[drop_n++] = g_host_exc_ports[i].port;
        g_host_exc_ports[i].port = new_port;
        g_host_exc_ports[i].behavior = new_port != MACH_PORT_NULL ? behavior : 0;
        g_host_exc_ports[i].flavor = new_port != MACH_PORT_NULL ? flavor : 0;
    }
    mach_exc_ports_unlock();
    if (old_count) {
        mach_exc_emit_old(self, n, tmp_masks, tmp_ports, tmp_behaviors, tmp_flavors,
                          old_masks, old_count, old_ports, old_behaviors, old_flavors);
    }
    for (uint32_t i = 0; i < drop_n; i++)
        ipc_port_deallocate(self, drop_ports[i]);
    return KERN_SUCCESS;
}

/* task_policy_get / task_policy_set (XNU osfmk/mach/task_policy.h & task_policy_private.h) */
static int32_t g_task_role = 1; /* TASK_FOREGROUND_APPLICATION */

int lsk_task_policy_get(uint32_t task, uint32_t flavor, void *policy_info,
                        uint32_t *policy_info_cnt, int *get_default) __asm__("_task_policy_get");
int lsk_task_policy_get(uint32_t task, uint32_t flavor, void *policy_info,
                        uint32_t *policy_info_cnt, int *get_default) {
    if (!task || !lsk_mach_task_is_self(task)) return KERN_INVALID_ARGUMENT;
    if (!policy_info || !policy_info_cnt || !get_default) return KERN_INVALID_ARGUMENT;
    int32_t *words = (int32_t *)policy_info;
    switch (flavor) {
    case 1: /* TASK_CATEGORY_POLICY (count = 1) */
        if (*policy_info_cnt < 1) return KERN_INVALID_ARGUMENT;
        if (*get_default) {
            words[0] = 0; /* TASK_UNSPECIFIED */
            *get_default = 1;
        } else {
            int32_t role = __atomic_load_n(&g_task_role, __ATOMIC_RELAXED);
            words[0] = role;
            *get_default = (role == 0) ? 1 : 0;
        }
        *policy_info_cnt = 1;
        return KERN_SUCCESS;
    case 3: /* TASK_SUPPRESSION_POLICY (count = 16) */
    case 4: /* TASK_POLICY_STATE (count = 16) */
        if (*policy_info_cnt < 16) return KERN_INVALID_ARGUMENT;
        for (int i = 0; i < 16; i++) words[i] = 0;
        *policy_info_cnt = 16;
        *get_default = 1;
        return KERN_SUCCESS;
    case 8: /* TASK_BASE_QOS_POLICY (count = 2) */
    case 9: /* TASK_OVERRIDE_QOS_POLICY (count = 2) */
        if (*policy_info_cnt < 2) return KERN_INVALID_ARGUMENT;
        words[0] = 0; /* LATENCY_QOS_TIER_UNSPECIFIED */
        words[1] = 0; /* THROUGHPUT_QOS_TIER_UNSPECIFIED */
        *policy_info_cnt = 2;
        *get_default = 1;
        return KERN_SUCCESS;
    case 10: /* TASK_BASE_LATENCY_QOS_POLICY (count = 1) */
    case 11: /* TASK_BASE_THROUGHPUT_QOS_POLICY (count = 1) */
        if (*policy_info_cnt < 1) return KERN_INVALID_ARGUMENT;
        words[0] = 0;
        *policy_info_cnt = 1;
        *get_default = 1;
        return KERN_SUCCESS;
    default:
        return mach_gap_flavor("mach.task_policy_get", flavor, KERN_INVALID_ARGUMENT);
    }
}

int lsk_task_policy_set(uint32_t task, uint32_t flavor, void *policy_info,
                        uint32_t policy_info_cnt) __asm__("_task_policy_set");
int lsk_task_policy_set(uint32_t task, uint32_t flavor, void *policy_info,
                        uint32_t policy_info_cnt) {
    if (!task || !lsk_mach_task_is_self(task) || !policy_info) return KERN_INVALID_ARGUMENT;
    const int32_t *words = (const int32_t *)policy_info;
    switch (flavor) {
    case 1: /* TASK_CATEGORY_POLICY */
        if (policy_info_cnt < 1) return KERN_INVALID_ARGUMENT;
        if (words[0] < -1 || words[0] > 9) return KERN_INVALID_ARGUMENT;
        __atomic_store_n(&g_task_role, words[0], __ATOMIC_RELAXED);
        return KERN_SUCCESS;
    case 3: /* TASK_SUPPRESSION_POLICY */
        return policy_info_cnt >= 16 ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
    case 8: /* TASK_BASE_QOS_POLICY */
    case 9: /* TASK_OVERRIDE_QOS_POLICY */
        return policy_info_cnt >= 2 ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
    case 10: /* TASK_BASE_LATENCY_QOS_POLICY */
    case 11: /* TASK_BASE_THROUGHPUT_QOS_POLICY */
        return policy_info_cnt >= 1 ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
    default:
        return mach_gap_flavor("mach.task_policy_set", flavor, KERN_INVALID_ARGUMENT);
    }
}

/* proc_pid_rusage (XNU bsd/sys/resource.h RUSAGE_INFO_V0..V6) */
struct darwin_rusage_info_v6 {
    uint8_t  ri_uuid[16];
    uint64_t ri_user_time;
    uint64_t ri_system_time;
    uint64_t ri_pkg_idle_wkups;
    uint64_t ri_interrupt_wkups;
    uint64_t ri_pageins;
    uint64_t ri_wired_size;
    uint64_t ri_resident_size;
    uint64_t ri_phys_footprint;
    uint64_t ri_proc_start_abstime;
    uint64_t ri_proc_exit_abstime;
    /* V1 */
    uint64_t ri_child_user_time;
    uint64_t ri_child_system_time;
    uint64_t ri_child_pkg_idle_wkups;
    uint64_t ri_child_interrupt_wkups;
    uint64_t ri_child_pageins;
    uint64_t ri_child_elapsed_abstime;
    /* V2 */
    uint64_t ri_diskio_bytesread;
    uint64_t ri_diskio_byteswritten;
    /* V3 */
    uint64_t ri_cpu_time_qos_default;
    uint64_t ri_cpu_time_qos_maintenance;
    uint64_t ri_cpu_time_qos_background;
    uint64_t ri_cpu_time_qos_utility;
    uint64_t ri_cpu_time_qos_legacy;
    uint64_t ri_cpu_time_qos_user_initiated;
    uint64_t ri_cpu_time_qos_user_interactive;
    uint64_t ri_billed_system_time;
    uint64_t ri_serviced_system_time;
    /* V4 */
    uint64_t ri_logical_writes;
    uint64_t ri_lifetime_max_phys_footprint;
    uint64_t ri_instructions;
    uint64_t ri_cycles;
    uint64_t ri_billed_energy;
    uint64_t ri_serviced_energy;
    uint64_t ri_interval_max_phys_footprint;
    uint64_t ri_runnable_time;
    /* V5 */
    uint64_t ri_flags;
    /* V6 */
    uint64_t ri_user_ptime;
    uint64_t ri_system_ptime;
    uint64_t ri_pinstructions;
    uint64_t ri_pcycles;
    uint64_t ri_energy_nj;
    uint64_t ri_penergy_nj;
    uint64_t ri_secure_time_in_system;
    uint64_t ri_secure_ptime_in_system;
    uint64_t ri_neural_footprint;
    uint64_t ri_lifetime_max_neural_footprint;
    uint64_t ri_interval_max_neural_footprint;
    uint64_t ri_reserved[9];
};
_Static_assert(offsetof(struct darwin_rusage_info_v6, ri_child_user_time) == 96, "RUSAGE_INFO_V0 is 96 bytes");
_Static_assert(offsetof(struct darwin_rusage_info_v6, ri_diskio_bytesread) == 144, "RUSAGE_INFO_V1 is 144 bytes");
_Static_assert(offsetof(struct darwin_rusage_info_v6, ri_cpu_time_qos_default) == 160, "RUSAGE_INFO_V2 is 160 bytes");
_Static_assert(offsetof(struct darwin_rusage_info_v6, ri_logical_writes) == 232, "RUSAGE_INFO_V3 is 232 bytes");
_Static_assert(offsetof(struct darwin_rusage_info_v6, ri_flags) == 296, "RUSAGE_INFO_V4 is 296 bytes");
_Static_assert(offsetof(struct darwin_rusage_info_v6, ri_user_ptime) == 304, "RUSAGE_INFO_V5 is 304 bytes");
_Static_assert(sizeof(struct darwin_rusage_info_v6) == 464, "RUSAGE_INFO_V6 is 464 bytes");

static uint64_t mach_timeval_to_abstime(int64_t sec, int64_t usec) {
    if (sec < 0) sec = 0;
    if (usec < 0) usec = 0;
#ifndef MACH_HOST_TEST
    uint64_t frq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (frq == 0) frq = 24000000ULL;
    return (uint64_t)sec * frq + ((uint64_t)usec * frq) / 1000000ULL;
#else
    return (uint64_t)sec * 1000000000ULL + (uint64_t)usec * 1000ULL;
#endif
}

static void mach_read_main_uuid(uint8_t out_uuid[16]) {
    const struct iosw_dyld_all_image_infos *infos = ioswine_task_dyld_infos;
    if (!infos || infos->image_count == 0 || !infos->images) return;
    uintptr_t mh_addr = (uintptr_t)infos->images[0].load_address;
    if (!mh_addr) return;
    const uint32_t *mh = (const uint32_t *)mh_addr;
    if (mh[0] != 0xfeedfacfu) return; /* MH_MAGIC_64 */
    uint32_t ncmds = mh[4];
    uint32_t sizeofcmds = mh[5];
    if (ncmds > 512 || sizeofcmds > 65536) return;
    const uint8_t *lc = (const uint8_t *)(mh_addr + 32); /* sizeof(mach_header_64) */
    const uint8_t *end = lc + sizeofcmds;
    for (uint32_t i = 0; i < ncmds && lc + 8 <= end; i++) {
        uint32_t cmd, cmdsize;
        __builtin_memcpy(&cmd, lc, 4);
        __builtin_memcpy(&cmdsize, lc + 4, 4);
        if (cmdsize < 8 || lc + cmdsize > end) break;
        if (cmd == 0x1bu /* LC_UUID */ && cmdsize >= 24) {
            __builtin_memcpy(out_uuid, lc + 8, 16);
            return;
        }
        lc += cmdsize;
    }
}

static void mach_parse_statm(uint64_t *out_resident_bytes, uint64_t *out_footprint_bytes) {
    (void)mach_read_statm(NULL, out_resident_bytes, out_footprint_bytes);
}

int lsk_proc_pid_rusage(int pid, int flavor, void *buffer) __asm__("_proc_pid_rusage");
int lsk_proc_pid_rusage(int pid, int flavor, void *buffer) {
    static const size_t k_sizes[7] = { 96, 144, 160, 232, 296, 304, 464 };
    if (!buffer) { set_errno(14 /* EFAULT */); return -1; }
    if (flavor < 0 || flavor > 6) { set_errno(22 /* EINVAL */); return -1; }
    int self_pid = (int)sys0(SYS_getpid);
    if (pid != 0 && pid != self_pid) { set_errno(3 /* ESRCH */); return -1; }

    struct darwin_rusage_info_v6 ri;
    __builtin_memset(&ri, 0, sizeof(ri));
    mach_read_main_uuid(ri.ri_uuid);

    uint64_t maxrss_bytes = 0;
#ifdef SYS_getrusage
    struct {
        int64_t ut_sec, ut_usec;
        int64_t st_sec, st_usec;
        long rest[14];
    } lru;
    __builtin_memset(&lru, 0, sizeof(lru));
    if (sys2(SYS_getrusage, 0 /* RUSAGE_SELF */, (long)&lru) == 0) {
        ri.ri_user_time = mach_timeval_to_abstime(lru.ut_sec, lru.ut_usec);
        ri.ri_system_time = mach_timeval_to_abstime(lru.st_sec, lru.st_usec);
        if (lru.rest[5] > 0) ri.ri_pageins = (uint64_t)lru.rest[5]; /* ru_majflt */
        if (lru.rest[0] > 0) maxrss_bytes = (uint64_t)lru.rest[0] * 1024ULL; /* Linux ru_maxrss in KiB */
    }
    if (flavor >= 1) {
        __builtin_memset(&lru, 0, sizeof(lru));
        if (sys2(SYS_getrusage, -1 /* RUSAGE_CHILDREN */, (long)&lru) == 0) {
            ri.ri_child_user_time = mach_timeval_to_abstime(lru.ut_sec, lru.ut_usec);
            ri.ri_child_system_time = mach_timeval_to_abstime(lru.st_sec, lru.st_usec);
            if (lru.rest[5] > 0) ri.ri_child_pageins = (uint64_t)lru.rest[5];
        }
    }
#endif

    uint64_t res_bytes = 0, foot_bytes = 0;
    mach_parse_statm(&res_bytes, &foot_bytes);
    if (res_bytes == 0) res_bytes = maxrss_bytes;
    if (foot_bytes == 0) foot_bytes = res_bytes;
    ri.ri_resident_size = res_bytes;
    ri.ri_phys_footprint = foot_bytes;
    ri.ri_lifetime_max_phys_footprint = maxrss_bytes > foot_bytes ? maxrss_bytes : foot_bytes;
    ri.ri_interval_max_phys_footprint = foot_bytes;

    __builtin_memcpy(buffer, &ri, k_sizes[flavor]);
    return 0;
}

/* mach_port_* management */
int lsk_mach_port_construct(uint32_t task, void *options, uint64_t context, uint32_t *name) __asm__("_mach_port_construct");
int lsk_mach_port_construct(uint32_t task, void *options, uint64_t context, uint32_t *name) {
    return ipc_port_construct(task, (mach_port_options_t *)options, context, name);
}

int lsk_krpc_mach_port_construct_trap(uint32_t task, void *options, uint64_t context, uint32_t *name) __asm__("__kernelrpc_mach_port_construct_trap");
int lsk_krpc_mach_port_construct_trap(uint32_t task, void *options, uint64_t context, uint32_t *name) {
    return ipc_port_construct(task, (mach_port_options_t *)options, context, name);
}

int lsk_krpc_mach_port_construct(uint32_t task, void *options, uint64_t context, uint32_t *name) __asm__("__kernelrpc_mach_port_construct");
int lsk_krpc_mach_port_construct(uint32_t task, void *options, uint64_t context, uint32_t *name) {
    return ipc_port_construct(task, (mach_port_options_t *)options, context, name);
}

int lsk_mach_port_destruct(uint32_t task, uint32_t name, int delta, uint64_t guard) __asm__("_mach_port_destruct");
int lsk_mach_port_destruct(uint32_t task, uint32_t name, int delta, uint64_t guard) {
    return ipc_port_destruct(task, name, delta, guard);
}

int lsk_krpc_mach_port_destruct_trap(uint32_t task, uint32_t name, int delta, uint64_t guard) __asm__("__kernelrpc_mach_port_destruct_trap");
int lsk_krpc_mach_port_destruct_trap(uint32_t task, uint32_t name, int delta, uint64_t guard) {
    return ipc_port_destruct(task, name, delta, guard);
}

int lsk_krpc_mach_port_destruct(uint32_t task, uint32_t name, int delta, uint64_t guard) __asm__("__kernelrpc_mach_port_destruct");
int lsk_krpc_mach_port_destruct(uint32_t task, uint32_t name, int delta, uint64_t guard) {
    return ipc_port_destruct(task, name, delta, guard);
}

int lsk_mach_port_allocate(uint32_t task, int right, uint32_t *name) __asm__("_mach_port_allocate");
int lsk_mach_port_allocate(uint32_t task, int right, uint32_t *name) {
    return ipc_port_allocate(task, right, name);
}

int lsk_krpc_mach_port_allocate(uint32_t task, int right, uint32_t *name) __asm__("__kernelrpc_mach_port_allocate");
int lsk_krpc_mach_port_allocate(uint32_t task, int right, uint32_t *name) {
    return ipc_port_allocate(task, right, name);
}

int lsk_krpc_mach_port_allocate_trap(uint32_t task, int right, uint32_t *name) __asm__("__kernelrpc_mach_port_allocate_trap");
int lsk_krpc_mach_port_allocate_trap(uint32_t task, int right, uint32_t *name) {
    return ipc_port_allocate(task, right, name);
}

int lsk_mach_port_allocate_name(uint32_t task, int right, uint32_t name) __asm__("_mach_port_allocate_name");
int lsk_mach_port_allocate_name(uint32_t task, int right, uint32_t name) {
    return ipc_port_allocate_name(task, right, name);
}

int lsk_krpc_mach_port_allocate_name(uint32_t task, int right, uint32_t name) __asm__("__kernelrpc_mach_port_allocate_name");
int lsk_krpc_mach_port_allocate_name(uint32_t task, int right, uint32_t name) {
    return ipc_port_allocate_name(task, right, name);
}

int lsk_mach_port_allocate_full(uint32_t task, int right, uint32_t proto, void *qos, uint32_t *name) __asm__("_mach_port_allocate_full");
int lsk_mach_port_allocate_full(uint32_t task, int right, uint32_t proto, void *qos, uint32_t *name) {
    return ipc_port_allocate_full(task, right, proto, qos, name);
}

int lsk_krpc_mach_port_allocate_full(uint32_t task, int right, uint32_t proto, void *qos, uint32_t *name) __asm__("__kernelrpc_mach_port_allocate_full");
int lsk_krpc_mach_port_allocate_full(uint32_t task, int right, uint32_t proto, void *qos, uint32_t *name) {
    return ipc_port_allocate_full(task, right, proto, qos, name);
}

int lsk_mach_port_deallocate(uint32_t task, uint32_t name) __asm__("_mach_port_deallocate");
int lsk_mach_port_deallocate(uint32_t task, uint32_t name) {
    return ipc_port_deallocate(task, name);
}

int lsk_krpc_mach_port_deallocate(uint32_t task, uint32_t name) __asm__("__kernelrpc_mach_port_deallocate");
int lsk_krpc_mach_port_deallocate(uint32_t task, uint32_t name) {
    return ipc_port_deallocate(task, name);
}

int lsk_krpc_mach_port_deallocate_trap(uint32_t task, uint32_t name) __asm__("__kernelrpc_mach_port_deallocate_trap");
int lsk_krpc_mach_port_deallocate_trap(uint32_t task, uint32_t name) {
    return ipc_port_deallocate(task, name);
}

int lsk_mach_port_destroy(uint32_t task, uint32_t name) __asm__("_mach_port_destroy");
int lsk_mach_port_destroy(uint32_t task, uint32_t name) {
    uintptr_t tsd = mach_tsd();
    if (tsd) {
        uintptr_t *p = (uintptr_t *)(tsd + 16); /* TSD[2] */
        if (*p == name) *p = 0;
        /* M8: TSD[8] is the thread special reply port cache; clear it too,
         * or a later get_special_reply_port returns the destroyed name. */
        uintptr_t *p8 = (uintptr_t *)(tsd + 64); /* TSD[8] */
        if (*p8 == name) *p8 = 0;
    }
    return ipc_port_destroy(task, name);
}

int lsk_krpc_mach_port_destroy(uint32_t task, uint32_t name) __asm__("__kernelrpc_mach_port_destroy");
int lsk_krpc_mach_port_destroy(uint32_t task, uint32_t name) {
    return lsk_mach_port_destroy(task, name);
}

int lsk_mach_port_insert_right(uint32_t task, uint32_t name, uint32_t poly, int right) __asm__("_mach_port_insert_right");
int lsk_mach_port_insert_right(uint32_t task, uint32_t name, uint32_t poly, int right) {
    return ipc_port_insert_right(task, name, poly, right);
}

int lsk_krpc_mach_port_insert_right(uint32_t task, uint32_t name, uint32_t poly, int right) __asm__("__kernelrpc_mach_port_insert_right");
int lsk_krpc_mach_port_insert_right(uint32_t task, uint32_t name, uint32_t poly, int right) {
    return ipc_port_insert_right(task, name, poly, right);
}

int lsk_krpc_mach_port_insert_right_trap(uint32_t task, uint32_t name, uint32_t poly, int right) __asm__("__kernelrpc_mach_port_insert_right_trap");
int lsk_krpc_mach_port_insert_right_trap(uint32_t task, uint32_t name, uint32_t poly, int right) {
    return ipc_port_insert_right(task, name, poly, right);
}

int lsk_mach_port_extract_right(uint32_t task, uint32_t name, int right, uint32_t *poly, int *acquired) __asm__("_mach_port_extract_right");
int lsk_mach_port_extract_right(uint32_t task, uint32_t name, int right, uint32_t *poly, int *acquired) {
    return ipc_port_extract_right(task, name, right, poly, acquired);
}

int lsk_krpc_mach_port_extract_right(uint32_t task, uint32_t name, int right, uint32_t *poly, int *acquired) __asm__("__kernelrpc_mach_port_extract_right");
int lsk_krpc_mach_port_extract_right(uint32_t task, uint32_t name, int right, uint32_t *poly, int *acquired) {
    return ipc_port_extract_right(task, name, right, poly, acquired);
}

int lsk_mach_port_mod_refs(uint32_t task, uint32_t name, int right, int delta) __asm__("_mach_port_mod_refs");
int lsk_mach_port_mod_refs(uint32_t task, uint32_t name, int right, int delta) {
    return ipc_port_mod_refs(task, name, right, delta);
}

int lsk_krpc_mach_port_mod_refs(uint32_t task, uint32_t name, int right, int delta) __asm__("__kernelrpc_mach_port_mod_refs");
int lsk_krpc_mach_port_mod_refs(uint32_t task, uint32_t name, int right, int delta) {
    return ipc_port_mod_refs(task, name, right, delta);
}

int lsk_krpc_mach_port_mod_refs_trap(uint32_t task, uint32_t name, int right, int delta) __asm__("__kernelrpc_mach_port_mod_refs_trap");
int lsk_krpc_mach_port_mod_refs_trap(uint32_t task, uint32_t name, int right, int delta) {
    return ipc_port_mod_refs(task, name, right, delta);
}

int lsk_mach_port_type(uint32_t task, uint32_t name, int *ptype) __asm__("_mach_port_type");
int lsk_mach_port_type(uint32_t task, uint32_t name, int *ptype) {
    return ipc_port_type(task, name, ptype);
}

int lsk_krpc_mach_port_type(uint32_t task, uint32_t name, int *ptype) __asm__("__kernelrpc_mach_port_type");
int lsk_krpc_mach_port_type(uint32_t task, uint32_t name, int *ptype) {
    return ipc_port_type(task, name, ptype);
}

int lsk_krpc_mach_port_type_trap(uint32_t task, uint32_t name, int *ptype) __asm__("__kernelrpc_mach_port_type_trap");
int lsk_krpc_mach_port_type_trap(uint32_t task, uint32_t name, int *ptype) {
    return ipc_port_type(task, name, ptype);
}

int lsk_mach_port_names(uint32_t task, uint32_t **names, uint32_t *names_cnt, uint32_t **types, uint32_t *types_cnt) __asm__("_mach_port_names");
int lsk_mach_port_names(uint32_t task, uint32_t **names, uint32_t *names_cnt, uint32_t **types, uint32_t *types_cnt) {
    return ipc_port_names(task, names, names_cnt, types, types_cnt);
}

int lsk_krpc_mach_port_names(uint32_t task, uint32_t **names, uint32_t *names_cnt, uint32_t **types, uint32_t *types_cnt) __asm__("__kernelrpc_mach_port_names");
int lsk_krpc_mach_port_names(uint32_t task, uint32_t **names, uint32_t *names_cnt, uint32_t **types, uint32_t *types_cnt) {
    return ipc_port_names(task, names, names_cnt, types, types_cnt);
}

int lsk_mach_port_get_refs(uint32_t task, uint32_t name, int right, uint32_t *refs) __asm__("_mach_port_get_refs");
int lsk_mach_port_get_refs(uint32_t task, uint32_t name, int right, uint32_t *refs) {
    return ipc_port_get_refs(task, name, right, refs);
}

int lsk_krpc_mach_port_get_refs(uint32_t task, uint32_t name, int right, uint32_t *refs) __asm__("__kernelrpc_mach_port_get_refs");
int lsk_krpc_mach_port_get_refs(uint32_t task, uint32_t name, int right, uint32_t *refs) {
    return ipc_port_get_refs(task, name, right, refs);
}

int lsk_mach_port_get_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t *cnt) __asm__("_mach_port_get_attributes");
int lsk_mach_port_get_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t *cnt) {
    return ipc_port_get_attributes(task, name, flavor, info, cnt);
}

int lsk_krpc_mach_port_get_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t *cnt) __asm__("__kernelrpc_mach_port_get_attributes");
int lsk_krpc_mach_port_get_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t *cnt) {
    return ipc_port_get_attributes(task, name, flavor, info, cnt);
}

int lsk_krpc_mach_port_get_attributes_trap(uint32_t task, uint32_t name, int flavor, void *info, uint32_t *cnt) __asm__("__kernelrpc_mach_port_get_attributes_trap");
int lsk_krpc_mach_port_get_attributes_trap(uint32_t task, uint32_t name, int flavor, void *info, uint32_t *cnt) {
    return ipc_port_get_attributes(task, name, flavor, info, cnt);
}

int lsk_mach_port_set_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t cnt) __asm__("_mach_port_set_attributes");
int lsk_mach_port_set_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t cnt) {
    return ipc_port_set_attributes(task, name, flavor, info, cnt);
}

int lsk_krpc_mach_port_set_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t cnt) __asm__("__kernelrpc_mach_port_set_attributes");
int lsk_krpc_mach_port_set_attributes(uint32_t task, uint32_t name, int flavor, void *info, uint32_t cnt) {
    return ipc_port_set_attributes(task, name, flavor, info, cnt);
}

int lsk_mach_port_get_context(uint32_t task, uint32_t name, uint64_t *context) __asm__("_mach_port_get_context");
int lsk_mach_port_get_context(uint32_t task, uint32_t name, uint64_t *context) {
    return ipc_port_get_context(task, name, context);
}

int lsk_krpc_mach_port_get_context(uint32_t task, uint32_t name, uint64_t *context) __asm__("__kernelrpc_mach_port_get_context");
int lsk_krpc_mach_port_get_context(uint32_t task, uint32_t name, uint64_t *context) {
    return ipc_port_get_context(task, name, context);
}

int lsk_mach_port_set_context(uint32_t task, uint32_t name, uint64_t context) __asm__("_mach_port_set_context");
int lsk_mach_port_set_context(uint32_t task, uint32_t name, uint64_t context) {
    return ipc_port_set_context(task, name, context);
}

int lsk_krpc_mach_port_set_context(uint32_t task, uint32_t name, uint64_t context) __asm__("__kernelrpc_mach_port_set_context");
int lsk_krpc_mach_port_set_context(uint32_t task, uint32_t name, uint64_t context) {
    return ipc_port_set_context(task, name, context);
}

int lsk_mach_port_guard(uint32_t task, uint32_t name, uint64_t guard, int strict) __asm__("_mach_port_guard");
int lsk_mach_port_guard(uint32_t task, uint32_t name, uint64_t guard, int strict) {
    return ipc_port_guard(task, name, guard, strict);
}

int lsk_krpc_mach_port_guard(uint32_t task, uint32_t name, uint64_t guard, int strict) __asm__("__kernelrpc_mach_port_guard");
int lsk_krpc_mach_port_guard(uint32_t task, uint32_t name, uint64_t guard, int strict) {
    return ipc_port_guard(task, name, guard, strict);
}

int lsk_krpc_mach_port_guard_trap(uint32_t task, uint32_t name, uint64_t guard, int strict) __asm__("__kernelrpc_mach_port_guard_trap");
int lsk_krpc_mach_port_guard_trap(uint32_t task, uint32_t name, uint64_t guard, int strict) {
    return ipc_port_guard(task, name, guard, strict);
}

int lsk_mach_port_unguard(uint32_t task, uint32_t name, uint64_t guard) __asm__("_mach_port_unguard");
int lsk_mach_port_unguard(uint32_t task, uint32_t name, uint64_t guard) {
    return ipc_port_unguard(task, name, guard);
}

int lsk_krpc_mach_port_unguard(uint32_t task, uint32_t name, uint64_t guard) __asm__("__kernelrpc_mach_port_unguard");
int lsk_krpc_mach_port_unguard(uint32_t task, uint32_t name, uint64_t guard) {
    return ipc_port_unguard(task, name, guard);
}

int lsk_krpc_mach_port_unguard_trap(uint32_t task, uint32_t name, uint64_t guard) __asm__("__kernelrpc_mach_port_unguard_trap");
int lsk_krpc_mach_port_unguard_trap(uint32_t task, uint32_t name, uint64_t guard) {
    return ipc_port_unguard(task, name, guard);
}

int lsk_mach_port_guard_with_flags(uint32_t task, uint32_t name, uint64_t guard, uint64_t flags) __asm__("_mach_port_guard_with_flags");
int lsk_mach_port_guard_with_flags(uint32_t task, uint32_t name, uint64_t guard, uint64_t flags) {
    return ipc_port_guard_with_flags(task, name, guard, flags);
}

int lsk_krpc_mach_port_guard_with_flags(uint32_t task, uint32_t name, uint64_t guard, uint64_t flags) __asm__("__kernelrpc_mach_port_guard_with_flags");
int lsk_krpc_mach_port_guard_with_flags(uint32_t task, uint32_t name, uint64_t guard, uint64_t flags) {
    return ipc_port_guard_with_flags(task, name, guard, flags);
}

int lsk_mach_port_swap_guard(uint32_t task, uint32_t name, uint64_t old_guard, uint64_t new_guard) __asm__("_mach_port_swap_guard");
int lsk_mach_port_swap_guard(uint32_t task, uint32_t name, uint64_t old_guard, uint64_t new_guard) {
    return ipc_port_swap_guard(task, name, old_guard, new_guard);
}

int lsk_krpc_mach_port_swap_guard(uint32_t task, uint32_t name, uint64_t old_guard, uint64_t new_guard) __asm__("__kernelrpc_mach_port_swap_guard");
int lsk_krpc_mach_port_swap_guard(uint32_t task, uint32_t name, uint64_t old_guard, uint64_t new_guard) {
    return ipc_port_swap_guard(task, name, old_guard, new_guard);
}

int lsk_mach_port_insert_member(uint32_t task, uint32_t name, uint32_t pset) __asm__("_mach_port_insert_member");
int lsk_mach_port_insert_member(uint32_t task, uint32_t name, uint32_t pset) {
    return ipc_port_insert_member(task, name, pset);
}

int lsk_krpc_mach_port_insert_member(uint32_t task, uint32_t name, uint32_t pset) __asm__("__kernelrpc_mach_port_insert_member");
int lsk_krpc_mach_port_insert_member(uint32_t task, uint32_t name, uint32_t pset) {
    return ipc_port_insert_member(task, name, pset);
}

int lsk_krpc_mach_port_insert_member_trap(uint32_t task, uint32_t name, uint32_t pset) __asm__("__kernelrpc_mach_port_insert_member_trap");
int lsk_krpc_mach_port_insert_member_trap(uint32_t task, uint32_t name, uint32_t pset) {
    return ipc_port_insert_member(task, name, pset);
}

int lsk_mach_port_extract_member(uint32_t task, uint32_t name, uint32_t pset) __asm__("_mach_port_extract_member");
int lsk_mach_port_extract_member(uint32_t task, uint32_t name, uint32_t pset) {
    return ipc_port_extract_member(task, name, pset);
}

int lsk_krpc_mach_port_extract_member(uint32_t task, uint32_t name, uint32_t pset) __asm__("__kernelrpc_mach_port_extract_member");
int lsk_krpc_mach_port_extract_member(uint32_t task, uint32_t name, uint32_t pset) {
    return ipc_port_extract_member(task, name, pset);
}

int lsk_krpc_mach_port_extract_member_trap(uint32_t task, uint32_t name, uint32_t pset) __asm__("__kernelrpc_mach_port_extract_member_trap");
int lsk_krpc_mach_port_extract_member_trap(uint32_t task, uint32_t name, uint32_t pset) {
    return ipc_port_extract_member(task, name, pset);
}

int lsk_mach_port_move_member(uint32_t task, uint32_t member, uint32_t after) __asm__("_mach_port_move_member");
int lsk_mach_port_move_member(uint32_t task, uint32_t member, uint32_t after) {
    return ipc_port_move_member(task, member, after);
}

int lsk_krpc_mach_port_move_member(uint32_t task, uint32_t member, uint32_t after) __asm__("__kernelrpc_mach_port_move_member");
int lsk_krpc_mach_port_move_member(uint32_t task, uint32_t member, uint32_t after) {
    return ipc_port_move_member(task, member, after);
}

int lsk_krpc_mach_port_move_member_trap(uint32_t task, uint32_t member, uint32_t after) __asm__("__kernelrpc_mach_port_move_member_trap");
int lsk_krpc_mach_port_move_member_trap(uint32_t task, uint32_t member, uint32_t after) {
    return ipc_port_move_member(task, member, after);
}

int lsk_mach_port_request_notification(uint32_t task, uint32_t name, int id, uint32_t sync, uint32_t notify, int poly, uint32_t *previous) __asm__("_mach_port_request_notification");
int lsk_mach_port_request_notification(uint32_t task, uint32_t name, int id, uint32_t sync, uint32_t notify, int poly, uint32_t *previous) {
    return ipc_port_request_notification(task, name, id, sync, notify, poly, previous);
}

int lsk_krpc_mach_port_request_notification(uint32_t task, uint32_t name, int id, uint32_t sync, uint32_t notify, int poly, uint32_t *previous) __asm__("__kernelrpc_mach_port_request_notification");
int lsk_krpc_mach_port_request_notification(uint32_t task, uint32_t name, int id, uint32_t sync, uint32_t notify, int poly, uint32_t *previous) {
    return ipc_port_request_notification(task, name, id, sync, notify, poly, previous);
}

int lsk_krpc_mach_port_request_notification_trap(uint32_t task, uint32_t name, int id, uint32_t sync, uint32_t notify, int poly, uint32_t *previous) __asm__("__kernelrpc_mach_port_request_notification_trap");
int lsk_krpc_mach_port_request_notification_trap(uint32_t task, uint32_t name, int id, uint32_t sync, uint32_t notify, int poly, uint32_t *previous) {
    return ipc_port_request_notification(task, name, id, sync, notify, poly, previous);
}

int lsk_mach_port_set_mscount(uint32_t task, uint32_t name, uint32_t mscount) __asm__("_mach_port_set_mscount");
int lsk_mach_port_set_mscount(uint32_t task, uint32_t name, uint32_t mscount) {
    return ipc_port_set_mscount(task, name, mscount);
}

int lsk_krpc_mach_port_set_mscount(uint32_t task, uint32_t name, uint32_t mscount) __asm__("__kernelrpc_mach_port_set_mscount");
int lsk_krpc_mach_port_set_mscount(uint32_t task, uint32_t name, uint32_t mscount) {
    return ipc_port_set_mscount(task, name, mscount);
}

int lsk_mach_port_kernel_object(uint32_t task, uint32_t name, uint32_t *kobject_type, uint32_t *kobject_addr) __asm__("_mach_port_kernel_object");
int lsk_mach_port_kernel_object(uint32_t task, uint32_t name, uint32_t *kobject_type, uint32_t *kobject_addr) {
    uint64_t address;
    int kr = ipc_port_kernel_object(task, name, kobject_type, &address);
    if (kr == KERN_SUCCESS && kobject_addr) *kobject_addr = (uint32_t)address;
    return kr;
}

int lsk_krpc_mach_port_kernel_object(uint32_t task, uint32_t name, uint32_t *kobject_type, uint32_t *kobject_addr) __asm__("__kernelrpc_mach_port_kernel_object");
int lsk_krpc_mach_port_kernel_object(uint32_t task, uint32_t name, uint32_t *kobject_type, uint32_t *kobject_addr) {
    return lsk_mach_port_kernel_object(task, name, kobject_type, kobject_addr);
}

int lsk_mach_port_kobject(uint32_t task, uint32_t name, uint32_t *kobject_type, uint64_t *kobject_addr) __asm__("_mach_port_kobject");
int lsk_mach_port_kobject(uint32_t task, uint32_t name, uint32_t *kobject_type, uint64_t *kobject_addr) {
    return ipc_port_kernel_object(task, name, kobject_type, kobject_addr);
}

int lsk_krpc_mach_port_kobject(uint32_t task, uint32_t name, uint32_t *kobject_type, uint64_t *kobject_addr) __asm__("__kernelrpc_mach_port_kobject");
int lsk_krpc_mach_port_kobject(uint32_t task, uint32_t name, uint32_t *kobject_type, uint64_t *kobject_addr) {
    return ipc_port_kernel_object(task, name, kobject_type, kobject_addr);
}

int lsk_mach_port_is_connection_for_service(uint32_t task, uint32_t name, uint32_t service, uint64_t *filter_policy) __asm__("_mach_port_is_connection_for_service");
int lsk_mach_port_is_connection_for_service(uint32_t task, uint32_t name, uint32_t service, uint64_t *filter_policy) {
    return ipc_port_is_connection_for_service(task, name, service, filter_policy);
}

int lsk_krpc_mach_port_is_connection_for_service(uint32_t task, uint32_t name, uint32_t service, uint64_t *filter_policy) __asm__("__kernelrpc_mach_port_is_connection_for_service");
int lsk_krpc_mach_port_is_connection_for_service(uint32_t task, uint32_t name, uint32_t service, uint64_t *filter_policy) {
    return ipc_port_is_connection_for_service(task, name, service, filter_policy);
}

/* mach_msg / mach_msg_trap */
int lsk_mach_msg_trap(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                      uint32_t rcv_name, uint32_t timeout, uint32_t notify) __asm__("_mach_msg_trap");
int lsk_mach_msg_trap(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                      uint32_t rcv_name, uint32_t timeout, uint32_t notify) {
    hangwd_mach_msg_begin(msg, (uint32_t)option, timeout);
    int kr = ipc_msg(msg, (uint32_t)option, send_size, rcv_size, rcv_name, timeout, notify, NULL, 0);
    hangwd_msg_end_hook();
    return kr;
}

int lsk_mach_msg_overwrite_trap(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                                uint32_t rcv_name, uint32_t timeout, uint32_t notify, void *scatter, uint32_t scatter_size) __asm__("_mach_msg_overwrite_trap");
int lsk_mach_msg_overwrite_trap(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                                uint32_t rcv_name, uint32_t timeout, uint32_t notify, void *scatter, uint32_t scatter_size) {
    hangwd_mach_msg_begin(msg, (uint32_t)option, timeout);
    int kr = ipc_msg(msg, (uint32_t)option, send_size, rcv_size, rcv_name, timeout, notify, scatter, scatter_size);
    hangwd_msg_end_hook();
    return kr;
}

int lsk_mach_msg2_trap(void *data, uint64_t options, uint64_t msgh_bits_and_send_size, uint64_t msgh_remote_and_local_port,
                       uint64_t msgh_voucher_and_id, uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority, uint64_t timeout) __asm__("_mach_msg2_trap");
int lsk_mach_msg2_trap(void *data, uint64_t options, uint64_t msgh_bits_and_send_size, uint64_t msgh_remote_and_local_port,
                       uint64_t msgh_voucher_and_id, uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority, uint64_t timeout) {
    hangwd_mach_msg2_begin(options, msgh_remote_and_local_port, msgh_voucher_and_id, timeout);
    int kr = ipc_msg2(data, options, msgh_bits_and_send_size, msgh_remote_and_local_port,
                      msgh_voucher_and_id, desc_count_and_rcv_name, rcv_size_and_priority, timeout);
    hangwd_msg_end_hook();
    return kr;
}

int lsk_mach_msg2_internal(void *data, uint64_t options, uint64_t msgh_bits_and_send_size, uint64_t msgh_remote_and_local_port,
                          uint64_t msgh_voucher_and_id, uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority, uint64_t timeout) __asm__("_mach_msg2_internal");
int lsk_mach_msg2_internal(void *data, uint64_t options, uint64_t msgh_bits_and_send_size, uint64_t msgh_remote_and_local_port,
                          uint64_t msgh_voucher_and_id, uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority, uint64_t timeout) {
    hangwd_mach_msg2_begin(options, msgh_remote_and_local_port, msgh_voucher_and_id, timeout);
    int kr = ipc_msg2(data, options, msgh_bits_and_send_size, msgh_remote_and_local_port,
                      msgh_voucher_and_id, desc_count_and_rcv_name, rcv_size_and_priority, timeout);
    hangwd_msg_end_hook();
    return kr;
}

int lsk_mach_msg(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                 uint32_t rcv_name, uint32_t timeout, uint32_t notify) __asm__("_mach_msg");
int lsk_mach_msg(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                 uint32_t rcv_name, uint32_t timeout, uint32_t notify) {
    hangwd_mach_msg_begin(msg, (uint32_t)option, timeout);
    int kr = ipc_msg(msg, (uint32_t)option, send_size, rcv_size, rcv_name, timeout, notify, NULL, 0);
    hangwd_msg_end_hook();
    return kr;
}

int lsk_mach_msg_overwrite(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                           uint32_t rcv_name, uint32_t timeout, uint32_t notify, void *scatter, uint32_t scatter_size) __asm__("_mach_msg_overwrite");
int lsk_mach_msg_overwrite(void *msg, int option, uint32_t send_size, uint32_t rcv_size,
                           uint32_t rcv_name, uint32_t timeout, uint32_t notify, void *scatter, uint32_t scatter_size) {
    hangwd_mach_msg_begin(msg, (uint32_t)option, timeout);
    int kr = ipc_msg(msg, (uint32_t)option, send_size, rcv_size, rcv_name, timeout, notify, scatter, scatter_size);
    hangwd_msg_end_hook();
    return kr;
}

int lsk_mach_msg_send(void *msg) __asm__("_mach_msg_send");
int lsk_mach_msg_send(void *msg) {
    if (!msg) return MACH_SEND_INVALID_HEADER;
    mach_msg_header_t *h = (mach_msg_header_t *)msg;
    return ipc_msg(msg, MACH_SEND_MSG, h->msgh_size, 0, 0, 0, 0, NULL, 0);
}

int lsk_mach_msg_receive(void *msg) __asm__("_mach_msg_receive");
int lsk_mach_msg_receive(void *msg) {
    if (!msg) return MACH_RCV_INVALID_NAME;
    mach_msg_header_t *h = (mach_msg_header_t *)msg;
    return ipc_msg(msg, MACH_RCV_MSG, 0, h->msgh_size, h->msgh_local_port, 0, 0, NULL, 0);
}

void lsk_mach_msg_destroy(void *msg) __asm__("_mach_msg_destroy");
void lsk_mach_msg_destroy(void *msg) {
    ipc_msg_destroy(msg);
}

int lsk_mach_msg_server_once(int (*demux)(void *, void *), uint32_t max_size, uint32_t rcv_name, int options) __asm__("_mach_msg_server_once");
int lsk_mach_msg_server_once(int (*demux)(void *, void *), uint32_t max_size, uint32_t rcv_name, int options) {
    if (!demux || max_size < sizeof(mach_msg_header_t)) return KERN_INVALID_ARGUMENT;
    uint64_t buf_addr = 0;
    size_t stride = ((size_t)max_size + 7) & ~(size_t)7;
    size_t alloc_sz = (stride * 2 + 16383) & ~(size_t)16383;
    int kr = mach_vm_allocate(0x103, &buf_addr, alloc_sz, 1 /* ANYWHERE */);
    if (kr != KERN_SUCCESS) return kr;
    if (!buf_addr) return KERN_RESOURCE_SHORTAGE;

    void *msg_buf = (void *)buf_addr;
    void *rep_buf = (void *)(buf_addr + stride);

    kr = ipc_msg(msg_buf, MACH_RCV_MSG | (uint32_t)options, 0, max_size, rcv_name, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL, NULL, 0);
    if (kr == MACH_MSG_SUCCESS) {
        int handled = demux(msg_buf, rep_buf);
        if (handled) {
            mach_msg_header_t *rh = (mach_msg_header_t *)rep_buf;
            ipc_msg(rep_buf, MACH_SEND_MSG | (uint32_t)options, rh->msgh_size, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL, NULL, 0);
        }
    }

    mach_vm_deallocate(0x103, buf_addr, alloc_sz);
    return kr;
}

int lsk_mach_msg_server(int (*demux)(void *, void *), uint32_t max_size, uint32_t rcv_name, int options) __asm__("_mach_msg_server");
int lsk_mach_msg_server(int (*demux)(void *, void *), uint32_t max_size, uint32_t rcv_name, int options) {
    while (1) {
        int kr = lsk_mach_msg_server_once(demux, max_size, rcv_name, options);
        if (kr != MACH_MSG_SUCCESS && kr != MACH_RCV_TOO_LARGE) {
            return kr;
        }
    }
}

/* mk_timer */
uint32_t lsk_mk_timer_create(void) __asm__("_mk_timer_create");
uint32_t lsk_mk_timer_create(void) {
    return ipc_mk_timer_create();
}

int lsk_mk_timer_destroy(uint32_t name) __asm__("_mk_timer_destroy");
int lsk_mk_timer_destroy(uint32_t name) {
    return ipc_mk_timer_destroy(name);
}

int lsk_mk_timer_arm(uint32_t name, uint64_t expire_time) __asm__("_mk_timer_arm");
int lsk_mk_timer_arm(uint32_t name, uint64_t expire_time) {
    return ipc_mk_timer_arm(name, expire_time);
}

int lsk_mk_timer_arm_leeway(uint32_t name, uint64_t mk_timer_flags, uint64_t expire_time, uint64_t mk_leeway) __asm__("_mk_timer_arm_leeway");
int lsk_mk_timer_arm_leeway(uint32_t name, uint64_t mk_timer_flags, uint64_t expire_time, uint64_t mk_leeway) {
    return ipc_mk_timer_arm_leeway(name, mk_timer_flags, expire_time, mk_leeway);
}

int lsk_mk_timer_cancel(uint32_t name, uint64_t *result_time) __asm__("_mk_timer_cancel");
int lsk_mk_timer_cancel(uint32_t name, uint64_t *result_time) {
    return ipc_mk_timer_cancel(name, result_time);
}

/* Semaphores */
#define KERN_TERMINATED 37
#define KERN_NOT_WAITING 48
#define KERN_OPERATION_TIMED_OUT 49
#define MACH_SEM_PENDING (-1)
#define FUTEX_WAIT_BITSET_PRIVATE (9 | FUTEX_PRIVATE_FLAG)

/* Standalone mach_sem_test links mach.c without ipc.c and probes the futex
 * path below. When ipc.c is linked (target dylib and cross-process tests),
 * semaphores live in ipc.c as PORT_KOBJECT_SEMAPHORE eventfd ports so they
 * can travel over cross-process Mach messages. */
#if !defined(__APPLE__)
#pragma weak ipc_sem_create
#pragma weak ipc_sem_destroy
#pragma weak ipc_sem_signal
#pragma weak ipc_sem_signal_all
#pragma weak ipc_sem_signal_thread
#pragma weak ipc_sem_wait
#define MACH_HAVE_IPC_SEM(fn) ((fn) != NULL)
#else
#define MACH_HAVE_IPC_SEM(fn) 1
#endif

struct mach_timespec {
    uint32_t tv_sec;
    int32_t tv_nsec;
};

/* The waiting call owns this node on its stack. The table lock protects the
 * list, result and lifetime, including the waker's last futex syscall. */
struct mach_sem_waiter {
    struct mach_sem_waiter *prev, *next;
    uint32_t thread;
    int result;
};

struct mach_sem {
    uint32_t id;
    int lifo;
    uint64_t permits;
    struct mach_sem_waiter *first, *last;
};
#define MAX_MACH_SEMS 512
static struct mach_sem g_mach_sems[MAX_MACH_SEMS];
/* ipc.c also produces names like 0x5003 (entry 80, generation 3).
 * Use a disjoint range and fail on exhaustion rather than alias a stale name. */
static uint32_t g_sem_counter = 0x01000000;
static uint32_t g_mach_sem_lock = 0;

static inline void mach_sem_lock(void) {
    /* Same 0/free, 1/held, 2/contended protocol as thread.c's unfair buckets. */
    uint32_t unlocked = 0;
    lsk_kenter();
    if (__atomic_compare_exchange_n(&g_mach_sem_lock, &unlocked, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    while (__atomic_exchange_n(&g_mach_sem_lock, 2, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, (long)&g_mach_sem_lock, FUTEX_WAIT_PRIVATE, 2, 0);
}

static inline void mach_sem_unlock(void) {
    if (__atomic_exchange_n(&g_mach_sem_lock, 0, __ATOMIC_RELEASE) == 2)
        sys3(SYS_futex, (long)&g_mach_sem_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

static struct mach_sem *mach_sem_lookup_locked(uint32_t id) {
    if (id == 0) return 0;
    for (int i = 0; i < MAX_MACH_SEMS; i++) {
        if (g_mach_sems[i].id == id) return &g_mach_sems[i];
    }
    return 0;
}

int lsk_semaphore_create(uint32_t task, uint32_t *semaphore, int policy, int value) __asm__("_semaphore_create");
int lsk_semaphore_create(uint32_t task, uint32_t *semaphore, int policy, int value) {
    if (!semaphore) return KERN_INVALID_ARGUMENT;
    *semaphore = MACH_PORT_NULL;
    /* SYNC_POLICY_USER_MASK: LIFO (2) and the legacy PREPOST bit (4). */
    if (!task || !lsk_mach_task_is_self(task) || value < 0 || (policy & ~6)) return KERN_INVALID_ARGUMENT;
    if (MACH_HAVE_IPC_SEM(ipc_sem_create)) return ipc_sem_create(policy, value, semaphore);
    mach_sem_lock();
    for (int i = 0; i < MAX_MACH_SEMS && g_sem_counter != MACH_PORT_DEAD; i++) {
        struct mach_sem *s = &g_mach_sems[i];
        if (!s->id) {
            s->id = g_sem_counter++;
            s->permits = (uint64_t)value;
            s->lifo = policy & 2;
            *semaphore = s->id;
            mach_sem_unlock();
            return KERN_SUCCESS;
        }
    }
    mach_sem_unlock();
    return KERN_RESOURCE_SHORTAGE;
}

static void mach_sem_unlink_locked(struct mach_sem *s, struct mach_sem_waiter *w) {
    if (w->prev) w->prev->next = w->next;
    else s->first = w->next;
    if (w->next) w->next->prev = w->prev;
    else s->last = w->prev;
}

static void mach_sem_wake_locked(struct mach_sem *s, struct mach_sem_waiter *w, int result) {
    mach_sem_unlink_locked(s, w);
    __atomic_store_n(&w->result, result, __ATOMIC_RELAXED);
    sys3(SYS_futex, (long)&w->result, FUTEX_WAKE_PRIVATE, 1);
}

static void mach_sem_signal_locked(struct mach_sem *s) {
    if (s->first) mach_sem_wake_locked(s, s->lifo ? s->last : s->first, KERN_SUCCESS);
    else s->permits++;
}

int lsk_semaphore_destroy(uint32_t task, uint32_t semaphore) __asm__("_semaphore_destroy");
int lsk_semaphore_destroy(uint32_t task, uint32_t semaphore) {
    if (!task || !lsk_mach_task_is_self(task)) return KERN_INVALID_ARGUMENT;
    if (MACH_HAVE_IPC_SEM(ipc_sem_destroy)) return ipc_sem_destroy(semaphore);
    mach_sem_lock();
    struct mach_sem *s = mach_sem_lookup_locked(semaphore);
    if (s) {
        while (s->first) mach_sem_wake_locked(s, s->first, KERN_TERMINATED);
        s->id = 0;
    }
    mach_sem_unlock();
    return s ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
}

int lsk_semaphore_signal(uint32_t semaphore) __asm__("_semaphore_signal");
int lsk_semaphore_signal(uint32_t semaphore) {
    if (MACH_HAVE_IPC_SEM(ipc_sem_signal)) return ipc_sem_signal(semaphore);
    mach_sem_lock();
    struct mach_sem *s = mach_sem_lookup_locked(semaphore);
    if (s) mach_sem_signal_locked(s);
    mach_sem_unlock();
    return s ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
}

int lsk_semaphore_signal_all(uint32_t semaphore) __asm__("_semaphore_signal_all");
int lsk_semaphore_signal_all(uint32_t semaphore) {
    if (MACH_HAVE_IPC_SEM(ipc_sem_signal_all)) return ipc_sem_signal_all(semaphore);
    mach_sem_lock();
    struct mach_sem *s = mach_sem_lookup_locked(semaphore);
    if (s) {
        while (s->first) mach_sem_wake_locked(s, s->first, KERN_SUCCESS);
    }
    mach_sem_unlock();
    return s ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
}

int lsk_semaphore_signal_thread(uint32_t semaphore, uint32_t thread) __asm__("_semaphore_signal_thread");
int lsk_semaphore_signal_thread(uint32_t semaphore, uint32_t thread) {
    if (thread) {
        uint32_t kind;
        if (ipc_port_kernel_object(lsk_mach_task_self(), thread, &kind, NULL) || kind != PORT_KOBJECT_THREAD)
            return KERN_INVALID_ARGUMENT;
    }
    if (MACH_HAVE_IPC_SEM(ipc_sem_signal_thread)) return ipc_sem_signal_thread(semaphore, thread);
    mach_sem_lock();
    struct mach_sem *s = mach_sem_lookup_locked(semaphore);
    int kr = KERN_INVALID_ARGUMENT;
    if (s) {
        struct mach_sem_waiter *w = s->lifo ? s->last : s->first;
        while (w && thread && w->thread != thread) w = s->lifo ? w->prev : w->next;
        kr = w ? KERN_SUCCESS : KERN_NOT_WAITING;
        if (w) mach_sem_wake_locked(s, w, KERN_SUCCESS);
    }
    mach_sem_unlock();
    return kr;
}

static int mach_sem_wait(uint32_t name, const uint32_t *signal_name, const struct mach_timespec *timeout) {
    if (MACH_HAVE_IPC_SEM(ipc_sem_wait)) {
        return ipc_sem_wait(name, signal_name, timeout != NULL,
                            timeout ? timeout->tv_sec : 0,
                            timeout ? timeout->tv_nsec : 0);
    }
    struct { long sec, nsec; } deadline;
    int poll = timeout && !timeout->tv_sec && !timeout->tv_nsec;
    if (timeout && !poll) {
        if ((uint32_t)timeout->tv_nsec >= 1000000000U) return KERN_INVALID_VALUE;
        if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&deadline) < 0) return KERN_FAILURE;
        deadline.sec += timeout->tv_sec;
        deadline.nsec += timeout->tv_nsec;
        if (deadline.nsec >= 1000000000L) {
            deadline.nsec -= 1000000000L;
            deadline.sec++;
        }
    }

    mach_sem_lock();
    struct mach_sem *s = mach_sem_lookup_locked(name);
    struct mach_sem *signal = signal_name ? mach_sem_lookup_locked(*signal_name) : NULL;
    if (!s || (signal_name && !signal)) {
        mach_sem_unlock();
        return KERN_INVALID_ARGUMENT;
    }

    struct mach_sem_waiter waiter = { .result = MACH_SEM_PENDING };
    if (s->permits) {
        s->permits--;
        waiter.result = KERN_SUCCESS;
    } else if (poll) {
        waiter.result = KERN_OPERATION_TIMED_OUT;
    } else {
        waiter.thread = lsk_mach_thread_self();
        waiter.prev = s->last;
        if (s->last) s->last->next = &waiter;
        else s->first = &waiter;
        s->last = &waiter;
    }
    /* XNU registers the wait (or decides the poll result) BEFORE posting. */
    if (signal) mach_sem_signal_locked(signal);

    while (waiter.result == MACH_SEM_PENDING) {
        mach_sem_unlock();
        /* WAIT uses a relative timeout. WAIT_BITSET without CLOCK_REALTIME
         * uses the same absolute monotonic deadline even after EINTR. */
        long ret = sys6(SYS_futex, (long)&waiter.result, FUTEX_WAIT_BITSET_PRIVATE,
                        MACH_SEM_PENDING, timeout ? (long)&deadline : 0, 0, UINT32_MAX);
        mach_sem_lock();
        if (waiter.result == MACH_SEM_PENDING && ret < 0 && ret != -4 /* EINTR */ && ret != -11 /* EAGAIN */) {
            /* Still linked, so s cannot have been destroyed or recycled. */
            mach_sem_unlink_locked(s, &waiter);
            waiter.result = ret == -110 /* ETIMEDOUT */ ? KERN_OPERATION_TIMED_OUT : KERN_FAILURE;
        }
    }
    mach_sem_unlock();
    return waiter.result;
}

int lsk_semaphore_wait(uint32_t semaphore) __asm__("_semaphore_wait");
int lsk_semaphore_wait(uint32_t semaphore) {
    return mach_sem_wait(semaphore, NULL, NULL);
}

int lsk_semaphore_timedwait(uint32_t semaphore, struct mach_timespec wait_time) __asm__("_semaphore_timedwait");
int lsk_semaphore_timedwait(uint32_t semaphore, struct mach_timespec wait_time) {
    return mach_sem_wait(semaphore, NULL, &wait_time);
}

int lsk_semaphore_wait_signal(uint32_t wait_sem, uint32_t sig_sem) __asm__("_semaphore_wait_signal");
int lsk_semaphore_wait_signal(uint32_t wait_sem, uint32_t sig_sem) {
    return mach_sem_wait(wait_sem, &sig_sem, NULL);
}

int lsk_semaphore_timedwait_signal(uint32_t wait_sem, uint32_t sig_sem, struct mach_timespec wait_time) __asm__("_semaphore_timedwait_signal");
int lsk_semaphore_timedwait_signal(uint32_t wait_sem, uint32_t sig_sem, struct mach_timespec wait_time) {
    return mach_sem_wait(wait_sem, &sig_sem, &wait_time);
}

/* The trap symbols are also callable from userspace. Only the public timed
 * wrappers pack mach_timespec_t into one register; traps take two scalars. */
int lsk_semaphore_signal_trap(uint32_t sem) __asm__("_semaphore_signal_trap");
int lsk_semaphore_signal_trap(uint32_t sem) {
    return lsk_semaphore_signal(sem);
}

int lsk_semaphore_signal_all_trap(uint32_t sem) __asm__("_semaphore_signal_all_trap");
int lsk_semaphore_signal_all_trap(uint32_t sem) {
    return lsk_semaphore_signal_all(sem);
}

int lsk_semaphore_signal_thread_trap(uint32_t sem, uint32_t thread) __asm__("_semaphore_signal_thread_trap");
int lsk_semaphore_signal_thread_trap(uint32_t sem, uint32_t thread) {
    return lsk_semaphore_signal_thread(sem, thread);
}

int lsk_semaphore_wait_trap(uint32_t sem) __asm__("_semaphore_wait_trap");
int lsk_semaphore_wait_trap(uint32_t sem) {
    return lsk_semaphore_wait(sem);
}

int lsk_semaphore_wait_signal_trap(uint32_t wait, uint32_t signal) __asm__("_semaphore_wait_signal_trap");
int lsk_semaphore_wait_signal_trap(uint32_t wait, uint32_t signal) {
    return lsk_semaphore_wait_signal(wait, signal);
}

int lsk_semaphore_timedwait_trap(uint32_t sem, uint32_t sec, int32_t nsec) __asm__("_semaphore_timedwait_trap");
int lsk_semaphore_timedwait_trap(uint32_t sem, uint32_t sec, int32_t nsec) {
    return lsk_semaphore_timedwait(sem, (struct mach_timespec){sec, nsec});
}

int lsk_semaphore_timedwait_signal_trap(uint32_t wait, uint32_t signal, uint32_t sec, int32_t nsec) __asm__("_semaphore_timedwait_signal_trap");
int lsk_semaphore_timedwait_signal_trap(uint32_t wait, uint32_t signal, uint32_t sec, int32_t nsec) {
    return lsk_semaphore_timedwait_signal(wait, signal, (struct mach_timespec){sec, nsec});
}

/* Vouchers */
/* __libkernel_voucher_init (init.c) installs a process-lifetime table at
 * startup. Keep its external declaration and the version-1 callback ABI. */
const uintptr_t *g_voucher_table = 0;
struct voucher_state;
struct voucher_functions {
    unsigned long version;
    int (*set)(mach_msg_header_t *);
    void (*clear)(mach_msg_header_t *);
    struct voucher_state *(*adopt)(mach_msg_header_t *);
    void (*revert)(struct voucher_state *);
};

int lsk_voucher_mach_msg_set(mach_msg_header_t *msg) __asm__("_voucher_mach_msg_set");
int lsk_voucher_mach_msg_set(mach_msg_header_t *msg) {
    const struct voucher_functions *tbl = (const void *)g_voucher_table;
    return tbl && tbl->set ? tbl->set(msg) : 0;
}

void lsk_voucher_mach_msg_clear(mach_msg_header_t *msg) __asm__("_voucher_mach_msg_clear");
void lsk_voucher_mach_msg_clear(mach_msg_header_t *msg) {
    const struct voucher_functions *tbl = (const void *)g_voucher_table;
    if (tbl && tbl->clear) tbl->clear(msg);
}

uint32_t lsk_voucher_mach_msg_get(void *msg) __asm__("_voucher_mach_msg_get");
uint32_t lsk_voucher_mach_msg_get(void *msg) {
    (void)msg;
    return 0;
}

int lsk_mach_voucher_deallocate(uint32_t name) __asm__("_mach_voucher_deallocate");
int lsk_mach_voucher_deallocate(uint32_t name) {
    return ipc_port_deallocate(lsk_mach_task_self(), name);
}

struct voucher_state *lsk_voucher_mach_msg_adopt(mach_msg_header_t *msg) __asm__("_voucher_mach_msg_adopt");
struct voucher_state *lsk_voucher_mach_msg_adopt(mach_msg_header_t *msg) {
    const struct voucher_functions *tbl = (const void *)g_voucher_table;
    if (tbl && tbl->adopt) return tbl->adopt(msg);
    return (struct voucher_state *)UINTPTR_MAX; /* VOUCHER_MACH_MSG_STATE_UNCHANGED */
}

void lsk_voucher_mach_msg_revert(struct voucher_state *state) __asm__("_voucher_mach_msg_revert");
void lsk_voucher_mach_msg_revert(struct voucher_state *state) {
    const struct voucher_functions *tbl = (const void *)g_voucher_table;
    if (tbl && tbl->revert) tbl->revert(state);
}

int lsk_mach_generate_activity_id(uint32_t target, int count, uint64_t *activity_id) __asm__("_mach_generate_activity_id");
int lsk_mach_generate_activity_id(uint32_t target, int count, uint64_t *activity_id) {
    (void)target;
    static uint64_t g_act_id = 1000;
    if (count <= 0 || count > 16 /* MACH_ACTIVITY_ID_COUNT_MAX */) return KERN_INVALID_ARGUMENT;
    if (!activity_id) return KERN_INVALID_ADDRESS;
    /* Reserve count consecutive IDs; the trap copies out only their base. */
    *activity_id = __atomic_fetch_add(&g_act_id, (uint64_t)count, __ATOMIC_RELAXED);
    return KERN_SUCCESS;
}

/* host_get_special_port: unprivileged tasks get no host special ports. libdispatch
 * (_dispatch_mach_host_port_init, 0x1be0325c0) treats KERN_INVALID_ARGUMENT (4) as a normal outcome. */
int lsk_host_get_special_port(uint32_t host, int node, int which, uint32_t *port) __asm__("_host_get_special_port");
int lsk_host_get_special_port(uint32_t host, int node, int which, uint32_t *port) {
    (void)host; (void)node; (void)which;
    if (port) *port = 0;
    return 4; /* KERN_INVALID_ARGUMENT */
}

/* host_get_io_main: with IOSWINE_IOKIT=1 hand out our in-process IOKit master port (iokit.c / iosurface.c,
 * Muse task 005); otherwise KERN_INVALID_ARGUMENT as before (IOKit clients then see "no IOKit"). */
extern const char *lsk_getenv(const char *name);
extern int iosurface_init(void);
extern uint32_t iokit_master_port(void);
int lsk_host_get_io_main(uint32_t host, uint32_t *main_port) __asm__("_host_get_io_main");
int lsk_host_get_io_main(uint32_t host, uint32_t *main_port) {
    (void)host;
    if (!main_port) return 4;
    *main_port = 0;
    if (!lsk_getenv("IOSWINE_IOKIT")) return 4; /* KERN_INVALID_ARGUMENT */
    if (iosurface_init() != 0) return 5;        /* KERN_FAILURE */
    *main_port = iokit_master_port();
    return *main_port ? 0 : 5;
}

int lsk_mig_strncpy_zerofill(char *dest, const char *src, int len) __asm__("_mig_strncpy_zerofill");
int lsk_mig_strncpy_zerofill(char *dest, const char *src, int len) {
    if (!dest || len <= 0) return 0;
    if (len == 1) {
        dest[0] = '\0';
        return (src && src[0] == '\0') ? 1 : 1;
    }
    int copied_len = 0;
    int hit_null = (src == NULL);
    for (int i = 0; i < len - 1; i++) {
        if (!hit_null) {
            char c = src[i];
            dest[i] = c;
            if (c == '\0') {
                hit_null = 1;
                copied_len = i + 1;
            }
        } else {
            dest[i] = '\0';
        }
    }
    dest[len - 1] = '\0';
    return hit_null ? copied_len : len;
}

int lsk_mig_strncpy(char *dest, const char *src, int len) __asm__("_mig_strncpy");
int lsk_mig_strncpy(char *dest, const char *src, int len) {
    if (!dest || len <= 0) return 0;
    for (int i = 0; i < len; i++) {
        if (!src) {
            dest[i] = '\0';
            return i + 1;
        }
        char c = src[i];
        dest[i] = c;
        if (c == '\0') return i + 1;
    }
    dest[len - 1] = '\0';
    return len;
}

/* host_create_mach_voucher: libdispatch (_voucher_init path, 0x1be034004) crashes on any error, so hand out a
 * real port name (receive + send right, never receives anything). Voucher attributes are ignored. */
int lsk_host_create_mach_voucher(uint32_t host, void *recipes, uint32_t size, uint32_t *voucher) __asm__("_host_create_mach_voucher");
int lsk_host_create_mach_voucher(uint32_t host, void *recipes, uint32_t size, uint32_t *voucher) {
    (void)host; (void)recipes; (void)size;
    if (!voucher) return KERN_INVALID_ARGUMENT;
    mach_port_options_t opts = { .flags = MPO_INSERT_SEND_RIGHT };
    return ipc_port_construct(ipc_task_self(), &opts, 0, voucher);
}

/* task_name_for_pid: our own pid -> the task self name (0x103); other pids do not exist for us. */
int lsk_task_name_for_pid(uint32_t target_tport, int pid, uint32_t *tn) __asm__("_task_name_for_pid");
int lsk_task_name_for_pid(uint32_t target_tport, int pid, uint32_t *tn) {
    (void)target_tport;
    if (!tn) return 4;
    if (pid == (int)sys0(SYS_getpid)) { *tn = 0x103; return 0; }
    *tn = 0;
    return 5; /* KERN_FAILURE */
}

/* mach_error_string / mach_error_type: minimal (callers only log the text). */
const char *lsk_mach_error_string(int err) __asm__("_mach_error_string");
const char *lsk_mach_error_string(int err) {
    switch (err) {
    case 0: return "(os/kern) successful";
    case 4: return "(os/kern) invalid argument";
    case 5: return "(os/kern) failure";
    case 15: return "(os/kern) invalid name";
    default: return "(ioswine) mach error";
    }
}
const char *lsk_mach_error_type(int err) __asm__("_mach_error_type");
const char *lsk_mach_error_type(int err) { (void)err; return "(os/kern)"; }

/* host_request_notification(host, type, port): libdispatch asks for calendar-change
 * notifications (HOST_NOTIFY_CALENDAR_CHANGE). Nothing ever changes the wall clock under us,
 * so accept and never notify. */
int lsk_host_request_notification(uint32_t host, int type, uint32_t port) __asm__("_host_request_notification");
int lsk_host_request_notification(uint32_t host, int type, uint32_t port) {
    (void)host; (void)type; (void)port;
    return 0;
}

/* pid_for_task: only our own task port maps to a pid. */
int lsk_pid_for_task(uint32_t task, int *pid) __asm__("_pid_for_task");
int lsk_pid_for_task(uint32_t task, int *pid) {
    if (!pid) return KERN_INVALID_ARGUMENT;
    if (task != 0 && (task == lsk_mach_task_self() || task == 0x103)) {
        *pid = (int)sys0(SYS_getpid);
        return KERN_SUCCESS;
    }
    *pid = -1;
    return KERN_FAILURE;
}

/* Per-CPU "cpuN" lines of /proc/stat in Darwin user/system/idle/nice order.
 * Returns the number of CPUs written (at most max). */
static unsigned mach_percpu_ticks(uint32_t (*ticks)[4], unsigned max) {
    char buf[8192];
    long n = mach_read_proc("/proc/stat", buf, sizeof(buf));
    if (n <= 0) return 0;
    unsigned count = 0;
    for (const char *line = buf; *line && count < max;) {
        const char *end = line;
        while (*end && *end != '\n') end++;
        if (line[0] == 'c' && line[1] == 'p' && line[2] == 'u' && line[3] >= '0' && line[3] <= '9') {
            const char *p = line + 3;
            while (*p >= '0' && *p <= '9') p++;
            uint32_t f[8] = {0};
            unsigned i = 0;
            for (; i < 8 && p < end; i++) {
                while (*p == ' ') p++;
                if (*p < '0' || *p > '9') break;
                do { f[i] = f[i] * 10u + (uint32_t)(*p++ - '0'); } while (*p >= '0' && *p <= '9');
            }
            if (i >= 4) {
                ticks[count][0] = f[0];
                ticks[count][1] = f[2] + f[5] + f[6];
                ticks[count][2] = f[3] + f[4];
                ticks[count][3] = f[1];
                count++;
            }
        }
        if (!*end) break;
        line = end + 1;
    }
    return count;
}

#define LSK_MAX_CPUS 64

/* host_processor_info: the out array is vm_allocate'd in our task and the
 * caller releases it with vm_deallocate, as with the MIG reply on Darwin. */
int lsk_host_processor_info(uint32_t host, int flavor, uint32_t *out_count,
                            uint64_t *out_info, uint32_t *out_info_cnt) __asm__("_host_processor_info");
int lsk_host_processor_info(uint32_t host, int flavor, uint32_t *out_count,
                            uint64_t *out_info, uint32_t *out_info_cnt) {
    (void)host;
    if (!out_count || !out_info || !out_info_cnt) return KERN_INVALID_ARGUMENT;
    uint32_t ticks[LSK_MAX_CPUS][4];
    unsigned ncpu = mach_percpu_ticks(ticks, LSK_MAX_CPUS);
    if (ncpu == 0) {
        ncpu = 1;
        if (mach_cpu_ticks(ticks[0]) != KERN_SUCCESS) {
            ticks[0][0] = ticks[0][1] = ticks[0][2] = ticks[0][3] = 0;
        }
    }
    unsigned words;
    if (flavor == 1 /* PROCESSOR_BASIC_INFO */) words = 5;
    else if (flavor == 2 /* PROCESSOR_CPU_LOAD_INFO */) words = 4;
    else return KERN_INVALID_ARGUMENT;

    uint64_t addr = 0;
    uint64_t size = (uint64_t)ncpu * words * sizeof(uint32_t);
    int kr = mach_vm_allocate(lsk_mach_task_self(), &addr, size, 1 /* VM_FLAGS_ANYWHERE */);
    if (kr != KERN_SUCCESS) return kr;
    uint32_t *out = (uint32_t *)(uintptr_t)addr;
    for (unsigned c = 0; c < ncpu; c++) {
        uint32_t *w = out + c * words;
        if (flavor == 1) {
            w[0] = 0x0100000C; /* CPU_TYPE_ARM64 */
            w[1] = 2;          /* CPU_SUBTYPE_ARM64E */
            w[2] = 1;          /* running */
            w[3] = c;          /* slot_num */
            w[4] = c == 0;     /* is_master */
        } else {
            for (unsigned i = 0; i < 4; i++) w[i] = ticks[c][i];
        }
    }
    *out_count = ncpu;
    *out_info = addr;
    *out_info_cnt = ncpu * words;
    return KERN_SUCCESS;
}

/* mach_error(str, err): libc prints "str error_string (hex)" to stderr. */
void lsk_mach_error(const char *str, int err) __asm__("_mach_error");
void lsk_mach_error(const char *str, int err) {
    char buf[256];
    unsigned n = 0;
    const char *parts[2] = { str ? str : "", lsk_mach_error_string(err) };
    for (unsigned k = 0; k < 2; k++) {
        for (const char *p = parts[k]; *p && n < sizeof(buf) - 16; p++) buf[n++] = *p;
        buf[n++] = ' ';
    }
    buf[n++] = '(';
    uint32_t v = (uint32_t)err;
    int started = 0;
    for (int s = 28; s >= 0; s -= 4) {
        unsigned d = (v >> s) & 0xf;
        if (d || started || s == 0) { buf[n++] = "0123456789abcdef"[d]; started = 1; }
    }
    buf[n++] = ')';
    buf[n++] = '\n';
    sys3(SYS_write, 2, (long)buf, n);
}

/* exception_raise: the MIG client for the old exc subsystem. Nobody in the
 * process can receive Mach exceptions (signals carry faults here), so report
 * the request as unsupported instead of pretending a handler ran. */
int lsk_exception_raise(uint32_t port, uint32_t thread, uint32_t task, int exception,
                        const int *code, uint32_t code_cnt) __asm__("_exception_raise");
int lsk_exception_raise(uint32_t port, uint32_t thread, uint32_t task, int exception,
                        const int *code, uint32_t code_cnt) {
    (void)port; (void)thread; (void)task; (void)code; (void)code_cnt;
    mach_gap_flavor("mach.exception_raise", exception, 0);
    return 46; /* KERN_NOT_SUPPORTED */
}
#endif /* !MACH_INSPECTION_HOST_TEST */
