#define _GNU_SOURCE
#include "guest.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int protected_node(const char *path, const struct stat *st, int kind, struct FTW *info) {
    (void)info;
    if (kind == FTW_SL || kind == FTW_SLN) return 0; /* sysroot links are only followed in the guest */
    if ((kind != FTW_F && kind != FTW_D) || (!S_ISREG(st->st_mode) && !S_ISDIR(st->st_mode)) ||
        st->st_uid || st->st_gid || (st->st_mode & 022)) {
        fprintf(stderr,"unprotected stage node: %s\n",path);
        errno = EPERM; return -1;
    }
    return 0;
}

int secure_guest_stage(void) {
    struct stat st;
    if (stat(".", &st) || st.st_uid || st.st_gid || (st.st_mode & 07777) != 0700) {
        errno = EPERM; return -1;
    }
    const char *trees[] = { "tests", "trust-bridge", "dsc", "certs",
        "sysroot-23G90", "23G90__iPhone17,3", "System", "usr" };
    for (size_t i=0;i<sizeof(trees)/sizeof(*trees);++i) {
        if (lstat(trees[i],&st) || !S_ISDIR(st.st_mode)) { errno=ENOTDIR; return -1; }
        if (nftw(trees[i],protected_node,32,FTW_PHYS)) return -1;
    }
    return 0;
}

/* The caller is still single-threaded, outside the chroot, in the launcher's
 * private mount namespace. Bind from THIS process before exec; a shell mount
 * of /proc/self would bind the short-lived mount process instead. The targets
 * are empty nodes in a newly-created root-owned chroot. No /proc/PID directory
 * is exposed: e.g. self/root, self/cwd, self/mem and self/ns do not exist. */
int guest_proc(const char *root) {
    if (chdir(root) < 0) return -1;
    const char *names[] = { "maps", "smaps", "fd" };
    for (size_t i = 0; i < sizeof(names)/sizeof(*names); ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/%s", names[i]);
        if (mount(path, path+1, NULL, MS_BIND, NULL) < 0 ||
            mount(NULL, path+1, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0)
            return -1;
    }
    /* commpage.c only consumes these scalar hardware properties. Do not
     * expose the privileged launcher's other auxv entries or addresses.
     * On daemon respawn the root-owned 0444 file already exists; verify its
     * exact metadata and contents instead of failing with EEXIST. */
    unsigned long hw[] = { AT_HWCAP, getauxval(AT_HWCAP), AT_HWCAP2, getauxval(AT_HWCAP2), AT_NULL, 0 };
    int fd = open("proc/self/auxv", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0444);
    if (fd >= 0) {
        if (write(fd, hw, sizeof(hw)) != sizeof(hw) || fchmod(fd, 0444) || close(fd)) return -1;
    } else if (errno == EEXIST) {
        struct stat st;
        unsigned long got[sizeof(hw) / sizeof(hw[0])];
        int rfd = open("proc/self/auxv", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (rfd < 0) return -1;
        int ok = fstat(rfd, &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_uid == 0 && st.st_gid == 0 && (st.st_mode & 07777) == 0444 &&
                 st.st_size == (off_t)sizeof(hw) &&
                 read(rfd, got, sizeof(got)) == (ssize_t)sizeof(got) &&
                 memcmp(got, hw, sizeof(hw)) == 0;
        close(rfd);
        if (!ok) { errno = EPERM; return -1; }
    } else {
        return -1;
    }
    return chroot(".") || chdir("/") ? -1 : 0;
}

/* Defense in depth for the two pinned NetProbe guests, not a general syscall
 * sandbox. Allow in-process tgkill (thread suspension uses it), never group,
 * broadcast or foreign-PID signalling. No descendants except guest threads. */
int guest_filter(pid_t self, int offline_app) {
#if defined(__aarch64__)
#define GUEST_ARCH AUDIT_ARCH_AARCH64
#elif defined(__x86_64__)
#define GUEST_ARCH AUDIT_ARCH_X86_64
#else
#error Unsupported syscall architecture
#endif
#define LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define EQ(value, yes, no) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, yes, no)
#define RET(value) BPF_STMT(BPF_RET | BPF_K, value)
#define DENY(nr) EQ(nr, 0, 1), RET(SECCOMP_RET_ERRNO | EPERM)
    /* Compare the kernel's pid_t argument (low 32 bits). No fallthrough on
     * mismatch: getpid() is captured in this address space before exec. */
#define SELF_ONLY(nr) EQ(nr, 0, 4), LOAD(args[0]), EQ((uint32_t)self, 0, 1), \
                      RET(SECCOMP_RET_ALLOW), RET(SECCOMP_RET_ERRNO | EPERM)
    struct sock_filter code[] = {
        LOAD(arch), EQ(GUEST_ARCH, 1, 0), RET(SECCOMP_RET_KILL_PROCESS), LOAD(nr),
#if defined(__x86_64__)
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x40000000U, 0, 1), RET(SECCOMP_RET_KILL_PROCESS),
#endif
        /* Offline cases keep AF_UNIX and kernel-local sockets. Do not grant
         * Internet socket creation even on a host that permits it by UID. */
        EQ(SYS_socket, 0, 4), LOAD(args[0]), EQ(AF_INET, 1, 0), EQ(AF_INET6, 0, 1),
        RET(offline_app ? SECCOMP_RET_ERRNO | EPERM : SECCOMP_RET_ALLOW), LOAD(nr),
        SELF_ONLY(SYS_kill), SELF_ONLY(SYS_tgkill),
        DENY(SYS_tkill), DENY(SYS_rt_sigqueueinfo), DENY(SYS_rt_tgsigqueueinfo),
        DENY(SYS_ptrace), DENY(SYS_process_vm_readv), DENY(SYS_process_vm_writev),
        DENY(SYS_pidfd_open), DENY(SYS_pidfd_getfd), DENY(SYS_pidfd_send_signal),
        DENY(SYS_io_uring_setup), DENY(SYS_unshare), DENY(SYS_setns),
#ifdef SYS_fork
        DENY(SYS_fork), DENY(SYS_vfork),
#endif
        EQ(SYS_clone3, 0, 1), RET(SECCOMP_RET_ERRNO | ENOSYS),
        EQ(SYS_clone, 0, 3), LOAD(args[0]),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 1, 0), RET(SECCOMP_RET_ERRNO | EPERM),
        RET(SECCOMP_RET_ALLOW)
    };
    struct sock_fprog prog = { .len = sizeof(code)/sizeof(*code), .filter = code };
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0);
}

/* Only the root supervisor runs this scan, never a guest. Check all real,
 * effective, saved and filesystem UIDs, including individual thread creds.
 * Ignore an entry disappearing during enumeration, not permission errors. */
static int scan_tasks(int procfd, const char *pid) {
    char path[80];
    snprintf(path, sizeof(path), "%s/task", pid);
    int fd = openat(procfd, path, O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || errno == ESRCH ? 0 : -1;
    DIR *threads = fdopendir(fd);
    if (!threads) { close(fd); return -1; }
    int rc = -1;
    struct dirent *entry;
    for (;;) {
        errno = 0;
        entry = readdir(threads);
        if (!entry) { rc = errno ? -1 : 0; break; }
        if (*entry->d_name == '.') continue;
        snprintf(path, sizeof(path), "%.20s/status", entry->d_name);
        int status = openat(fd, path, O_RDONLY | O_CLOEXEC);
        if (status < 0) { if (errno == ENOENT || errno == ESRCH) continue; break; }
        FILE *f = fdopen(status, "r");
        if (!f) { close(status); break; }
        unsigned u[4]; char line[512]; int found = 0;
        errno = 0;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "Uid: %u %u %u %u", u, u+1, u+2, u+3) == 4) { found = 1; break; }
        }
        int vanished = ferror(f) && errno == ESRCH;
        fclose(f);
        if (vanished) continue;
        if (!found) { errno = EIO; break; }
        for (int j = 0; j < 4; ++j) {
            if (u[j] != PROBE_UID && u[j] != TRUSTD_UID) continue;
            fprintf(stderr, "guest uid %u already in use by pid %s tid %s\n", u[j], pid, entry->d_name);
            errno = EBUSY;
            goto done;
        }
    }
done:
    { int saved = errno; closedir(threads); errno = saved; }
    return rc;
}

int check_guest_uids(void) {
    DIR *proc = opendir("/proc");
    if (!proc) return -1;
    int procfd = dirfd(proc);
    if (procfd < 0) { int saved=errno; closedir(proc); errno=saved; return -1; }
    struct dirent *e;
    int rc;
    for (;;) {
        errno = 0;
        e = readdir(proc);
        if (!e) { rc = errno ? -1 : 0; break; }
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        if (scan_tasks(procfd, e->d_name) < 0) { rc = -1; break; }
    }
    int saved = errno;
    closedir(proc); errno = saved;
    return rc;
}
