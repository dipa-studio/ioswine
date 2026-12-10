/* SPDX-License-Identifier: MIT. Original client of the pinned Apple codegen service. */
#import "abi.h"
#include "wire.h"
extern void *dlopen(const char *, int), *dlsym(void *, const char *);
typedef struct {
    long signature;
    char data[56];
} DarwinThreadAttr;
extern int pthread_attr_init(DarwinThreadAttr *), pthread_attr_destroy(DarwinThreadAttr *);
extern int pthread_attr_setstacksize(DarwinThreadAttr *, size_t);
extern int pthread_create(void **, const DarwinThreadAttr *, void *(*)(void *), void *),
    pthread_join(void *, void **);
/* 23G90 _MTLCodeGenServiceCreate (0x261e8fc7c) forwards x0 directly to
 * MTLCompilerObject::MTLCompilerObject(std::__1::string const&) (0x261e8f8c8),
 * which inspects byte +0x17 as a libc++ ABI v1 SSO tag/length byte. */
typedef struct {
    char data[23];
    uint8_t size;
} LibcxxShortString;
_Static_assert(sizeof(LibcxxShortString) == 24 && offsetof(LibcxxShortString, size) == 23,
               "libc++ ABI v1 short-string layout");
typedef void (^CodeReply)(int32_t, const void *, size_t, const char *);
typedef void (*BuildRequest)(void *, uint32_t, uint32_t, const void *, size_t, CodeReply);
typedef struct {
    const void *request;
    size_t size;
    IWBytes air, diagnostic;
} Compile;
@interface IOSwineMetalCompilerLock : NSObject
@end
@implementation IOSwineMetalCompilerLock
@end
static bool validCacheDir(const char *dir) {
    if (!dir || *dir != '/') return false;
    size_t n = strlen(dir);
    if (n < 2 || n > 256) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)dir[i];
        if (c <= ' ' || c == '"' || c == '\'' || c == '\\') return false;
    }
    return true;
}
static void *compileThread(void *context) {
    Compile *job = context;
    @autoreleasepool {
        @synchronized([IOSwineMetalCompilerLock class]) {
            static void *service;
            static BuildRequest build;
            if (!service) {
                static void *image, *lazy;
                /* Preload libGPUCompilerImplLazy into the global symbol table before
                 * MTLGPUCompilerBuildFromSourceToBuffer (0x25450a1d0) resolves
                 * __clang_metalfe_GPUCompiler_compileFromSourceWrapper via
                 * MaybeLazyLibrary::findInImplicitLoadedImages (0x21337a498).
                 * Otherwise findInExplicitLoadedImage (0x21337a4b0) calls dlopen on
                 * ".../Libraries/./libGPUCompilerImplLazy.dylib", which misses
                 * loader/dsc_path.c's exact dylibsTrie lookup and triggers SIGABRT (rc=134). */
                if (!lazy)
                    lazy = dlopen(
                        "/System/Library/PrivateFrameworks/GPUCompiler.framework/Libraries/libGPUCompilerImplLazy.dylib",
                        10 /* RTLD_NOW | RTLD_GLOBAL */);
                if (!image)
                    image = dlopen(
                        "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32023/MTLCompiler",
                        2 /* RTLD_NOW */);
                if (!image)
                    return NULL;
                void *(*create)(const LibcxxShortString *) = dlsym(image, "MTLCodeGenServiceCreate");
                build = dlsym(image, "MTLCodeGenServiceBuildRequest");
                static const LibcxxShortString processName = {"ioswine", 7};
                if (!create || !build || !(service = create(&processName)))
                    return NULL;
            }
            build(service, 0, 13, job->request, job->size,
                  ^(int32_t status, const void *p, size_t n, const char *message) {
                    if (status && message && *message) {
                        size_t mlen = strlen(message);
                        if (mlen > 4096) mlen = 4096;
                        if (iw_append(&job->diagnostic, message, mlen)) iw_append(&job->diagnostic, "", 1);
                    }
                    if (status || !p || n < 16)
                        return;
                    const uint8_t *bytes = p;
                    uint32_t header, warnings;
                    __builtin_memcpy(&header, bytes + 8, 4);
                    __builtin_memcpy(&warnings, bytes + 12, 4);
                    if (header < 16 || header > n || warnings > n - header)
                        return;
                    size_t at = (size_t)header + warnings;
                    if (n - at >= 4 && !__builtin_memcmp(bytes + at, "MTLB", 4))
                        iw_append(&job->air, bytes + at, n - at);
                  });
        }
    }
    return NULL;
}
bool iw_compile_apple(const char *source, size_t n, IWBytes *air, IWBytes *diagnostic) {
    static const char baseArgs[] = "--driver-mode=metal -x metal -std=metal3.1 -ffast-math";
    static const char cacheFlag[] = " -fmodules-cache-path=";
    const char *tmp = getenv("TMPDIR");
    bool useCache = validCacheDir(tmp);
    size_t argsLen = sizeof(baseArgs) + (useCache ? (sizeof(cacheFlag) - 1) + strlen(tmp) : 0);
    if (n > IW_MAX_MESSAGE - argsLen - 32)
        return false;
    uint32_t paddedSource = (uint32_t)((n + 4) & ~(size_t)3);
    /* 23G90 MTLCompilerObject::buildRequest (0x261ea218c, 0x261ea2bc0, 0x261ea2c14)
     * reads four uint32_t header fields: {sourceLen, extraLen, argsLen, flags}. */
    uint32_t header[4] = {paddedSource, 0, (uint32_t)argsLen, 0};
    size_t len = sizeof(header) + paddedSource + argsLen;
    uint8_t *req = calloc(1, len);
    if (!req)
        return false;
    __builtin_memcpy(req, header, sizeof(header));
    __builtin_memcpy(req + 16, source, n);
    uint8_t *dst = req + 16 + paddedSource;
    __builtin_memcpy(dst, baseArgs, sizeof(baseArgs) - 1);
    dst += sizeof(baseArgs) - 1;
    if (useCache) {
        __builtin_memcpy(dst, cacheFlag, sizeof(cacheFlag) - 1);
        dst += sizeof(cacheFlag) - 1;
        size_t tlen = strlen(tmp);
        __builtin_memcpy(dst, tmp, tlen);
    }
    Compile job = {.request = req, .size = len};
    DarwinThreadAttr attr;
    void *thread;
    if (!pthread_attr_init(&attr)) {
        bool started = !pthread_attr_setstacksize(&attr, 16u << 20) &&
                       !pthread_create(&thread, &attr, compileThread, &job);
        pthread_attr_destroy(&attr);
        if (started)
            pthread_join(thread, NULL);
    }
    free(req);
    *air = job.air;
    *diagnostic = job.diagnostic;
    return air->size != 0;
}
