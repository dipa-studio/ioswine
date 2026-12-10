/*
 * tests/host/app_dlopen_probe.c - Manual, cache-dependent probe (plain build
 * only: the cache's preferred VA lies in the x86 ASan shadow gap). Maps the
 * pinned 23G90 cache, an app's executable and embedded frameworks exactly like
 * dyld_setup (fixups included), then preflights a runtime dlopen of a bundle
 * image and prints the loader's failure reason. Guest code never runs.
 *
 *   build: clang -std=gnu11 -O1 -g -DIOSWINE_LOADER_HOST_TEST -Itests/host/loader-plugin -Iloader \
 *          tests/host/app_dlopen_probe.c loader/dyld_apis.c loader/macho.c loader/plugin.c \
 *          loader/dsc.c loader/dsc_path.c loader/swift_opt.c loader/objc_opt.c -o build/app_dlopen_probe
 *   run:   build/app_dlopen_probe <dsc> <libsystem_kernel.dylib> <App.app/Exe> [--load] <dlopen path>...
 *   --load: map, bind and register each image in order (no initializers), so later
 *           paths bind against it for real instead of a dependency preflight.
 *           List bundled dependencies first: a dependency that is not loaded yet
 *           goes through open_image, which would run its (guest) initializers.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../loader/dyld.c"

int rt_log_enabled;
uint64_t g_pagesize = 4096;
void rt_boot_stage(const char *stage) { (void)stage; }
int ldprintf(int fd, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    int r = vdprintf(fd, fmt, a);
    va_end(a);
    return r;
}
void die(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "die: ");
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
    exit(127);
}
uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) { (void)key; (void)disc; return value; }
uint64_t pac_auth(uint64_t value, unsigned key, uint64_t disc) { (void)key; (void)disc; return value; }
uint64_t pac_strip_code(uint64_t value) { return value; }
void commpage_setup(void) { abort(); }
void lsk_swap(uint64_t our_mh, uint64_t *out_patched) { (void)our_mh; (void)out_patched; abort(); }
void sigsys_allow_range(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; abort(); }

/* open_image without objc notification or initializers (guest code). */
static uint64_t probe_load(const char *path) {
    static struct image imgs[64];
    static int n;
    if (n == 64) return 0;
    struct image *img = &imgs[n];
    if (!prepare_plugin(path, img, 0, 0)) return 0;
    char *saved = strdup(path);
    uint32_t first = g_nimg;
    if (!add_image(img->base, saved) || !close_over_deps(first)) { dlopen_why("too-many-images", NULL); return 0; }
    tlv_setup(img);
    publish_images(first);
    for (uint32_t i = first; i < g_nimg; i++) g_img_inited[i] = 1;
    n++;
    return img->base;
}

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: %s <dsc> <lsk> <exe> <dlopen-path>...\n", argv[0]); return 2; }
    g_pagesize = (uint64_t)sysconf(_SC_PAGESIZE);
    dsc_load(argv[1]);
    macho_map(argv[2], (int64_t)LSK_BASE, &g_lsk);   /* exports only (_lsk_tlv_get_addr) */
    macho_bind_resolver = resolver;
    macho_bind_resolver_checked = resolver_checked;
    set_app_dir_from_exe(argv[3]);
    macho_map(argv[3], 0, &g_exe);
    build_image_list();
    for (int k = g_nframeworks - 1; k >= 0; k--) {
        macho_fixup(&g_frameworks[k]);
        tlv_setup(&g_frameworks[k]);
    }
    macho_fixup(&g_exe);
    printf("launch closure: %u images, %d embedded frameworks\n", g_nimg, g_nframeworks);
    int bad = 0, load = 0;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--load")) { load = 1; continue; }
        load_lock();
        g_dlopen_why[0] = 0;
        uint64_t ok = load ? probe_load(argv[i]) : open_image(argv[i], 0, 1 /* preflight: map, bind, unmap */);
        printf("%s: %s%s\n", argv[i], ok ? "OK" : "FAILED ", ok ? "" : g_dlopen_why);
        load_unlock();
        bad |= !ok;
    }
    return bad;
}
