/* Host control for the helper's CFBundle decisions. No XPC peer or service
 * bootstrap: an image export alone must never pass the lookup. */
#include <assert.h>
#include <string.h>
#include <stdio.h>

#define main unused_helper_main
#define dlopen test_dlopen
#define dlsym test_dlsym
#define fflush test_fflush
#include "../../tools/webkit-helper/main.c"
#undef main
#undef dlopen
#undef dlsym
#undef fflush

static char cf, wk, bundle_obj, wrong_id;
static int registered, metadata, valid_id, has_function, creates, lookups, released;
static const char *expected;
static void *string(void *alloc, const char *text, unsigned encoding) {
    assert(!alloc && encoding == 0x08000100); return (void *)text;
}
static void *by_id(const void *id) {
    assert(!strcmp(id, "com.apple.WebKit")); return registered ? &bundle_obj : NULL;
}
static void *url(void *alloc, const unsigned char *path, long len, unsigned char directory) {
    assert(!alloc && directory && len == (long)strlen(framework) && !strcmp((const char *)path, framework));
    return (void *)framework;
}
static void *create(void *alloc, const void *path) {
    assert(!alloc && !strcmp(path, framework)); ++creates;
    registered = metadata && valid_id;
    return metadata ? &bundle_obj : NULL;
}
static void *identifier(const void *bundle) { assert(bundle == &bundle_obj); return valid_id ? "com.apple.WebKit" : &wrong_id; }
static void *copy_executable(void *bundle) { assert(bundle == &bundle_obj); return &wk; }
static unsigned char equal(const void *a, const void *b) { return !strcmp(a,b); }
static void *function(void *bundle, const void *name) {
    assert(registered && bundle == &bundle_obj && !strcmp(name, expected)); ++lookups;
    return has_function ? &wk : NULL;
}
static void release(const void *p) { assert(p); if (p == &bundle_obj) ++released; }
int test_fflush(void *stream) { assert(!stream); return fflush(NULL); }

void *test_dlopen(const char *path, int flags) {
    assert(flags == 4);
    if (!strcmp(path, cf_image)) return &cf;
    assert(!strcmp(path, WEBKIT_FRAMEWORK "/WebKit")); return &wk;
}
void *test_dlsym(void *handle, const char *symbol) {
    if (handle == &wk) { assert(!strcmp(symbol, expected)); return &wk; }
    assert(handle == &cf);
    if (!strcmp(symbol,"CFStringCreateWithCString")) return string;
    if (!strcmp(symbol,"CFURLCreateFromFileSystemRepresentation")) return url;
    if (!strcmp(symbol,"CFBundleGetBundleWithIdentifier")) return by_id;
    if (!strcmp(symbol,"CFBundleCreate")) return create;
    if (!strcmp(symbol,"CFBundleGetIdentifier")) return identifier;
    if (!strcmp(symbol,"CFBundleCopyExecutableURL")) return copy_executable;
    if (!strcmp(symbol,"CFEqual")) return equal;
    if (!strcmp(symbol,"CFBundleGetFunctionPointerForName")) return function;
    if (!strcmp(symbol,"CFRelease")) return release;
    assert(0); return NULL;
}

int main(void) {
    expected = "WebContentServiceInitializer";
    assert(prepare_bundle("WebContent", 1) && !lookups);  /* missing directory; image export exists */
    metadata = 1;
    assert(prepare_bundle("WebContent", 1) && !lookups && released == 1); /* different bundle ID */
    valid_id = 1;
    assert(prepare_bundle("WebContent", 1) && lookups == 1 && released == 2); /* CF has no function */
    registered = 0; has_function = 1;
    assert(!prepare_bundle("WebContent", 1) && lookups == 2 && released == 2); /* retain new registration */
    int before = creates;
    expected = "NetworkServiceInitializer";
    assert(!prepare_bundle("Networking", 0) && lookups == 3 && creates == before);
    registered = 0;
    assert(!prepare_bundle("Networking", 0) && released == 3); /* standalone probe releases its registration */
    puts("webkit_bundle_test: missing/foreign bundle and direct-export-only rejected; exact per-role CF lookup required");
}
