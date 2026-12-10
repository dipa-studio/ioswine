#include "crash_report.h"
#include "linux.h"
#include <stdint.h>
#include <stddef.h>

#define LSK_MH_MAGIC_64     0xfeedfacfu
#define LSK_LC_SEGMENT_64   0x19u
#define LSK_VM_PROT_EXECUTE 4

struct lsk_mach_header_64 {
    uint32_t magic;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};

struct lsk_load_command {
    uint32_t cmd;
    uint32_t cmdsize;
};

struct lsk_segment_command_64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    int32_t maxprot;
    int32_t initprot;
    uint32_t nsects;
    uint32_t flags;
};

struct crash_buf {
    char *data;
    size_t cap;
    size_t len;
};

static void cb_init(struct crash_buf *b, char *data, size_t cap) {
    b->data = data;
    b->cap = cap;
    b->len = 0;
}

static void cb_char(struct crash_buf *b, char c) {
    if (b->len < b->cap) b->data[b->len++] = c;
}

static void cb_mem(struct crash_buf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n && b->len < b->cap; i++) b->data[b->len++] = s[i];
}

static void cb_str(struct crash_buf *b, const char *s) {
    if (!s) return;
    while (*s && b->len < b->cap) b->data[b->len++] = *s++;
}

static void cb_hex0x(struct crash_buf *b, uint64_t val) {
    static const char hex[] = "0123456789abcdef";
    cb_str(b, "0x");
    for (int i = 15; i >= 0; i--) cb_char(b, hex[(val >> (i * 4)) & 0xf]);
}

static void cb_hex_compact(struct crash_buf *b, uint64_t val) {
    static const char hex[] = "0123456789abcdef";
    cb_str(b, "0x");
    int started = 0;
    for (int i = 15; i >= 0; i--) {
        unsigned nib = (unsigned)((val >> (i * 4)) & 0xf);
        if (nib || started || i == 0) {
            cb_char(b, hex[nib]);
            started = 1;
        }
    }
}

uint64_t lsk_strip_pac(uint64_t val) {
#if defined(__aarch64__)
    register uint64_t x16 __asm__("x16") = val;
    __asm__(".inst 0xdac143f0" : "+r"(x16)); /* xpaci x16 */
    return x16;
#else
    if (val >= (1ULL << 48)) return val & 0x0000ffffffffffffULL;
    return val;
#endif
}

/* Async-signal-safe mapping check using raw SYS_mincore so signal dumps
 * never fault on unmapped addresses. */
int lsk_addr_readable(uint64_t addr, size_t len) {
    if (len == 0 || addr < 0x10000ULL || addr >= 0xffffffffffffULL) return 0;
    if (addr + len < addr || addr + len > 0xffffffffffffULL) return 0;
    uint64_t page_sz = 4096;
    uint64_t p = addr & ~(page_sz - 1);
    unsigned char vec[4];
    long r = sys3(SYS_mincore, (long)p, (long)page_sz, (long)vec);
    if (r == -22 /* EINVAL: 16K page kernel */) {
        page_sz = 16384;
        p = addr & ~(page_sz - 1);
        r = sys3(SYS_mincore, (long)p, (long)page_sz, (long)vec);
    }
    if (r != 0) return 0;
    uint64_t end_p = (addr + len - 1) & ~(page_sz - 1);
    while (p < end_p) {
        p += page_sz;
        if (sys3(SYS_mincore, (long)p, (long)page_sz, (long)vec) != 0) return 0;
    }
    return 1;
}

static int segname_eq(const char seg[16], const char *lit) {
    for (int i = 0; i < 16; i++) {
        char c = seg[i];
        char l = lit[i];
        if (c != l) return 0;
        if (l == '\0') return 1;
    }
    return lit[16] == '\0';
}

static void copy_safe_basename(const char *path, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    out[0] = '\0';
    uint64_t p = (uint64_t)(uintptr_t)path;
    if (p < 0x10000ULL || p >= 0xffffffffffffULL) return;

    char tmp[512];
    size_t n = 0;
    uint64_t checked_page = ~(uint64_t)0;
    while (n < sizeof(tmp) - 1) {
        uint64_t addr = p + n;
        uint64_t pg = addr & ~4095ULL;
        if (pg != checked_page) {
            if (!lsk_addr_readable(addr, 1)) break;
            checked_page = pg;
        }
        char c = *(const volatile char *)(uintptr_t)addr;
        if (c == '\0') break;
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) {
            n = 0;
            break;
        }
        tmp[n++] = c;
    }
    if (n == 0) return;
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        if (tmp[i] == '/' && i + 1 < n) start = i + 1;
    }
    size_t len = n - start;
    if (len >= out_cap) len = out_cap - 1;
    for (size_t i = 0; i < len; i++) out[i] = tmp[start + i];
    out[len] = '\0';
}

/* Returns: 2 = __TEXT or executable segment match, 1 = other non-__LINKEDIT segment match, 0 = none. */
static int match_macho_image(uint64_t mh, const char *path, uint64_t addr, struct lsk_image_match *out) {
    if (mh < 0x10000ULL || mh >= 0xffffffffffffULL || (mh & 3)) return 0;
    if (!lsk_addr_readable(mh, sizeof(struct lsk_mach_header_64))) return 0;

    struct lsk_mach_header_64 hdr;
    __builtin_memcpy(&hdr, (const void *)(uintptr_t)mh, sizeof(hdr));
    if (hdr.magic != LSK_MH_MAGIC_64) return 0;
    if (hdr.ncmds == 0 || hdr.ncmds > 512 || hdr.sizeofcmds > 131072) return 0;
    if (!lsk_addr_readable(mh + sizeof(hdr), hdr.sizeofcmds)) return 0;

    const uint8_t *cp = (const uint8_t *)(uintptr_t)(mh + sizeof(hdr));
    const uint8_t *end = cp + hdr.sizeofcmds;
    int64_t slide = 0;
    int have_slide = 0;
    int best = 0;

    for (uint32_t i = 0; i < hdr.ncmds && cp + sizeof(struct lsk_load_command) <= end; i++) {
        struct lsk_load_command lc;
        __builtin_memcpy(&lc, cp, sizeof(lc));
        if (lc.cmdsize < sizeof(lc) || cp + lc.cmdsize > end) break;
        if (lc.cmd == LSK_LC_SEGMENT_64 && lc.cmdsize >= sizeof(struct lsk_segment_command_64)) {
            struct lsk_segment_command_64 sc;
            __builtin_memcpy(&sc, cp, sizeof(sc));
            int is_text = segname_eq(sc.segname, "__TEXT");
            if (is_text) {
                slide = (int64_t)(mh - sc.vmaddr);
                have_slide = 1;
            }
            if (sc.filesize == 0 && segname_eq(sc.segname, "__PAGEZERO")) {
                cp += lc.cmdsize;
                continue;
            }
            if (segname_eq(sc.segname, "__LINKEDIT")) {
                cp += lc.cmdsize;
                continue;
            }
            if (have_slide && sc.vmsize > 0) {
                uint64_t lo = (uint64_t)((int64_t)sc.vmaddr + slide);
                uint64_t hi = lo + sc.vmsize;
                if (hi > lo && addr >= lo && addr < hi) {
                    int quality = (is_text || (sc.initprot & LSK_VM_PROT_EXECUTE)) ? 2 : 1;
                    if (quality > best) {
                        best = quality;
                        if (out) {
                            out->base = mh;
                            out->offset = (addr >= mh) ? (addr - mh) : (addr - lo);
                            copy_safe_basename(path, out->name, sizeof(out->name));
                            if (out->name[0] == '\0') {
                                out->name[0] = '?';
                                out->name[1] = '\0';
                            }
                        }
                        if (best == 2) return 2;
                    }
                }
            }
        }
        cp += lc.cmdsize;
    }
    return best;
}

int lsk_lookup_image_addr(uint64_t raw_addr,
                          const struct iosw_dyld_all_image_infos *infos,
                          uint64_t lsk_base,
                          struct lsk_image_match *out) {
    uint64_t addr = lsk_strip_pac(raw_addr);
    if (addr < 0x10000ULL || addr >= 0xffffffffffffULL) return 0;

    struct lsk_image_match fallback;
    int have_fallback = 0;

    if (lsk_base) {
        int rc = match_macho_image(lsk_base, "libsystem_kernel.dylib", addr, out);
        if (rc == 2) return 1;
        if (rc == 1 && out) {
            fallback = *out;
            have_fallback = 1;
        }
    }

    if (infos && lsk_addr_readable((uint64_t)(uintptr_t)infos, sizeof(*infos))) {
        uint32_t count = __atomic_load_n(&infos->image_count, __ATOMIC_ACQUIRE);
        if (count > 4096) count = 4096;
        const struct iosw_dyld_image_info *arr = infos->images;
        if (arr && (uint64_t)(uintptr_t)arr >= 0x10000ULL && (uint64_t)(uintptr_t)arr < 0xffffffffffffULL) {
            uint64_t checked_page = ~(uint64_t)0;
            for (uint32_t i = 0; i < count; i++) {
                uint64_t ent_addr = (uint64_t)(uintptr_t)&arr[i];
                uint64_t pg0 = ent_addr & ~4095ULL;
                uint64_t pg1 = (ent_addr + sizeof(arr[i]) - 1) & ~4095ULL;
                if (pg0 != checked_page || pg1 != checked_page) {
                    if (!lsk_addr_readable(ent_addr, sizeof(arr[i]))) break;
                    checked_page = pg1;
                }
                uint64_t mh = arr[i].load_address;
                const char *path = arr[i].path;
                struct lsk_image_match cand;
                int rc = match_macho_image(mh, path, addr, &cand);
                if (rc == 2) {
                    if (out) *out = cand;
                    return 1;
                }
                if (rc == 1 && !have_fallback) {
                    fallback = cand;
                    have_fallback = 1;
                }
            }
        }
    }

    if (have_fallback) {
        if (out) *out = fallback;
        return 1;
    }
    return 0;
}

static void cb_image_annot(struct crash_buf *b, uint64_t addr,
                           const struct iosw_dyld_all_image_infos *infos,
                           uint64_t lsk_base) {
    struct lsk_image_match m;
    if (lsk_lookup_image_addr(addr, infos, lsk_base, &m)) {
        cb_str(b, " (");
        cb_str(b, m.name);
        cb_str(b, " base=");
        cb_hex_compact(b, m.base);
        cb_str(b, " +");
        cb_hex_compact(b, m.offset);
        cb_str(b, ")");
    }
}

static size_t read_safe_cstr(uint64_t addr, char *dst, size_t max_len, int printable_only) {
    if (addr < 0x10000ULL || addr >= 0xffffffffffffULL) return 0;
    size_t len = 0;
    uint64_t checked_page = ~(uint64_t)0;
    while (len < max_len) {
        uint64_t a = addr + len;
        uint64_t pg = a & ~4095ULL;
        if (pg != checked_page) {
            if (!lsk_addr_readable(a, 1)) return 0;
            checked_page = pg;
        }
        unsigned char c = *(const volatile unsigned char *)(uintptr_t)a;
        if (c == 0) break;
        if (printable_only && (c < 9 || c > 126)) return 0;
        dst[len++] = (char)c;
    }
    return len;
}

static void lsk_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    int retries = 0;
    while (off < len) {
        long w = sys_write(fd, buf + off, len - off);
        if (w > 0) {
            off += (size_t)w;
            retries = 0;
        } else if (w == -4 /* EINTR */ && retries < 16) {
            retries++;
        } else {
            break;
        }
    }
}

size_t lsk_crash_format(char *out, size_t cap, const struct lsk_crash_ctx *ctx) {
    struct crash_buf b;
    cb_init(&b, out, cap);
    if (!ctx || !ctx->mc) {
        cb_str(&b, "\n[lsk CRASH] sig=");
        cb_hex0x(&b, ctx ? (uint64_t)(unsigned int)ctx->sig : 0);
        cb_str(&b, " tid=");
        cb_hex0x(&b, ctx ? ctx->tid : 0);
        cb_str(&b, " (no ucontext)\n");
        return b.len;
    }

    const struct lsk_sigcontext_a64 *mc = ctx->mc;
    uint64_t pc = lsk_strip_pac(mc->pc);
    uint64_t lr = lsk_strip_pac(mc->regs[30]);

    cb_str(&b, "\n[lsk CRASH] sig=");
    cb_hex0x(&b, (uint64_t)(unsigned int)ctx->sig);
    cb_str(&b, " pc=");
    cb_hex0x(&b, pc);
    cb_str(&b, " lr=");
    cb_hex0x(&b, lr);
    cb_str(&b, " sp=");
    cb_hex0x(&b, mc->sp);
    cb_str(&b, " fp=");
    cb_hex0x(&b, mc->regs[29]);
    cb_str(&b, " tid=");
    cb_hex0x(&b, ctx->tid);
    cb_str(&b, " fault=");
    cb_hex0x(&b, ctx->fault_addr);
    cb_str(&b, " x0=");
    cb_hex0x(&b, mc->regs[0]);
    cb_str(&b, " x8=");
    cb_hex0x(&b, mc->regs[8]);
    cb_str(&b, " x9=");
    cb_hex0x(&b, mc->regs[9]);
    cb_str(&b, " x16=");
    cb_hex0x(&b, mc->regs[16]);

    cb_str(&b, "\n[lsk PC] ");
    cb_hex0x(&b, pc);
    cb_image_annot(&b, pc, ctx->dyld_infos, ctx->lsk_base);
    cb_str(&b, "\n[lsk LR] ");
    cb_hex0x(&b, lr);
    cb_image_annot(&b, lr, ctx->dyld_infos, ctx->lsk_base);

    cb_str(&b, "\n[lsk REGS] x19=");
    cb_hex0x(&b, mc->regs[19]);
    cb_str(&b, " x20=");
    cb_hex0x(&b, mc->regs[20]);
    cb_str(&b, " x21=");
    cb_hex0x(&b, mc->regs[21]);
    cb_str(&b, " x22=");
    cb_hex0x(&b, mc->regs[22]);
    cb_str(&b, " x23=");
    cb_hex0x(&b, mc->regs[23]);
    cb_str(&b, " x24=");
    cb_hex0x(&b, mc->regs[24]);
    cb_str(&b, " x25=");
    cb_hex0x(&b, mc->regs[25]);

    cb_str(&b, "\n[lsk ALLREGS]");
    for (int r = 0; r < 31; r++) {
        char nm[5];
        nm[0] = ' ';
        nm[1] = 'x';
        nm[2] = (char)('0' + r / 10);
        nm[3] = (char)('0' + r % 10);
        nm[4] = '=';
        cb_mem(&b, nm, 5);
        cb_hex0x(&b, mc->regs[r]);
        if (r % 8 == 7) cb_str(&b, "\n[lsk ALLREGS]");
    }

    cb_str(&b, "\n[lsk STACK]");
    if (mc->sp >= 0x10000ULL && mc->sp < 0xffffffffffffULL && (mc->sp & 7) == 0) {
        for (int k = 0; k < 24; k++) {
            uint64_t slot = mc->sp + (uint64_t)k * 8ULL;
            if (!lsk_addr_readable(slot, 8)) break;
            uint64_t val = *(const volatile uint64_t *)(uintptr_t)slot;
            cb_char(&b, ' ');
            cb_hex0x(&b, val);
            if (k % 6 == 5 && k != 23) cb_str(&b, "\n[lsk STACK]");
        }
    }
    cb_char(&b, '\n');

    uint64_t fp = mc->regs[29];
    for (int i = 0; i < 16 && fp >= 0x10000ULL && fp < 0xffffffffffffULL && (fp & 7) == 0; i++) {
        if (!lsk_addr_readable(fp, 16)) break;
        const volatile uint64_t *frame = (const volatile uint64_t *)(uintptr_t)fp;
        uint64_t next_fp = frame[0];
        uint64_t flr = lsk_strip_pac(frame[1]);
        cb_str(&b, "  [lsk frame] lr=");
        cb_hex0x(&b, flr);
        cb_str(&b, " fp=");
        cb_hex0x(&b, fp);
        cb_image_annot(&b, flr, ctx->dyld_infos, ctx->lsk_base);
        cb_char(&b, '\n');
        if (next_fp <= fp || (next_fp - fp) >= 0x1000000ULL || next_fp >= 0xffffffffffffULL || (next_fp & 7))
            break;
        fp = next_fp;
    }

    if (ctx->include_apple_probes) {
        if (pc == 0x1be046260ULL || (pc >= 0x1be000000ULL && pc < 0x1be100000ULL)) {
            if (lsk_addr_readable(0x1eb635238ULL + 8, 8)) {
                uint64_t msg_addr = *(const volatile uint64_t *)(uintptr_t)(0x1eb635238ULL + 8);
                char msg[256];
                size_t len = read_safe_cstr(msg_addr, msg, sizeof(msg), 1);
                if (len > 0) {
                    cb_str(&b, "  [libdispatch crash] ");
                    cb_mem(&b, msg, len);
                    cb_char(&b, '\n');
                }
            }
            uint64_t q = mc->regs[19];
            if (q > 0x100000000ULL && q < 0xffffffffffffULL && lsk_addr_readable(q + 40, 40)) {
                uint64_t lbl = *(const volatile uint64_t *)(uintptr_t)(q + 72);
                if (lbl < 0x100000000ULL || lbl >= 0xffffffffffffULL) {
                    lbl = *(const volatile uint64_t *)(uintptr_t)(q + 40);
                }
                char label[128];
                size_t len = read_safe_cstr(lbl, label, sizeof(label), 1);
                if (len > 0) {
                    cb_str(&b, "  [queue label] ");
                    cb_mem(&b, label, len);
                    cb_char(&b, '\n');
                }
            }
        }

        if (ctx->sig == 5) {
            uint64_t cand[4] = { mc->regs[0], mc->regs[19], mc->regs[20], mc->regs[21] };
            for (int c = 0; c < 4; c++) {
                if (cand[c] < 0x100000000ULL || cand[c] >= 0xffffffffffffULL) continue;
                char msg[300];
                size_t len = read_safe_cstr(cand[c], msg, sizeof(msg), 1);
                if (len >= 8) {
                    cb_str(&b, "[lsk TRAP msg] ");
                    cb_mem(&b, msg, len);
                    cb_char(&b, '\n');
                }
            }
        }

        if (lsk_addr_readable(0x1ecc9e608ULL, 8)) {
            uint64_t hp_addr = *(const volatile uint64_t *)(uintptr_t)0x1ecc9e608ULL;
            cb_str(&b, "[lsk HOOKS] dispatch xpc hooks=");
            cb_hex0x(&b, hp_addr);
            if (hp_addr > 0x100000000ULL && hp_addr < 0xffffffffffffULL && lsk_addr_readable(hp_addr, 48)) {
                const volatile uint64_t *hp = (const volatile uint64_t *)(uintptr_t)hp_addr;
                for (int i = 0; i < 6; i++) {
                    cb_char(&b, ' ');
                    cb_hex0x(&b, hp[i] & 0xffffffffffffULL);
                }
            }
            cb_char(&b, '\n');
        }
    }

    return b.len;
}

int lsk_crash_report_emit(struct lsk_crash_gate *gate,
                          int fd,
                          const struct lsk_crash_ctx *ctx,
                          int *out_is_first) {
    uint64_t tid = (ctx && ctx->tid) ? ctx->tid : 1;
    if (gate && __atomic_load_n(&gate->write_lock, __ATOMIC_ACQUIRE) == tid) {
        if (out_is_first) *out_is_first = 0;
        return -1;
    }

    int is_first = 1;
    if (gate) {
        uint64_t zero = 0;
        is_first = __atomic_compare_exchange_n(&gate->first_tid, &zero, tid,
                                               0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (out_is_first) *out_is_first = is_first;

    char stack_buf[8192];
    size_t len = lsk_crash_format(stack_buf, sizeof(stack_buf), ctx);

    if (gate && !is_first) {
        for (int spin = 0; spin < 200000; spin++) {
            if (__atomic_load_n(&gate->first_done, __ATOMIC_ACQUIRE)) break;
            sys0(SYS_sched_yield);
        }
    }

    int got_lock = 0;
    if (gate) {
        for (int spin = 0; spin < 200000; spin++) {
            uint64_t zero = 0;
            if (__atomic_compare_exchange_n(&gate->write_lock, &zero, tid,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                got_lock = 1;
                break;
            }
            sys0(SYS_sched_yield);
        }
    }

    if (len > 0) lsk_write_all(fd, stack_buf, len);

    if (is_first && ctx && ctx->on_first_after_write) {
        ctx->on_first_after_write(ctx->on_first_arg);
    }

    if (gate && is_first) {
        __atomic_store_n(&gate->first_done, 1, __ATOMIC_RELEASE);
    }
    if (gate && got_lock) {
        __atomic_store_n(&gate->write_lock, 0, __ATOMIC_RELEASE);
    }
    return 0;
}

void lsk_dump_frames_emit(volatile int *lock,
                          int fd,
                          uint64_t tid,
                          uint32_t tsd3,
                          const struct lsk_sigcontext_a64 *mc,
                          const struct iosw_dyld_all_image_infos *infos,
                          uint64_t lsk_base) {
    char stack_buf[4096];
    struct crash_buf b;
    cb_init(&b, stack_buf, sizeof(stack_buf));

    cb_str(&b, "[lsk DUMP] tid=");
    cb_hex0x(&b, tid);
    cb_str(&b, " tsd3=");
    cb_hex0x(&b, tsd3);

    uint64_t fp_val = 0;
    if (mc) {
        uint64_t pc = lsk_strip_pac(mc->pc);
        uint64_t lr = lsk_strip_pac(mc->regs[30]);
        cb_str(&b, " pc="); cb_hex0x(&b, pc);
        cb_str(&b, " lr="); cb_hex0x(&b, lr);
        cb_str(&b, " x0="); cb_hex0x(&b, mc->regs[0]);
        cb_str(&b, " x1="); cb_hex0x(&b, mc->regs[1]);
        cb_str(&b, " x16="); cb_hex0x(&b, mc->regs[16]);
        cb_image_annot(&b, pc, infos, lsk_base);
        fp_val = mc->regs[29];
    }
    cb_char(&b, '\n');

    uint64_t fp = fp_val;
    for (int f = 0; f < 24 && fp > 0x100000ULL && fp < 0xffffffffffffULL && (fp & 7) == 0; f++) {
        if (!lsk_addr_readable(fp, 16)) break;
        const volatile uint64_t *frame = (const volatile uint64_t *)(uintptr_t)fp;
        uint64_t next_fp = frame[0];
        uint64_t flr = lsk_strip_pac(frame[1]);
        cb_str(&b, "  lr=");
        cb_hex0x(&b, flr);
        cb_image_annot(&b, flr, infos, lsk_base);
        cb_char(&b, '\n');
        if (next_fp <= fp || (next_fp - fp) >= 0x1000000ULL || next_fp >= 0xffffffffffffULL || (next_fp & 7))
            break;
        fp = next_fp;
    }

    int got_lock = 0;
    if (lock) {
        for (int spin = 0; spin < 10000; spin++) {
            if (!__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE)) {
                got_lock = 1;
                break;
            }
            sys0(SYS_sched_yield);
        }
    }

    if (b.len > 0) lsk_write_all(fd, stack_buf, b.len);

    if (lock && got_lock) {
        __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
    }
}
