/* Read-only qemu-aarch64 plugin for Aidoku 0.9-4 / UIKitCore 23G90.
 * Registers are sampled before the instruction. See swipe-boundary.md. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

enum { FP = 32 }; /* Low double of vN (zN when the guest exposes SVE). */
struct field { const char *name; unsigned reg; };
struct site { uint64_t pc; const char *name; struct field fields[4]; };
static const struct site sites[] = {
    {0x10057cac4, "app-delegate", {{"reader",0},{"finished",3},{"completed",5}}},
    {0x10057cb60, "app-will-transition", {{"reader",0}}},
    {0x1005820e4, "app-finish-body", {{"reader",20},{"completed",2}}},
    {0x1005f88a4, "app-slider-stopped", {{"readerHost",0}}},
    {0x1891b41a0, "uikit-suite-init", {{"name",2}}},
    {0x1891b5500, "startup-cycle-result", {{"enabled",0}}},
    {0x18920c888, "uikit-prefs-snapshot", {{"dictionary",0}}},
    {0x18920d1e8, "cycle-use-default", {{"usesBuiltin",0}}},
    {0x18920d214, "cycle-cache-store", {{"enabled",8},{"sourceAddress",19}}},
    {0x18920d258, "internal-prefs-gate", {{"allowed",0}}},
    {0x18920d36c, "cycle-key-lookup", {{"prefRecord",19},{"object",0}}},
    {0x18974e998, "smooth-callback", {{"scroll",0},{"link",2}}},
    {0x18974e9f8, "time-source", {{"scroll",19},{"updateCycleEnabled",0}}},
    {0x18974ea10, "times", {{"scroll",19},{"update_s",FP+8},{"target_s",FP+0}}},
    {0x18974ebf8, "update-gate", {{"scroll",0},{"flags",8}}},
    {0x18974ee20, "sync-step", {{"scroll",19},{"update_s",FP+8},{"elapsed_ms",FP+9}}},
    {0x18974ef2c, "paging-step-returned", {{"scroll",19},{"result",0}}},
    {0x18a001860, "queue-end-drag", {{"scroll",0},{"decelerate",2}}},
    {0x18a0018d4, "queue-end-deceleration", {{"scroll",0}}},
    {0x18a003d68, "queue-notify-end", {{"scroll",0},{"manual",2},{"finished",6},{"completed",7}}},
    {0x18a004448, "queue-commit-gesture", {{"scroll",0},{"canComplete",5}}},
    {0x18ab6c2e8, "async-step", {{"scroll",0},{"update_s",FP+0}}},
};

struct registers { struct qemu_plugin_register *reg[64]; };
static struct qemu_plugin_scoreboard *registers;
static gsize verified;
static GHashTable *hits[G_N_ELEMENTS(sites)]; /* count per site AND receiver */
G_LOCK_DEFINE_STATIC(output);

static void cpu_init(unsigned cpu, void *unused) {
    (void)unused;
    struct registers *r = qemu_plugin_scoreboard_find(registers, cpu);
    memset(r, 0, sizeof(*r));
    GArray *all = qemu_plugin_get_registers();
    for (guint i = 0; i < all->len; ++i) {
        qemu_plugin_reg_descriptor d = g_array_index(all, qemu_plugin_reg_descriptor, i);
        char bank, extra;
        unsigned n;
        if (sscanf(d.name, "%c%u%c", &bank, &n, &extra) != 2 || n >= 32) continue;
        if (bank == 'x') r->reg[n] = d.handle;
        if (bank == 'v' || bank == 'z' || bank == 'd') r->reg[FP + n] = d.handle;
    }
    g_array_free(all, TRUE);
}

static bool uuid_at(uint64_t addr, const char uuid[16], GByteArray *buf) {
    return qemu_plugin_read_memory_vaddr(addr, buf, 16) && buf->len == 16 &&
           !memcmp(buf->data, uuid, 16);
}

static bool read_reg(struct registers *r, unsigned reg, GByteArray *buf, uint64_t *value) {
    g_byte_array_set_size(buf, 0);
    if (!r->reg[reg] || !qemu_plugin_read_register(r->reg[reg], buf) || buf->len < 8) return false;
    memcpy(value, buf->data, 8);
    *value = GUINT64_FROM_LE(*value);
    return true;
}

static void executed(unsigned cpu, void *userdata) {
    const struct site *s = userdata;
    g_autoptr(GByteArray) buf = g_byte_array_new();
    if (g_once_init_enter(&verified)) {
        bool ok = uuid_at(0x1000011d8, "\x5b\x37\x4f\x19\x4c\x03\x37\x38\xb5\x32\xb7\xa9\x97\x04\x59\xf4", buf) &&
                  uuid_at(0x189129740, "\x0d\x94\x42\x2f\xfe\x7c\x30\x2e\xb8\x96\x3b\xc5\x87\x3c\x0c\xfc", buf);
        fprintf(stderr, "[swipe-boundary] %s\n", ok ? "Aidoku and UIKitCore UUIDs verified" :
                "unexpected/unmapped guest images; disabled");
        g_once_init_leave(&verified, ok ? 1 : 2);
    }
    if (verified != 1) return;

    struct registers *r = qemu_plugin_scoreboard_find(registers, cpu);
    uint64_t receiver = 0;
    bool known = read_reg(r, s->fields[0].reg, buf, &receiver);
    /* _UIInternalPreferenceSync is shared by the other UIKit preferences. */
    if (s->pc == 0x18920d36c && (!known || receiver != 0x1ecd36bc0)) return;
    GHashTable *counts = hits[s - sites];
    gpointer key = (gpointer)(uintptr_t)receiver;
    G_LOCK(output);
    unsigned n = 1 + GPOINTER_TO_UINT(g_hash_table_lookup(counts, key));
    g_hash_table_insert(counts, key, GUINT_TO_POINTER(n));
    /* Only the per-tick sites are sampled. An early programmatic transition
     * must not use up the budget for a later real delegate notification. */
    bool per_tick = (s->pc >= 0x18974e998 && s->pc <= 0x18974ef2c) || s->pc == 0x18ab6c2e8;
    if (!per_tick || n <= 4 || (n & (n - 1)) == 0) {
        GString *line = g_string_new(NULL);
        g_string_append_printf(line, "[swipe-boundary] %s #%u", s->name, n);
        for (size_t i = 0; i < G_N_ELEMENTS(s->fields) && s->fields[i].name; ++i) {
            struct field f = s->fields[i];
            uint64_t value = receiver;
            bool ok = i ? read_reg(r, f.reg, buf, &value) : known;
            g_string_append_printf(line, " %s=", f.name);
            if (!ok) g_string_append(line, "unreadable");
            else if (f.reg >= FP) {
                double number;
                memcpy(&number, &value, sizeof(number));
                g_string_append_printf(line, "%.6f", number);
            } else g_string_append_printf(line, "0x%" PRIx64, value);
        }
        fprintf(stderr, "%s\n", line->str);
        g_string_free(line, TRUE);
    }
    G_UNLOCK(output);
}

static void translated(struct qemu_plugin_tb *tb, void *unused) {
    (void)unused;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    if (start > sites[G_N_ELEMENTS(sites)-1].pc) return;
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < G_N_ELEMENTS(sites); ++i) {
        if (sites[i].pc < start) continue;
        size_t offset = (sites[i].pc - start) / 4;
        if (offset >= n) break;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, offset);
        if (qemu_plugin_insn_vaddr(insn) == sites[i].pc)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, executed, QEMU_PLUGIN_CB_R_REGS, (void *)&sites[i]);
    }
}

static void finish(void *unused) {
    (void)unused;
    for (size_t i = 0; i < G_N_ELEMENTS(hits); ++i) g_hash_table_unref(hits[i]);
    qemu_plugin_scoreboard_free(registers);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                          int argc, char **argv) {
    (void)argv;
    if (argc || info->system_emulation || strcmp(info->target_name, "aarch64")) return -1;
    for (size_t i = 0; i < G_N_ELEMENTS(hits); ++i) hits[i] = g_hash_table_new(NULL, NULL);
    registers = qemu_plugin_scoreboard_new(sizeof(struct registers));
    qemu_plugin_register_vcpu_init_cb(id, cpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    qemu_plugin_register_atexit_cb(id, finish, NULL);
    return 0;
}
