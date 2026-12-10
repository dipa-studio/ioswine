/* Compare dyld's two handles and scoped dlsym against actual linked Network exports. */
extern void *dlopen(const char *, int);
extern int dlclose(void *);
extern void *dlsym(void *, const char *);
extern unsigned _dyld_image_count(void);
extern _Bool _dyld_shared_cache_contains_path(const char *);
extern int puts(const char *);
/* Addresses only; this probe does not call the private functions. */
extern void nw_protocol_options_access_handle(void);
extern void nw_protocol_metadata_access_handle(void);
extern void nw_protocol_options_copy(void);

int main(void) {
    unsigned before = _dyld_image_count();  /* Network is in the launch closure. */
    if (!_dyld_shared_cache_contains_path("/System/Library/Frameworks/OpenGLES.framework/OpenGLES") ||
        !_dyld_shared_cache_contains_path("/usr/lib/libnetwork.dylib") ||
        _dyld_shared_cache_contains_path("/System/Library/Frameworks/OpenGLES.framework/Info.plist") ||
        _dyld_shared_cache_contains_path("/usr/lib/libNetwork.dylib") || _dyld_image_count() != before) {
        puts("dsc-path: FAIL cache membership or side effect");
        return 5;
    }
    void *old = dlopen("/usr/lib/libnetwork.dylib", 5);  /* RTLD_LAZY | RTLD_LOCAL */
    void *network = dlopen("/System/Library/Frameworks/Network.framework/Network", 5);
    if (!old || old != network || _dyld_image_count() != before) {
        puts("dsc-path: FAIL image identity");
        return 1;
    }
    const struct { const char *name; void *address; } exports[] = {
        { "nw_protocol_options_access_handle", (void *)nw_protocol_options_access_handle },
        { "nw_protocol_metadata_access_handle", (void *)nw_protocol_metadata_access_handle },
        { "nw_protocol_options_copy", (void *)nw_protocol_options_copy },
    };
    for (unsigned i = 0; i < sizeof(exports) / sizeof(exports[0]); ++i) {
        if (dlsym(old, exports[i].name) != exports[i].address ||
            dlsym(network, exports[i].name) != exports[i].address) {
            puts(exports[i].name);
            return 2;
        }
    }
    if (dlsym(old, "nw_protocol_ioswine_missing") || dlopen("/usr/lib/libNetwork.dylib", 5)) {
        puts("dsc-path: FAIL accepted a missing symbol or path");
        return 3;
    }
    if (dlclose(old) || dlsym(network, exports[0].name) != exports[0].address || dlclose(network)) {
        puts("dsc-path: FAIL surviving handle");
        return 4;
    }
    puts("dsc-path: PASS one image, three linked exports, exact misses, surviving handle");
    return 0;
}
