/* Environment lookup and PTHREAD_PTR_MUNGE_TOKEN injection for libsystem_kernel.
 * Injecting the token into the fixed-size initial Darwin envp array overwrites
 * one slot (preferring IOSWINE_DSC=); preserve the overwritten entry so
 * lsk_getenv() still returns its original value (e.g. when spawning helpers). */
#pragma once
#include <stddef.h>

struct lsk_env {
    const char **envp;
    const char *replaced;
};

static inline const char *lsk_env_match(const char *s, const char *name, size_t nlen) {
    if (!s) return NULL;
    size_t j = 0;
    while (j < nlen && s[j] == name[j]) j++;
    if (j == nlen && s[j] == '=') return &s[j + 1];
    return NULL;
}

static inline const char *lsk_env_get(const struct lsk_env *env, const char *name) {
    if (!env || !name) return NULL;
    size_t nlen = 0;
    while (name[nlen]) nlen++;
    const char *val = lsk_env_match(env->replaced, name, nlen);
    if (val) return val;
    if (!env->envp) return NULL;
    for (int i = 0; env->envp[i]; i++) {
        val = lsk_env_match(env->envp[i], name, nlen);
        if (val) return val;
    }
    return NULL;
}

/* Record initial envp, detect IPC trace flags, and inject munge_token into
 * envp (preserving any overwritten entry in env->replaced). Returns 1 if
 * IOSWINE_IPC_TRACE=1 or IOSWINE_LOG=1 is set, else 0. */
static inline int lsk_env_init(struct lsk_env *env, const char **envp, char *munge_token) {
    int trace = 0;
    env->envp = envp;
    env->replaced = NULL;
    if (!envp) return 0;

    char **ep = (char **)envp;
    int has_munge = 0;
    int dsc_idx = -1;
    int ioswine_idx = -1;

    for (int i = 0; ep[i]; i++) {
        const char *s = ep[i];
        if (lsk_env_match(s, "PTHREAD_PTR_MUNGE_TOKEN", 23))
            has_munge = 1;
        if (s[0] == 'I' && s[1] == 'O' && s[2] == 'S' && s[3] == 'W' &&
            s[4] == 'I' && s[5] == 'N' && s[6] == 'E' && s[7] == '_') {
            if ((s[8] == 'I' && s[9] == 'P' && s[10] == 'C' && s[11] == '_' &&
                 s[12] == 'T' && s[13] == 'R' && s[14] == 'A' && s[15] == 'C' &&
                 s[16] == 'E' && s[17] == '=' && s[18] == '1') ||
                (s[8] == 'L' && s[9] == 'O' && s[10] == 'G' && s[11] == '=' && s[12] == '1')) {
                trace = 1;
            }
            if (dsc_idx < 0 && s[8] == 'D' && s[9] == 'S' && s[10] == 'C' && s[11] == '=')
                dsc_idx = i;
            if (ioswine_idx < 0)
                ioswine_idx = i;
        }
    }

    if (!has_munge && munge_token) {
        int slot = dsc_idx >= 0 ? dsc_idx : (ioswine_idx >= 0 ? ioswine_idx : (ep[0] ? 0 : -1));
        if (slot >= 0) {
            env->replaced = ep[slot];
            ep[slot] = munge_token;
        }
    }
    return trace;
}
