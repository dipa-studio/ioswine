#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include "../../../loader/dyld.c"

int rt_log_enabled;
uint64_t g_pagesize;
int ldprintf(int fd, const char *fmt, ...) {
    va_list a; va_start(a, fmt); int r = vdprintf(fd, fmt, a); va_end(a); return r;
}
void die(const char *fmt, ...) {
    va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); abort();
}
static const char libobjc[] = "/usr/lib/libobjc.A.dylib";
static uint64_t cached_objc;
uint64_t __wrap_dsc_image(const char *name) { return name && !strcmp(name, libobjc) ? cached_objc : 0; }
uint64_t __wrap_dsc_cached_image(const char *name) { return __wrap_dsc_image(name); }

extern uint64_t dyld_api_call(uint64_t slot, uint64_t *args);
static uint64_t api(unsigned slot, uintptr_t a, uintptr_t b) {
    uint64_t args[8] = {0, a, b};
    return dyld_api_call(slot, args);
}
static uint64_t *section(uint64_t mh, unsigned kind) {
    uint64_t args[8] = {0, mh, 0, kind};
    uint64_t ptr = dyld_api_call(111, args);
    assert(ptr && args[1] >= 8);
    return (void *)ptr;
}

/* This is the receiving side of libobjc's v4 mapped/init contract. The
 * native process reads actual fixed-up Mach-O metadata, never arm64 code. */
static uint64_t loaded_class;
static int maps, inits;
static uint64_t class_named(uint64_t mh, const char *name) {
    uint64_t args[8] = {0, mh, 0, 12};
    uint64_t **classes = (void *)dyld_api_call(111, args);
    for (size_t i = 0; i < args[1] / 8; i++) {
        uint64_t *ro = (void *)(classes[i][4] & ~7ull);
        if (!strcmp((char *)ro[3], name)) return (uintptr_t)classes[i];
    }
    return 0;
}
static void mapped(uint32_t count, const struct objc_mapped_info *info, void *block) {
    assert(count == 1 && info->flags == 4 && !info->section_meta);
    void (*mutable)(void *, uint32_t);
    memcpy(&mutable, (char *)block + 16, sizeof mutable);
    mutable(block, 0);
    uint64_t *cls = (void *)class_named(info->mh, "IOSWineProbeDevice"), *proto = (void *)*section(info->mh, 18);
    assert(cls && !class_named(info->mh, "NoSuchDevice"));
    assert(cls[1] == dsc_lookup(cached_objc, "_OBJC_CLASS_$_NSObject"));
    assert(((uint64_t *)cls[0])[1] == dsc_lookup(cached_objc, "_OBJC_METACLASS_$_NSObject"));
    assert(cls[2] == dsc_lookup(cached_objc, "__objc_empty_cache"));
    loaded_class = (uintptr_t)cls;
    assert(!strcmp((char *)proto[1], "IOSWineProbeProtocol"));
    assert(!strcmp((char *)*section(info->mh, 7), "loaderProbeValue"));
    assert(api(13, (uintptr_t)info->path, 0x115) == info->mh); /* reentrant NOLOAD */
    assert(api(13, (uintptr_t)info->path, 0x106) == info->mh && !inits);
    maps++;
}
static void initialized(const struct objc_mapped_info *info) {
    assert(maps == 1 && !inits && loaded_class == api(16, info->mh, (uintptr_t)"OBJC_CLASS_$_IOSWineProbeDevice"));
    inits++;
}
static void *open_thread(void *path) { return (void *)api(13, (uintptr_t)path, 0x106); }

static unsigned constructor_calls;
static void constructor(int argc, char **argv, char **envp, char **apple, void *vars) {
    assert(argc == 1 && !argv && !envp && !apple && vars == &g_vars);
    constructor_calls++;
}

static void run_slots(uint64_t *slots, unsigned count, const struct image *file) {
    struct {
        struct mach_header_64 header;
        struct segment_command_64 seg;
        struct section_64 sec;
    } image = {.header = {.ncmds = 1}, .seg = {.cmd = LC_SEGMENT_64, .nsects = 1,
              .cmdsize = sizeof image.seg + sizeof image.sec},
              .sec = {.addr = (uintptr_t)slots, .size = count * sizeof *slots, .flags = 9}};
    unsigned before = constructor_calls;
    run_initializers((uintptr_t)&image, file, 1, NULL, NULL, NULL);
    assert(constructor_calls == before + count);
}

void test_initializer_pac(uint64_t callback, void (*run)(uint64_t *, unsigned, const struct image *));
void test_dlsym_pac(uint64_t mh);
void test_gles_dlsym_pac(uint64_t mh, int expect_signed);

static void test_gles_redirect_and_pac(uint64_t mh) {
    static const char glengine[] = "/System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle/GLEngine";
    static const char glengine_dbl[] = "/System/Library/Frameworks/OpenGLES.framework//GLEngine.bundle/GLEngine";
    static const char want_default[] = "/System/Library/Extensions/IOSwineGLEngine.bundle/IOSwineGLEngine";
    char sys_single[2048], sys_double[2048];
    assert(snprintf(sys_single, sizeof sys_single, "%s%s", g_sysroot, glengine) < (int)sizeof sys_single);
    assert(snprintf(sys_double, sizeof sys_double, "%s%s", g_sysroot, glengine_dbl) < (int)sizeof sys_double);

    assert(!gles_plugin_configure(NULL) && !gles_plugin_configure("") && !gles_plugin_configure("0"));
    assert(!gles_plugin_configure("../Evil") && !gles_plugin_configure(".hidden"));
    assert(!strcmp(gles_plugin_redirect(glengine), glengine));

    assert(gles_plugin_configure("1"));
    assert(!strcmp(gles_plugin_redirect(glengine), want_default));
    assert(!strcmp(gles_plugin_redirect(glengine_dbl), want_default));
    assert(!strcmp(gles_plugin_redirect(sys_single), want_default));
    assert(!strcmp(gles_plugin_redirect(sys_double), want_default));
    assert(!strcmp(gles_plugin_redirect("/System/Library/Frameworks/OpenGLES.framework/OpenGLES"),
                   "/System/Library/Frameworks/OpenGLES.framework/OpenGLES"));

    assert(gles_plugin_configure("Custom-GL.v1"));
    assert(!strcmp(gles_plugin_redirect(glengine),
                   "/System/Library/Extensions/Custom-GL.v1.bundle/Custom-GL.v1"));
    assert(!gles_plugin_configure("0"));

    /* Forced-PAC qemu-user mode: arm64 app leaves normal dlsym unsigned, but
     * signs the opt-in GLES plugin exports for arm64e OpenGLES/libGFXShared. */
    g_exe.arm64e = 0;
    g_pac_keys_forced = 1;
    g_gles_plugin_mh = 0;
    test_gles_dlsym_pac(mh, 0);
    g_gles_plugin_mh = mh;
    test_gles_dlsym_pac(mh, 1);
    g_pac_keys_forced = 0;
    test_gles_dlsym_pac(mh, 0);
    g_gles_plugin_mh = 0;
}

int main(int argc, char **argv) {
    assert(argc == 4);
    g_pagesize = sysconf(_SC_PAGESIZE);
    g_sysroot = argv[1];
    const char *guest = argv[2];
    char host[2048];
    assert(snprintf(host, sizeof host, "%s%s", g_sysroot, guest) < (int)sizeof host);
    dyld_apis_setup();
    struct image cache;
    assert(plugin_map(g_sysroot, libobjc, &cache, 0));
    cached_objc = cache.base;
    if (!strcmp(argv[3], "pac")) {
        char uid[64];
        snprintf(uid, sizeof uid, "IOSWINE_CLIPBOARD_UID=%u", (unsigned)getuid());
        char *clip_env[] = {"IOSWINE_CLIPBOARD_SOCKET=@private-test", uid, NULL, NULL};
        assert(!clipboard_config(clip_env)); /* Socket override alone is never opt-in. */
        clip_env[2] = "IOSWINE_CLIPBOARD_BRIDGE=0";
        assert(!clipboard_config(clip_env));
        clip_env[2] = "IOSWINE_CLIPBOARD_BRIDGE=10";
        assert(!clipboard_config(clip_env));
        clip_env[2] = "IOSWINE_CLIPBOARD_BRIDGE=1";
        assert(clipboard_config(clip_env));
        int pair[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && clipboard_peer(pair[0]));
        ++clipboard_uid;
        assert(!clipboard_peer(pair[0]));
        close(pair[0]); close(pair[1]);
        clip_env[1] = "IOSWINE_CLIPBOARD_UID=4294967296";
        assert(!clipboard_config(clip_env));
        puts("clipboard: socket-only/off/bad pin rejected; real peer credentials matched and mismatched");
        test_initializer_pac((uintptr_t)constructor, run_slots);
        g_exe = cache;
        g_exe.arm64e = 1;
        assert(add_image(cache.base, libobjc));
        publish_images(0);
        test_dlsym_pac(cache.base);
        test_gles_redirect_and_pac(cache.base);
        puts("slide-v5 and chained initializer PAC operands, plain initializers, dlsym code/data and GLES redirect OK");
        return 0;
    }
    uint64_t cb[] = {4, (uintptr_t)mapped, (uintptr_t)initialized, 0, 0};
    api(107, (uintptr_t)cb, 0);
    assert(!api(13, (uintptr_t)guest, 0x115));
    if (!strcmp(argv[3], "reject")) {
        assert(!api(17, (uintptr_t)guest, 0) && !api(13, (uintptr_t)guest, 0x106));
        assert(!dyld_image_count() && !maps && !inits);
        return 0;
    }
    assert(api(17, (uintptr_t)guest, 0) && api(17, (uintptr_t)host, 0));
    assert(!dyld_image_count() && !maps && !inits);
    /* One free slot does not fit both the plugin and its dependency. Neither
     * is visible, and the same image can be retried after restoring space. */
    for (g_nimg = 0; g_nimg < MAX_IMAGES - 1; g_nimg++) g_images[g_nimg].path = "/stub";
    assert(!api(13, (uintptr_t)guest, 0x106) && !dyld_image_count() && g_nimg == MAX_IMAGES - 1);
    g_nimg = 0;
    pthread_t threads[6]; uint64_t mh = 0;
    for (unsigned i = 0; i < 6; i++) assert(!pthread_create(threads+i, NULL, open_thread, i%2 ? host : (void *)guest));
    for (unsigned i = 0; i < 6; i++) {
        void *h; assert(!pthread_join(threads[i], &h) && h);
        if (i) assert((uintptr_t)h == mh);
        mh = (uintptr_t)h;
    }
    assert(maps == 1 && inits == 1 && dyld_image_count() == 2);
    assert(api(13, (uintptr_t)guest, 0x115) == mh && api(106, mh, 0) == mh);
    int *value = (void *)api(16, mh, (uintptr_t)"probeValue");
    int **rebase = (void *)api(16, mh, (uintptr_t)"probeRebase");
    assert(value && *value == 73 && rebase && *rebase == value);
    assert(api(16, mh, (uintptr_t)"probeSelector") && !api(16, mh, (uintptr_t)"noSuchExport"));
    assert(!api(16, -2, (uintptr_t)"probeValue")); /* RTLD_LOCAL */
    assert(api(13, (uintptr_t)guest, 0x109) == mh && api(16, -2, (uintptr_t)"probeValue") == (uintptr_t)value);
    printf("%s: preflight, two-level binds, rebase, named class/protocol/selector metadata, +load notification and concurrent handles OK\n", guest);
}
