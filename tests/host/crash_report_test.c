#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "crash_report.h"

struct fake_macho {
    struct {
        uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
    } hdr;
    struct {
        uint32_t cmd, cmdsize;
        char segname[16];
        uint64_t vmaddr, vmsize, fileoff, filesize;
        int32_t maxprot, initprot;
        uint32_t nsects, flags;
    } segs[3];
    uint8_t body[4096];
};

static struct fake_macho *make_fake_image(uint64_t link_vmaddr, uint64_t text_size, uint64_t data_size) {
    size_t map_sz = 65536;
    void *p = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    struct fake_macho *m = (struct fake_macho *)p;
    memset(m, 0, sizeof(*m));
    m->hdr.magic = 0xfeedfacfu;
    m->hdr.cputype = 0x0100000c;
    m->hdr.filetype = 6;
    m->hdr.ncmds = 3;
    m->hdr.sizeofcmds = sizeof(m->segs);

    /* __PAGEZERO */
    m->segs[0].cmd = 0x19;
    m->segs[0].cmdsize = sizeof(m->segs[0]);
    memcpy(m->segs[0].segname, "__PAGEZERO", 10);
    m->segs[0].vmaddr = 0;
    m->segs[0].vmsize = link_vmaddr;
    m->segs[0].filesize = 0;

    /* __TEXT */
    m->segs[1].cmd = 0x19;
    m->segs[1].cmdsize = sizeof(m->segs[1]);
    memcpy(m->segs[1].segname, "__TEXT", 6);
    m->segs[1].vmaddr = link_vmaddr;
    m->segs[1].vmsize = text_size;
    m->segs[1].filesize = text_size;
    m->segs[1].initprot = 5; /* R|X */

    /* __DATA */
    m->segs[2].cmd = 0x19;
    m->segs[2].cmdsize = sizeof(m->segs[2]);
    memcpy(m->segs[2].segname, "__DATA", 6);
    m->segs[2].vmaddr = link_vmaddr + text_size;
    m->segs[2].vmsize = data_size;
    m->segs[2].filesize = data_size;
    m->segs[2].initprot = 3; /* R|W */

    return m;
}

static void test_image_lookup_and_format(void) {
    struct fake_macho *exe = make_fake_image(0x100000000ULL, 0x8000, 0x4000);
    struct fake_macho *fw  = make_fake_image(0x0ULL,         0x6000, 0x2000);
    struct fake_macho *lsk = make_fake_image(0x0ULL,         0x8000, 0x2000);

    struct iosw_dyld_image_info imgs[2] = {
        { .load_address = (uint64_t)(uintptr_t)exe, .path = "/data/local/tmp/ioswine/Feather.app/Feather", .file_mod_date = 0 },
        { .load_address = (uint64_t)(uintptr_t)fw,  .path = "/data/local/tmp/ioswine/Feather.app/Frameworks/AsyncDisplayKit.framework/AsyncDisplayKit", .file_mod_date = 0 },
    };
    struct iosw_dyld_all_image_infos infos = {
        .version = 2,
        .image_count = 2,
        .images = imgs,
    };

    uint64_t pc = (uint64_t)(uintptr_t)exe + 0x1234;
    uint64_t lr = (uint64_t)(uintptr_t)fw  + 0x2340;
    uint64_t lsk_addr = (uint64_t)(uintptr_t)lsk + 0x3450;

    struct lsk_image_match m;
    assert(lsk_lookup_image_addr(pc, &infos, (uint64_t)(uintptr_t)lsk, &m) == 1);
    assert(m.base == (uint64_t)(uintptr_t)exe);
    assert(m.offset == 0x1234);
    assert(strcmp(m.name, "Feather") == 0);

    assert(lsk_lookup_image_addr(lr, &infos, (uint64_t)(uintptr_t)lsk, &m) == 1);
    assert(m.base == (uint64_t)(uintptr_t)fw);
    assert(m.offset == 0x2340);
    assert(strcmp(m.name, "AsyncDisplayKit") == 0);

    assert(lsk_lookup_image_addr(lsk_addr, &infos, (uint64_t)(uintptr_t)lsk, &m) == 1);
    assert(m.base == (uint64_t)(uintptr_t)lsk);
    assert(m.offset == 0x3450);
    assert(strcmp(m.name, "libsystem_kernel.dylib") == 0);

    /* Synthetic frame chain on stack */
    uint64_t frames[6];
    frames[4] = 0; /* end of chain */
    frames[5] = lsk_addr;
    frames[2] = (uint64_t)(uintptr_t)&frames[4];
    frames[3] = lr;
    frames[0] = (uint64_t)(uintptr_t)&frames[2];
    frames[1] = pc;

    uint64_t fake_stack[24];
    for (int i = 0; i < 24; i++) fake_stack[i] = 0xdead0000ULL + (uint64_t)i;

    struct lsk_sigcontext_a64 mc;
    memset(&mc, 0, sizeof(mc));
    mc.pc = pc;
    mc.regs[30] = lr;
    mc.regs[29] = (uint64_t)(uintptr_t)&frames[0];
    mc.sp = (uint64_t)(uintptr_t)fake_stack;

    struct lsk_crash_ctx ctx = {
        .sig = 11,
        .tid = 0x1234,
        .fault_addr = 0x5278e4000ULL,
        .mc = &mc,
        .dyld_infos = &infos,
        .lsk_base = (uint64_t)(uintptr_t)lsk,
        .include_apple_probes = 0,
    };

    char out[8192];
    size_t n = lsk_crash_format(out, sizeof(out), &ctx);
    assert(n > 0 && n < sizeof(out));
    /* No NUL bytes inside formatted output! */
    assert(memchr(out, '\0', n) == NULL);
    out[n] = '\0';

    assert(strstr(out, "[lsk CRASH] sig=0x000000000000000b") != NULL);
    assert(strstr(out, "[lsk PC] ") != NULL);
    assert(strstr(out, "(Feather base=") != NULL);
    assert(strstr(out, "+0x1234)") != NULL);
    assert(strstr(out, "[lsk LR] ") != NULL);
    assert(strstr(out, "(AsyncDisplayKit base=") != NULL);
    assert(strstr(out, "+0x2340)") != NULL);
    assert(strstr(out, "(libsystem_kernel.dylib base=") != NULL);
    assert(strstr(out, "+0x3450)") != NULL);
    assert(strstr(out, "[lsk STACK] 0x00000000dead0000") != NULL);

    munmap(exe, 65536);
    munmap(fw, 65536);
    munmap(lsk, 65536);
}

static void test_corrupt_pointers_safe(void) {
    /* Reserve and unmap a page so we have a guaranteed unmapped pointer. */
    void *dead = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(dead != MAP_FAILED);
    munmap(dead, 4096);

    struct lsk_sigcontext_a64 mc;
    memset(&mc, 0, sizeof(mc));
    mc.pc = 0xdeadbeefULL;
    mc.regs[30] = 0xfeedfaceULL;
    mc.sp = (uint64_t)(uintptr_t)dead;
    mc.regs[29] = (uint64_t)(uintptr_t)dead;

    struct lsk_crash_ctx ctx = {
        .sig = 11,
        .tid = 0x99,
        .fault_addr = 0,
        .mc = &mc,
        .dyld_infos = (const struct iosw_dyld_all_image_infos *)dead,
        .lsk_base = (uint64_t)(uintptr_t)dead,
        .include_apple_probes = 0,
    };

    char out[8192];
    size_t n = lsk_crash_format(out, sizeof(out), &ctx);
    assert(n > 0 && n < sizeof(out));
    assert(memchr(out, '\0', n) == NULL);
    out[n] = '\0';
    assert(strstr(out, "[lsk CRASH] sig=0x000000000000000b") != NULL);
    assert(strstr(out, "[lsk frame]") == NULL);

    /* NULL ucontext is also safe. */
    ctx.mc = NULL;
    n = lsk_crash_format(out, sizeof(out), &ctx);
    assert(n > 0);
    assert(memchr(out, '\0', n) == NULL);
}

struct mt_shared {
    pthread_barrier_t barrier;
    struct lsk_crash_gate gate;
    int fd;
    struct iosw_dyld_all_image_infos infos;
    uint64_t lsk_base;
    int delay_first_us;
    uint64_t winning_tid;
};

struct mt_arg {
    struct mt_shared *sh;
    int idx;
    uint64_t pc;
    uint64_t lr;
    int is_first;
};

static void first_epilogue_cb(void *arg) {
    struct mt_arg *a = (struct mt_arg *)arg;
    if (a->sh->delay_first_us > 0) usleep((useconds_t)a->sh->delay_first_us);
    char marker[64];
    int len = snprintf(marker, sizeof(marker), "[lsk FIRST_EPILOGUE] tid=0x%016lx\n",
                       (unsigned long)(0x1000 + a->idx));
    ssize_t w = write(a->sh->fd, marker, (size_t)len);
    (void)w;
}

static void *mt_crash_worker(void *p) {
    struct mt_arg *a = (struct mt_arg *)p;
    uint64_t tid = 0x1000ULL + (uint64_t)a->idx;

    uint64_t frames[4];
    frames[2] = 0;
    frames[3] = a->lr + (uint64_t)a->idx * 4;
    frames[0] = (uint64_t)(uintptr_t)&frames[2];
    frames[1] = a->pc + (uint64_t)a->idx * 4;

    uint64_t stack_vals[24];
    for (int i = 0; i < 24; i++) stack_vals[i] = (tid << 16) | (uint64_t)i;

    struct lsk_sigcontext_a64 mc;
    memset(&mc, 0, sizeof(mc));
    mc.pc = a->pc + (uint64_t)a->idx * 4;
    mc.regs[30] = a->lr + (uint64_t)a->idx * 4;
    mc.regs[29] = (uint64_t)(uintptr_t)&frames[0];
    mc.sp = (uint64_t)(uintptr_t)stack_vals;
    for (int r = 0; r < 29; r++) mc.regs[r] = (tid << 8) | (uint64_t)r;

    struct lsk_crash_ctx ctx = {
        .sig = 11,
        .tid = tid,
        .fault_addr = 0x500000000ULL + tid,
        .mc = &mc,
        .dyld_infos = &a->sh->infos,
        .lsk_base = a->sh->lsk_base,
        .include_apple_probes = 0,
        .on_first_after_write = first_epilogue_cb,
        .on_first_arg = a,
    };

    pthread_barrier_wait(&a->sh->barrier);
    int rc = lsk_crash_report_emit(&a->sh->gate, a->sh->fd, &ctx, &a->is_first);
    assert(rc == 0);
    if (a->is_first) {
        __atomic_store_n(&a->sh->winning_tid, tid, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void verify_serialized_reports(const char *buf, size_t len, int expected_count, uint64_t expected_first_tid) {
    assert(memchr(buf, '\0', len) == NULL);
    const char *p = buf;
    const char *end = buf + len;
    int seen_reports = 0;
    uint64_t seen_tids[16];

    while (p < end) {
        while (p < end && *p == '\n') p++;
        if (p >= end) break;

        /* Each report must start cleanly with [lsk CRASH] */
        assert(strncmp(p, "[lsk CRASH] sig=0x000000000000000b ", 35) == 0);
        const char *tid_pos = strstr(p, " tid=0x");
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        assert(tid_pos != NULL && nl != NULL && tid_pos < nl);
        uint64_t tid = strtoull(tid_pos + 7, NULL, 16);
        if (seen_reports == 0) {
            assert(tid == expected_first_tid);
        }
        seen_tids[seen_reports] = tid;

        /* Verify exact line order with zero interleaving */
        p = nl + 1;
        assert(strncmp(p, "[lsk PC] ", 9) == 0);
        p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;

        assert(strncmp(p, "[lsk LR] ", 9) == 0);
        p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;

        assert(strncmp(p, "[lsk REGS] ", 11) == 0);
        p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;

        for (int line = 0; line < 4; line++) {
            assert(strncmp(p, "[lsk ALLREGS] ", 14) == 0);
            p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;
        }

        for (int line = 0; line < 4; line++) {
            assert(strncmp(p, "[lsk STACK] ", 12) == 0);
            p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;
        }

        for (int f = 0; f < 2; f++) {
            assert(strncmp(p, "  [lsk frame] lr=0x", 19) == 0);
            p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;
        }

        if (seen_reports == 0) {
            /* First report must include its epilogue BEFORE any second report starts */
            assert(strncmp(p, "[lsk FIRST_EPILOGUE] tid=0x", 27) == 0);
            uint64_t etid = strtoull(p + 27, NULL, 16);
            assert(etid == expected_first_tid);
            p = memchr(p, '\n', (size_t)(end - p)); assert(p); p++;
        }

        seen_reports++;
    }

    assert(seen_reports == expected_count);
    for (int i = 0; i < seen_reports; i++) {
        for (int j = i + 1; j < seen_reports; j++) {
            assert(seen_tids[i] != seen_tids[j]);
        }
    }
}

static void test_multithread_serialization(void) {
    struct fake_macho *exe = make_fake_image(0x100000000ULL, 0x8000, 0x2000);
    struct fake_macho *lsk = make_fake_image(0x0ULL,         0x8000, 0x2000);
    struct iosw_dyld_image_info imgs[1] = {
        { .load_address = (uint64_t)(uintptr_t)exe, .path = "/app/Feather.app/Feather", .file_mod_date = 0 },
    };

    for (int round = 0; round < 5; round++) {
        FILE *tmp = tmpfile();
        assert(tmp != NULL);
        int fd = fileno(tmp);

        struct mt_shared sh;
        memset(&sh, 0, sizeof(sh));
        pthread_barrier_init(&sh.barrier, NULL, 8);
        sh.fd = fd;
        sh.infos.version = 2;
        sh.infos.image_count = 1;
        sh.infos.images = imgs;
        sh.lsk_base = (uint64_t)(uintptr_t)lsk;
        sh.delay_first_us = (round == 0) ? 15000 : 1000; /* ensure secondary threads wait on first_done */

        pthread_t th[8];
        struct mt_arg args[8];
        for (int i = 0; i < 8; i++) {
            args[i].sh = &sh;
            args[i].idx = i;
            args[i].pc = (uint64_t)(uintptr_t)exe + 0x100;
            args[i].lr = (uint64_t)(uintptr_t)lsk + 0x200;
            args[i].is_first = 0;
            assert(pthread_create(&th[i], NULL, mt_crash_worker, &args[i]) == 0);
        }
        int first_count = 0;
        for (int i = 0; i < 8; i++) {
            pthread_join(th[i], NULL);
            if (args[i].is_first) first_count++;
        }
        assert(first_count == 1);
        pthread_barrier_destroy(&sh.barrier);

        off_t sz = lseek(fd, 0, SEEK_END);
        assert(sz > 0);
        char *buf = malloc((size_t)sz + 1);
        assert(buf != NULL);
        assert(pread(fd, buf, (size_t)sz, 0) == sz);
        buf[sz] = '\0';

        verify_serialized_reports(buf, (size_t)sz, 8, sh.winning_tid);

        free(buf);
        fclose(tmp);
    }

    munmap(exe, 65536);
    munmap(lsk, 65536);
}

static void test_reentrancy_guard(void) {
    struct lsk_crash_gate gate = { .first_tid = 0x77, .first_done = 0, .write_lock = 0x77 };
    struct lsk_crash_ctx ctx = { .sig = 11, .tid = 0x77, .mc = NULL };
    int is_first = 99;
    int rc = lsk_crash_report_emit(&gate, 2, &ctx, &is_first);
    assert(rc == -1);
    assert(is_first == 0);
}

struct dump_shared {
    pthread_barrier_t barrier;
    volatile int lock;
    int fd;
    uint64_t lsk_base;
};

static void *mt_dump_worker(void *p) {
    struct dump_shared *sh = (struct dump_shared *)p;
    uint64_t tid = (uint64_t)(uintptr_t)pthread_self() & 0xffffULL;
    if (tid == 0) tid = 1;

    uint64_t frames[4];
    frames[2] = 0;
    frames[3] = sh->lsk_base + 0x500;
    frames[0] = (uint64_t)(uintptr_t)&frames[2];
    frames[1] = sh->lsk_base + 0x400;

    struct lsk_sigcontext_a64 mc;
    memset(&mc, 0, sizeof(mc));
    mc.pc = sh->lsk_base + 0x300;
    mc.regs[30] = sh->lsk_base + 0x350;
    mc.regs[29] = (uint64_t)(uintptr_t)&frames[0];

    pthread_barrier_wait(&sh->barrier);
    lsk_dump_frames_emit(&sh->lock, sh->fd, tid, 0x303, &mc, NULL, sh->lsk_base);
    return NULL;
}

static void test_dump_frames_serialization(void) {
    struct fake_macho *lsk = make_fake_image(0x0ULL, 0x8000, 0x2000);
    FILE *tmp = tmpfile();
    assert(tmp != NULL);
    int fd = fileno(tmp);

    struct dump_shared sh;
    memset(&sh, 0, sizeof(sh));
    pthread_barrier_init(&sh.barrier, NULL, 8);
    sh.fd = fd;
    sh.lsk_base = (uint64_t)(uintptr_t)lsk;

    pthread_t th[8];
    for (int i = 0; i < 8; i++) assert(pthread_create(&th[i], NULL, mt_dump_worker, &sh) == 0);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&sh.barrier);

    off_t sz = lseek(fd, 0, SEEK_END);
    assert(sz > 0);
    char *buf = malloc((size_t)sz + 1);
    assert(buf != NULL);
    assert(pread(fd, buf, (size_t)sz, 0) == sz);
    buf[sz] = '\0';

    const char *p = buf, *end = buf + sz;
    int dumps = 0;
    while (p < end) {
        assert(strncmp(p, "[lsk DUMP] tid=0x", 17) == 0);
        const char *nl = memchr(p, '\n', (size_t)(end - p)); assert(nl);
        assert(strstr(p, "(libsystem_kernel.dylib base=") != NULL);
        p = nl + 1;
        for (int f = 0; f < 2; f++) {
            assert(strncmp(p, "  lr=0x", 7) == 0);
            nl = memchr(p, '\n', (size_t)(end - p)); assert(nl);
            p = nl + 1;
        }
        dumps++;
    }
    assert(dumps == 8);

    free(buf);
    fclose(tmp);
    munmap(lsk, 65536);
}

int main(void) {
    test_image_lookup_and_format();
    test_corrupt_pointers_safe();
    test_multithread_serialization();
    test_reentrancy_guard();
    test_dump_frames_serialization();
    printf("crash_report_test: 5 suites PASS\n");
    return 0;
}
