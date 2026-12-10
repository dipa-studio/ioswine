#include "errno.h"
#include "gap_log.h"
#include <stdint.h>
#include <stddef.h>

extern int32_t *iosw_ref_errno;
extern const char *lsk_getenv(const char *name);

/* IOSWINE_ERRNO_LOG=1 (or =all): one deduplicated gap line per (errno,
 * libsystem_kernel site) that set a failure errno, e.g.
 *   [gap] kind=errno name=EACCES detail=lsk+0x1a2b4 caller=0x18f0e1234
 * "lsk+" is the offset from this image's Mach-O header (llvm-symbolizer
 * --obj=build/libsystem_kernel.dylib), caller the guest return address of
 * the first hit. Count lines follow at 256, 512, ... and at exit. "1" skips
 * the retry/poll errnos (EINTR, EAGAIN, EINPROGRESS, ETIMEDOUT). Compare a
 * root and a non-root run of one app with tools/nonroot_diff.py. */
extern const char __dso_handle;
static int g_errno_log; /* 0 off, 1 failures, 2 all */

void lsk_errno_log_init(void) {
    const char *v = lsk_getenv("IOSWINE_ERRNO_LOG");
    if (!v) return;
    if (v[0] == '1' && !v[1]) g_errno_log = 1;
    else if (v[0] == 'a' && v[1] == 'l' && v[2] == 'l' && !v[3]) g_errno_log = 2;
}

static const char *errno_name(int e) {
    static const char names[][16] = {
        "0", "EPERM", "ENOENT", "ESRCH", "EINTR", "EIO", "ENXIO", "E2BIG", "ENOEXEC", "EBADF",
        "ECHILD", "EDEADLK", "ENOMEM", "EACCES", "EFAULT", "ENOTBLK", "EBUSY", "EEXIST", "EXDEV", "ENODEV",
        "ENOTDIR", "EISDIR", "EINVAL", "ENFILE", "EMFILE", "ENOTTY", "ETXTBSY", "EFBIG", "ENOSPC", "ESPIPE",
        "EROFS", "EMLINK", "EPIPE", "EDOM", "ERANGE", "EAGAIN", "EINPROGRESS", "EALREADY", "ENOTSOCK", "EDESTADDRREQ",
        "EMSGSIZE", "EPROTOTYPE", "ENOPROTOOPT", "EPROTONOSUPPORT", "ESOCKTNOSUPPORT", "ENOTSUP", "EPFNOSUPPORT", "EAFNOSUPPORT", "EADDRINUSE", "EADDRNOTAVAIL",
        "ENETDOWN", "ENETUNREACH", "ENETRESET", "ECONNABORTED", "ECONNRESET", "ENOBUFS", "EISCONN", "ENOTCONN", "ESHUTDOWN", "ETOOMANYREFS",
        "ETIMEDOUT", "ECONNREFUSED", "ELOOP", "ENAMETOOLONG", "EHOSTDOWN", "EHOSTUNREACH", "ENOTEMPTY", "EPROCLIM", "EUSERS", "EDQUOT",
        "ESTALE", "EREMOTE", "EBADRPC", "ERPCMISMATCH", "EPROGUNAVAIL", "EPROGMISMATCH", "EPROCUNAVAIL", "ENOLCK", "ENOSYS", "EFTYPE",
        "EAUTH", "ENEEDAUTH", "EPWROFF", "EDEVERR", "EOVERFLOW", "EBADEXEC", "EBADARCH", "ESHLIBVERS", "EBADMACHO", "ECANCELED",
        "EIDRM", "ENOMSG", "EILSEQ", "ENOATTR", "EBADMSG", "EMULTIHOP", "ENODATA", "ENOLINK", "ENOSR", "ENOSTR",
        "EPROTO", "ETIME", "EOPNOTSUPP", "ENOPOLICY", "ENOTRECOVERABLE", "EOWNERDEAD", "EQFULL",
    };
    return e > 0 && e < (int)(sizeof(names) / sizeof(names[0])) ? names[e] : NULL;
}

__attribute__((noinline)) static void errno_log(int err, uint64_t site, uint64_t caller) {
    if (g_errno_log == 1 && (err == 4 || err == 35 || err == 36 || err == 60)) return;
    char name[24], detail[32];
    const char *n = errno_name(err);
    if (!n) n = iosw_gap_num(name, sizeof(name), "E#", (uint64_t)(uint32_t)err, 0);
#if __has_feature(ptrauth_intrinsics)
    site = (uint64_t)(uintptr_t)__builtin_ptrauth_strip((void *)(uintptr_t)site, 0);
#endif
    uint64_t base = (uint64_t)(uintptr_t)&__dso_handle;
    iosw_gap_num(detail, sizeof(detail), "lsk+", site - base, 1);
    iosw_gap("errno", n, detail, caller);
}

void set_errno(int err) {
    if (__builtin_expect(g_errno_log != 0, 0) && err)
        errno_log(err, (uint64_t)(uintptr_t)__builtin_return_address(0),
                  (uint64_t)(uintptr_t)__builtin_return_address(1));
    uint64_t tsd = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    if (tsd) {
        int **errno_ptr = (int **)(tsd + 8); /* TSD slot 1 */
        if (*errno_ptr) {
            **errno_ptr = err;
        }
    }
    if (iosw_ref_errno) {
        *iosw_ref_errno = err;
    }
}

int linux_to_darwin_errno(long linux_err) {
    if (linux_err >= 0) return 0;
    long err = -linux_err;
    switch (err) {
        case 11:  return 35; /* EAGAIN / EWOULDBLOCK */
        case 35:  return 11; /* EDEADLK */
        case 36:  return 63; /* ENAMETOOLONG */
        case 37:  return 77; /* ENOLCK */
        case 38:  return 78; /* ENOSYS */
        case 39:  return 66; /* ENOTEMPTY */
        case 40:  return 62; /* ELOOP */
        case 42:  return 91; /* ENOMSG */
        case 61:  return 96; /* ENODATA */
        case 62:  return 101;/* ETIME */
        case 75:  return 84; /* EOVERFLOW */
        case 88:  return 38; /* ENOTSOCK */
        case 89:  return 39; /* EDESTADDRREQ */
        case 90:  return 40; /* EMSGSIZE */
        case 91:  return 41; /* EPROTOTYPE */
        case 92:  return 42; /* ENOPROTOOPT */
        case 93:  return 43; /* EPROTONOSUPPORT */
        case 94:  return 44; /* ESOCKTNOSUPPORT */
        case 95:  return 45; /* ENOTSUP / EOPNOTSUPP */
        case 96:  return 46; /* EPFNOSUPPORT */
        case 97:  return 47; /* EAFNOSUPPORT */
        case 98:  return 48; /* EADDRINUSE */
        case 99:  return 49; /* EADDRNOTAVAIL */
        case 100: return 50; /* ENETDOWN */
        case 101: return 51; /* ENETUNREACH */
        case 102: return 52; /* ENETRESET */
        case 103: return 53; /* ECONNABORTED */
        case 104: return 54; /* ECONNRESET */
        case 105: return 55; /* ENOBUFS */
        case 106: return 56; /* EISCONN */
        case 107: return 57; /* ENOTCONN */
        case 108: return 58; /* ESHUTDOWN */
        case 109: return 59; /* ETOOMANYREFS */
        case 110: return 60; /* ETIMEDOUT */
        case 111: return 61; /* ECONNREFUSED */
        case 112: return 64; /* EHOSTDOWN */
        case 113: return 65; /* EHOSTUNREACH */
        case 114: return 37; /* EALREADY */
        case 115: return 36; /* EINPROGRESS */
        case 125: return 89; /* ECANCELED */
        default:  return (int)err;
    }
}

int *lsk_error(void) __asm__("___error");
int *lsk_error(void) {
    uint64_t tsd = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    if (tsd) {
        int **errno_ptr = (int **)(tsd + 8);
        if (*errno_ptr) return *errno_ptr;
    }
    return iosw_ref_errno;
}

long lsk_cerror(int err) __asm__("_cerror");
long lsk_cerror(int err) {
    set_errno(err);
    return -1;
}

long lsk_cerror_nocancel(int err) __asm__("_cerror_nocancel");
long lsk_cerror_nocancel(int err) {
    set_errno(err);
    return -1;
}
