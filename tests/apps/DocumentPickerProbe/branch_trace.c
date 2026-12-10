/* Read-only instruction execution receipts for the unslid iPhone17,3 23G90 cache. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static const struct site { uint64_t pc; const char *name; } sites[] = {
    {0x18a0f5ca0, "initForOpeningContentTypes:asCopy:"},
    {0x18a0f6fa8, "picker-viewDidLoad"},
    {0x18a0f7414, "presentationControllerDidDismiss:"},
    {0x18a0f7854, "tellDelegateDocumentPickerWasCancelled"},
    {0x18a0f7894, "send-documentPickerWasCancelled:"},
    {0x18a0f78fc, "callDelegateWithSelectedURLsAndDismiss:"},
    {0x18a0f7d88, "_didTapCancel"},
    {0x18a0f7e20, "cancel-auto-dismiss"},
    {0x18a0f98f0, "non-nil-extension-instantiate"},
    {0x18a0f9910, "nil-extension-branch"},
    {0x18a0f99a4, "send-nil-extension-error"},
    {0x20e5c8394, "display-remote-after-success"},
    {0x20e5c851c, "browser-stores-container"},
    {0x20e5cb7f0, "remote-service-terminated"},
    {0x20e5d4be0, "DOCRemoteContainer-displayError:return"},
    {0x20e5d4c94, "factory-asks-serviceExtension"},
    {0x20e5d4d18, "instantiate-Files-container"},
    {0x20e5d58a0, "lookup-Files-extension"},
    {0x20e5d58bc, "lookup-returned-error"},
};

G_LOCK_DEFINE_STATIC(cache);
static gboolean checked, matches;

static void executed(unsigned cpu, void *data) {
    const struct site *site = data;
    G_LOCK(cache);
    if (!checked) {
        static const guint8 uuid[] = {0xf2,0x16,0xd3,0xf4,0x70,0x64,0x33,0x59,
                                      0x88,0x40,0x41,0xc1,0xd1,0xa2,0xa7,0x2e};
        g_autoptr(GByteArray) bytes = g_byte_array_new();
        matches = qemu_plugin_read_memory_vaddr(0x180000058, bytes, sizeof(uuid)) &&
                  bytes->len == sizeof(uuid) && !memcmp(bytes->data, uuid, sizeof(uuid));
        checked = TRUE;
        fprintf(stderr, "[files-pc] %s\n", matches ? "23G90 cache verified" : "unexpected cache; disabled");
    }
    if (matches) fprintf(stderr, "[files-pc] cpu=%u pc=%#" PRIx64 " %s\n", cpu, site->pc, site->name);
    G_UNLOCK(cache);
}

static void translated(struct qemu_plugin_tb *tb, void *unused) {
    (void)unused;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    size_t count = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < G_N_ELEMENTS(sites); i++) {
        uint64_t pc = sites[i].pc;
        if (pc < start) continue;
        size_t index = (pc - start) / 4;
        if (index >= count) break;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, index);
        if (qemu_plugin_insn_vaddr(insn) == pc)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, executed, QEMU_PLUGIN_CB_NO_REGS, (void *)&sites[i]);
    }
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
    (void)argv;
    if (argc || info->system_emulation || strcmp(info->target_name, "aarch64")) return -1;
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    return 0;
}
