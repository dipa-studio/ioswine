#pragma once
#include "../../libsystem_kernel/src/webkit_relay_api.h"

/* libsystem_kernel in the DSC is the loader-visible Mach-O. The loader
 * replaces its existing function bodies, not its exported-symbol trie. */
extern int __sysctlbyname(const char *, size_t, void *, size_t *, const void *, size_t);
static inline int wk_relay(unsigned op, uint32_t token, uint32_t port, struct webkit_relay_result *result) {
    size_t size = sizeof(*result);
    struct webkit_relay_request request = {op, token, port};
    return __sysctlbyname(WEBKIT_RELAY_CTL, sizeof(WEBKIT_RELAY_CTL)-1, result, &size, &request, sizeof(request));
}
