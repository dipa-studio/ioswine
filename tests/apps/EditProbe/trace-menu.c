/* Read-only 23G90 selection trace. Operands are sampled BEFORE the named instruction. */
#include <qemu-plugin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

enum { D0 = 32 }; /* Low 64 bits of the FP/SIMD register. */
#define ADD_SCHEDULED_TIMER UINT64_C(0x1808e3158)
struct field { const char *name; unsigned reg; };
static const struct site {
    uint64_t pc;
    const char *name;
    struct field fields[5];
} sites[] = {
    {ADD_SCHEDULED_TIMER, "Foundation adds block NSTimer", {{"loop",0},{"timer",1},{"requestedMode",2}}},
    {0x18945d81c, "cancel delayed menu: invalidate", {{"timer",0},{"assistant",19}}},
    {0x1896dc804, "HID-derived _setType:", {{"touch",0},{"type",2}}},
    {0x1896e9ca0, "UITapRecognizer schedule tooSlow:", {{"tapEngine",0},{"delay_s",D0}}},
    {0x1896ff480, "arm long press delayed action", {{"gesture",2},{"delay_s",D0},{"mode",5}}},
    {0x189700698, "long press enoughTimeElapsed:", {{"gesture",0}}},
    {0x1897006b4, "elapsed veto: _gotTouchEnd bit 0", {{"flags",8},{"gesture",0}}},
    {0x1897006c8, "elapsed veto: _gotTooMany bit 1", {{"flags",8},{"gesture",19}}},
    {0x1897006d4, "elapsed requires Possible", {{"state",0},{"gesture",19}}},
    {0x189700700, "elapsed touch count", {{"actual",0},{"required",8},{"gesture",19}}},
    {0x189700738, "elapsed setState:", {{"gesture",0},{"state",2}}},
    {0x189842eb0, "long press lift: valid touches and state 1..3 required", {{"gesture",19},{"valid",20},{"state",0}}},
    {0x189843b30, "end contact: start inter-tap timeout", {{"tapEngine",0},{"delay_s",D0}}},
    {0x1898599e4, "UITapRecognizer tooSlow: fired", {{"tapEngine",0}}},
    {0x18a0a2fe8, "_presentEditMenuWithPreferredDirection:replacements:overrideMenu:", {{"assistant",0}}},
    {0x18a0a3050, "presentation needs selectionView.window", {{"window",23}}},
    {0x18a0a30dc, "view _shouldShowEditMenu veto", {{"allowed",0}}},
    {0x18a0a3124, "clipped target must intersect raw rect", {{"intersects",0}}},
    {0x18a0a3180, "send presentSelectionCommandsWithConfiguration:", {{"contextInteraction",0},{"configuration",2}}},
    {0x18a0a452c, "showSelectionCommands", {{"assistant",0}}},
    {0x18a0a458c, "recent dismissal: show only if action selected", {{"byAction",0}}},
    {0x18a0a4920, "selection isCommitting", {{"committing",24},{"forContextMenu",20}}},
    {0x18a0a4a7c, "schedule menu NSTimer", {{"assistant",21},{"block",3},{"delay_s",D0}}},
    {0x18a0a4a8c, "store menu NSTimer", {{"assistant",21},{"timer",0},{"previous",8}}},
    {0x18a0a4abc, "menu NSTimer block fired", {{"block",0},{"timer",1}}},
    {0x18a0a4ba0, "request async arrow direction", {{"view",0}}},
    {0x18a0a4be0, "received async arrow direction", {{"block",0}}},
    {0x18a0a4c70, "shouldSuppressSelectionCommands veto", {{"suppressed",24}}},
    {0x18a0a4c98, "reuse visible menu", {{"updated",0}}},
    {0x18a0a4ccc, "UIKeyboardImpl hasMarkedText veto", {{"marked",24}}},
    {0x18a0a4e90, "request presentation", {{"assistant",0}}},
    {0x18a11ca3c, "UIAsyncTextInteraction presentEditMenuForSelection", {{"interaction",0}}},
    {0x18a1a008c, "loupe: touch behavior", {{"state",3}}},
    {0x18a1a0530, "loupe end: interactive input", {{"interactive",0}}},
    {0x18a1a0a30, "loupe end range", {{"empty",27},{"unchanged",25}}},
    {0x18a1a0a6c, "loupe: unchanged selection requests menu", {{"assistant",0}}},
    {0x18a1a0a8c, "loupe: read-only selection can request menu", {{"editable",0}}},
    {0x18a1a0b3c, "loupe: distance vs near-caret threshold", {{"distance",D0+8},{"threshold",D0}}},
    {0x18a1a0b5c, "loupe: near caret requests delayed menu", {{"assistant",0},{"delay_s",D0}}},
    {0x18a2071a8, "multi-tap recognized by engine", {{"gesture",0},{"tapEngine",2}}},
    {0x18a2072c8, "multi-tap engine expired/failed: setState:", {{"gesture",0},{"state",2}}},
    {0x18a207310, "multi-tap reset counters", {{"gesture",0},{"tapEngine",2}}},
    {0x18a27ffc8, "legacy UICalloutBar show", {{"bar",0}}},
    {0x18a5b2aa8, "async selectTextWithGranularity", {{"controller",0},{"granularity",2},{"completion",3}}},
    {0x18a5b5eb8, "sync selection completion", {{"completion",0}}},
    {0x18a5c5670, "force gesture requires force?", {{"required",0},{"gesture",20}}},
    {0x18a5c56c8, "force gesture failed", {{"gesture",0},{"state",2}}},
    {0x18a97e448, "variable-delay loupe setDelay:", {{"gesture",0},{"pointer",20},{"delay_s",D0}}},
    {0x18a98d524, "text interaction will present", {{"interaction",0}}},
    {0x18a98e664, "UITextContextMenuInteraction presentSelectionCommandsWithConfiguration:", {{"interaction",0}}},
    {0x18a98e6b8, "send presentEditMenuWithConfiguration:", {{"editInteraction",0},{"configuration",2}}},
    {0x18a991b94, "_textInputLivesInKeyWindow result", {{"eligible",0}}},
    {0x18a996fa8, "loupe delegate should begin", {{"allowed",0}}},
    {0x18a996fc8, "loupeGesture:", {{"gesture",2}}},
    {0x18a9971fc, "route loupe state", {{"gesture",19},{"state",2}}},
    {0x18a99a6e8, "UITextSelectionInteraction toggleSelectionCommands", {{"interaction",0}}},
    {0x18a99a758, "toggle: hide or show", {{"visibleOrRecentlyDismissed",22},{"assistant",0}}},
    {0x18a99a7b8, "delayed show: indirect veto", {{"indirect",0}}},
    {0x18a99a8dc, "gesture touch.type (2=Pencil)", {{"type",0}}},
    {0x18a99aadc, "_isRepeatedTap: recognizer tapCount", {{"count",0},{"gesture",19}}},
    {0x18a99ab74, "granularity for recognizer tapCount", {{"count",19},{"granularity",0}}},
    {0x18a99acf0, "repeat gate", {{"repeated",25},{"shift",0}}},
    {0x18a99af20, "single tap pre-key-window gate", {{"wasOriginallyFirstResponder",8}}},
    {0x18a99af58, "single tap toggle inputs", {{"indirect",0},{"pencil",26},{"empty",27},{"inside",20},{"eligible",25}}},
    {0x18a99af74, "single tap inside: toggle request", {{"interaction",0}}},
    {0x18a99b008, "repeat selection completion called", {{"completion",0}}},
    {0x18a99b690, "send selectTextWithGranularity", {{"controller",0},{"granularity",2},{"completion",3}}},
    {0x18a99b73c, "oneFingerTapSelectsAll:", {{"gesture",2}}},
    {0x18a99b85c, "UITextSelectionInteraction _handleMultiTapGesture:", {{"interaction",0},{"gesture",2}}},
    {0x18a99b890, "multi-tap gesture state", {{"state",0}}},
    {0x18a99b8e4, "keyboard inline-completion path", {{"markedInline",22}}},
    {0x18a99bb4c, "Began highlight/grabber path: show commands", {{"assistant",0}}},
    {0x18a99be30, "didUpdateSelectionWithGesture gates", {{"inside",21},{"shift",27},{"repeated",28},{"empty",26}}},
    {0x18a99bee0, "ranged selection: send showSelectionCommands", {{"assistant",0}}},
    {0x18a99bfe4, "caret: refinement recognizer state", {{"state",0},{"repeated",28}}},
    {0x18a99c018, "caret: request delayed menu", {{"delay_s",D0}}},
    {0x18a9bccbc, "assistant automaticSelectionCommandsSuppressed bit 0", {{"flags",8}}},
    {0x18a9bccf0, "hide selection UI for text view", {{"hidden",19}}},
    {0x18a9bcd18, "keyboard suppression", {{"suppressed",21}}},
    {0x18a9bcd60, "browser input automatic menu permission", {{"allowed",0}}},
    {0x18a9bcd94, "async client suppression", {{"suppressed",0}}},
    {0x18a9bcdc0, "text view suppression", {{"suppressed",0}}},
    {0x18a9d10c4, "legacy UITextSelectionView showSelectionCommands", {{"selectionView",0}}},
    {0x18aa14650, "UITextField willPresentEditMenuWithAnimator:", {{"field",0}}},
    {0x18aa86c2c, "content presentation displayMenu:", {{"menu",2}}},
    {0x18aafe57c, "overlay presentation displayMenu:", {{"menu",2}}},
    {0x18ab376f4, "loupe: accelerated behavior", {{"state",3}}},
    {0x18ab37a6c, "accelerated loupe: interactive input", {{"interactive",0}}},
    {0x18ab37b44, "accelerated loupe end: root allows commands", {{"allowed",24}}},
    {0x18ab37b5c, "accelerated loupe requests menu", {{"assistant",0}}},
    {0x18ab80218, "UIEditMenuInteraction presentEditMenuWithConfiguration:", {{"interaction",0},{"configuration",2}}},
    {0x18ab80268, "edit interaction needs attached view", {{"view",21}}},
    {0x18ab802f0, "prepare menu and suggested actions", {{"interaction",0}}},
    {0x18ab8049c, "prepared menu must exist", {{"menu",0}}},
    {0x18ab804a8, "configuration still active", {{"configuration",9}}},
    {0x18ab804c4, "out-of-process edit menu driver", {{"enabled",0}}},
    {0x18ab80580, "driver displayMenu:configuration:", {{"driver",0},{"menu",2}}},
    {0x18abb753c, "loupe: cursor behavior", {{"state",3}}},
};

struct registers { struct qemu_plugin_register *handle[64]; };
static struct qemu_plugin_scoreboard *registers;

static void cpu_init(unsigned cpu, void *unused) {
    (void)unused;
    struct registers *r = qemu_plugin_scoreboard_find(registers, cpu);
    memset(r, 0, sizeof(*r));
    GArray *all = qemu_plugin_get_registers();
    for (guint i = 0; i < all->len; i++) {
        qemu_plugin_reg_descriptor d = g_array_index(all, qemu_plugin_reg_descriptor, i);
        char bank, trailing;
        unsigned n;
        if (sscanf(d.name, "%c%u%c", &bank, &n, &trailing) != 2 || n >= 32) continue;
        if (bank == 'x') r->handle[n] = d.handle;
        if (bank == 'v' || bank == 'z' || bank == 'd') r->handle[D0 + n] = d.handle;
    }
    g_array_free(all, TRUE);
}

static bool read_word(GByteArray *bytes, uint64_t *value) {
    if (bytes->len < sizeof(*value)) return false;
    memcpy(value, bytes->data, sizeof(*value));
    *value = GUINT64_FROM_LE(*value);
    return true;
}

static bool reg_value(const struct registers *r, unsigned reg, GByteArray *bytes, uint64_t *value) {
    g_byte_array_set_size(bytes, 0);
    return r->handle[reg] && qemu_plugin_read_register(r->handle[reg], bytes) && read_word(bytes, value);
}

/* Same two reads as 23G90 CFRunLoopCopyCurrentMode at 0x18354c71c/724,
 * on the thread adding this timer. Both objc/CF object fields are ordinary pointers. */
static void append_active_mode(GString *line, const struct registers *r, GByteArray *bytes) {
    uint64_t loop, mode;
    if (reg_value(r, 0, bytes, &loop) && loop &&
        qemu_plugin_read_memory_vaddr(loop + 0xa60, bytes, 8) && read_word(bytes, &mode)) {
        if (!mode) {
            g_string_append(line, " activeMode=none");
            return;
        }
        if (qemu_plugin_read_memory_vaddr(mode + 0x50, bytes, 8) && read_word(bytes, &mode)) {
            g_string_append_printf(line, " activeMode=0x%" PRIx64, mode);
            return;
        }
    }
    g_string_append(line, " activeMode=unreadable");
}

static void entered(unsigned int cpu, void *data) {
    const struct site *site = data;
    struct registers *r = qemu_plugin_scoreboard_find(registers, cpu);
    g_autoptr(GByteArray) bytes = g_byte_array_new();
    GString *line = g_string_new(NULL);
    g_string_append_printf(line, "[edit-menu] cpu=%u pc=0x%" PRIx64 " %s", cpu, site->pc, site->name);
    for (size_t i = 0; i < G_N_ELEMENTS(site->fields) && site->fields[i].name; i++) {
        struct field field = site->fields[i];
        g_string_append_printf(line, " %s=", field.name);
        uint64_t bits;
        if (!reg_value(r, field.reg, bytes, &bits)) {
            g_string_append(line, "unreadable");
            continue;
        }
        if (field.reg >= D0) {
            double value;
            memcpy(&value, &bits, sizeof(value));
            g_string_append_printf(line, "%.6f", value);
        } else {
            g_string_append_printf(line, "0x%" PRIx64, bits);
        }
    }
    if (site->pc == ADD_SCHEDULED_TIMER) append_active_mode(line, r, bytes);
    fprintf(stderr, "%s\n", line->str);
    g_string_free(line, TRUE);
}

static void translated(struct qemu_plugin_tb *tb, void *data) {
    (void)data;
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    size_t count = qemu_plugin_tb_n_insns(tb);
    /* Fixed-width A64 instructions. A gate can be in the middle of a TB. */
    size_t lo = 0, hi = G_N_ELEMENTS(sites);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sites[mid].pc < start) lo = mid + 1;
        else hi = mid;
    }
    for (size_t i = lo; i < G_N_ELEMENTS(sites); i++) {
        uint64_t offset = (sites[i].pc - start) / 4;
        if (offset >= count) break;
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, offset);
        if (qemu_plugin_insn_vaddr(insn) == sites[i].pc)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, entered, QEMU_PLUGIN_CB_R_REGS, (void *)&sites[i]);
    }
}

static void finished(void *unused) {
    (void)unused;
    qemu_plugin_scoreboard_free(registers);
}

static bool pinned_cache(void) {
    const uint8_t expected[] = {0xf2,0x16,0xd3,0xf4,0x70,0x64,0x33,0x59,0x88,0x40,0x41,0xc1,0xd1,0xa2,0xa7,0x2e};
    const char *path = getenv("IOSWINE_DSC");
    FILE *cache = path ? fopen(path, "rb") : NULL;
    if (!cache) return false;
    uint8_t uuid[sizeof(expected)];
    bool match = fseek(cache, 0x58, SEEK_SET) == 0 && fread(uuid, 1, sizeof(uuid), cache) == sizeof(uuid)
                 && memcmp(uuid, expected, sizeof(uuid)) == 0;
    fclose(cache);
    return match;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
    (void)argv;
    if (argc || info->system_emulation || strcmp(info->target_name, "aarch64") != 0 || !pinned_cache()) {
        fputs("[edit-menu] requires aarch64 user mode and the pinned 23G90 main cache in IOSWINE_DSC\n", stderr);
        return -1;
    }
    registers = qemu_plugin_scoreboard_new(sizeof(struct registers));
    qemu_plugin_register_vcpu_init_cb(id, cpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    qemu_plugin_register_atexit_cb(id, finished, NULL);
    fputs("[edit-menu] armed 23G90 selection, timer and presentation gates\n", stderr);
    return 0;
}
