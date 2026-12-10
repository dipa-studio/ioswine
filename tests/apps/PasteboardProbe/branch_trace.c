/* Optional 23G90 PC capture. Does not inspect a board, argument or result. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static struct site {
    uint64_t pc;
    const char *label;
    unsigned samples;
} sites[] = {
    {0x18a65fab4, "UIKit persistent save", 0},
    {0x18a65fb38, "UIKit local map write", 0},
    {0x18a65fb4c, "UIKit local changeCount update", 0},
    {0x2687b9a6c, "lookup sync proxy call", 0},
    {0x2687bd300, "lookup sync reply block", 0},
    {0x2687c688c, "item proxy call", 0},
    {0x2687c6904, "item proxy error block", 0},
    {0x2687c6988, "item reply block", 0},
    {0x2687c7854, "lookup sync proxy error block", 0},
    {0x2687c7b2c, "save sync proxy call", 0},
    {0x2687c7c34, "save sync proxy error block", 0},
    {0x2687c7c84, "save sync reply block", 0},
    {0x2687d12bc, "provider loadRepresentation entry", 0},
};

static FILE *receipt;
static gboolean checked, matches;
G_LOCK_DEFINE_STATIC(receipt_lock);

static void executed(unsigned cpu, void *data) {
    (void)cpu;
    struct site *site = data;
    G_LOCK(receipt_lock);
    if (!checked) {
        const guint8 uuid[] = {0xf2,0x16,0xd3,0xf4,0x70,0x64,0x33,0x59,
                               0x88,0x40,0x41,0xc1,0xd1,0xa2,0xa7,0x2e};
        g_autoptr(GByteArray) bytes = g_byte_array_new();
        matches = qemu_plugin_read_memory_vaddr(0x180000058, bytes, sizeof(uuid)) &&
                  bytes->len == sizeof(uuid) && !memcmp(uuid, bytes->data, sizeof(uuid));
        checked = TRUE;
        fprintf(receipt, "PasteboardBranch: %s\n", matches ? "cache UUID verified" : "cache mismatch; samples disabled");
    }
    if (matches && site->samples < 12) {
        site->samples++;
        fprintf(receipt, "PasteboardBranch: %s\n", site->label);
    }
    G_UNLOCK(receipt_lock);
}

static void translated(struct qemu_plugin_tb *tb, void *unused) {
    (void)unused;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    if (start > sites[G_N_ELEMENTS(sites) - 1].pc) return;
    size_t count = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < G_N_ELEMENTS(sites); i++) {
        if (sites[i].pc < start) continue;
        uint64_t offset = (sites[i].pc - start) / 4;
        if (offset >= count) break;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, offset);
        if (qemu_plugin_insn_vaddr(insn) == sites[i].pc)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, executed, QEMU_PLUGIN_CB_NO_REGS, &sites[i]);
    }
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv) {
    (void)argv;
    if (argc || info->system_emulation || strcmp(info->target_name, "aarch64")) return -1;
    /* Keep the host receipt when the guest suppresses UIKit's own stderr. */
    int fd = dup(STDERR_FILENO);
    if (fd < 0) return -1;
    receipt = fdopen(fd, "w");
    if (!receipt) { close(fd); return -1; }
    setvbuf(receipt, NULL, _IONBF, 0);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    fputs("PasteboardBranch: armed\n", receipt);
    return 0;
}
