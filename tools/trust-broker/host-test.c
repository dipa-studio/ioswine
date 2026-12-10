#define _GNU_SOURCE
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "xpcwire.h"
#include "relay.h"

enum { MAX_BODY = 512 * 1024, LIMIT = 32 + MAX_BODY, STALL = 70, OVERSIZE_REPLY = 80, STOP_ACTIVE = 90 };
static pid_t expected_app, daemon_pid;
static const char *broker, *self;

static double seconds(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void wait_path(const char *path) {
    for (int i = 0; i < 500; ++i) {
        if (!access(path, F_OK)) return;
        usleep(10000);
    }
    fprintf(stderr, "no %s\n", path);
    abort();
}

static int endpoint(const char *path, int server) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    if (server) {
        assert(!bind(fd, (struct sockaddr *)&addr, sizeof(addr)));
        assert(!listen(fd, 32));
    } else assert(!connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
    return fd;
}

static void write_all(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        assert(n > 0);
        size -= n;
        p += n;
    }
}

static size_t receive(int fd, unsigned char *buf, size_t cap) {
    size_t used = 0;
    for (;;) {
        assert(used < cap);
        ssize_t n = recv(fd, buf + used, cap - used, 0);
        assert(n >= 0);
        if (!n) return used;
        used += n;
    }
}

static uint32_t word(const unsigned char *p) {
    uint32_t n;
    memcpy(&n, p, sizeof(n));
    return ntohl(n);
}

static unsigned char *make_frame(unsigned id, unsigned size, int reply) {
    unsigned char *frame = malloc(32 + size + 1), *pad = malloc(size);
    assert(frame && pad);
    xw_builder b;
    assert(!xw_builder_init(&b, frame+32, size) && !xw_dict_begin(&b));
    if (reply) assert(!xw_dict_add_int64(&b, "result", 4));
    else assert(!xw_dict_add_uint64(&b, "operation", 8));
    assert(size >= b.len + 16);
    unsigned n = size - b.len - 16; /* padded key "padding", data type + length */
    for (unsigned i = 0; i < n; ++i) pad[i] = (unsigned char)(i*31 + id + reply);
    if (n > 16384) assert(!xw_dict_add_data_ool(&b, "padding", n, 1, XW_MSG_TYPE_MOVE_SEND));
    else assert(!xw_dict_add_data(&b, "padding", pad, n));
    assert(!xw_dict_end(&b));
    if (b.ndescs) memcpy(frame+32+b.len, pad, n);
    assert(size == b.len + (b.ndescs ? n : 0));
    uint32_t words[] = { htonl(0x54423831), 0, htonl(id), htonl(reply ? XW_MSGH_ID_XPC_REPLY : 0x40000000),
                         0, htonl(b.ndescs), htonl(b.len), htonl(size) };
    memcpy(frame, words, sizeof(words));
    frame[32+size] = 0xab;
    free(pad);
    return frame;
}

static void *answer(void *arg) {
    int fd = (int)(intptr_t)arg;
    unsigned char *in = malloc(8 + LIMIT + 2);
    assert(in);
    size_t n = receive(fd, in, 8 + LIMIT + 2);
    if (n) {
        int got = creat("daemon-got-bytes", 0600);
        if (got >= 0) close(got);
        assert(n >= 8 && !memcmp(in, "TPI1", 4) && word(in+4) == (unsigned)expected_app);
    }
    if (n > 8) {
        assert(n >= 40 && n <= LIMIT + 8);
        unsigned id = word(in+16), size = word(in+36);
        assert(size <= MAX_BODY && n == 40 + size);
        unsigned char *want = make_frame(id, size, 0);
        assert(!memcmp(want, in+8, 32+size));
        free(want);
        unsigned char *out = make_frame(id, size, 1);
        if (id == STALL || id == STOP_ACTIVE) {
            write_all(fd, out, 1); /* Partial reply with no half-close. */
            int marker = creat(id == STALL ? "stalled" : "active", 0600);
            assert(marker >= 0);
            close(marker);
            for (;;) pause();
        }
        write_all(fd, out, 32 + size + (id == OVERSIZE_REPLY));
        free(out);
        assert(!shutdown(fd, SHUT_WR));
    }
    free(in);
    close(fd);
    return NULL;
}

static void mock(pid_t app) {
    expected_app = app;
    if (!unlink("delay-bind")) usleep(300000);
    int listener = endpoint("daemon.sock", 1);
    int ready = creat("daemon.ready", 0600);
    assert(ready >= 0);
    close(ready);
    for (;;) {
        int fd = accept(listener, NULL, NULL);
        assert(fd >= 0);
        pthread_t t;
        assert(!pthread_create(&t, NULL, answer, (void *)(intptr_t)fd));
        assert(!pthread_detach(t));
    }
}

static pid_t launch(char **args) {
    pid_t parent = getpid(), pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(!prctl(PR_SET_PDEATHSIG, SIGKILL) && getppid() == parent);
        execv(args[0], args);
        _exit(127);
    }
    return pid;
}

static pid_t start_broker(uid_t au, uid_t du, pid_t dp, int spawn) {
    char appuid[32], apppid[32], daemonuid[32], daemonpid[32];
    snprintf(appuid, sizeof(appuid), "%u", au);
    snprintf(apppid, sizeof(apppid), "%d", getpid());
    snprintf(daemonuid, sizeof(daemonuid), "%u", du);
    snprintf(daemonpid, sizeof(daemonpid), "%d", dp);
    char *args[] = { (char *)broker, "--app-sock", "app.sock", "--app-uid", appuid, "--app-pid", apppid,
                     "--ready-file", "ready", "--daemon-sock", "daemon.sock", "--daemon-uid", daemonuid,
                     spawn ? "--spawn-daemon" : "--daemon-pid", spawn ? (char *)self : daemonpid,
                     spawn ? "mock" : NULL, apppid, NULL };
    pid_t pid = launch(args);
    wait_path("ready");
    return pid;
}

static void stop_broker(pid_t pid, int sig) {
    int status;
    assert(!kill(pid, sig));
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(access("app.sock", F_OK) && access("ready", F_OK));
}

static void exchange(unsigned id, unsigned size);

static void touch(const char *path) {
    int fd = creat(path, 0600);
    assert(fd >= 0);
    close(fd);
}

/* Spawn-mode broker running this binary as "hang" daemon. */
static char **hang_args(char *buf[], char appuid[32], char apppid[32], const char *start_ms, int ready) {
    snprintf(appuid, 32, "%u", geteuid());
    snprintf(apppid, 32, "%d", getpid());
    int n = 0;
    buf[n++] = (char *)broker;
    buf[n++] = "--app-sock"; buf[n++] = "app.sock";
    buf[n++] = "--app-uid"; buf[n++] = appuid;
    buf[n++] = "--app-pid"; buf[n++] = apppid;
    if (ready) { buf[n++] = "--ready-file"; buf[n++] = "ready"; }
    buf[n++] = "--daemon-sock"; buf[n++] = "daemon.sock";
    buf[n++] = "--daemon-uid"; buf[n++] = appuid;
    buf[n++] = "--daemon-start-ms"; buf[n++] = (char *)start_ms;
    buf[n++] = "--spawn-daemon"; buf[n++] = (char *)self; buf[n++] = "hang"; buf[n++] = apppid;
    buf[n] = NULL;
    return buf;
}

static int dead(pid_t pid) {
    for (int i = 0; i < 400; ++i) {
        if (kill(pid, 0) < 0 && errno == ESRCH) return 1;
        usleep(5000);
    }
    return 0;
}

static void all_hung_dead(void) {
    FILE *f = fopen("hung.pid", "r");
    assert(f);
    int pid, count = 0;
    while (fscanf(f, "%d", &pid) == 1) { assert(dead(pid)); count++; }
    fclose(f);
    assert(count > 0);
    assert(!unlink("hung.pid"));
}

static void wait_listener(const char *path) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, path);
    for (int i = 0; i < 500; ++i) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(fd >= 0);
        int ok = !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
        close(fd);
        if (ok) return;
        usleep(10000);
    }
    fprintf(stderr, "no listener on %s\n", path);
    abort();
}

static void start_recovery_tests(void) {
    char appuid[32], apppid[32], *args[32];
    pid_t daemon_peer;
    unlink("daemon.ready");
    unlink("hung.pid");
    /* One stuck start: killed after --daemon-start-ms, respawned, then served. */
    touch("hang-once");
    double start = seconds();
    pid_t b = launch(hang_args(args, appuid, apppid, "400", 1));
    wait_path("daemon.ready");
    assert(seconds() - start > 0.35);
    {
        FILE *f = fopen("hung.pid", "r");
        int hung;
        assert(f && fscanf(f, "%d", &hung) == 1);
        fclose(f);
        assert(dead(hung));
        int direct = endpoint("daemon.sock", 0);
        struct ucred peer;
        socklen_t len = sizeof(peer);
        assert(!getsockopt(direct, SOL_SOCKET, SO_PEERCRED, &peer, &len));
        close(direct);
        assert(peer.pid != hung);
        daemon_peer = peer.pid;
    }
    daemon_pid = daemon_peer;
    exchange(20, 1024);
    stop_broker(b, SIGTERM);
    assert(dead(daemon_peer));
    assert(!unlink("hung.pid") && !unlink("daemon.ready"));
    puts("PASS stalled daemon start is killed after the start budget and respawned once");

    /* An asleep start (no CPU) is restarted long before a generous budget. */
    touch("hang-once");
    start = seconds();
    b = launch(hang_args(args, appuid, apppid, "20000", 1));
    wait_path("daemon.ready");
    double idle = seconds() - start;
    assert(idle > 1.9 && idle < 4.0);
    stop_broker(b, SIGTERM);
    all_hung_dead();
    assert(!unlink("daemon.ready"));
    printf("PASS idle daemon start restarted after %.2f s of a 20 s budget\n", idle);

    /* A start that keeps burning CPU is slow, not stuck: it gets the full budget. */
    touch("spin-once");
    start = seconds();
    b = launch(hang_args(args, appuid, apppid, "3500", 1));
    wait_path("daemon.ready");
    double busy = seconds() - start;
    assert(busy > 3.4);
    stop_broker(b, SIGTERM);
    all_hung_dead();
    assert(!unlink("daemon.ready"));
    printf("PASS busy daemon start keeps its %.2f s budget\n", busy);

    /* A start that stalls again stops the broker; launch.sh sees it exit. */
    touch("hang-always");
    start = seconds();
    b = launch(hang_args(args, appuid, apppid, "300", 1));
    int status;
    assert(waitpid(b, &status, 0) == b && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    assert(seconds() - start < 4);
    assert(access("app.sock", F_OK) && access("ready", F_OK));
    all_hung_dead();
    assert(!unlink("hang-always"));
    puts("PASS repeated stalled start: bounded broker exit, no daemon, socket or marker left");

    /* A broker killed outright leaves app.sock and ready; the next one replaces both. */
    int stale = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, "app.sock");
    assert(stale >= 0 && !bind(stale, (struct sockaddr *)&addr, sizeof(addr)));
    close(stale);
    touch("ready");
    b = launch(hang_args(args, appuid, apppid, "5000", 1));
    wait_path("daemon.ready");
    wait_listener("app.sock");
    {
        int direct = endpoint("daemon.sock", 0);
        struct ucred peer;
        socklen_t len = sizeof(peer);
        assert(!getsockopt(direct, SOL_SOCKET, SO_PEERCRED, &peer, &len));
        close(direct);
        daemon_pid = peer.pid;
    }
    exchange(21, 512);
    /* A live listener is never stolen by a second broker. */
    pid_t second = launch(hang_args(args, appuid, apppid, "5000", 0));
    assert(waitpid(second, &status, 0) == second && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    exchange(22, 512);
    stop_broker(b, SIGTERM);
    unlink("hung.pid");
    assert(!unlink("daemon.ready"));
    puts("PASS stale app socket and readiness marker replaced; a live listener is kept");

    /* The launcher is SIGKILLed: the broker follows it and stops its daemon. */
    pid_t keeper = fork();
    assert(keeper >= 0);
    if (!keeper) {
        assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
        int p[2];
        assert(!pipe(p));
        pid_t launcher = fork();
        assert(launcher >= 0);
        if (!launcher) {
            pid_t child = fork();
            assert(child >= 0);
            if (!child) {
                execv(broker, hang_args(args, appuid, apppid, "5000", 1));
                _exit(127);
            }
            assert(write(p[1], &child, sizeof(child)) == sizeof(child));
            for (;;) pause();
        }
        pid_t child;
        assert(read(p[0], &child, sizeof(child)) == sizeof(child));
        wait_path("daemon.ready");
        wait_listener("app.sock");
        assert(!kill(launcher, SIGKILL) && waitpid(launcher, NULL, 0) == launcher);
        int st;
        assert(waitpid(child, &st, 0) == child && WIFEXITED(st) && !WEXITSTATUS(st));
        assert(access("app.sock", F_OK) && access("ready", F_OK));
        _exit(0);
    }
    assert(waitpid(keeper, &status, 0) == keeper && WIFEXITED(status) && !WEXITSTATUS(status));
    all_hung_dead();
    assert(!unlink("daemon.ready"));
    puts("PASS broker exits with its launcher and reaps the daemon");
}

static int request(unsigned id, unsigned size, int extra) {
    int fd = endpoint("app.sock", 0);
    unsigned char *frame = make_frame(id, size, 0);
    write_all(fd, frame, 32 + size + extra);
    free(frame);
    assert(!shutdown(fd, SHUT_WR));
    return fd;
}

static void exchange(unsigned id, unsigned size) {
    int fd = request(id, size, 0);
    unsigned char *buf = malloc(8 + LIMIT + 1);
    unsigned char *out = make_frame(id, size, 1);
    assert(buf && receive(fd, buf, 8 + LIMIT + 1) == 40 + size);
    assert(!memcmp(buf, "TPI1", 4) && word(buf+4) == (unsigned)daemon_pid);
    assert(!memcmp(buf+8, out, 32+size));
    free(out);
    free(buf);
    close(fd);
}

static void *concurrent(void *arg) {
    exchange((unsigned)(uintptr_t)arg, MAX_BODY);
    return NULL;
}

/* On an aborted exchange the authenticated prelude alone is possible, but
 * the opposite endpoint must never get a usable TB81 prefix and EOF. */
static void no_frame(int fd, int allow_prelude) {
    unsigned char buf[16];
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf+total, sizeof(buf)-total);
        if (!n || (n < 0 && errno == ECONNRESET)) break;
        assert(n > 0);
        total += n;
        assert(total <= (allow_prelude ? 8u : 0u));
    }
    close(fd);
}

static void rejected(void) {
    int fd = endpoint("app.sock", 0);
    shutdown(fd, SHUT_WR);
    no_frame(fd, 0);
}

/* /proc/<pid>/status parser behind verified-relay-v1 (launch.sh's daemon checks). */
static void status_parser_tests(void) {
    const char *good = "Name:\tloader\nUmask:\t0077\nState:\tS (sleeping)\nPPid:\t4242\n"
        "Uid:\t282\t282\t282\t282\nGid:\t282\t282\t282\t282\nGroups:\t\nCapInh:\t0000000000000000\n"
        "CapEff:\t0000000000000000\nNoNewPrivs:\t1\nSeccomp:\t2\nSeccomp_filters:\t1\n";
    assert(daemon_status_ok(good, 282, 4242));
    assert(!daemon_status_ok(good, 283, 4242));
    assert(!daemon_status_ok(good, 282, 4243));
    static const char *const bad[][2] = {
        {"Uid:\t282\t282\t282\t282", "Uid:\t282\t0\t282\t282"},
        {"Gid:\t282\t282\t282\t282", "Gid:\t282\t282\t282\t3003"},
        {"Groups:\t\n", "Groups:\t3003 \n"},
        {"CapEff:\t0000000000000000", "CapEff:\t0000000000000400"},
        {"NoNewPrivs:\t1", "NoNewPrivs:\t0"},
        {"Seccomp:\t2\n", "Seccomp:\t0\n"},
        {"PPid:\t4242", "PPid:\t1"},
        {"Seccomp:\t2\n", "Sxccomp:\t2\n"}, /* a missing field fails too */
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        char text[1024];
        const char *at = strstr(good, bad[i][0]);
        assert(at);
        snprintf(text, sizeof(text), "%.*s%s%s", (int)(at - good), good, bad[i][1], at + strlen(bad[i][0]));
        assert(!daemon_status_ok(text, 282, 4242));
    }
    puts("PASS daemon jail status parser: exact uid/gid, no groups/caps, no_new_privs, seccomp, broker parent");
}

/* verified-relay-v1: with the jail check failing, a request never reaches the
 * daemon and gets no reply; with it passing, an early request is held until
 * the respawned daemon listens and then answered. */
static void verified_relay_tests(uid_t uid) {
    int vf = creat("verify-result", 0600);
    assert(vf >= 0 && write(vf, "fail", 4) == 4 && !close(vf));
    unlink("daemon.ready");
    unlink("daemon-got-bytes");
    pid_t b = start_broker(uid, uid, 0, 1);
    wait_path("daemon.ready");
    no_frame(request(30, 512, 0), 0);
    no_frame(request(31, 4096, 0), 0);
    assert(access("daemon-got-bytes", F_OK));
    vf = open("verify-result", O_WRONLY | O_TRUNC);
    assert(vf >= 0 && write(vf, "ok", 2) == 2 && !close(vf));
    int direct = endpoint("daemon.sock", 0);
    struct ucred peer;
    socklen_t len = sizeof(peer);
    assert(!getsockopt(direct, SOL_SOCKET, SO_PEERCRED, &peer, &len));
    close(direct);
    daemon_pid = peer.pid;
    exchange(32, 512);
    assert(!access("daemon-got-bytes", F_OK));
    /* Gate opened before the daemon listens: the request waits, then succeeds. */
    assert(!unlink("daemon.ready") && !unlink("daemon-got-bytes"));
    touch("delay-bind");
    pid_t old = daemon_pid;
    assert(!kill(old, SIGKILL));
    for (int i = 0; i < 500 && !(kill(old, 0) < 0 && errno == ESRCH); ++i) usleep(5000);
    double t0 = seconds();
    int fd = request(33, 512, 0);
    unsigned char *buf = malloc(8 + LIMIT + 1);
    assert(buf && receive(fd, buf, 8 + LIMIT + 1) == 40 + 512);
    daemon_pid = (pid_t)word(buf + 4);
    assert(daemon_pid != old && seconds() - t0 > 0.25);
    free(buf);
    close(fd);
    stop_broker(b, SIGTERM);
    assert(!unlink("verify-result"));
    unlink("daemon.ready");
    unlink("daemon-got-bytes");
    puts("PASS verified relay: failed jail check forwards nothing and replies nothing; an early request waits for the verified daemon");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "crash")) _exit(1);
    if (argc == 3 && !strcmp(argv[1], "mock")) mock(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "hang")) {
        /* A daemon that never publishes its listener, as on a stuck start. */
        FILE *pids = fopen("hung.pid", "a");
        assert(pids);
        fprintf(pids, "%d\n", getpid());
        fclose(pids);
        if (!unlink("spin-once")) for (volatile unsigned long spin = 0;; ++spin) {}
        if (!access("hang-always", F_OK) || !unlink("hang-once")) for (;;) pause();
        mock(atoi(argv[2]));
    }
    assert(argc == 2);
    alarm(90);
    setbuf(stdout, NULL);
    self = argv[0]; broker = argv[1]; /* absolute paths supplied by host-test.sh */
    uid_t uid = geteuid();
    char apppid[32];
    snprintf(apppid, sizeof(apppid), "%d", getpid());
    char *args[] = { (char *)self, "mock", apppid, NULL };
    daemon_pid = launch(args);
    wait_path("daemon.ready");
    pid_t b = start_broker(uid, uid, daemon_pid, 0);
    for (unsigned i = 0; i < 3; ++i) exchange(i+1, i ? 4096 : MAX_BODY);
    pthread_t t[8];
    for (unsigned i = 0; i < 8; ++i) assert(!pthread_create(t+i, NULL, concurrent, (void *)(uintptr_t)(i+10)));
    for (unsigned i = 0; i < 8; ++i) assert(!pthread_join(t[i], NULL));
    puts("PASS 3 sequential + 8 concurrent, 512 KiB, exact peer PIDs/frames and EOF both ways");
    no_frame(request(60, MAX_BODY, 1), 0);
    no_frame(request(OVERSIZE_REPLY, MAX_BODY, 0), 1);
    exchange(61, 128);
    puts("PASS one byte over budget rejected in both directions; next exchange succeeds");
    double start = seconds();
    int stalled = request(STALL, 128, 0);
    wait_path("stalled");
    exchange(71, 1024);
    assert(seconds() - start < 5);
    no_frame(stalled, 1);
    double elapsed = seconds() - start;
    assert(elapsed > 19 && elapsed < 25);
    exchange(72, 256);
    printf("PASS stalled partial reply %.3f s; other exchanges succeed during and after stall\n", elapsed);
    pid_t stranger = fork();
    assert(stranger >= 0);
    if (!stranger) { rejected(); _exit(0); }
    int status;
    assert(waitpid(stranger, &status, 0) == stranger && WIFEXITED(status) && !WEXITSTATUS(status));
    stop_broker(b, SIGTERM);
    b = start_broker(uid+1, uid, daemon_pid, 0); rejected(); stop_broker(b, SIGTERM);
    b = start_broker(uid, uid+1, daemon_pid, 0); rejected(); stop_broker(b, SIGTERM);
    b = start_broker(uid, uid, getpid(), 0); rejected(); stop_broker(b, SIGTERM);
    puts("PASS wrong UID and PID rejected, both socket roles");
    b = start_broker(uid, uid, daemon_pid, 0);
    assert(!rename("daemon.sock", "offline"));
    rejected();
    assert(!rename("offline", "daemon.sock"));
    exchange(73, 128);
    assert(!kill(daemon_pid, SIGTERM) && waitpid(daemon_pid, NULL, 0) == daemon_pid);
    rejected(); rejected();
    stop_broker(b, SIGINT);
    puts("PASS dead external daemon fails closed; SIGINT removes socket and readiness marker");
    assert(!unlink("daemon.sock") && !unlink("daemon.ready"));
    b = start_broker(uid, uid, 0, 1);
    wait_path("daemon.ready");
    int direct = endpoint("daemon.sock", 0);
    struct ucred peer;
    socklen_t len = sizeof(peer);
    assert(!getsockopt(direct, SOL_SOCKET, SO_PEERCRED, &peer, &len));
    close(direct);
    daemon_pid = peer.pid;
    exchange(10, 1236);
    /* Simulate Apple trustd idle-exit: kill the supervised daemon and verify
     * the broker seamlessly respawns it, pins the new PID, and serves requests. */
    pid_t old_daemon = daemon_pid;
    assert(!unlink("daemon.ready"));
    assert(!kill(old_daemon, SIGTERM));
    wait_path("daemon.ready");
    direct = endpoint("daemon.sock", 0);
    len = sizeof(peer);
    assert(!getsockopt(direct, SOL_SOCKET, SO_PEERCRED, &peer, &len));
    close(direct);
    assert(peer.pid != old_daemon);
    daemon_pid = peer.pid;
    exchange(11, 512);
    puts("PASS supervised daemon idle-exit triggers seamless respawn with new pinned PID");
    /* Simulate SIGTRAP crash while a request arrives before daemon.sock is recreated:
     * delay-bind makes the respawned daemon wait 300ms before binding daemon.sock so
     * connect_daemon must retry ENOENT until the respawned daemon is ready. */
    old_daemon = daemon_pid;
    assert(!unlink("daemon.ready"));
    {
        int marker = creat("delay-bind", 0600);
        assert(marker >= 0);
        close(marker);
    }
    assert(!kill(old_daemon, SIGTRAP));
    for (int i = 0; i < 500; ++i) {
        if (kill(old_daemon, 0) < 0 && errno == ESRCH) break;
        usleep(5000);
    }
    assert(kill(old_daemon, 0) < 0 && errno == ESRCH);
    {
        int fd = request(12, 512, 0);
        unsigned char *buf = malloc(8 + LIMIT + 1);
        unsigned char *out = make_frame(12, 512, 1);
        assert(buf && receive(fd, buf, 8 + LIMIT + 1) == 40 + 512);
        assert(!memcmp(buf, "TPI1", 4));
        pid_t new_pid = (pid_t)word(buf + 4);
        assert(new_pid > 1 && new_pid != old_daemon);
        assert(!memcmp(buf + 8, out, 32 + 512));
        free(out);
        free(buf);
        close(fd);
        daemon_pid = new_pid;
    }
    wait_path("daemon.ready");
    exchange(13, 256);
    puts("PASS SIGTRAP crash + in-flight respawn recovers daemon.sock without ENOENT");
    int unfinished = request(STOP_ACTIVE, 128, 0);
    wait_path("active");
    double stopping = seconds();
    stop_broker(b, SIGTERM);
    assert(seconds()-stopping < 3 && kill(daemon_pid, 0) == -1 && errno == ESRCH);
    no_frame(unfinished, 1);
    puts("PASS spawned daemon PID authenticated; SIGTERM reaps child and cancels active connection");
    /* Crash-loop negative control: rapidly failing daemon must stop the broker. */
    {
        char appuid[32], daemonuid[32];
        snprintf(appuid, sizeof(appuid), "%u", uid);
        snprintf(daemonuid, sizeof(daemonuid), "%u", uid);
        char *cargs[] = { (char *)broker, "--app-sock", "app.sock", "--app-uid", appuid, "--app-pid", apppid,
                          "--daemon-sock", "daemon.sock", "--daemon-uid", daemonuid,
                          "--spawn-daemon", (char *)self, "crash", NULL };
        pid_t cb = launch(cargs);
        double cs = seconds();
        int cstatus = 0;
        assert(waitpid(cb, &cstatus, 0) == cb && WIFEXITED(cstatus) && WEXITSTATUS(cstatus) == 1);
        assert(seconds() - cs < 5);
        puts("PASS crash-looping daemon triggers bounded broker exit");
    }
    status_parser_tests();
    verified_relay_tests(uid);
    start_recovery_tests();
    return 0;
}
