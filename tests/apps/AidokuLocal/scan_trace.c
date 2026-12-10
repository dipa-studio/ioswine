/* Optional, read-only host plugin for the release Local Files catalogue.
 * See scan_trace.md for the image, replay and scope of the counts. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define IMAGE_SHA256 "9fb728032741641614d6d775becee8ec0aa5750665ad8437b00b836848b97063"
/* LC_UUID command, including cmd and cmdsize, at __TEXT + 0x11d0. */
static const guint8 uuid_command[] = {
    0x1b,0,0,0, 0x18,0,0,0, 0x5b,0x37,0x4f,0x19,0x4c,0x03,0x37,0x38,
    0xb5,0x32,0xb7,0xa9,0x97,0x04,0x59,0xf4,
};

enum operand { HIT, REGISTER, SWIFT_COUNT, SEARCH_SNAPSHOT, SEARCH_APPLIED };
struct marker {
    uint64_t pc;
    const char *name;
    enum operand operand;
    unsigned reg;
};

/* Sorted, unslid app PCs only. Register operands are sampled BEFORE the
 * instruction. SWIFT_COUNT reads offset 16 of native Array/Set storage. */
static const struct marker sites[] = {
    {0x100036750, "search-snapshot-append", SEARCH_SNAPSHOT, 0},
    {0x10003677c, "search-snapshot-apply-returned", SEARCH_APPLIED, 0},
    {0x1000a3ed8, "aidoku-main", HIT, 0},
    {0x100255d8c, "series-fetch-error", HIT, 0},
    {0x100257e48, "create-manga", HIT, 0},
    {0x100258778, "manga-save-call", HIT, 0},
    {0x100258784, "manga-save-yes", HIT, 0},
    {0x1002587a0, "manga-save-no", HIT, 0},
    {0x1002588b4, "create-chapter", HIT, 0},
    {0x100258c7c, "chapter-parent-fetch-error", HIT, 0},
    {0x100259678, "chapter-save-call", HIT, 0},
    {0x100259684, "chapter-save-yes", HIT, 0},
    {0x1002596b0, "chapter-save-no", HIT, 0},
    {0x100259788, "chapter-parent-missing", HIT, 0},
    {0x10025d9e8, "upload-file", HIT, 0},
    {0x10025dd2c, "archive-open", HIT, 0},
    {0x10025dd50, "archive-open-error", HIT, 0},
    {0x10025e0cc, "archive-open-ok", HIT, 0},
    {0x10025e6cc, "indexed-pages", REGISTER, 8},
    {0x1002627b4, "scan-suppressed", HIT, 0},
    {0x1002627f0, "scan-joined", HIT, 0},
    {0x100262cb8, "local-contents", REGISTER, 9},
    {0x100262d10, "directory-resource-error", HIT, 0},
    {0x100262fb8, "disk-diff-folders", SWIFT_COUNT, 0},
    {0x100262fbc, "disk-diff-to-add", SWIFT_COUNT, 1},
    {0x1002631c8, "series-contents-before-await", REGISTER, 8},
    {0x100263408, "series-archives-before-await", REGISTER, 19},
    {0x10026f8e4, "local-search-calls-scan", HIT, 0},
    {0x10026f900, "local-search-scan-returned", HIT, 0},
    {0x10026f9f4, "local-search-results", SWIFT_COUNT, 0},
    {0x1007eae54, "search-will-display-cell", HIT, 0},
    {0x1007ecb2c, "search-result-cancelled", HIT, 0},
    {0x1007ecc44, "search-publish-entries", SWIFT_COUNT, 24},
    {0x1007ecc64, "search-publish-returned", HIT, 0},
    {0x1007ecd20, "search-result-error", HIT, 0},
};

struct registers { struct qemu_plugin_register *x[31]; };
static struct qemu_plugin_scoreboard *registers;
static gsize image_state;
/* Separate budgets so an empty initial snapshot cannot hide a later book. */
static unsigned printed[G_N_ELEMENTS(sites)][3];
G_LOCK_DEFINE_STATIC(output);

static void cpu_init(unsigned cpu, void *userdata) {
    (void)userdata;
    struct registers *regs = qemu_plugin_scoreboard_find(registers, cpu);
    GArray *all = qemu_plugin_get_registers();
    memset(regs, 0, sizeof(*regs));
    for (guint i = 0; i < all->len; i++) {
        qemu_plugin_reg_descriptor d = g_array_index(all, qemu_plugin_reg_descriptor, i);
        unsigned n;
        char extra;
        if (sscanf(d.name, "x%u%c", &n, &extra) == 1 && n < G_N_ELEMENTS(regs->x))
            regs->x[n] = d.handle;
    }
    g_array_free(all, TRUE);
}

static bool register_value(struct registers *regs, unsigned n, GByteArray *buf, uint64_t *out) {
    g_byte_array_set_size(buf, 0);
    if (!regs->x[n] || !qemu_plugin_read_register(regs->x[n], buf) || buf->len != 8) return false;
    memcpy(out, buf->data, 8);
    *out = GUINT64_FROM_LE(*out);
    return true;
}

static bool word_at(uint64_t base, unsigned offset, GByteArray *buf, uint64_t *out) {
    if (!base || base > UINT64_MAX - offset ||
        !qemu_plugin_read_memory_vaddr(base + offset, buf, 8)) return false;
    memcpy(out, buf->data, 8);
    *out = GUINT64_FROM_LE(*out);
    return true;
}

static void executed(unsigned cpu, void *userdata) {
    const struct marker *site = userdata;
    g_autoptr(GByteArray) buf = g_byte_array_new();
    if (g_once_init_enter(&image_state)) {
        bool match = qemu_plugin_read_memory_vaddr(0x1000011d0, buf, sizeof(uuid_command)) &&
                     memcmp(buf->data, uuid_command, sizeof(uuid_command)) == 0;
        fprintf(stderr, "[local-scan] %s\n", match ? "guest UUID verified at 0x100000000" :
                                                    "guest UUID mismatch/unreadable; markers disabled");
        g_once_init_leave(&image_state, match ? 1 : 2);
    }
    if (image_state != 1) return;

    struct registers *regs = qemu_plugin_scoreboard_find(registers, cpu);
    uint64_t value = 0;
    if (site->operand == SEARCH_SNAPSHOT || site->operand == SEARCH_APPLIED) {
        /* updateDataSource() is shared. Its saved LR must be the return to
         * SourceSearchViewController's $entries sink (the error == nil arm). */
        if (!register_value(regs, 29, buf, &value) || !word_at(value, 8, buf, &value) ||
            value != 0x1007e9ca8) return;
    }
    char detail[48] = "";
    unsigned bucket = 0;
    if (site->operand != HIT && site->operand != SEARCH_APPLIED) {
        bool ok = register_value(regs, site->reg, buf, &value);
        if (ok && site->operand != REGISTER) ok = word_at(value, 16, buf, &value);
        if (ok) {
            snprintf(detail, sizeof(detail), " count=%" PRIu64, value);
            bucket = value != 0;
        } else {
            strcpy(detail, " count=unreadable");
            bucket = 2;
        }
    }
    G_LOCK(output);
    unsigned *seen = &printed[site - sites][bucket];
    if (*seen < 2) {
        (*seen)++;
        fprintf(stderr, "[local-scan] cpu=%u pc=0x%" PRIx64 " %s%s\n", cpu, site->pc, site->name, detail);
    }
    G_UNLOCK(output);
}

static void translated(struct qemu_plugin_tb *tb, void *userdata) {
    (void)userdata;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    if (start > sites[G_N_ELEMENTS(sites) - 1].pc) return;
    size_t count = qemu_plugin_tb_n_insns(tb);
    size_t lo = 0, hi = G_N_ELEMENTS(sites);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sites[mid].pc < start) lo = mid + 1;
        else hi = mid;
    }
    for (size_t i = lo; i < G_N_ELEMENTS(sites); i++) {
        size_t offset = (sites[i].pc - start) / 4;
        if (offset >= count) break;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, offset);
        if (qemu_plugin_insn_vaddr(insn) == sites[i].pc)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, executed, sites[i].operand == HIT ?
                QEMU_PLUGIN_CB_NO_REGS : QEMU_PLUGIN_CB_R_REGS, (void *)&sites[i]);
    }
}

static void finished(void *userdata) {
    qemu_plugin_scoreboard_free(userdata);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                          int argc, char **argv) {
    if (info->system_emulation || strcmp(info->target_name, "aarch64") ||
        argc != 1 || !g_str_has_prefix(argv[0], "image=")) return -1;
    g_autoptr(GMappedFile) image = g_mapped_file_new(argv[0] + strlen("image="), FALSE, NULL);
    if (!image) return -1;
    g_autofree char *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
        (const guchar *)g_mapped_file_get_contents(image), g_mapped_file_get_length(image));
    if (strcmp(digest, IMAGE_SHA256)) {
        fprintf(stderr, "[local-scan] refusing unexpected Aidoku SHA-256: %s\n", digest);
        return -1;
    }
    registers = qemu_plugin_scoreboard_new(sizeof(struct registers));
    qemu_plugin_register_vcpu_init_cb(id, cpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    qemu_plugin_register_atexit_cb(id, finished, registers);
    fprintf(stderr, "[local-scan] image SHA-256 verified; awaiting Aidoku 0.9 (4) markers\n");
    return 0;
}
