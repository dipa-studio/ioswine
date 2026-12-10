/* Read-only host-side QEMU instruction probes for Aidoku 0.9 (4) / 23G90. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

struct marker {
    uint64_t pc;
    const char *name;
};

#define SOURCE_SAVE UINT64_C(0x1002f4d64)
#define SOURCE_SAVE_RETURN UINT64_C(0x1002f4d68)
#define SQLITE_BUSY_BRANCH UINT64_C(0x185ba7e68)
#define SQLITE_LOCKED_BRANCH UINT64_C(0x185ba7eb4)
#define SQLITE_CANTOPEN_BRANCH UINT64_C(0x185ba7ee8)

static const struct marker markers[] = {
    {0x1003c9b2c, "confirm-built"},
    {0x1003cb044, "confirm-action"},
    {0x1003ca0e4, "task-create-returned"},
    {0x1003cb07c, "task-body"},
    {0x1003c9d64, "submit-main-actor"},
    {0x1002f3fbc, "create-source-entry"},
    {0x1002f4438, "create-source-local"},
    {0x1002df09c, "perform-background-task-send"},
    {0x1002df0a0, "perform-background-task-send-returned"},
    {0x100310ed8, "source-db-block"},
    {SOURCE_SAVE, "context-save"},
    {SOURCE_SAVE_RETURN, "context-save-returned"},
    {0x1002f4d70, "context-save-yes"},
    {0x1002f4d84, "context-save-no"},
    {0x1002f4a04, "background-await-returned"},
    {0x1002f4b48, "publish-state-returned"},
    {0x1003c9dec, "create-source-returned"},
    {0x1003c9e58, "dismiss-main-actor"},
    {0x1003c9e8c, "dismiss-target-present"},
    {0x1003c9e98, "dismiss-send"},
    {0x1003c9e9c, "dismiss-send-returned"},
    /* Cache-wide: these can also execute for unrelated controls. */
    {0x18d463c80, "swiftui-confirm-init"},
    {0x18d2c9b14, "swiftui-baritem-objc-action"},
    {SQLITE_BUSY_BRANCH, "sqlite-busy"},
    {SQLITE_LOCKED_BRANCH, "sqlite-locked"},
    {SQLITE_CANTOPEN_BRANCH, "sqlite-cantopen"},
};

static void executed(unsigned int cpu, void *userdata) {
    const struct marker *marker = userdata;
    /* Core Data retries on this worker. Log only the first retry in Aidoku's
     * source save, even if the retry loop runs thousands of times. */
    static _Thread_local int waiting_for_retry;
    if (marker->pc == SOURCE_SAVE) waiting_for_retry = 1;
    if (marker->pc == SOURCE_SAVE_RETURN) waiting_for_retry = 0;
    if (marker->pc == SQLITE_BUSY_BRANCH || marker->pc == SQLITE_LOCKED_BRANCH ||
        marker->pc == SQLITE_CANTOPEN_BRANCH) {
        if (!waiting_for_retry) return;
        waiting_for_retry = 0;
    }
    fprintf(stderr, "[local-setup] cpu=%u pc=0x%" PRIx64 " %s\n", cpu, marker->pc, marker->name);
}

static void translated(struct qemu_plugin_tb *tb, void *userdata) {
    (void)userdata;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    size_t count = qemu_plugin_tb_n_insns(tb);
    /* AArch64 linux-user TBs contain sequential four-byte instructions. */
    for (size_t i = 0; i < G_N_ELEMENTS(markers); i++) {
        uint64_t pc = markers[i].pc;
        if (pc < start || (pc - start) / 4 >= count) continue;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, (pc - start) / 4);
        if (qemu_plugin_insn_vaddr(insn) == pc) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, executed, QEMU_PLUGIN_CB_NO_REGS,
                                                   (void *)&markers[i]);
        }
    }
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                          int argc, char **argv) {
    (void)argv;
    if (argc || info->system_emulation || strcmp(info->target_name, "aarch64") != 0) return -1;
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    fprintf(stderr, "[local-setup] armed for Aidoku 5B374F19 / cache 23G90, unslid PCs\n");
    return 0;
}
