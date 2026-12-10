/* Host unit test for loader/sigsys.c raw Darwin syscall emulation:
 *   - Darwin syscall 5 (SYS_open) & 398 (SYS_open_nocancel)
 *   - Darwin syscall 463 (SYS_openat) & 464 (SYS_openat_nocancel)
 *   - Darwin-to-Linux O_* flag translation + errno translation + read/write/lseek/close
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define IOSWINE_LOADER_HOST_TEST 1
#include "../../loader/sigsys.c"

int rt_log_enabled;
void ioswine_sigreturn(void) { abort(); }
int ldprintf(int fd, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vdprintf(fd, fmt, args);
    va_end(args);
    return n;
}
void die(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    abort();
}

static struct sigcontext_a64 invoke(long nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    struct sigcontext_a64 mc;
    memset(&mc, 0, sizeof(mc));
    mc.pc = 0x10312b1b8ull;
    mc.regs[16] = (uint64_t)nr;
    mc.regs[0] = a0;
    mc.regs[1] = a1;
    mc.regs[2] = a2;
    mc.regs[3] = a3;
    darwin_syscall(&mc);
    return mc;
}

int main(void) {
    char dir_tmpl[] = "/tmp/opencode/sigsys-open-test-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);

    char file_path[256], link_path[256];
    snprintf(file_path, sizeof(file_path), "%s/sample.txt", dir);
    snprintf(link_path, sizeof(link_path), "%s/sample.link", dir);

    /* 1. Darwin SYS_open (5) with O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC */
    uint64_t d_flags = 1u /* O_WRONLY */ | 0x0200u /* O_CREAT */ | 0x0400u /* O_TRUNC */ | 0x1000000u /* O_CLOEXEC */;
    struct sigcontext_a64 mc = invoke(5, (uint64_t)(uintptr_t)file_path, d_flags, 0640, 0);
    assert((mc.pstate & PSTATE_C) == 0);
    int fd = (int)mc.regs[0];
    assert(fd >= 0);
    int fdflags = fcntl(fd, F_GETFD);
    assert(fdflags >= 0 && (fdflags & FD_CLOEXEC) != 0);

    /* Write + close via Darwin syscalls 4 and 6 */
    const char msg[] = "hello-sigsys";
    mc = invoke(4, (uint64_t)fd, (uint64_t)(uintptr_t)msg, sizeof(msg) - 1, 0);
    assert((mc.pstate & PSTATE_C) == 0 && mc.regs[0] == sizeof(msg) - 1);
    mc = invoke(6, (uint64_t)fd, 0, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0 && mc.regs[0] == 0);

    /* 2. O_CREAT | O_EXCL on existing file -> Darwin EEXIST (17) + carry set */
    mc = invoke(5, (uint64_t)(uintptr_t)file_path, 1u | 0x0200u | 0x0800u, 0640, 0);
    assert((mc.pstate & PSTATE_C) != 0 && mc.regs[0] == 17);

    /* 3. O_APPEND | O_WRONLY via open_nocancel (398) */
    mc = invoke(398, (uint64_t)(uintptr_t)file_path, 1u | 0x0008u, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);
    fd = (int)mc.regs[0];
    const char tail[] = "-tail";
    mc = invoke(397, (uint64_t)fd, (uint64_t)(uintptr_t)tail, sizeof(tail) - 1, 0);
    assert((mc.pstate & PSTATE_C) == 0 && mc.regs[0] == sizeof(tail) - 1);
    mc = invoke(399, (uint64_t)fd, 0, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);

    /* 4. Read back + lseek (199) */
    mc = invoke(5, (uint64_t)(uintptr_t)file_path, 0 /* O_RDONLY */, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);
    fd = (int)mc.regs[0];
    mc = invoke(199, (uint64_t)fd, 6, 0 /* SEEK_SET */, 0);
    assert((mc.pstate & PSTATE_C) == 0 && mc.regs[0] == 6);
    char rbuf[32] = {0};
    mc = invoke(396, (uint64_t)fd, (uint64_t)(uintptr_t)rbuf, sizeof(rbuf) - 1, 0);
    assert((mc.pstate & PSTATE_C) == 0 && mc.regs[0] == 11);
    assert(strcmp(rbuf, "sigsys-tail") == 0);
    mc = invoke(6, (uint64_t)fd, 0, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);

    /* 5. O_DIRECTORY (0x100000) on regular file -> ENOTDIR (20); on dir -> succeeds */
    mc = invoke(5, (uint64_t)(uintptr_t)file_path, 0x100000u, 0, 0);
    assert((mc.pstate & PSTATE_C) != 0 && mc.regs[0] == 20);
    mc = invoke(5, (uint64_t)(uintptr_t)dir, 0x100000u | 0x1000000u, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);
    int dirfd = (int)mc.regs[0];
    assert(dirfd >= 0);

    /* 6. openat (463) with explicit dirfd and with Darwin AT_FDCWD (-2) */
    mc = invoke(463, (uint64_t)(int64_t)dirfd, (uint64_t)(uintptr_t)"sample.txt", 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);
    assert(close((int)mc.regs[0]) == 0);
    mc = invoke(464, (uint64_t)(int64_t)(-2), (uint64_t)(uintptr_t)file_path, 0, 0);
    assert((mc.pstate & PSTATE_C) == 0);
    assert(close((int)mc.regs[0]) == 0);
    assert(close(dirfd) == 0);

    /* 7. O_NOFOLLOW (0x0100) on symlink -> Darwin ELOOP (62, mapped from Linux 40) */
    assert(symlink(file_path, link_path) == 0);
    mc = invoke(5, (uint64_t)(uintptr_t)link_path, 0x0100u, 0, 0);
    assert((mc.pstate & PSTATE_C) != 0 && mc.regs[0] == 62);

    /* 8. Missing file -> ENOENT (2); unimplemented syscall -> Darwin ENOSYS (78) */
    char missing[256];
    snprintf(missing, sizeof(missing), "%s/does-not-exist", dir);
    mc = invoke(5, (uint64_t)(uintptr_t)missing, 0, 0, 0);
    assert((mc.pstate & PSTATE_C) != 0 && mc.regs[0] == 2);

    mc = invoke(9999, 0, 0, 0, 0);
    assert((mc.pstate & PSTATE_C) != 0 && mc.regs[0] == 78);

    /* Cleanup */
    unlink(link_path);
    unlink(file_path);
    rmdir(dir);

    puts("sigsys_open_test: ALL PASS");
    return 0;
}
