/* Process identities used by the installed, privileged session helper. Never
 * identify an executable by basename, or search arbitrary shell arguments. */
#ifndef ISWS_SESSION_PROCESS_H
#define ISWS_SESSION_PROCESS_H
#include "sysinfo.h"
#include <string.h>

/* WEBKIT_PROCESS: the non-root WebKit guest's staged helper; reported with the
 * helpers (AV_PID) so a lingering one still keeps the launcher busy. */
enum session_role { OTHER_PROCESS, LAUNCH_SCRIPT, TRUST_PROCESS, GPU_HELPER, AV_HELPER, GUEST_LOADER, CANDIDATE_HASH,
                    WEBKIT_PROCESS };

static inline bool broker_name(const char *name) {
    return !strcmp(name, "trust-broker") || (!strncmp(name, "broker.", 7) && name[7] && !strchr(name, '/'));
}

static inline bool session_shell(const char *exe) {
#if defined(ISWS_TEST_SESSION_DIR) && !defined(__ANDROID__)
    if (!strcmp(exe, ISWS_TEST_SESSION_DIR "/test-sh")) return true;
#endif
    return !strcmp(exe, "/system/bin/sh") || !strcmp(exe, "/system/bin/mksh");
}

static inline enum session_role session_role(const char *exe, const char *script) {
    if (session_shell(exe) && !strcmp(script, ISWS_LAUNCH_SCRIPT)) return LAUNCH_SCRIPT;
    const char prefix[] = ISWS_IOSWINE_DIR "/";
    if (strncmp(exe, prefix, sizeof(prefix) - 1)) return OTHER_PROCESS;
    const char *path = exe + sizeof(prefix) - 1;
    if (!strcmp(path, "ioswine-loader")) return GUEST_LOADER;
    if (!strcmp(path, "trustd/ioswine-trust-broker-android") || broker_name(path) ||
        (!strncmp(path, "trustd/", 7) && broker_name(path + 7))) return TRUST_PROCESS;
    if (!strncmp(path, "classic-gpu/", 12)) {
        path += 12;
        size_t digest = strspn(path, "0123456789abcdef");
        if (digest != 64) return OTHER_PROCESS;
        if (!strcmp(path + digest, "/ioswine-loader")) return GUEST_LOADER;
        if (!strcmp(path + digest, "/android/trust-broker")) return TRUST_PROCESS;
        return OTHER_PROCESS;
    }
    const char *leaf = strchr(path, '/');
    if (!leaf || leaf - path <= 5 || strspn(path + 5,
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != (size_t)(leaf - path - 5)) return OTHER_PROCESS;
    if (!strncmp(path, ".iwm.", 5)) {
        if (!strcmp(leaf, "/helper")) return GPU_HELPER;
        if (!strcmp(leaf, "/audio-helper") || !strcmp(leaf, "/gles-helper") || !strcmp(leaf, "/vdec-helper")) return AV_HELPER;
    }
    if (!strncmp(path, ".iwt.", 5) && (!strcmp(leaf, "/daemon-loader") || !strcmp(leaf, "/daemon/loader") ||
        broker_name(leaf + 1))) return TRUST_PROCESS;
    if (!strncmp(path, ".iwg.", 5)) {
        if (!strcmp(leaf, "/ro/ioswine-loader")) return GUEST_LOADER;
        if (!strcmp(leaf, "/ro/WebKitHelper")) return WEBKIT_PROCESS;
    }
    return OTHER_PROCESS;
}

/* mktemp -d "$DIR/.iw[mtg].XXXXXXXX": one launch.sh session's private tree. */
static inline bool session_dir_name(const char *name) {
    return (!strncmp(name, ".iwm.", 5) || !strncmp(name, ".iwt.", 5) || !strncmp(name, ".iwg.", 5)) &&
           strlen(name) == 13 &&
           strspn(name + 5, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") == 8;
}
#endif
