/* Native x86 Linux, no guest instructions executed. Use the loader-plugin
 * host syscall/PAC adapter, but bind against the actual 23G90 export tries. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../loader/dyld.c"

int rt_log_enabled;
uint64_t g_pagesize;
void rt_boot_stage(const char *stage) { (void)stage; }
int ldprintf(int fd, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int n = vdprintf(fd, fmt, ap); va_end(ap); return n;
}
void die(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); abort();
}
int main(int argc, char **argv) {
    assert(argc == 3);
    const char *guest = "/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal";
    g_pagesize = sysconf(_SC_PAGESIZE);
    g_sysroot = argv[2];
    dsc_load(argv[1]);
    assert(dyld_dlopen_preflight(guest));
    assert(!dyld_image_count());
    puts("IOSwineMetal: production loader preflight passed against 23G90; no image published");
    /* Reopen as a non-executable preflight mapping so we can inspect the
     * results of the production two-level binds before unmapping. */
    struct image img;
    assert(prepare_plugin(guest, &img, 0, 1));
    uint64_t metal = dsc_image("/System/Library/Frameworks/Metal.framework/Metal");
    uint64_t *cls = (void *)dsc_lookup(img.base, "_OBJC_CLASS_$_IOSwineMetalDevice");
    uint64_t *meta = (void *)dsc_lookup(img.base, "_OBJC_METACLASS_$_IOSwineMetalDevice");
    assert(cls && meta && cls[0] == (uintptr_t)meta);
    assert(cls[1] == dsc_lookup(metal, "_OBJC_CLASS_$__MTLDevice"));
    assert(meta[1] == dsc_lookup(metal, "_OBJC_METACLASS_$__MTLDevice"));
    printf("IOSwineMetalDevice: superclass=0x%lx metaclass-super=0x%lx\n", cls[1], meta[1]);
    plugin_unmap(&img);
    return 0;
}
