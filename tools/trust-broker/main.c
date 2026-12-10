#define _GNU_SOURCE
#include "relay.h"
#include "guest.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/capability.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_WORKERS = 32, EXCHANGE_MS = 20000, RESPAWN_LIMIT = 5, RESPAWN_WINDOW_MS = 15000,
       DAEMON_START_MS = 8000, STALL_RESTARTS = 1, START_POLL_MS = 100,
       /* A healthy start binds its listener in 0.3-1.5 s and burns CPU the whole
        * time. A start that is still unbound after IDLE_START_MS and used no CPU
        * for IDLE_FLAT_MS is asleep for good (all threads in futex waits), not slow. */
       IDLE_START_MS = 2000, IDLE_FLAT_MS = 1000, DUMP_WAIT_MS = 300 };
static pid_t workers[MAX_WORKERS], child_daemon;
static int child_daemon_status;
static sigset_t signals;
/* A spawned daemon must publish its bridge listener within daemon_start_ms.
 * daemon_spawned_ms is 0 once it did (or when no start is being watched). */
static unsigned daemon_start_ms = DAEMON_START_MS;
static int64_t daemon_spawned_ms;
/* CPU ticks the starting daemon has used, and when they last changed. */
static long long daemon_cpu_ticks = -1;
static int64_t daemon_cpu_changed_ms;

static void fail(const char *what) {
    perror(what);
    exit(1);
}

static void usage(void) {
    fputs("usage: ioswine-trust-broker --app-sock PATH --app-uid UID --app-pid PID\n"
          "       --daemon-sock PATH [--daemon-uid UID] [--ready-file PATH]\n"
          "       [--daemon-start-ms MS]\n"
          "       (--daemon-pid PID | [--daemon-root DIR] --spawn-daemon EXE [ARG...])\n"
          "       ioswine-trust-broker exec-app 2000 ROOT EXE [ARG...]\n"
          "       ioswine-trust-broker exec-app-offline 60001 ROOT EXE [ARG...]\n"
          "       ioswine-trust-broker check-guest-uids\n", stderr);
    exit(2);
}

static unsigned number(const char *s, unsigned min, unsigned max) {
    if (*s < '0' || *s > '9') usage();
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (*end || errno || n < min || n > max) usage();
    return (unsigned)n;
}

/* An open proc directory refers to this process instance, even if the PID
 * is recycled later. Works on Android kernels predating pidfd_open. */
static void pin(struct peer *p) {
    char path[40];
    snprintf(path, sizeof(path), "/proc/%d", p->pid);
    p->procfd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
}

static void close_extra_fds(void) {
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) fail("open fd directory");
    struct dirent *entry;
    for (;;) {
        errno = 0;
        entry = readdir(dir);
        if (!entry) { if (errno) fail("read fd directory"); break; }
        int fd = atoi(entry->d_name);
        if (fd > 2 && fd != dirfd(dir) && close(fd)) fail("close inherited fd");
    }
    closedir(dir);
}

static void on_parent_death(pid_t parent) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) _exit(1);
}

enum guest_role { DAEMON, OFFLINE_APP, LIVE_APP };

static void exec_guest(uid_t uid, const char *root, enum guest_role role,
                       pid_t parent, char **command) {
    close_extra_fds();
    if (root) {
        uid_t expected = role == DAEMON ? TRUSTD_UID :
                         role == LIVE_APP ? LIVE_APP_UID : PROBE_UID;
        if (uid != expected) { errno = EPERM; fail("guest uid"); }
        if (role == DAEMON) {
            if (unshare(CLONE_NEWNS) < 0) fail("unshare daemon mount namespace");
            if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0) fail("private daemon mounts");
        }
        if (role != LIVE_APP && unshare(CLONE_NEWNET) < 0) fail("unshare guest network");
        if (guest_proc(root) < 0) fail("bind own proc files / enter guest root");
    }
    if (geteuid() == 0) {
        /* Android kernels/netd require AID_INET (3003) for dnsproxyd and a
         * legitimate INTERNET-permitted UID (AID_SHELL=2000) for cgroup BPF
         * inet_socket_create. Only the live app receives it; trustd and offline
         * apps drop all groups and stay in empty network namespaces. */
        gid_t inet_group = 3003;
        int app_network = root && role == LIVE_APP;
        if (setgroups(app_network ? 1 : 0, &inet_group) ||
            setresgid(uid, uid, uid) || setresuid(uid, uid, uid))
            fail("set guest credentials");
    } else if (geteuid() != uid || getuid() != uid) {
        errno = EPERM;
        fail("unexpected launcher uid");
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) fail("no new privileges");
    if (parent) on_parent_death(parent); /* setresuid clears the earlier setting */
    if (root) {
        struct __user_cap_header_struct hdr = { .version = _LINUX_CAPABILITY_VERSION_3 };
        struct __user_cap_data_struct none[2] = {0};
        if (syscall(SYS_capset,&hdr,none)) fail("clear guest capabilities");
        if (guest_filter(getpid(), role == OFFLINE_APP) < 0) fail("guest process filter");
    }
    umask(077);
    execv(command[0], command);
    fail(command[0]);
}

static int signal_channel(void) {
    sigemptyset(&signals);
    sigaddset(&signals, SIGCHLD);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    if (sigprocmask(SIG_BLOCK, &signals, NULL)) fail("block signals");
    const struct sigaction normal = { .sa_handler = SIG_DFL };
    if (sigaction(SIGCHLD, &normal, NULL) || sigaction(SIGTERM, &normal, NULL) ||
        sigaction(SIGINT, &normal, NULL)) fail("signal disposition");
    int fd = signalfd(-1, &signals, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd < 0) fail("signalfd");
    return fd;
}

static void child_start(pid_t parent) {
    on_parent_death(parent);
    if (sigprocmask(SIG_UNBLOCK, &signals, NULL)) _exit(1);
}

static int free_slot(void) {
    for (int i = 0; i < MAX_WORKERS; ++i) if (!workers[i]) return i;
    return -1;
}

static void forget(pid_t pid) {
    if (pid == child_daemon) child_daemon = 0;
    for (int i = 0; i < MAX_WORKERS; ++i) if (workers[i] == pid) workers[i] = 0;
}

static void reap(void) {
    pid_t pid;
    int status;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == child_daemon) child_daemon_status = status;
        forget(pid);
    }
}

static int spawn_daemon(struct peer *daemon, const char *root,
                        const char *service, char **command) {
    if (daemon->procfd >= 0) {
        close(daemon->procfd);
        daemon->procfd = -1;
    }
    struct stat st;
    if (service && lstat(service, &st) == 0 && S_ISSOCK(st.st_mode))
        unlink(service);
    pid_t parent = getpid();
    child_daemon = fork();
    if (child_daemon < 0) { perror("fork trustd"); return -1; }
    if (child_daemon == 0) {
        child_start(parent);
        exec_guest(daemon->uid, root, DAEMON, parent, command);
    }
    daemon->pid = child_daemon;
    pin(daemon);
    if (daemon->procfd < 0) {
        perror("pin daemon pid");
        kill(child_daemon, SIGKILL);
        waitpid(child_daemon, NULL, 0);
        child_daemon = 0;
        return -1;
    }
    daemon_spawned_ms = daemon_start_ms && service ? monotonic_ms() : 0;
    if (daemon_spawned_ms < 0) daemon_spawned_ms = 0;
    daemon_cpu_ticks = -1;
    daemon_cpu_changed_ms = daemon_spawned_ms;
    return 0;
}

static int service_listening(const char *service) {
    struct stat st;
    return lstat(service, &st) == 0 && S_ISSOCK(st.st_mode);
}

/* Record where each daemon thread sleeps before the stalled start is killed.
 * The launcher appends this log to last-run.log on teardown. */
static void report_stall(const struct peer *daemon, int64_t waited) {
    fprintf(stderr, "trustd start stalled: daemon pid=%d no listener after %lld ms\n",
            daemon->pid, (long long)waited);
    int dir = daemon->procfd >= 0 ? openat(daemon->procfd, "task", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    DIR *tasks = dir >= 0 ? fdopendir(dir) : NULL;
    if (!tasks) {
        if (dir >= 0) close(dir);
        return;
    }
    struct dirent *entry;
    int shown = 0;
    while ((entry = readdir(tasks)) && shown < 24) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        char path[64], stat_line[256] = "", wchan[64] = "?";
        snprintf(path, sizeof(path), "%s/stat", entry->d_name);
        int fd = openat(dirfd(tasks), path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, stat_line, sizeof(stat_line) - 1);
        close(fd);
        if (n <= 0) continue;
        stat_line[n] = 0;
        char *open = strchr(stat_line, '('), *close_paren = strrchr(stat_line, ')');
        if (!open || !close_paren || close_paren < open || !close_paren[1]) continue;
        *close_paren = 0;
        snprintf(path, sizeof(path), "%s/wchan", entry->d_name);
        fd = openat(dirfd(tasks), path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            n = read(fd, wchan, sizeof(wchan) - 1);
            close(fd);
            wchan[n > 0 ? n : 0] = 0;
            if (n <= 0) strcpy(wchan, "?");
        }
        fprintf(stderr, "trustd task %s (%.32s) state=%c wchan=%s\n",
                entry->d_name, open + 1, close_paren[2], wchan);
        shown++;
    }
    closedir(tasks);
}

/* utime + stime of the whole daemon process (all threads), -1 if unreadable. */
static long long daemon_cpu(const struct peer *daemon) {
    if (daemon->procfd < 0) return -1;
    int fd = openat(daemon->procfd, "stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char line[512];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0) return -1;
    line[n] = 0;
    char *p = strrchr(line, ')');
    if (!p) return -1;
    /* Fields after "pid (comm)": state is field 3, utime 14, stime 15. */
    unsigned long long utime = 0, stime = 0;
    if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2)
        return -1;
    return (long long)(utime + stime);
}

/* lsk's SIGQUIT handler writes every thread's pc/lr chain and last ulock
 * wait to the daemon's stderr (this log) without exiting. */
static void dump_daemon(const struct peer *daemon) {
    if (!child_daemon || daemon->pid != child_daemon || kill(child_daemon, SIGQUIT)) return;
    poll(NULL, 0, DUMP_WAIT_MS);
}

/* Returns the poll timeout until the next start check, or -2 to stop the
 * broker after the stalled start has already been retried. */
static int watch_daemon_start(const struct peer *daemon, const char *service,
                              unsigned *stall_restarts) {
    if (!daemon_spawned_ms || !child_daemon) return -1;
    int64_t now = monotonic_ms();
    if (now < 0) return -1;
    if (service_listening(service)) {
        fprintf(stderr, "trust-broker: daemon pid=%d listening after %lld ms\n",
                daemon->pid, (long long)(now - daemon_spawned_ms));
        daemon_spawned_ms = 0;
        return -1;
    }
    long long cpu = daemon_cpu(daemon);
    if (cpu != daemon_cpu_ticks) {
        daemon_cpu_ticks = cpu;
        daemon_cpu_changed_ms = now;
    }
    int idle = cpu >= 0 && now - daemon_spawned_ms >= IDLE_START_MS &&
               now - daemon_cpu_changed_ms >= IDLE_FLAT_MS &&
               (unsigned)IDLE_START_MS < daemon_start_ms;
    int64_t left = daemon_spawned_ms + daemon_start_ms - now;
    if (left > 0 && !idle) return left < START_POLL_MS ? (int)left : START_POLL_MS;
    if (idle)
        fprintf(stderr, "trustd start idle: no CPU for %lld ms (%lld ticks)\n",
                (long long)(now - daemon_cpu_changed_ms), cpu);
    report_stall(daemon, now - daemon_spawned_ms);
    dump_daemon(daemon);
    daemon_spawned_ms = 0;
    if (*stall_restarts >= STALL_RESTARTS) {
        fputs("trustd start stalled again; stopping broker\n", stderr);
        return -2;
    }
    ++*stall_restarts;
    fputs("trustd start stalled; restarting daemon\n", stderr);
    /* SIGCHLD then respawns it through the regular crash path. */
    kill(child_daemon, SIGKILL);
    return -1;
}

static void signal_children(int sig) {
    if (child_daemon > 0) kill(child_daemon, sig);
    for (int i = 0; i < MAX_WORKERS; ++i) if (workers[i]) kill(workers[i], sig);
}

static void stop_children(void) {
    signal_children(SIGTERM);
    for (int i = 0; i < 100; ++i) {
        pid_t pid = waitpid(-1, NULL, WNOHANG);
        if (pid < 0 && errno == ECHILD) return;
        if (pid > 0) forget(pid);
        else poll(NULL, 0, 10);
    }
    signal_children(SIGKILL);
    while (waitpid(-1, NULL, 0) > 0 || errno == EINTR) {}
}

static int handle_daemon_exit(struct peer *daemon, const char *root,
                              const char *service, char **command,
                              int64_t respawn_ts[RESPAWN_LIMIT],
                              unsigned *respawn_count) {
    if (!command || child_daemon) return 0;
    int64_t now = monotonic_ms();
    if (WIFEXITED(child_daemon_status))
        fprintf(stderr, "trustd exited status=%d\n", WEXITSTATUS(child_daemon_status));
    else if (WIFSIGNALED(child_daemon_status))
        fprintf(stderr, "trustd killed sig=%d\n", WTERMSIG(child_daemon_status));
    else
        fputs("trustd exited\n", stderr);
    if (*respawn_count >= RESPAWN_LIMIT &&
        now >= 0 && now - respawn_ts[*respawn_count % RESPAWN_LIMIT] < RESPAWN_WINDOW_MS) {
        fputs("trustd crash-looping; stopping broker\n", stderr);
        return -1;
    }
    respawn_ts[*respawn_count % RESPAWN_LIMIT] = now >= 0 ? now : 0;
    (*respawn_count)++;
    if (spawn_daemon(daemon, root, service, command) < 0) return -1;
    fprintf(stderr, "trust-broker: respawned daemon pid=%d uid=%u\n",
            daemon->pid, daemon->uid);
    return 0;
}

static int serve(int listener, int sigfd, const struct peer *app,
                 const char *service, struct peer *daemon,
                 const char *root, char **command) {
    pid_t parent = getpid();
    int supervised = command != NULL;
    /* A spawned daemon in its jail root: relay only after its jail checks. */
    int jailed = supervised && root;
#ifdef TRUST_BROKER_HOST_TEST
    if (supervised && !access("verify-result", F_OK)) jailed = 1;
#endif
    int64_t respawn_ts[RESPAWN_LIMIT] = {0};
    unsigned respawn_count = 0, stall_restarts = 0;
    for (;;) {
        int slot = free_slot();
        int timeout = supervised ? watch_daemon_start(daemon, service, &stall_restarts) : -1;
        if (timeout == -2) return 1;
        struct pollfd p[] = { {sigfd, POLLIN, 0}, {slot < 0 ? -1 : listener, POLLIN, 0} };
        if (poll(p, 2, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("listener poll");
            return 1;
        }
        if (p[0].revents) {
            struct signalfd_siginfo info;
            if (read(sigfd, &info, sizeof(info)) != sizeof(info)) return 1;
            if (info.ssi_signo != SIGCHLD) return 0;
            reap();
            if (handle_daemon_exit(daemon, root, service, command,
                                   respawn_ts, &respawn_count) < 0)
                return 1;
        }
        if (p[1].revents) {
            int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (fd < 0) { perror("accept"); return 1; }
            reap();
            if (handle_daemon_exit(daemon, root, service, command,
                                   respawn_ts, &respawn_count) < 0) {
                close(fd);
                return 1;
            }
            int64_t now = monotonic_ms();
            /* Reject other processes before allocating a worker or opening
             * the private daemon socket. Recheck liveness in the worker. */
            if (now >= 0 && authenticate(fd, app) >= 0) {
                pid_t worker = fork();
                if (worker == 0) {
                    child_start(parent);
                    close(sigfd);
                    close(listener);
                    if (relay(fd, app, service, daemon, now + EXCHANGE_MS, supervised, jailed) < 0) {
                        perror("trust exchange");
                        _exit(1);
                    }
                    _exit(0);
                }
                if (worker < 0) perror("fork worker");
                else workers[slot] = worker;
            }
            close(fd);
        }
    }
}

/* Replace only a dead listener's socket file (connect is refused); never
 * steal a path that something still serves. */
static int bind_app_socket(const char *entry) {
    int fd = unix_socket_at(entry, 1, 0);
    if (fd >= 0 || errno != EADDRINUSE) return fd;
    struct stat st;
    if (lstat(entry, &st) || !S_ISSOCK(st.st_mode)) { errno = EADDRINUSE; return -1; }
    int probe = unix_socket_at(entry, 0, monotonic_ms() + 50);
    if (probe >= 0 || errno != ECONNREFUSED) {
        if (probe >= 0) close(probe);
        errno = EADDRINUSE;
        return -1;
    }
    if (unlink(entry)) return -1;
    fputs("trust-broker: replaced stale app socket\n", stderr);
    return unix_socket_at(entry, 1, 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "check-guest-stage")) {
        if (secure_guest_stage() < 0) fail("guest stage check");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "check-guest-uids")) {
        if (check_guest_uids() < 0) fail("guest UID check");
        return 0;
    }
    if (argc >= 2 && (!strcmp(argv[1], "exec-app") || !strcmp(argv[1], "exec-app-offline"))) {
        if (argc < 5) usage();
        enum guest_role role = !strcmp(argv[1], "exec-app-offline") ? OFFLINE_APP : LIVE_APP;
        exec_guest(number(argv[2], 1, UINT_MAX - 1), argv[3], role, 0, argv + 4);
    }
    struct peer app = { .uid = (uid_t)-1, .procfd = -1 }, daemon = { .uid = 282, .procfd = -1 };
    const char *entry = NULL, *service = NULL, *ready = NULL, *root = NULL;
    char **command = NULL;
    for (int i = 1; i < argc;) {
        const char *key = argv[i++];
        if (i == argc || !*argv[i]) usage();
        const char *value = argv[i++];
        if (!strcmp(key, "--app-sock")) entry = value;
        else if (!strcmp(key, "--daemon-sock")) service = value;
        else if (!strcmp(key, "--ready-file")) ready = value;
        else if (!strcmp(key, "--app-uid")) app.uid = number(value, 0, UINT_MAX - 1);
        else if (!strcmp(key, "--app-pid")) app.pid = number(value, 2, INT_MAX);
        else if (!strcmp(key, "--daemon-uid")) daemon.uid = number(value, 0, UINT_MAX - 1);
        else if (!strcmp(key, "--daemon-pid")) daemon.pid = number(value, 2, INT_MAX);
        else if (!strcmp(key, "--daemon-root")) root = value;
        else if (!strcmp(key, "--daemon-start-ms")) daemon_start_ms = number(value, 0, 600000);
        else if (!strcmp(key, "--spawn-daemon")) { command = &argv[i - 1]; break; }
        else usage();
    }
    if (!entry || !service || app.uid == (uid_t)-1 || !app.pid ||
        (!!command == !!daemon.pid) || (root && !command)) usage();
    /* A launcher killed without its teardown must not leave the broker, its
     * private mounts and the jailed daemon behind: follow it out. */
    pid_t launcher = getppid();
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != launcher) fail("follow launcher");
    pin(&app);
    if (app.procfd < 0) fail("pin app pid");
    int sigfd = signal_channel();
    int rc = 1, listener = -1, ready_created = 0;
    umask(077);
    /* Claim the app endpoint first: a second broker on the same session
     * must fail before it replaces the daemon's bridge socket. */
    listener = bind_app_socket(entry);
    if (listener < 0) { perror("bind app socket"); goto done; }
    if (chmod(entry, 0222) || listen(listener, MAX_WORKERS)) { perror("listen"); goto done; }
    if (command) {
        if (spawn_daemon(&daemon, root, service, command) < 0) goto done;
    } else {
        pin(&daemon);
        if (daemon.procfd < 0) { perror("pin daemon pid"); goto done; }
    }
    fprintf(stderr, "trust-broker: app pid=%d uid=%u daemon pid=%d uid=%u\n",
            app.pid, app.uid, daemon.pid, daemon.uid);
    if (ready) {
        struct stat st;
        /* A broker killed outright leaves its marker; this one is not ready yet. */
        if (lstat(ready, &st) == 0 && S_ISREG(st.st_mode)) unlink(ready);
        int fd = open(ready, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
        if (fd < 0) { perror("create ready file"); goto done; }
        close(fd);
        ready_created = 1;
    }
    rc = serve(listener, sigfd, &app, service, &daemon, root, command);
done:
    if (daemon.procfd >= 0) close(daemon.procfd);
    if (ready_created) unlink(ready);
    if (listener >= 0) { close(listener); unlink(entry); }
    stop_children();
    return rc;
}
