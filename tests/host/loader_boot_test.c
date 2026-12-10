/* Exercise darwin_boot and embedded-image lookup on the native host. The
 * fixtures contain Mach-O headers and native callback pointers, no guest code. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <poll.h>
#include <sys/wait.h>
#include <time.h>
#include "../../loader/dyld.c"

int rt_log_enabled;
uint64_t g_pagesize;
static int report_fd = -1, gate_fd = -1;
static int time_cache;
void rt_boot_stage(const char *stage) {
    if (time_cache) {
        struct timespec ts;
        assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
        printf("%s now_ns=%llu\n", stage, (unsigned long long)ts.tv_sec * 1000000000 + ts.tv_nsec);
    }
    if (report_fd >= 0 && !strcmp(stage, "wait_supervisor"))
        assert(write(report_fd, "W", 1) == 1);
}
int ldprintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = vdprintf(fd, fmt, ap);
    va_end(ap);
    return rc;
}
void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    _exit(127); /* match the freestanding loader's fatal status */
}

extern uint64_t dyld_api_call(uint64_t slot, uint64_t *args);
struct fixture {
    struct mach_header_64 mh;
    struct segment_command_64 text;
    struct section_64 sections[3];
    struct { uint32_t cmd, size, nameoff, timestamp, current, compat; char name[64]; } dep;
    init_fn init;
};
static struct fixture main_image, system_image;
static char events[16];
static size_t nevents;
static void record(char event) {
    assert(nevents + 1 < sizeof events);
    events[nevents++] = event;
}
static void main_init(int argc, char **argv, char **envp, char **apple, void *vars) {
    assert(argc == 1 && argv && envp && apple && vars == &g_vars);
    record('M');
}
static void mid_init(int argc, char **argv, char **envp, char **apple, void *vars) {
    (void)argc; (void)argv; (void)envp; (void)apple; (void)vars;
    record('B');
}
static void leaf_init(int argc, char **argv, char **envp, char **apple, void *vars) {
    (void)argc; (void)argv; (void)envp; (void)apple; (void)vars;
    record('A');
}
static void wrong_slice_init(int argc, char **argv, char **envp, char **apple, void *vars) {
    (void)argc; (void)argv; (void)envp; (void)apple; (void)vars;
    assert(!"selected arm64e slice instead of plain arm64 slice");
}

static struct fixture fixture(uint64_t preferred, const char *dependency, init_fn init) {
    struct fixture f = {
        .mh = {.magic = MH_MAGIC_64, .cputype = CPU_TYPE_ARM64, .filetype = MH_DYLIB,
               .ncmds = dependency ? 2 : 1},
        .text = {.cmd = LC_SEGMENT_64, .cmdsize = sizeof f.text + sizeof f.sections,
                 .segname = "__TEXT", .vmaddr = preferred, .vmsize = 4096,
                 .filesize = sizeof f, .maxprot = PROT_READ, .initprot = PROT_READ, .nsects = 3},
        .sections = {{.size = 8}, {.size = 8},
                     {.sectname = "__mod_init_func", .addr = preferred + offsetof(struct fixture, init),
                      .size = 8, .flags = 9}},
        .dep = {.cmd = LC_LOAD_DYLIB, .size = sizeof f.dep, .nameoff = offsetof(struct fixture, dep.name) - offsetof(struct fixture, dep)},
        .init = init
    };
    memcpy(f.sections[0].sectname, "__objc_imageinfo", 16);
    memcpy(f.sections[1].sectname, "__objc_nlclslist", 16);
    f.mh.sizeofcmds = f.text.cmdsize;
    if (dependency) {
        assert(strlen(dependency) < sizeof f.dep.name);
        strcpy(f.dep.name, dependency);
        f.mh.sizeofcmds += f.dep.size;
    }
    return f;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void write_fixture(const char *path, const struct fixture *f) {
    FILE *out = fopen(path, "wb");
    assert(out && fwrite(f, sizeof *f, 1, out) == 1 && fclose(out) == 0);
}

/* Match YouTube's libswiftCompatibilitySpan.dylib universal layout:
   FAT_MAGIC (big-endian) with arm64 at 0x4000 and arm64e (caps 0x80000002) at 0x18000. */
static void write_fat_fixture(const char *path, const struct fixture *arm64_f,
                              const struct fixture *arm64e_f) {
    const uint32_t off0 = 0x4000u, off1 = 0x18000u;
    const size_t total = (size_t)off1 + sizeof *arm64e_f;
    uint8_t *buf = calloc(1, total);
    assert(buf);
    put_be32(buf + 0, FAT_MAGIC);
    put_be32(buf + 4, 2);
    put_be32(buf + 8, CPU_TYPE_ARM64);
    put_be32(buf + 12, CPU_SUBTYPE_ARM64_ALL);
    put_be32(buf + 16, off0);
    put_be32(buf + 20, (uint32_t)sizeof *arm64_f);
    put_be32(buf + 24, 14);
    put_be32(buf + 28, CPU_TYPE_ARM64);
    put_be32(buf + 32, 0x80000002u);
    put_be32(buf + 36, off1);
    put_be32(buf + 40, (uint32_t)sizeof *arm64e_f);
    put_be32(buf + 44, 14);
    memcpy(buf + off0, arm64_f, sizeof *arm64_f);
    memcpy(buf + off1, arm64e_f, sizeof *arm64e_f);
    FILE *out = fopen(path, "wb");
    assert(out && fwrite(buf, total, 1, out) == 1 && fclose(out) == 0);
    free(buf);
}

static void mapped(uint32_t count, const struct objc_mapped_info *infos, void *block) {
    (void)infos; (void)block;
    assert(count == 4 && !nevents);
}
static void objc_load(const struct objc_mapped_info *info) {
    assert(g_image_infos.libsystem_initialized);
    if (info->mh == g_libsystem) record('s');
    else if (info->mh == g_exe.base) record('m');
    else if (info->mh == g_frameworks[0].base) record('b');
    else { assert(info->mh == g_frameworks[1].base); record('a'); }
}
static void system_init(int argc, char **argv, char **envp, char **apple, void *vars) {
    (void)argc; (void)argv; (void)envp; (void)apple; (void)vars;
    if (report_fd >= 0) {
        assert(!strcmp(envp[0], "FIRST=1") && !strcmp(envp[1], "LAST=1") && !envp[2]);
        assert(fcntl(gate_fd, F_GETFD) < 0 && errno == EBADF);
        assert(write(report_fd, "I", 1) == 1);
    }
    uint64_t callbacks[] = {4, (uintptr_t)mapped, (uintptr_t)objc_load, 0, 0};
    uint64_t args[8] = {0, (uintptr_t)callbacks};
    dyld_api_call(107, args);
    record('S');
}
static void added(uint64_t mh, long slide) {
    int idx = image_index(mh);
    assert(idx >= 0);
    uint64_t args[8] = {0, (uint64_t)idx};
    assert((uint64_t)slide == dyld_api_call(4, args));
    assert((uint64_t)slide == (mh == g_exe.base ? 0 : mh));
    record('s');
}
static int entry(int argc, char **argv, char **envp, char **apple) {
    (void)argc; (void)argv; (void)envp; (void)apple;
    fprintf(stderr, "boot order: %s (libSystem, Leaf, Middle, Main)\n", events);
    assert(!strcmp(events, "SsaAbBmM"));
    return 0;
}

/* A failed dlopen can roll back a whole closure. Pigeonhole two headers
 * into one starting slot; retry after rollback in reverse order. */
static void check_image_rollback(void) {
    static struct mach_header_64 headers[2 * MAX_IMAGES + 1];
    int first[2 * MAX_IMAGES] = {0};
    uint64_t a = 0, b = 0;
    for (size_t i = 0; i < sizeof headers / sizeof headers[0]; i++) {
        size_t slot = image_address_hash((uintptr_t)&headers[i]) & (2 * MAX_IMAGES - 1);
        if (first[slot]) {
            a = (uintptr_t)&headers[first[slot] - 1];
            b = (uintptr_t)&headers[i];
            break;
        }
        first[slot] = (int)i + 1;
    }
    assert(a && b);
    assert(add_image(a, "first") && add_image(b, "second"));
    assert(add_image(a, "alias") && g_nimg == 5);
    assert(image_index(a) == -1 && image_index(b) == -1);
    discard_unpublished_images(3);
    assert(add_image(b, "second") && add_image(a, "first") && g_nimg == 5);
    publish_images(3);
    assert(image_index(b) == 3 && image_index(a) == 4);
}

/* Minimal cache header with an invalid path followed by two valid aliases
 * for the same address. Load it via the normal read-only index builder. */
static void check_cache_paths(void) {
    size_t size = 2 * g_pagesize;
    uint8_t *header = calloc(1, size);
    assert(header);
    char *space = mmap(NULL, 3 * g_pagesize, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(space != MAP_FAILED && !munmap(space + g_pagesize, g_pagesize));
    *(uint32_t *)(header + 0x138) = 0x200; /* mappingWithSlideOffset */
    *(uint32_t *)(header + 0x13c) = 1;
    uint64_t *mapping = (void *)(header + 0x200);
    mapping[0] = (uintptr_t)(space + g_pagesize);
    mapping[1] = g_pagesize;
    *(uint32_t *)(header + 0x1c0) = 0x300; /* imagesOffset */
    *(uint32_t *)(header + 0x1c4) = 3;
    for (unsigned i = 0; i < 3; i++) {
        uint8_t *image = header + 0x300 + 32 * i;
        *(uint64_t *)image = mapping[0];
        *(uint32_t *)(image + 24) = i == 0 ? (uint32_t)size : 0x400 + 16 * i;
    }
    strcpy((char *)header + 0x410, "first");
    strcpy((char *)header + 0x420, "second");
    char path[] = "build/tests/host/cache-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && write(fd, header, size) == (ssize_t)size && !close(fd));
    dsc_load(path);
    assert(!strcmp(dsc_image_path(mapping[0]), "first"));
    assert(dsc_image_raw("second") == mapping[0] && !dsc_image_path(mapping[0] + 1));
    assert(!unlink(path) && !munmap(space, 3 * g_pagesize));
    free(header);
}

/* Two live Mach-O views: Avcodec re-exports ordinal 1 from an already mapped
   Avutil. Register only its resolved path so the lookup must expand LC_RPATH. */
static void check_reexports(void) {
    struct export_fixture {
        struct mach_header_64 mh;
        struct segment_command_64 text;
        struct linkedit_data_command exports;
        struct { uint32_t cmd, size, offset; char name[52]; } rpath;
        struct { uint32_t cmd, size, offset, timestamp, current, compat; char name[48]; } dep;
        uint8_t trie[64];
    } codec = {
        .mh = {.magic = MH_MAGIC_64, .ncmds = 4},
        .text = {.cmd = LC_SEGMENT_64, .cmdsize = sizeof codec.text, .segname = "__TEXT"},
        .exports = {.cmd = LC_DYLD_EXPORTS_TRIE, .cmdsize = sizeof codec.exports,
                    .dataoff = offsetof(struct export_fixture, trie)},
        .rpath = {0x8000001c, sizeof codec.rpath, 12, "@executable_path/Frameworks"},
        .dep = {LC_LOAD_DYLIB, sizeof codec.dep, 24, 0, 0, 0, "@rpath/Avutil.framework/Avutil"},
    }, util = codec;
    const char sym[] = "_av_buffer_default_free";
    size_t node = 3 + sizeof sym;
    codec.trie[1] = 1;
    memcpy(codec.trie + 2, sym, sizeof sym);
    codec.trie[node - 1] = node;
    memcpy(util.trie, codec.trie, node);
    memcpy(codec.trie + node, (uint8_t[]){3, 8, 1, 0, 0}, 5); /* same name, ordinal 1 */
    memcpy(util.trie + node, (uint8_t[]){2, 0, 42, 0}, 4);
    codec.exports.datasize = node + 5;
    util.exports.datasize = node + 4;
    util.mh.ncmds = 2;
    struct export_fixture format = codec, frameworks[] = {codec, util};
    const char *codec_name = "@rpath/Avcodec.framework/Avcodec";
    strcpy(format.dep.name, codec_name);
    set_app_dir_from_exe("/fixture/Spotube.app/Spotube");
    g_exe.base = (uintptr_t)&format;
    g_frameworks[0].base = (uintptr_t)&frameworks[0];
    g_frameworks[1].base = (uintptr_t)&frameworks[1];
    g_nframeworks = 2;
    *framework_key(codec_name, 0) = (struct framework_key){codec_name, 0, 0};
    const char *path = "/fixture/Spotube.app/Frameworks/Avutil.framework/Avutil";
    strcpy(g_framework_paths[1], path);
    *framework_key(path, 1) = (struct framework_key){path, 1, 1};
    g_frameworks[0].path = "/fixture/Spotube.app/Frameworks/Avcodec.framework/Avcodec";
    uint64_t address = 0;
    assert(resolver_checked(&g_exe, 1, sym, 0, &address) && address == g_frameworks[1].base + 42);
    frameworks[0].exports.datasize = 0;
    frameworks[0].dep.cmd = LC_REEXPORT_DYLIB;
    assert(dsc_lookup(g_frameworks[0].base, sym) == address);
    assert(!dsc_lookup(g_frameworks[0].base, "_absent") && g_nframeworks == 2);
}

static void check_gate(char **argv, const char *token) {
    int gate[2], report[2];
    assert(!pipe(gate) && !pipe(report));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(gate[1]); close(report[0]);
        report_fd = report[1]; gate_fd = gate[0];
        char setting[64];
        snprintf(setting, sizeof setting, "IOSWINE_READY_FD=%d", gate_fd);
        char *env[] = {"FIRST=1", setting, "LAST=1", NULL};
        int fd = loader_take_ready_fd(env);
        assert(fd == gate_fd && !setting[0]);
        loader_wait_ready(fd);
        darwin_boot(1, argv, env, env);
    }
    close(gate[0]); close(report[1]);
    struct pollfd event = {.fd = report[0], .events = POLLIN};
    char ch;
    assert(poll(&event, 1, 2000) == 1 && read(report[0], &ch, 1) == 1 && ch == 'W');
    assert(poll(&event, 1, 50) == 0); /* no initializer, and no premature exit */
    if (*token) assert(write(gate[1], token, 1) == 1);
    close(gate[1]);
    assert(poll(&event, 1, 2000) == 1);
    int success = *token == 'G';
    assert(read(report[0], &ch, 1) == success && (!success || ch == 'I'));
    close(report[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    assert(WEXITSTATUS(status) == (success ? 0 : 127));
}

int main(int argc, char **argv) {
    if (argc == 3 && (!strcmp(argv[1], "raw-fixture") || !strcmp(argv[1], "prepared-fixture"))) {
        extern void test_prepared_cache(const char *, int);
        test_prepared_cache(argv[2], !strcmp(argv[1], "prepared-fixture"));
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "gate-exec")) {
        /* Native loader stand-in for the launcher suite: retain the PID and
           execute the guest stand-in only through the production FD parser/wait. */
        extern char **environ;
        int fd = loader_take_ready_fd(environ);
        assert(fd >= 0 && !getenv("IOSWINE_READY_FD"));
        FILE *marker = fopen("loader-preparing.tmp", "w");
        assert(marker && fprintf(marker, "%d", getpid()) > 0 && !fclose(marker));
        assert(!rename("loader-preparing.tmp", "loader-preparing"));
        loader_wait_ready(fd);
        assert(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
        execvp(argv[2], argv + 2);
        return 126;
    }
    assert(argc == 2);
    g_pagesize = sysconf(_SC_PAGESIZE);
    if (!strcmp(argv[1], "reexports")) { check_reexports(); return 0; }
    if (!strcmp(argv[1], "tpidrro")) {
        extern void test_tpidrro_patch(void);
        test_tpidrro_patch();
        return 0;
    }
    if (!strcmp(argv[1], "rebase")) {
        extern void test_parallel_rebase(const char *dir);
        test_parallel_rebase("build/tests/host");
        return 0;
    }
    if (!strncmp(argv[1], "pinned-cache", 12)) {
        int samples = !strcmp(argv[1], "pinned-cache-samples");
        extern void dsc_load_with_samples(const char *path);
        time_cache = 1;
        rt_boot_stage("cache_map");
        if (samples) dsc_load_with_samples(getenv("IOSWINE_DSC"));
        else dsc_load(getenv("IOSWINE_DSC"));
        rt_boot_stage("cache_done");
        assert(dsc_stat_plain == 18332992 && dsc_stat_auth == 10067162 && dsc_nsamples == (samples ? DSC_NSAMPLES : 0));
        for (int i = 0; i < dsc_nsamples; ++i)
            assert(*(uint64_t *)dsc_samples[i].loc == dsc_samples[i].target); /* host PAC is identity */
        return 0;
    }
    /* A high, available address for ASan. Real embedded images prefer 0,
       so both have nonzero (and distinct) slides, just as on arm64. */
    size_t span = 0x10000000 + g_pagesize;
    void *space = mmap(NULL, span, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(space != MAP_FAILED && !munmap(space, span));
    g_framework_next_base = (uintptr_t)space;

    char tmp[] = "build/tests/host/boot-XXXXXX";
    assert(mkdtemp(tmp));
    char app[128], mid[128], leaf[128];
    snprintf(app, sizeof app, "%s/Main", tmp);
    snprintf(mid, sizeof mid, "%s/Middle", tmp);
    snprintf(leaf, sizeof leaf, "%s/Leaf", tmp);
    main_image = fixture((uintptr_t)&main_image, "@executable_path/Middle", main_init);
    struct fixture middle = fixture(0, "@executable_path/Leaf", mid_init);
    struct fixture bottom_arm64 = fixture(0, NULL, leaf_init);
    struct fixture bottom_arm64e = fixture(0, NULL, wrong_slice_init);
    bottom_arm64e.mh.cpusubtype = 0x80000002u;
    write_fixture(mid, &middle);
    write_fat_fixture(leaf, &bottom_arm64, &bottom_arm64e);
    struct mach_header_64 probed = {0};
    macho_read_header(leaf, &probed);
    assert(probed.magic == MH_MAGIC_64 && probed.cputype == CPU_TYPE_ARM64 &&
           probed.cpusubtype == CPU_SUBTYPE_ARM64_ALL);
    g_exe = (struct image){.base = (uintptr_t)&main_image, .entry = (uintptr_t)entry, .path = app};
    set_app_dir_from_exe(app);
    build_image_list();
    assert(g_nimg == 3 && g_nframeworks == 2);
    assert(g_frameworks[0].slice_offset == 0 && !g_frameworks[0].arm64e);
    assert(g_frameworks[1].slice_offset == 0x4000 && !g_frameworks[1].arm64e);
    assert(g_frameworks[1].file_size == sizeof bottom_arm64);
    assert(resolve_embedded_framework("@loader_path/Leaf", g_frameworks[0].base, 1) == g_frameworks[1].base);
    assert(resolve_embedded_framework(mid, g_exe.base, 1) == g_frameworks[0].base);
    assert(g_nframeworks == 2);
    assert(!unlink(mid) && !unlink(leaf) && !rmdir(tmp));

    dyld_apis_setup();
    if (!strcmp(argv[1], "paths")) {
        assert(!strcmp(g_frameworks[0].path, mid) && !strcmp(g_frameworks[1].path, leaf));
        assert(!strcmp(dyld_image_path(1), mid) && !strcmp(dyld_image_path(2), leaf));
        check_image_rollback();
        check_cache_paths();
        return 0;
    }
    if (!strcmp(argv[1], "slides")) {
        uint64_t args[8] = {0, (uintptr_t)added};
        dyld_api_call(6, args);
        assert(!strcmp(events, "sss"));
        return 0;
    }
    g_libsystem = (uintptr_t)&system_image;
    system_image = fixture(g_libsystem, NULL, system_init);
    assert(add_image(g_libsystem, "/usr/lib/libSystem.B.dylib"));
    publish_images(3);
    if (!strncmp(argv[1], "gate-", 5)) {
        const char *name = argv[1] + 5;
        check_gate(argv, !strcmp(name, "go") ? "G" : !strcmp(name, "eof") ? "" : "X");
        return 0;
    }
    assert(!strcmp(argv[1], "order"));
    char *env[] = {NULL};
    darwin_boot(1, argv, env, env);
}
