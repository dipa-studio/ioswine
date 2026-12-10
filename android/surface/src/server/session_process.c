/* Compiled into the installed APK helper, not the presenter process. */
#include "session_process.h"
#include <ftw.h>
#include <sys/syscall.h>

static bool proc_link(int dir, const char *name, char *out, size_t cap) {
    ssize_t n = readlinkat(dir, name, out, cap - 1);
    if (n <= 0 || (size_t)n == cap - 1) return false;
    out[n] = 0;
    return true;
}

/* A manifest verification can outlive mksh on TERM. Only the launcher's
 * exact sha256sum invocation inside the protected candidate store qualifies;
 * never signal other toybox applets, or hashes of unrelated paths. */
static bool candidate_hash(int dir, const char *name, const char *arg, const char *next) {
    const char *leaf = strrchr(name, '/');
    if (strcmp(leaf ? leaf + 1 : name, "sha256sum")) return false;
    char cwd[512];
    bool check = !strcmp(arg, "-c") && !strcmp(next, "SHA256SUMS");
    if (check && !proc_link(dir, "cwd", cwd, sizeof(cwd))) return false;
    const char prefix[] = ISWS_IOSWINE_DIR "/classic-gpu/";
    const char *path = check ? cwd : arg;
    if (check && !strcmp(path, ISWS_IOSWINE_DIR "/trustd")) return true;
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return false;
    path += sizeof(prefix) - 1;
    return strspn(path, "0123456789abcdef") == 64 && (check ? !path[64] : path[64] == '/');
}

static enum session_role identify_process(int dir, bool include_hash) {
    char exe[512], cmd[512] = {0};
    if (!proc_link(dir, "exe", exe, sizeof(exe))) return OTHER_PROCESS;
    char *deleted = strstr(exe, " (deleted)");
    if (deleted && !deleted[10]) *deleted = 0;
    bool hash = !strcmp(exe, "/system/bin/toybox") || !strcmp(exe, "/system/bin/sha256sum");
#if defined(ISWS_TEST_SESSION_DIR) && !defined(__ANDROID__)
    hash = hash || !strcmp(exe, ISWS_TEST_SESSION_DIR "/sha256sum");
#endif
    if (hash && !include_hash) return OTHER_PROCESS;
    if (!hash && !session_shell(exe)) return session_role(exe, "");
    int fd = openat(dir, "cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return OTHER_PROCESS;
    ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    const char *arg = n > 0 ? memchr(cmd, 0, (size_t)n) : NULL;
    if (!arg) return OTHER_PROCESS;
    arg++;
    if (!memchr(arg, 0, (size_t)(cmd + n - arg))) return OTHER_PROCESS;
    if (hash) {
        /* Verify that this job belongs to a launch.sh subshell, not an
         * operator independently checking the candidate. */
        if (!candidate_hash(dir, cmd, arg, arg + strlen(arg) + 1)) return OTHER_PROCESS;
        int statfd = openat(dir, "stat", O_RDONLY | O_CLOEXEC);
        if (statfd < 0) return OTHER_PROCESS;
        char statline[512];
        n = read(statfd, statline, sizeof(statline) - 1);
        close(statfd);
        if (n <= 0) return OTHER_PROCESS;
        statline[n] = 0;
        char *end = strrchr(statline, ')');
        int parent;
        if (!end || sscanf(end + 1, " %*c %d", &parent) != 1 || parent < 2) return OTHER_PROCESS;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d", parent);
        int pdir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (pdir < 0) return OTHER_PROCESS;
        /* Only inspect the verified shell executable's direct script arg. */
        bool owned = identify_process(pdir, false) == LAUNCH_SCRIPT;
        close(pdir);
        return owned ? CANDIDATE_HASH : OTHER_PROCESS;
    }
    if (!strcmp(arg, "./launch.sh") || !strcmp(arg, "launch.sh")) {
        char cwd[512];
        if (proc_link(dir, "cwd", cwd, sizeof(cwd)) && !strcmp(cwd, ISWS_IOSWINE_DIR)) return LAUNCH_SCRIPT;
    }
    return session_role(exe, arg);
}

struct member { int fd; int pid; enum session_role role; bool termed; };
struct members { struct member *list; size_t count; };

/* /proc/<pid>/stat field 22 is the process start in boot-time clock ticks.
 * comm (field 2) is parenthesized and can itself contain spaces or ')'. */
static long long start_ticks(int dir) {
    int fd = openat(dir, "stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    char *p = strrchr(buf, ')');
    for (int field = 3; p && field <= 22; field++) {
        p = strchr(p, ' ');
        if (p) ++p;
    }
    return p ? strtoll(p, NULL, 10) : 0;
}

enum scan_mode { SCAN_STATUS, SCAN_PIN, SCAN_COUNT };

static bool pinned(const struct members *targets, int pid) {
    for (size_t i = 0; i < targets->count; i++)
        if (targets->list[i].pid == pid) return true;
    return false;
}

/* SCAN_STATUS is the read-only status probe. On Stop, SCAN_PIN pins
 * identities before signalling even the first shell: otherwise its children
 * may be reparented before we can verify them. On kernels without pidfds,
 * fail closed. SCAN_COUNT returns the number of live session processes. */
static int scan_processes_mode(struct members *targets, enum scan_mode mode) {
    DIR *proc = opendir("/proc");
    if (!proc) return -1;
    int rc = 0, live = 0;
    long long oldest = 0;
    struct dirent *entry;
    while ((entry = readdir(proc))) {
        if (!isdigit((unsigned char)entry->d_name[0])) continue;
        int pid = atoi(entry->d_name);
        if (pid == getpid() || (mode == SCAN_PIN && pinned(targets, pid))) continue;
        int dir = openat(dirfd(proc), entry->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) continue;
        enum session_role role = identify_process(dir, mode != SCAN_STATUS);
        if (role != OTHER_PROCESS) {
            if (mode == SCAN_COUNT) {
                live++;
            } else if (mode == SCAN_STATUS) {
                static const char *const keys[] = {"", "SCRIPT_PID", "TRUST_PID", "METAL_PID", "AV_PID", "PID", "HASH_PID",
                                                   "AV_PID"};
                printf("%s=%d\n", keys[role], pid);
                long long ticks = start_ticks(dir);
                if (ticks > 0 && (!oldest || ticks < oldest)) oldest = ticks;
            } else {
                int pin = syscall(__NR_pidfd_open, pid, 0);
                /* An fd for a dead /proc/<pid> cannot resolve exe, even if a
                 * new process now has the same numeric PID. */
                if (pin >= 0) {
                    if (identify_process(dir, true) != role) close(pin);
                    else {
                        struct member *next = realloc(targets->list, (targets->count + 1) * sizeof(*next));
                        if (!next) { close(pin); rc = -1; }
                        else {
                            targets->list = next;
                            next[targets->count++] = (struct member){pin, pid, role, false};
                        }
                    }
                } else if (errno != ESRCH) rc = -1;
            }
        }
        close(dir);
    }
    closedir(proc);
    if (mode == SCAN_STATUS && oldest) {
        struct timespec boot;
        long hz = sysconf(_SC_CLK_TCK);
        if (hz > 0 && !clock_gettime(CLOCK_BOOTTIME, &boot)) {
            long long age = boot.tv_sec - oldest / hz;
            printf("SESSION_AGE=%lld\n", age > 0 ? age : 0);
        }
    }
    return mode == SCAN_COUNT ? live : rc;
}

static int scan_processes(struct members *targets) {
    return scan_processes_mode(targets, targets ? SCAN_PIN : SCAN_STATUS);
}

static bool member_exited(const struct member *m) {
    struct pollfd p = {.fd = m->fd, .events = POLLIN};
    return poll(&p, 1, 0) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR));
}

static int send_signal(const struct member *m, int sig) {
    return syscall(__NR_pidfd_send_signal, m->fd, sig, NULL, 0) < 0 && errno != ESRCH ? -1 : 0;
}

/* TERM the launch scripts first: their EXIT trap owns the orderly teardown
 * (log archive, session directories). Then every other new member. */
static int terminate_new(struct members *targets) {
    int rc = 0;
    for (int scripts = 1; scripts >= 0; scripts--) {
        for (size_t i = 0; i < targets->count; i++) {
            struct member *m = &targets->list[i];
            if (m->termed || (m->role == LAUNCH_SCRIPT) != scripts) continue;
            m->termed = true;
            if (send_signal(m, SIGTERM)) rc = -1;
        }
    }
    return rc;
}

static int64_t stop_clock_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool all_exited(const struct members *targets, bool scripts_only) {
    for (size_t i = 0; i < targets->count; i++) {
        const struct member *m = &targets->list[i];
        if ((!scripts_only || m->role == LAUNCH_SCRIPT) && !member_exited(m)) return false;
    }
    return true;
}

/* Poll until every member (or every launch script) exited; pin and TERM
 * helpers that a still-running supervisor starts meanwhile. */
static int await_members(struct members *targets, int64_t deadline, bool rescan) {
    int rc = 0;
    int64_t next_scan = stop_clock_ms() + 150;
    for (;;) {
        if (all_exited(targets, false)) return rc;
        int64_t now = stop_clock_ms();
        if (now >= deadline) return rc;
        if (rescan && now >= next_scan) {
            if (scan_processes(targets) || terminate_new(targets)) rc = -1;
            next_scan = now + 150;
        }
        usleep(20000);
    }
}

static char proc_state(int pid) {
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return '?';
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return '?';
    buf[n] = 0;
    const char *end = strrchr(buf, ')');
    return end && end[1] == ' ' && end[2] ? end[2] : '?';
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st; (void)ftw;
    if (type == FTW_DP) rmdir(path);
    else unlink(path);
    return 0;
}

static int open_dir_entry(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)ftw;
    if (type == FTW_D && !(st->st_mode & S_IWUSR)) chmod(path, (st->st_mode & 07777) | S_IRWXU);
    return 0;
}

/* Remove session trees whose launch.sh died before its EXIT trap finished.
 * Never cross into another mount (a leftover bind) or follow a link. */
static int sweep_session_dirs(void) {
    int base = open(ISWS_IOSWINE_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (base < 0) return 0;
    struct stat bst;
    DIR *dir = fstat(base, &bst) ? NULL : fdopendir(base);
    if (!dir) { close(base); return 0; }
    int removed = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        struct stat st;
        if (!session_dir_name(entry->d_name) || fstatat(base, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) ||
            !S_ISDIR(st.st_mode) || st.st_dev != bst.st_dev || st.st_uid != geteuid()) continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", ISWS_IOSWINE_DIR, entry->d_name);
        nftw(path, open_dir_entry, 16, FTW_PHYS | FTW_MOUNT);
        nftw(path, remove_entry, 16, FTW_PHYS | FTW_MOUNT | FTW_DEPTH);
        if (fstatat(base, entry->d_name, &st, AT_SYMLINK_NOFOLLOW)) removed++;
    }
    closedir(dir);
    return removed;
}

static void note_stop(const char *what) {
    int fd = open(ISWS_IOSWINE_DIR "/last-run.log", O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    dprintf(fd, "session-stop: %s\n", what);
    close(fd);
}

enum { STOP_GRACE_MS = 2000, STOP_KILL_MS = 700 };

/* Deterministic Stop: TERM launch.sh and the session, give launch.sh's
 * teardown a bounded grace, SIGKILL whatever remains (including helpers it
 * started meanwhile), then clean the trees a killed launch.sh left behind.
 * Idempotent: with nothing running it only sweeps stale session trees. */
static int session_stop(void) {
    struct members targets = {0};
    int rc = scan_processes(&targets);
    if (terminate_new(&targets)) rc = -1;
    if (await_members(&targets, stop_clock_ms() + STOP_GRACE_MS, true)) rc = -1;
    if (scan_processes(&targets) || terminate_new(&targets)) rc = -1;
    bool scripts_killed = !all_exited(&targets, true);
    size_t killed = 0;
    for (size_t i = 0; i < targets.count; i++) {
        if (member_exited(&targets.list[i])) continue;
        killed++;
        if (send_signal(&targets.list[i], SIGKILL)) rc = -1;
    }
    if (killed) await_members(&targets, stop_clock_ms() + STOP_KILL_MS, false);
    char note[256];
    size_t used = 0;
    for (size_t i = 0; i < targets.count; i++) {
        struct member *m = &targets.list[i];
        if (!member_exited(m)) {
            rc = -1;
            /* Uninterruptible sleep: the kernel finishes the pending SIGKILL later. */
            char state = proc_state(m->pid);
            printf("pid %d did not exit (state %c)\n", m->pid, state);
            if (used < sizeof(note) - 32)
                used += (size_t)snprintf(note + used, sizeof(note) - used, " %d(%c)", m->pid, state);
        }
        close(m->fd);
    }
    free(targets.list);
    if (used) {
        char line[320];
        snprintf(line, sizeof(line), "processes still exiting after SIGKILL:%s", note);
        note_stop(line);
    } else if (killed) {
        char line[96];
        snprintf(line, sizeof(line), "SIGKILLed %zu process%s after %d ms%s", killed, killed == 1 ? "" : "es",
                 STOP_GRACE_MS, scripts_killed ? " (launch.sh teardown incomplete)" : "");
        note_stop(line);
    }
    /* Only with the whole session gone: a live launch.sh owns its trees. */
    if (scan_processes_mode(NULL, SCAN_COUNT) == 0) {
        int removed = sweep_session_dirs();
        if (removed) {
            char line[64];
            snprintf(line, sizeof(line), "removed %d stale session director%s", removed, removed == 1 ? "y" : "ies");
            note_stop(line);
        }
    }
    return rc ? 1 : 0;
}
