/* Passive QEMU 11.1.3 instruction receipts, pinned unslid iOS 23G90. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <string.h>

#if QEMU_PLUGIN_VERSION != 7
#error "result-trace.so requires the QEMU 11.1.3 plugin API (7)"
#endif

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
struct marker { uint64_t pc; const char *name; int reg; };
static const struct marker marks[] = {
    {0x2a3890f60, "getaddrinfo-send-with-reply", -1},
    {0x2a3891b04, "stop-send-with-reply", -1},
    {0x2a3891078, "command-accepted", -1}, /* reply callback, zero command error */
    {0x2a3892c50, "event-id-matched", -1}, /* connection event, not reply */
    {0x2a3892084, "A-size-check", -1},
    {0x2a3892088, "A-size-accepted", -1},
    {0x2a3892ab8, "result-linked", -1}, /* previous instruction stored result at list tail */
    {0x181c09224, "network-address-input", -1},
    {0x181c094c4, "network-insert-endpoint-call", -1},
    /* Optional transport receipts. Error sites are AFTER the Darwin TSD load,
     * not before the syscall and not a later sample of the thread's errno. */
    {0x181c0b640, "insert-return", 23},
    {0x181ac7c18, "necp-add-errno", 27},
    {0x181c17b3c, "necp-add-flow-size", 5},
    {0x181c17b50, "necp-add-flow-errno", 24},
    {0x181dedd90, "socket-errno", 20},
    {0x181deffb4, "set-necp-uuid-errno", 21},
    {0x181dee9e0, "set-necp-uuid-errno", 25},
    {0x181e02b74, "connectx-srcif", 22},
    {0x181e02b90, "connectx-srclen", 8},
    {0x181e02d6c, "connectx-flags", 3},
    {0x181e02d70, "connectx-return", 0},
    {0x181e02d88, "connectx-errno", 22}, /* EINPROGRESS (36) is normal */
    {0x182c80b88, "socket-internal-error", 1},
    {0x181faacc4, "nw-posix-error", 0},
};

static int transport;
static _Thread_local struct qemu_plugin_register *regs[31];
static _Thread_local GByteArray *value;

static void init_regs(unsigned cpu, void *arg) {
    (void)cpu; (void)arg;
    GArray *list = qemu_plugin_get_registers();
    for (guint i = 0; i < list->len; i++) {
        qemu_plugin_reg_descriptor r = g_array_index(list, qemu_plugin_reg_descriptor, i);
        unsigned n;
        char suffix;
        if (sscanf(r.name, "x%u%c", &n, &suffix) == 1 && n < G_N_ELEMENTS(regs)) regs[n] = r.handle;
    }
    g_array_free(list, TRUE);
    value = g_byte_array_new();
}

static void free_regs(unsigned cpu, void *arg) {
    (void)cpu; (void)arg;
    g_clear_pointer(&value, g_byte_array_unref);
}

static int read_reg(unsigned index, uint64_t *out) {
    if (!value || !regs[index]) return 0;
    g_byte_array_set_size(value, 0);
    if (!qemu_plugin_read_register(regs[index], value) || value->len != sizeof(*out)) return 0;
    memcpy(out, value->data, sizeof(*out));
    *out = GUINT64_FROM_LE(*out);
    return 1;
}

static void observed(unsigned cpu, void *arg) {
    const struct marker *m = arg;
    if (m->reg < 0) {
        fprintf(stderr,"[dns-result-edge] cpu=%u %s\n",cpu,m->name);
        return;
    }
    uint64_t v, lr;
    if (!read_reg(m->reg, &v)) {
        fprintf(stderr, "[dns-transport] cpu=%u %s=unavailable\n", cpu, m->name);
    } else if (m->pc == 0x181c17b3c) {
        uint64_t request;
        uint16_t fields[2]; /* u16 flags, u16 statistics count; never read the UUIDs. */
        if (v >= 36 && read_reg(4, &request) && request && request <= UINT64_MAX - 36 &&
            qemu_plugin_read_memory_vaddr(request + 32, value, sizeof(fields)) && value->len >= sizeof(fields)) {
            memcpy(fields, value->data, sizeof(fields));
            fprintf(stderr, "[dns-transport] cpu=%u %s=%u flags=%#x stats=%u\n", cpu, m->name,
                    (unsigned)v, (unsigned)GUINT16_FROM_LE(fields[0]), (unsigned)GUINT16_FROM_LE(fields[1]));
        } else fprintf(stderr, "[dns-transport] cpu=%u %s=%u fields=unavailable\n", cpu, m->name, (unsigned)v);
    } else if (m->pc == 0x181faacc4) {
        if ((int32_t)v != 45) return;
        if (read_reg(30, &lr))
            fprintf(stderr, "[dns-transport] cpu=%u %s=45 lr=%#" G_GINT64_MODIFIER "x\n", cpu, m->name, lr);
        else fprintf(stderr, "[dns-transport] cpu=%u %s=45 lr=unavailable\n", cpu, m->name);
    } else {
        fprintf(stderr, "[dns-transport] cpu=%u %s=%d\n", cpu, m->name, (int32_t)v);
    }
}
static void translated(struct qemu_plugin_tb *tb, void *arg) {
    (void)arg;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (unsigned i=0; i<G_N_ELEMENTS(marks); i++) {
        if (marks[i].reg >= 0 && !transport) continue;
        uint64_t pc = marks[i].pc;
        if (pc < start || (pc-start)/4 >= n) continue;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb,(pc-start)/4);
        if (qemu_plugin_insn_vaddr(insn) == pc)
            qemu_plugin_register_vcpu_insn_exec_cb(insn,observed,
                marks[i].reg < 0 ? QEMU_PLUGIN_CB_NO_REGS : QEMU_PLUGIN_CB_R_REGS, (void *)&marks[i]);
    }
}
QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                          int argc, char **argv) {
    if (info->system_emulation || strcmp(info->target_name,"aarch64")) return -1;
    transport = argc == 1 && !strcmp(argv[0], "transport=on");
    if (argc && !transport) return -1;
    if (transport) {
        qemu_plugin_register_vcpu_init_cb(id, init_regs, NULL);
        qemu_plugin_register_vcpu_exit_cb(id, free_regs, NULL);
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id,translated,NULL);
    return 0;
}
