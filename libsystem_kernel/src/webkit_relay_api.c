/* The condition for entering this service is checked against the loader's
 * initial environment. A guest request cannot select an executable, a Linux
 * PID, an inherited fd, or a child environment. */
#ifdef __linux__
#define _GNU_SOURCE 1
#endif
#include "webkit_relay_api.h"
#include "bsd_io.h"
#include "ipc.h"
#include "xpcwire.h"
#ifndef __APPLE__
#pragma weak trust_bridge_helper_socket /* host fixtures without ipc.c */
#endif
const char *trust_bridge_helper_socket(void);
#ifdef __linux__
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>
static long raw(long n, long a, long b, long c, long d, long e, long f) {
    long rc = syscall(n, a, b, c, d, e, f);
    return rc == -1 ? -errno : rc;
}
#else
#include "linux.h"
#define SYS_dup3 24
#define raw sys6
#define SYS_execve 221
#define SYS_wait4 260
#define SYS_close_range 436
#define SYS_sigaltstack 132
#endif
#ifdef __linux__
long webkit_relay_test_uid = -1; /* host tests only: simulate a root UI process */
static long current_uid(int effective) {
    return webkit_relay_test_uid >= 0 ? webkit_relay_test_uid : raw(effective ? SYS_geteuid : SYS_getuid, 0, 0, 0, 0, 0, 0);
}
#else
static long current_uid(int effective) { return sys6(effective ? SYS_geteuid : SYS_getuid, 0, 0, 0, 0, 0, 0); }
#endif
#define CALL(n,a,b,c,d,e) raw(SYS_##n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),0)

enum { CHILDREN = 16, CHILD_FD = 3, SIGCHLD_LINUX = 17, SIGTERM_LINUX = 15, SIGKILL_LINUX = 9 };
static struct { uint32_t token; int pid; } children[CHILDREN]; /* ipc_lock */
static uint32_t sequence;
static int using_webkit_relay;

static int enabled(void) {
    const char *s = lsk_getenv("IOSWINE_WEBKIT_HELPER");
    return s && s[0] == '1' && !s[1];
}

static int reply_trace_enabled(void) {
    const char *s = lsk_getenv("IOSWINE_WEBKIT_REPLY_TRACE");
    return s && s[0] == '1' && !s[1];
}

int webkit_relay_tracing(void) {
    return __atomic_load_n(&using_webkit_relay, __ATOMIC_ACQUIRE) && reply_trace_enabled();
}

/* Selected entries of the 23G90 WebKit message description table. These
 * are wire names, not callbacks or evidence that the peer decoded the body. */
static const char *coreipc_name(uint16_t id) {
    switch (id) {
    case 21: return "AuxiliaryProcess_ShutDown";
    case 47: return "DrawingArea_DispatchAfterEnsuringDrawing";
    case 48: return "DrawingArea_DispatchAfterEnsuringDrawingReply";
    case 49: return "DrawingArea_DisplayDidRefresh";
    case 80: return "GPUProcessConnection_DidInitialize";
    case 96: return "GPUProcess_CreateGPUConnectionToWebProcess";
    case 99: return "GPUProcess_InitializeGPUProcess";
    case 560: return "NetworkConnectionToWebProcess_PageLoadCompleted";
    case 578: return "NetworkConnectionToWebProcess_RemoveLoadIdentifier";
    case 587: return "NetworkConnectionToWebProcess_ScheduleResourceLoad";
    case 615: return "NetworkContentRuleListManager_AddContentRuleLists";
    case 695: return "NetworkProcessProxy_TerminateWebProcess";
    case 705: return "NetworkProcess_AddWebsiteDataStore";
    case 747: return "NetworkProcess_CreateNetworkConnectionToWebProcess";
    case 748: return "NetworkProcess_CreateNetworkConnectionToWebProcessReply";
    case 809: return "NetworkProcess_InitializeNetworkProcess";
    case 810: return "NetworkProcess_InitializeNetworkProcessReply";
    case 846: return "NetworkProcess_PrepareToSuspend";
    case 847: return "NetworkProcess_PrepareToSuspendReply";
    case 848: return "NetworkProcess_ProcessDidResume";
    case 1814: return "RemoteLayerTreeDrawingAreaProxy_AsyncSetLayerContents";
    case 1815: return "RemoteLayerTreeDrawingAreaProxy_CommitLayerTree";
    case 1816: return "RemoteLayerTreeDrawingAreaProxy_NotifyPendingCommitLayerTree";
    case 2645: return "WebFrame_CreateProvisionalFrame";
    case 2648: return "WebFrame_DestroyProvisionalFrame";
    case 2842: return "WebPageProxy_ContentRuleListNotification";
    case 2846: return "WebPageProxy_DecidePolicyForNavigationActionAsync";
    case 2847: return "WebPageProxy_DecidePolicyForNavigationActionAsyncReply";
    case 2848: return "WebPageProxy_DecidePolicyForNewWindowAction";
    case 2850: return "WebPageProxy_DecidePolicyForResponse";
    case 2851: return "WebPageProxy_DecidePolicyForResponseReply";
    case 2866: return "WebPageProxy_DidCommitLoadForFrame";
    case 2870: return "WebPageProxy_DidCreateSubframe";
    case 2876: return "WebPageProxy_DidFailLoadForFrame";
    case 2877: return "WebPageProxy_DidFailProvisionalLoadForFrame";
    case 2879: return "WebPageProxy_DidFinishDocumentLoadForFrame";
    case 2880: return "WebPageProxy_DidFinishLoadForFrame";
    case 2883: return "WebPageProxy_DidFinishProgress";
    case 2885: return "WebPageProxy_DidFirstLayoutForFrame";
    case 2897: return "WebPageProxy_DidReachLayoutMilestone";
    case 2901: return "WebPageProxy_DidReceiveServerRedirectForProvisionalLoadForFrame";
    case 2909: return "WebPageProxy_DidStartProgress";
    case 2910: return "WebPageProxy_DidStartProvisionalLoadForFrame";
    case 3207: return "WebPage_Close";
    case 3458: return "WebPage_LoadData";
    case 3460: return "WebPage_LoadDidCommitInAnotherProcess";
    case 3461: return "WebPage_LoadRequest";
    case 3462: return "WebPage_LoadRequestWaitingForProcessLaunch";
    case 3573: return "WebPage_RunJavaScriptInFrameInScriptWorld";
    case 3574: return "WebPage_RunJavaScriptInFrameInScriptWorldReply";
    case 3595: return "WebPage_SetActivityState";
    case 3596: return "WebPage_SetActivityStateReply";
    case 3837: return "WebProcessProxy_CreateGPUProcessConnection";
    case 3838: return "WebProcessProxy_CreateLogStream";
    case 3839: return "WebProcessProxy_CreateLogStreamReply";
    case 3880: return "WebProcess_CreateWebPage";
    case 3909: return "WebProcess_InitializeWebProcess";
    case 3910: return "WebProcess_InitializeWebProcessReply";
    case 3920: return "WebProcess_PrepareToSuspend";
    case 3921: return "WebProcess_PrepareToSuspendReply";
    case 3923: return "WebProcess_ProcessDidResume";
    case 3995: return "WebResourceLoader_ContentFilterDidBlockLoad";
    case 3997: return "WebResourceLoader_DidFailResourceLoad";
    case 3999: return "WebResourceLoader_DidFinishResourceLoad";
    case 4000: return "WebResourceLoader_DidReceiveData";
    case 4001: return "WebResourceLoader_DidReceiveResource";
    case 4002: return "WebResourceLoader_DidReceiveResponse";
    case 4006: return "WebResourceLoader_StopLoadingAfterXFrameOptionsOrContentSecurityPolicyDenied";
    case 4008: return "WebResourceLoader_WillSendRequest";
    case 4009: return "WebResourceLoader_WillSendRequestReply";
    case 4195: return "WebUserContentController_AddContentRuleLists";
    case 4198: return "WebUserContentController_AddUserScripts";
    case 4210: return "CancelSyncMessageReply";
    case 4211: return "InitializeConnection";
    case 4213: return "ProcessOutOfStreamMessage";
    case 4214: return "SetStreamDestinationID";
    case 4215: return "SyncMessageReply";
    case 4240: return "NetworkConnectionToWebProcess_PerformSynchronousLoad";
    case 4377: return "WebPageProxy_DecidePolicyForNavigationActionSync";
    case 4451: return "WebProcessProxy_GetNetworkProcessConnection";
    case 4453: return "WebProcessProxy_ShouldTerminate";
    default: return NULL;
    }
}

/* Unlisted IDs are still traced as "CoreIPC#<id>" so a stalled exchange
 * shows the last frame each side sent. The caller prints the name right
 * away, so a small ring of buffers is enough. */
static const char *coreipc_id_name(uint16_t id) {
    static char ring[8][16];
    static unsigned next;
    const char *known = coreipc_name(id);
    if (known) return known;
    char *b = ring[__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % 8];
    static const char prefix[] = "CoreIPC#";
    __builtin_memcpy(b, prefix, sizeof(prefix) - 1);
    char digits[5];
    int n = 0;
    do { digits[n++] = (char)('0' + id % 10); id /= 10; } while (id);
    char *q = b + sizeof(prefix) - 1;
    while (n) *q++ = digits[--n];
    *q = 0;
    return b;
}

enum { COREIPC_INLINE = 0x0dba0dba, COREIPC_OOL = 0x0dba1dba };

/* Called after relay_deliver has imported every descriptor. An OOL body is
 * a local, relay-owned copy, never the address from the peer's packet. */
static const char *coreipc_frame_name(const mach_msg_header_t *h, uint32_t size) {
    const uint8_t *p = (const uint8_t *)(h + 1);
    uint8_t prefix[4];
    size -= sizeof(*h);
    int ool = h->msgh_id == COREIPC_OOL;
    if (h->msgh_bits & MACH_MSGH_BITS_COMPLEX) {
        uint32_t count;
        if (size < sizeof(count)) return NULL;
        __builtin_memcpy(&count, p, sizeof(count));
        p += sizeof(count);
        size -= sizeof(count);
        if (!count) return NULL;
        uint32_t ports = count - ool;
        if (ports > size / sizeof(mach_msg_port_descriptor_t)) return NULL;
        for (uint32_t i = 0; i < ports; ++i) {
            if (p[11] != MACH_MSG_PORT_DESCRIPTOR) return NULL;
            p += sizeof(mach_msg_port_descriptor_t);
            size -= sizeof(mach_msg_port_descriptor_t);
        }
        if (ool) {
            mach_msg_ool_descriptor_t body;
            if (size != sizeof(body)) return NULL;
            __builtin_memcpy(&body, p, sizeof(body));
            if (body.type != MACH_MSG_OOL_DESCRIPTOR || !body.address || body.size < 16 ||
                lsk_copy_bytes(prefix, (const void *)(uintptr_t)body.address, sizeof(prefix))) return NULL;
            p = prefix;
            size = body.size;
        }
    } else if (ool) return NULL;

    /* Encoder: flags at +0, aligned uint16_t MessageName at +2 and
     * uint64_t destinationID at +8. Never print data from the payload. */
    uint16_t id;
    if (size < 16 || p[0] > 15) return NULL;
    __builtin_memcpy(&id, p + 2, sizeof(id));
    return coreipc_id_name(id);
}

const char *webkit_relay_message_name(const void *msg, uint32_t size, uint32_t receive_name) {
    if (!__atomic_load_n(&using_webkit_relay, __ATOMIC_ACQUIRE)) return NULL;
    const mach_msg_header_t *h = msg;
    if (!h || size < sizeof(*h) || size != h->msgh_size) return NULL;
    if (h->msgh_id == COREIPC_INLINE || h->msgh_id == COREIPC_OOL)
        return reply_trace_enabled() ? coreipc_frame_name(h, size) : NULL;
    xw_envelope env;
    xw_reader reader;
    xw_value value;
    const char *name;
    uint32_t len;
    if (xw_envelope_parse(msg, size, &env) || env.body_is_ool ||
        xw_reader_init(&reader, env.payload, env.payload_len, env.descs, env.ndescs) ||
        xw_dict_find(&reader, "message-name", &value) || xw_as_string(&value, &name, &len)) return NULL;
    if (len == sizeof("bootstrap") && !__builtin_memcmp(name, "bootstrap", len)) return "bootstrap";
    if (len == sizeof("process-finished-launching") && !__builtin_memcmp(name, "process-finished-launching", len)) {
        if (receive_name && reply_trace_enabled()) kevent_trace_mach_reply(receive_name);
        return "process-finished-launching";
    }
    return NULL;
}

static long wait_child(int pid, int *status, int flags) {
    long rc;
    do { rc = CALL(wait4,pid,status,flags,0,0); } while (rc == -4 /* EINTR */);
    return rc;
}
static void stop_child(int pid) {
    /* ECHILD means already reaped. Never signal that numeric PID. */
    if (wait_child(pid, NULL, 1 /* WNOHANG */) == 0) {
        CALL(kill,pid,SIGKILL_LINUX,0,0,0);
        wait_child(pid, NULL, 0);
    }
}

static const char *const inherited[] = {
    "IOSWINE_SYSROOT", "IOSWINE_DSC", "IOSWINE_TLS", "IOSWINE_LSK", "HOME", "CFFIXED_USER_HOME",
    "TMPDIR", "PTHREAD_MUTEX_USE_ULOCK", "IOSWINE_IOKIT", "IOSWINE_SWIFT_CACHE", "IOSWINE_IPC_TRACE",
    "IOSWINE_WEBKIT_REPLY_TRACE", "IOSWINE_VM_BACKING_TRACE", "IOSWINE_NECP_TRACE", "IOSWINE_NO_DNSSD", "IOSWINE_DNSSD_UDS", "IPHONE_SHARED_RESOURCES_DIRECTORY",
    "IOSWINE_ERRNO_LOG"
};
int webkit_relay_child_locked(uint32_t pid) {
    if (!pid) return 0;
    for (unsigned i = 0; i < CHILDREN; ++i)
        if (children[i].token && children[i].pid == (int)pid) return 1;
    return 0;
}

static size_t string_length(const char *s) { size_t n = 0; while (s[n]) ++n; return n; }
static int make_environment(char **env, char *bytes, size_t capacity, int is_content) {
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof(inherited)/sizeof(*inherited); ++i) {
        const char *name = inherited[i], *value = lsk_getenv(name);
        if (!value) continue;
        size_t key = string_length(name), len = string_length(value);
        if (key + len + 2 > capacity) return 0;
        env[n++] = bytes;
        __builtin_memcpy(bytes, name, key);
        bytes[key] = '=';
        __builtin_memcpy(bytes + key + 1, value, len + 1);
        bytes += key + len + 2;
        capacity -= key + len + 2;
    }
    /* Networking reaches the trust broker only through this process's
     * proxy; WebContent gets no trust socket at all. */
#ifndef __APPLE__
    const char *trust = !is_content && trust_bridge_helper_socket ? trust_bridge_helper_socket() : NULL;
#else
    const char *trust = is_content ? NULL : trust_bridge_helper_socket();
#endif
    static const char trust_key[] = "IOSWINE_TRUST_SOCK=";
    if (trust) {
        size_t len = string_length(trust);
        if (sizeof(trust_key) + len > capacity) return 0;
        env[n++] = bytes;
        __builtin_memcpy(bytes, trust_key, sizeof(trust_key) - 1);
        __builtin_memcpy(bytes + sizeof(trust_key) - 1, trust, len + 1);
    }
    env[n++] = is_content ? "IOSWINE_WEBKIT_ROLE=content" : "IOSWINE_WEBKIT_ROLE=network";
    env[n++] = "IOSWINE_WEBKIT_CHILD_FD=3";
    env[n++] = "JavaScriptCoreUseJIT=0";
    env[n++] = "JSC_useJIT=0";
    env[n++] = "GIGACAGE_ENABLED=0";
    env[n] = NULL;
    return 1;
}

/* Kernels before close_range: enumerate the fork snapshot, including fds
 * above a subsequently lowered RLIMIT_NOFILE. This never scans rlim_max. */
static int close_other_fds(int child_fd, int exec_status) {
    int dir = (int)CALL(openat,-100,"/proc/self/fd",02000000 | 0200000 /* CLOEXEC | DIRECTORY */,0,0);
    if (dir < 0) return 0;
    char buf[1024];
    long n;
    while ((n = CALL(getdents64,dir,buf,sizeof(buf),0,0)) != 0) {
        if (n == -4) continue;
        if (n < 0) break;
        for (long offset = 0; offset < n;) {
            /* linux_dirent64: d_reclen at 16, d_type at 18, d_name at 19. */
            uint16_t len;
            __builtin_memcpy(&len, buf + offset + 16, sizeof(len));
            const char *s = buf + offset + 19;
            if (*s != '.') {
                int fd = 0;
                while (*s >= '0' && *s <= '9') fd = fd * 10 + (*s++ - '0');
                if (!*s && fd > 2 && fd != dir && fd != child_fd && fd != exec_status)
                    CALL(close,fd,0,0,0,0);
            }
            offset += len;
        }
    }
    CALL(close,dir,0,0,0,0);
    return n == 0;
}

/* After fork use only Linux syscalls. In particular do not take a guest
 * allocator/dispatch/IPC lock or run a Darwin atfork handler. */
static void exec_helper(int pair[2], int ack[2], int parent, char **argv, char **env, int is_content) {
    uint64_t term_mask = UINT64_C(1) << (SIGTERM_LINUX - 1);
    unsigned long default_action[4] = {0};
    CALL(close,pair[0],0,0,0,0);
    CALL(close,ack[0],0,0,0,0);
    /* SIGKILL, not SIGTERM: the exec'd helper runs xpc_main, which sets
     * SIGTERM to SIG_IGN, so an orphaned WebContent/Networking otherwise
     * outlives the UI process and keeps writing into its HOME. */
    int ok = !CALL(rt_sigaction,SIGTERM_LINUX,default_action,0,8,0) &&
             !CALL(rt_sigprocmask,1 /* SIG_UNBLOCK */,&term_mask,0,8,0) &&
             !CALL(prctl,1 /* PR_SET_PDEATHSIG */,SIGKILL_LINUX,0,0,0) &&
             CALL(getppid,0,0,0,0,0) == parent &&
             !CALL(prctl,38 /* PR_SET_NO_NEW_PRIVS */,1,0,0,0) &&
             (!is_content || !CALL(prctl,4 /* PR_SET_DUMPABLE */,0,0,0,0));
    if (current_uid(0) == 0 || current_uid(1) == 0) {
        char failed = 1;
        CALL(write,ack[1],&failed,1,0,0);
        CALL(exit_group,126,0,0,0,0);
    }
    /* ack[1] stays CLOEXEC; keep all other UI process descriptors out of the
     * new loader, including the presenter and any unrelated app sockets. */
    if (ok && CALL(close_range,3,UINT32_MAX,4 /* CLOSE_RANGE_CLOEXEC */,0,0))
        ok = close_other_fds(pair[1], ack[1]);
    if (ok && pair[1] != CHILD_FD) {
        ok = CALL(dup3,pair[1],CHILD_FD,0,0,0) == CHILD_FD;
        CALL(close,pair[1],0,0,0,0);
    } else if (ok) ok = !CALL(fcntl,CHILD_FD,2 /* F_SETFD */,0,0,0);
    /* This is the same executable inode selected by IOSWINE_LOADER. Use
     * the kernel's reference so a concurrent rename cannot change it. */
    if (ok) CALL(execve,"/proc/self/exe",argv,env,0,0);
    char failed = 1;
    CALL(write,ack[1],&failed,1,0,0);
    CALL(exit_group,127,0,0,0,0);
    __builtin_unreachable();
}

static int start_helper(unsigned op, struct webkit_relay_result *result) {
    const char *loader = lsk_getenv("IOSWINE_LOADER"), *helper = lsk_getenv("IOSWINE_WEBKIT_HELPER_BIN");
    if (!loader || *loader != '/' || !helper || *helper != '/') return 22;
    if (current_uid(0) == 0 || current_uid(1) == 0) return 1; /* EPERM: never spawn helpers as root */
    /* st_dev and st_ino are the leading two u64s of Linux's LP64 stat on
     * both arm64 and the x86-64 test host. The helper must use this loader:
     * its seccomp IP ranges and the child loader mappings must match. */
    uint64_t selected[32], self[32];
    if (CALL(newfstatat,-100,loader,selected,0,0) || CALL(newfstatat,-100,"/proc/self/exe",self,0,0) ||
        selected[0] != self[0] || selected[1] != self[1]) return 22;
    char *argv[] = {(char *)loader, (char *)helper, op == WK_START_CONTENT ? "WebContent" : "Networking", NULL};
    int is_content = op == WK_START_CONTENT;
    char bytes[16384], *env[sizeof(inherited)/sizeof(*inherited) + 7];
    if (!make_environment(env, bytes, sizeof(bytes), is_content)) return 7; /* E2BIG */
    int pair[2], ack[2];
    if (ipc_relay_pair(pair)) return 24;
    if (CALL(pipe2,ack,02000000 /* O_CLOEXEC */,0,0,0)) {
        CALL(close,pair[0],0,0,0,0); CALL(close,pair[1],0,0,0,0);
        return 24;
    }
    if (ack[1] <= CHILD_FD) { /* stdin/out/err can all be closed */
        int copy = (int)CALL(fcntl,ack[1],1030 /* F_DUPFD_CLOEXEC */,CHILD_FD + 1,0,0);
        CALL(close,ack[1],0,0,0,0);
        if (copy < 0) {
            CALL(close,ack[0],0,0,0,0); CALL(close,pair[0],0,0,0,0); CALL(close,pair[1],0,0,0,0);
            return 24;
        }
        ack[1] = copy;
    }
    int parent = (int)CALL(getpid,0,0,0,0,0);
#ifdef __linux__
    int pid = fork();
#else
    int pid = (int)CALL(clone,SIGCHLD_LINUX,0,0,0,0);
#endif
    if (!pid) exec_helper(pair, ack, parent, argv, env, is_content);
    CALL(close,ack[1],0,0,0,0);
    char failed;
    long n;
    do { n = CALL(read,ack[0],&failed,1,0,0); } while (n == -4);
    CALL(close,ack[0],0,0,0,0);
    /* A successfully exec'd helper can exit without reading its identity
     * marker. Keep its endpoint open until we consume ours: an unread close
     * on SOCK_SEQPACKET otherwise makes our recvmsg fail with ECONNRESET. */
    int registered = pid > 0 && n == 0 && !ipc_relay_parent(pair[0], &result->port);
    CALL(close,pair[1],0,0,0,0);
    if (!registered) {
        CALL(close,pair[0],0,0,0,0);
        if (pid > 0) stop_child(pid);
        return 5;
    }
    ipc_lock();
    for (unsigned i = 0; i < CHILDREN; ++i) {
        if (children[i].pid) continue;
        /* Encode the slot in the low bits so rollover cannot collide with
         * a live handle in another slot. Zero is reserved. */
        if (!(++sequence << 4)) ++sequence;
        result->token = children[i].token = (sequence << 4) | i;
        result->pid = children[i].pid = pid;
        break;
    }
    ipc_unlock();
    if (result->token) {
        __atomic_store_n(&using_webkit_relay, 1, __ATOMIC_RELEASE);
        return 0;
    }
    ipc_port_deallocate(ipc_task_self(), result->port);
    stop_child(pid);
    return 35; /* EAGAIN */
}

/* The LSK crash handler runs on the faulting stack and _sigaltstack is a
 * no-op, so a stack overflow in a helper ends in a silent SIGSEGV (0xb).
 * Give the attaching (main) thread a Linux alternate stack and keep the
 * already installed fault handlers, adding only SA_ONSTACK. */
static void child_crash_altstack(void) {
    enum { ALT = 64 * 1024, SA_ONSTACK_LINUX = 0x08000000 };
    struct { void *sp; int flags; size_t size; } ss = {0};
    struct { void *handler; unsigned long flags; void *restorer; uint64_t mask; } act;
    long base = CALL(mmap,0,ALT,3 /* RW */,0x22 /* PRIVATE|ANONYMOUS */,-1);
    if (base < 0 && base > -4096) return;
    ss.sp = (void *)base;
    ss.size = ALT;
    if (CALL(sigaltstack,&ss,0,0,0,0)) { CALL(munmap,base,ALT,0,0,0); return; }
    static const int sigs[] = {4, 5, 7, 11}; /* ILL TRAP BUS SEGV */
    for (unsigned i = 0; i < sizeof(sigs)/sizeof(*sigs); ++i) {
        if (CALL(rt_sigaction,sigs[i],0,&act,8,0) || (unsigned long)act.handler <= 1) continue;
        act.flags |= SA_ONSTACK_LINUX;
        CALL(rt_sigaction,sigs[i],&act,0,8,0);
    }
}

int webkit_relay_control(void *out, size_t *size, const void *input, size_t input_size) {
    const char *fd = lsk_getenv("IOSWINE_WEBKIT_CHILD_FD");
    int child_mode = fd && fd[0] == '3' && !fd[1];
    if (!child_mode && !enabled()) return 2;
    if (!size) return 22;
    if (!out) { *size = sizeof(struct webkit_relay_result); return 0; }
    if (!input || input_size != sizeof(struct webkit_relay_request) || *size != sizeof(struct webkit_relay_result)) return 22;
    struct webkit_relay_request r;
    struct webkit_relay_result result = {0};
    __builtin_memcpy(&r, input, sizeof(r));
    int rc = 0;
    if (r.op == WK_ATTACH) {
        if (!child_mode || __atomic_exchange_n(&using_webkit_relay, 1, __ATOMIC_ACQ_REL)) return 1;
        if (ipc_relay_child_listener(CHILD_FD, r.port)) { CALL(close,CHILD_FD,0,0,0,0); return 5; }
        child_crash_altstack();
    } else if (child_mode) return 1;
    else if (r.op == WK_START_CONTENT || r.op == WK_START_NETWORK) rc = start_helper(r.op, &result);
    else if ((r.op == WK_STOP || r.op == WK_POLL) && r.token) {
        unsigned i = r.token & 15u;
        ipc_lock();
        int pid = children[i].token == r.token ? children[i].pid : 0;
        if (pid && r.op == WK_POLL) {
            long waited = wait_child(pid, &result.wait_status, 1 /* WNOHANG */);
            if (!waited) result.pid = pid;
            else if (waited == pid) result.token = r.token;
            else if (waited != -10 /* ECHILD */) rc = 5;
        }
        if (pid && !result.pid && !rc) children[i].pid = 0;
        ipc_unlock();
        if (pid && r.op == WK_STOP) stop_child(pid);
    } else return 22;
    if (!rc) __builtin_memcpy(out, &result, sizeof(result));
    return rc;
}

/* 23G90 libxpc (__xpc_copy_entitlements_data, 0x197f90f2c) and Security
 * (SecTaskLoadEntitlements, 0x188eccb84) query peer entitlements via
 * csops_audittoken(pid, CS_OPS_DER_ENTITLEMENTS_BLOB, ...). Both sides of
 * WebKit::XPCEndpoint / WebKit::XPCEndpointClient require the peer to hold
 * com.apple.private.webkit.use-xpc-endpoint == true. */
enum {
    WK_CS_OPS_STATUS                = 0u,
    WK_CS_OPS_ENTITLEMENTS_BLOB     = 7u,
    WK_CS_OPS_DER_ENTITLEMENTS_BLOB = 16u,
    WK_CS_VALID                     = 0x00000001u,
    WK_CS_ADHOC                     = 0x00000002u,
    WK_CS_MAGIC_ENTITLEMENTS        = 0xfade7171u,
    WK_CS_MAGIC_DER_ENTITLEMENTS    = 0xfade7172u,
    WK_ERR_ESRCH                    = 3,
    WK_ERR_EINVAL                   = 22,
    WK_ERR_ERANGE                   = 34
};

static const char wk_ent_use_xpc_endpoint[] = "com.apple.private.webkit.use-xpc-endpoint";
static const char wk_xml_entitlements[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "<key>com.apple.private.webkit.use-xpc-endpoint</key>\n"
    "<true/>\n"
    "</dict>\n"
    "</plist>\n";

enum {
    WK_ENT_KEY_LEN  = sizeof(wk_ent_use_xpc_endpoint) - 1, /* 41 (0x29) */
    WK_DER_PAIR_LEN = 2 + WK_ENT_KEY_LEN + 3,              /* 46 (0x2e) */
    WK_DER_DICT_LEN = 2 + WK_DER_PAIR_LEN,                 /* 48 (0x30) */
    WK_DER_ROOT_LEN = 3 + 2 + WK_DER_DICT_LEN,             /* 53 (0x35) */
    WK_DER_BODY_LEN = 2 + WK_DER_ROOT_LEN                  /* 55 (0x37) */
};
_Static_assert(WK_ENT_KEY_LEN == 41 && WK_DER_ROOT_LEN < 128 && WK_DER_BODY_LEN == 55,
               "WebKit DER entitlement short-form ASN.1 lengths");

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int webkit_peer_authorized(int target_pid, int self_pid) {
    if (target_pid <= 0 || target_pid == self_pid) return 0;
    if (!__atomic_load_n(&using_webkit_relay, __ATOMIC_ACQUIRE)) return 0;
    const char *fd = lsk_getenv("IOSWINE_WEBKIT_CHILD_FD");
    int child_mode = fd && fd[0] == '3' && !fd[1];
    if (!child_mode && !enabled()) return 0;
    int ok = 0;
    ipc_lock();
    if (child_mode) {
        ok = ipc_relay_has_peer_locked((uint32_t)target_pid);
    } else {
        for (unsigned i = 0; i < CHILDREN; ++i) {
            if (children[i].pid == target_pid) {
                ok = 1;
                break;
            }
        }
    }
    ipc_unlock();
    return ok;
}

static int copy_cs_blob(void *useraddr, size_t usersize, uint32_t magic,
                        const void *payload, size_t payload_len) {
    uint32_t total = (uint32_t)(8u + payload_len);
    uint8_t hdr[8];
    if (usersize < sizeof(hdr)) return WK_ERR_ERANGE;
    put_be32(hdr, magic);
    put_be32(hdr + 4, total);
    __builtin_memcpy(useraddr, hdr, sizeof(hdr));
    if (usersize < total) return WK_ERR_ERANGE;
    __builtin_memcpy((uint8_t *)useraddr + sizeof(hdr), payload, payload_len);
    return 0;
}

int webkit_relay_csops(int pid, uint32_t ops, void *useraddr, size_t usersize,
                       const void *audit_token, int *out_errno) {
    if (ops != WK_CS_OPS_STATUS &&
        ops != WK_CS_OPS_ENTITLEMENTS_BLOB &&
        ops != WK_CS_OPS_DER_ENTITLEMENTS_BLOB) {
        return 0;
    }
    int err = 0;
    int self_pid = (int)CALL(getpid,0,0,0,0,0);
    int target_pid = pid == 0 ? self_pid : pid;
    if (!useraddr || pid < 0 || target_pid <= 0) {
        err = WK_ERR_EINVAL;
    } else if (audit_token) {
        uint32_t tok_pid = 0, tok_ver = 0;
        __builtin_memcpy(&tok_pid, (const uint8_t *)audit_token + 20, sizeof(tok_pid));
        __builtin_memcpy(&tok_ver, (const uint8_t *)audit_token + 28, sizeof(tok_ver));
        if (tok_pid != (uint32_t)target_pid || tok_ver != 1u) err = WK_ERR_ESRCH;
    }
    if (!err && ops == WK_CS_OPS_STATUS) {
        if (usersize < sizeof(uint32_t)) {
            err = WK_ERR_ERANGE;
        } else {
            uint32_t flags = webkit_peer_authorized(target_pid, self_pid) ? (WK_CS_VALID | WK_CS_ADHOC) : 0u;
            __builtin_memcpy(useraddr, &flags, sizeof(flags));
        }
    } else if (!err) {
        if (usersize < 8u) {
            err = WK_ERR_ERANGE;
        } else if (!webkit_peer_authorized(target_pid, self_pid)) {
            for (size_t i = 0; i < usersize; ++i) ((uint8_t *)useraddr)[i] = 0;
        } else if (ops == WK_CS_OPS_DER_ENTITLEMENTS_BLOB) {
            uint8_t der[WK_DER_BODY_LEN];
            _Static_assert(11 + WK_ENT_KEY_LEN + 3 == sizeof(der), "CoreEntitlements DER layout");
            der[0] = 0x70; der[1] = WK_DER_ROOT_LEN;           /* [APPLICATION 16] CONSTRUCTED */
            der[2] = 0x02; der[3] = 0x01; der[4] = 0x01;       /* INTEGER 1 (CoreEntitlements v1) */
            der[5] = 0xb0; der[6] = WK_DER_DICT_LEN;           /* [CONTEXT 16] CONSTRUCTED */
            der[7] = 0x30; der[8] = WK_DER_PAIR_LEN;           /* SEQUENCE */
            der[9] = 0x0c; der[10] = WK_ENT_KEY_LEN;           /* UTF8String */
            __builtin_memcpy(der + 11, wk_ent_use_xpc_endpoint, WK_ENT_KEY_LEN);
            der[11 + WK_ENT_KEY_LEN + 0] = 0x01;               /* BOOLEAN */
            der[11 + WK_ENT_KEY_LEN + 1] = 0x01;               /* length 1 */
            der[11 + WK_ENT_KEY_LEN + 2] = 0xff;               /* true */
            err = copy_cs_blob(useraddr, usersize, WK_CS_MAGIC_DER_ENTITLEMENTS, der, sizeof(der));
        } else {
            err = copy_cs_blob(useraddr, usersize, WK_CS_MAGIC_ENTITLEMENTS,
                               wk_xml_entitlements, sizeof(wk_xml_entitlements) - 1);
        }
    }
    if (out_errno) *out_errno = err;
    return 1;
}
