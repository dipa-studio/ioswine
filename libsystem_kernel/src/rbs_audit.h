#pragma once
/* RBSProcessHandle audit token for the app's own handle.
 *
 * The RBS handshake handle from fakerb carries _pid but no "_bsAuditToken"
 * (real runningboardd sends a keyed-archived BaseBoard BSAuditToken there),
 * so -[RBSProcessHandle auditToken] returns all zeros. FrontBoard checks
 * that a handle's pid matches its audit token pid:
 * -[FBProcess _configureIntrinsicsFromHandle:] traps (brk) on the mismatch.
 * UIActivityViewController hits this through SHSheetScene's
 * FBSceneWorkspace -> FBProcessManager, so every share sheet crashed the app.
 *
 * rbs_audit_fill_self keeps any real token; it only fills an all-zero token
 * for a handle whose pid is our own pid, in the layout
 * bsxpc_audit_token_forge and TASK_AUDIT_TOKEN (mach.c) use:
 * auid euid egid ruid rgid pid asid pidversion. */
#include <stdint.h>

typedef struct {
    uint32_t val[8];
} rbs_audit_token;

static inline int rbs_audit_fill_self(rbs_audit_token *tok, int handle_pid, int self_pid,
                                      uint32_t uid, uint32_t euid, uint32_t gid, uint32_t egid) {
    for (unsigned i = 0; i < 8; i++)
        if (tok->val[i])
            return 0;
    if (handle_pid <= 0 || handle_pid != self_pid)
        return 0;
    tok->val[0] = uid;
    tok->val[1] = euid;
    tok->val[2] = egid;
    tok->val[3] = uid;
    tok->val[4] = gid;
    tok->val[5] = (uint32_t)self_pid;
    tok->val[6] = 0;
    tok->val[7] = 1;
    return 1;
}

#if defined(__aarch64__) && !defined(RBS_AUDIT_HOST_TEST) && !defined(SNAPSHOT_HOST_TEST)
/* Included by snapshot.c (snap_function, lsk_sign_fn, snap_log_str). */
typedef rbs_audit_token (*rbs_audit_imp)(void *self, void *cmd);
static rbs_audit_imp g_rbs_orig_audit_token;
static const char *(*g_rbs_class_name)(void *cls);

static rbs_audit_token rbs_audit_token_hook(void *self, void *cmd) {
    rbs_audit_imp orig = __atomic_load_n(&g_rbs_orig_audit_token, __ATOMIC_ACQUIRE);
    rbs_audit_token tok = {{0}};
    if (orig)
        tok = orig(self, cmd);
    int (*send_int)(void *, void *) = snap_function("objc_msgSend");
    void *(*sel)(const char *) = snap_function("sel_registerName");
    if (!self || !send_int || !sel)
        return tok;
    int pid = send_int(self, sel("pid"));
    if (rbs_audit_fill_self(&tok, pid, (int)sys0(SYS_getpid), (uint32_t)sys0(SYS_getuid),
                            (uint32_t)sys0(SYS_geteuid), (uint32_t)sys0(SYS_getgid),
                            (uint32_t)sys0(SYS_getegid))) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL))
            snap_log_str("[rbs] filled empty self-handle audit token\n");
    }
    return tok;
}

static void rbs_audit_class_initializing(void *context, void *cls) {
    (void)context;
    const char *name = g_rbs_class_name ? g_rbs_class_name(cls) : NULL;
    if (!name || !snap_nav_name_eq(name, "RBSProcessHandle") ||
        __atomic_load_n(&g_rbs_orig_audit_token, __ATOMIC_ACQUIRE))
        return;
    void *(*sel)(const char *) = snap_function("sel_registerName");
    void *(*method)(void *, void *) = snap_function("class_getInstanceMethod");
    void *(*get_imp)(void *) = snap_function("method_getImplementation");
    void *(*set_imp)(void *, void *) = snap_function("method_setImplementation");
    if (!sel || !method || !get_imp || !set_imp)
        return;
    void *m = method(cls, sel("auditToken"));
    void *orig = m ? get_imp(m) : NULL;
    if (!orig)
        return;
    __atomic_store_n(&g_rbs_orig_audit_token, (rbs_audit_imp)lsk_sign_fn(orig), __ATOMIC_RELEASE);
    set_imp(m, lsk_sign_fn((void *)rbs_audit_token_hook));
    snap_log_str("[rbs] hooked -[RBSProcessHandle auditToken]\n");
}

static void rbs_audit_install_hooks(void) {
    void (*observe)(void (*)(void *, void *), void *) = snap_function("_objc_addWillInitializeClassFunc");
    g_rbs_class_name = snap_function("class_getName");
    if (observe && g_rbs_class_name)
        observe(rbs_audit_class_initializing, NULL);
}
#endif
