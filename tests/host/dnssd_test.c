/* Run the production parser/resolver, wire messages and worker state. The
 * Mach adapter below captures sends; sockets, iflist/netlink and clocks are real. */
#define _GNU_SOURCE
#include <assert.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/un.h>
#include <unistd.h>
#include "dnssd.c"
#include "bsd_io.h"

static unsigned sends, destroyed, released;
static union message sent;
static int fail_send;
static int capture_send(mach_msg_header_t *h, uint32_t len) {
    return ipc_msg(h, MACH_SEND_MSG, len, 0, 0, 0, 0, 0, 0);
}
/* Daemon bootstrap is exercised against real Mach ports in dnssd_registration_test. */
const char *lsk_getenv(const char *name) { return getenv(name); }
int launchd_checkin_service(const char *name, mach_port_name_t *receive) {
    (void)name; (void)receive; abort();
}
int ipc_service_send(mach_msg_header_t *h, uint32_t len) { return capture_send(h, len); }
mach_port_t ipc_task_self(void) {
    return 1;
}
int ipc_port_has_receive_right(mach_port_name_t name) { return name == 77; }
int ipc_port_destroy(mach_port_t t, mach_port_name_t n) {
    assert(t && n);
    ++destroyed;
    return 0;
}
int ipc_port_deallocate(mach_port_t t, mach_port_name_t n) {
    assert(t && n);
    ++released;
    return 0;
}
int ipc_port_is_connection_for_service(mach_port_t t, mach_port_name_t c, mach_port_name_t l, uint64_t *p) {
    *p = 0;
    return !(t && (c == 101 || c == 102) && l == 77);
}
int ipc_port_get_attributes(mach_port_t t, mach_port_name_t n, int f, void *p, uint32_t *s) {
    (void)t;
    (void)n;
    (void)f;
    (void)p;
    (void)s;
    abort();
}
void ipc_msg_destroy(void *m) {
    (void)m;
}
int ipc_msg(void *m, uint64_t opt, uint32_t n, uint32_t size, mach_port_name_t port, uint32_t to,
            mach_port_name_t notify, void *scatter, uint32_t sn) {
    (void)size;
    (void)port;
    (void)to;
    (void)notify;
    (void)scatter;
    (void)sn;
    assert(opt & MACH_SEND_MSG);
    assert(n <= sizeof(sent));
    ++sends;
    memcpy(&sent, m, n);
    return fail_send;
}
static char dir[] = "build/dnssd-test-XXXXXX", hostpath[160], confpath[160], proxypath[160];
static struct dnssd_config config;
static int udp, tcp, unixfd;
static unsigned done;
static unsigned loop_queries;

static void text_file(const char *p, const char *s) {
    FILE *f = fopen(p, "w");
    assert(f && fputs(s, f) >= 0 && !fclose(f));
}
static void write_exact(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        assert(k > 0);
        p += k;
        n -= k;
    }
}
static void read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t k = read(fd, p, n);
        assert(k > 0);
        p += k;
        n -= k;
    }
}
static unsigned wire_name(uint8_t *p, const char *s) {
    unsigned n = 0;
    while (*s) {
        unsigned start = n++;
        while (*s && *s != '.')
            p[n++] = *s++;
        p[start] = n - 1 - start;
        if (*s)
            ++s;
    }
    p[n++] = 0;
    return n;
}
static size_t dns_fixture(uint8_t *p, size_t n, int stream) {
    assert(n >= 17 && p[4] == 0 && p[5] == 1);
    char name[256];
    size_t at = 12;
    assert(read_name(p, n, &at, name));
    unsigned type = be16(p + at);
    assert(type == 1 || type == 28);
    assert(n == at + 4);
    p[2] = 0x81;
    p[3] = 0x80;
    if (same(name, "timeout.test") || (same(name, "slow4.test") && type == 1) ||
        (same(name, "slow6.test") && type == 28))
        return 0;
    if ((same(name, "ipv6-only.test") && type == 1) || (same(name, "ipv4-only.test") && type == 28))
        return n; /* NOERROR/NODATA only for this family */
    if (same(name, "absent.test")) {
        p[3] |= 3;
        return n;
    }
    if (same(name, "failure.test")) {
        p[3] |= 2;
        return n;
    }
    if (same(name, "mismatch.test")) {
        p[13] = 'x';
        return n;
    }
    if (same(name, "tcp.test") && !stream) {
        p[2] |= 2;
        return n;
    }
    p[7] = 1;
    if (same(name, "cycle.test")) {
        p[n] = 0xc0;
        p[n + 1] = n;
        return n + 2;
    }
    p[n++] = 0xc0;
    p[n++] = 12;
    const char *alias = NULL;
    if (same(name, "alias.test")) alias = "chain.test";
    if (same(name, "chain.test")) alias = "answer.test";
    if (same(name, "loop1.test") || same(name, "loop2.test")) {
        __atomic_add_fetch(&loop_queries, 1, __ATOMIC_RELAXED);
        alias = same(name, "loop1.test") ? "loop2.test" : "loop1.test";
    }
    put16(p + n, alias ? 5 : type);
    put16(p + n + 2, 1);
    p[n + 7] = 30;
    if (alias) {
        unsigned l = wire_name(p + n + 10, alias);
        put16(p + n + 8, l);
        n += 10 + l;
        if (!same(name, "chain.test"))
            return n;
        p[7] = 2;
        n += wire_name(p + n, "answer.test");
        put16(p + n, type);
        put16(p + n + 2, 1);
    }
    unsigned len = type == 1 ? 4 : 16;
    put16(p + n + 8, len);
    n += 10;
    if (same(name, "short.test"))
        return n + len - 1;
    int family = type == 1 ? AF_INET : AF_INET6;
    assert(inet_pton(family, type == 1 ? "192.0.2.4" : "2001:db8::4", p + n) == 1);
    if (!strncmp(name, "feed", 4)) p[n + len - 1] = atoi(name + 4);
    return n + len;
}
static size_t proxy_row(uint8_t *p, int family, const char *ip, uint32_t scope, const char *canon) {
    unsigned len = family == AF_INET ? 16 : 28;
    uint32_t header[] = {htonl(1), 0, htonl(family), htonl(SOCK_STREAM), htonl(6), htonl(len)};
    memcpy(p, header, sizeof(header));
    uint8_t *sa = p + sizeof(header);
    memset(sa, 0, len);
    sa[0] = family;
    assert(inet_pton(family, ip, sa + (family == AF_INET ? 4 : 8)) == 1);
    if (family == AF_INET6) memcpy(sa + 24, &scope, 4);
    unsigned canon_len = canon ? strlen(canon) + 1 : 0;
    uint32_t wire_len = htonl(canon_len);
    memcpy(sa + len, &wire_len, 4);
    if (canon_len) memcpy(sa + len + 4, canon, canon_len);
    return sizeof(header) + len + 4 + canon_len;
}
static void proxy_fixture(int fd) {
    char cmd[320];
    unsigned n = 0;
    do {
        assert(n < sizeof(cmd));
        read_exact(fd, cmd + n, 1);
    } while (cmd[n++]);
    if (same(cmd, "getaddrinfo absent.test ^ 0 2 1 6 0")) {
        int32_t gai = 8;
        uint8_t b[12] = {'4', '0', '1', 0, 0, 0, 0, 4};
        memcpy(b + 8, &gai, 4);
        write_exact(fd, b, sizeof(b));
        return;
    }
    if (same(cmd, "getaddrinfo nodata6.test ^ 0 10 1 6 0") || same(cmd, "getaddrinfo again6.test ^ 0 10 1 6 0")) {
        int32_t gai = cmd[12] == 'n' ? 4 /* EAI_FAIL, as zeus netd for A-only names */ : 2 /* EAI_AGAIN */;
        uint8_t b[12] = {'4', '0', '1', 0, 0, 0, 0, 4};
        memcpy(b + 8, &gai, 4);
        write_exact(fd, b, sizeof(b));
        return;
    }
    if (same(cmd, "getaddrinfo failure.test ^ 0 0 1 6 0")) {
        const uint8_t short_error[] = {'4', '0', '1', 0, 0, 0, 0, 4, 8};
        write_exact(fd, short_error, sizeof(short_error));
        return;
    }
    write_exact(fd, "222", 4);
    uint8_t row[128];
    size_t nr = proxy_row(row, AF_INET6, "fe80::4", 7, "AnSwEr.TeSt.");
    if (same(cmd, "getaddrinfo alias.test ^ 0 2 1 6 0") || same(cmd, "getaddrinfo scoped-net.test ^ 0 2 1 6 101")) {
        nr = proxy_row(row, AF_INET, "192.0.2.4", 0, "answer.test");
        write_exact(fd, row, nr);
    } else if (same(cmd, "getaddrinfo alias.test ^ 0 10 1 6 0")) {
        write_exact(fd, row, nr);
    } else if (!strncmp(cmd, "getaddrinfo feed", 16)) {
        unsigned id;
        assert(sscanf(cmd, "getaddrinfo feed%u", &id) == 1 && id < 12);
        char expected[80], ip[40];
        snprintf(expected, sizeof(expected), "getaddrinfo feed%u.test ^ 0 0 1 6 0", id);
        assert(same(cmd, expected)); /* one AF_UNSPEC request per hostname */
        snprintf(ip, sizeof(ip), "2001:db8::%x", id);
        nr = proxy_row(row, AF_INET6, ip, 0, NULL);
        write_exact(fd, row, nr);
        snprintf(ip, sizeof(ip), "192.0.2.%u", id);
        nr = proxy_row(row, AF_INET, ip, 0, NULL);
        write_exact(fd, row, nr);
    } else if (same(cmd, "getaddrinfo scoped.test ^ 0 10 1 6 0")) {
        for (size_t i = 0; i < nr; i++) {
            write_exact(fd, row + i, 1);
            if (i % 7 == 0) usleep(100);
        }
    } else {
        assert(strstr(cmd, " ^ 0 0 1 6 0"));
        nr = proxy_row(row, AF_INET, "192.0.2.4", 0, NULL);
        write_exact(fd, row, nr); /* a malformed tail must discard this valid prefix */
        nr = proxy_row(row, AF_INET6, "2001:db8::4", 0, "answer.test");
        if (strstr(cmd, " bad-marker.test ")) { row[3] = 2; nr = 4; }
        else if (strstr(cmd, " bad-len.test ")) { row[23] = 16; nr = 24; }
        else if (strstr(cmd, " bad-family.test ")) { row[24] = AF_INET; nr = 52; }
        else if (strstr(cmd, " short-row.test ")) nr -= 3;
        else if (strstr(cmd, " bad-canon.test ")) row[nr - 1] = 'x';
        else assert(strstr(cmd, " answer.test ") || strstr(cmd, " missing-end.test "));
        write_exact(fd, row, nr);
        if (!strstr(cmd, " answer.test ")) return;
        /* More wire rows than the result limit, but only two distinct RRs. */
        for (unsigned i = 0; i < DNSSD_RECORDS; i++) write_exact(fd, row, nr);
    }
    uint32_t zero = 0;
    write_exact(fd, &zero, 4);
}
static void *server_thread(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
        struct pollfd pf[] = {{udp, POLLIN, 0}, {tcp, POLLIN, 0}, {unixfd, POLLIN, 0}};
        int ready = poll(pf, 3, 20);
        assert(ready >= 0);
        for (unsigned i = 0; i < 3; i++)
            if (pf[i].revents & POLLIN) {
                uint8_t packet[1024] = {0};
                if (!i) {
                    struct sockaddr_in peer;
                    socklen_t size = sizeof(peer);
                    int n = recvfrom(udp, packet, sizeof(packet), 0, (void *)&peer, &size);
                    assert(n > 0);
                    char query_name[DNSSD_NAMELEN];
                    size_t qpos = 12;
                    assert(read_name(packet, n, &qpos, query_name));
                    size_t out = dns_fixture(packet, n, 0);
                    if (out && same(query_name, "id.test")) {
                        packet[0] ^= 1;
                        uint8_t saved = packet[out - 1];
                        packet[out - 1] = 99;
                        assert(sendto(udp, packet, out, 0, (void *)&peer, size) == (ssize_t)out);
                        packet[0] ^= 1;
                        packet[out - 1] = saved;
                    }
                    if (out)
                        assert(sendto(udp, packet, out, 0, (void *)&peer, size) == (ssize_t)out);
                } else {
                    int fd = accept(pf[i].fd, 0, 0);
                    assert(fd >= 0);
                    if (i == 2)
                        proxy_fixture(fd);
                    else {
                        uint16_t size;
                        read_exact(fd, &size, 2);
                        unsigned n = ntohs(size);
                        assert(n <= sizeof(packet));
                        read_exact(fd, packet, n);
                        n = dns_fixture(packet, n, 1);
                        size = htons(n);
                        write_exact(fd, &size, 2);
                        write_exact(fd, packet, n);
                    }
                    close(fd);
                }
            }
    }
    return 0;
}
static pthread_t start_servers(void) {
    assert(mkdtemp(dir));
    snprintf(hostpath, sizeof(hostpath), "%s/hosts", dir);
    snprintf(confpath, sizeof(confpath), "%s/resolv.conf", dir);
    snprintf(proxypath, sizeof(proxypath), "%s/proxy", dir);
    text_file(hostpath, "192.0.2.33 host.test alias.host.test # fixture\n");
    text_file(confpath, "nameserver 127.0.0.1\n");
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    tcp = socket(AF_INET, SOCK_STREAM, 0);
    udp = socket(AF_INET, SOCK_DGRAM, 0);
    assert(tcp >= 0 && udp >= 0 && !bind(tcp, (void *)&sa, sizeof(sa)) && !listen(tcp, 8));
    socklen_t n = sizeof(sa);
    assert(!getsockname(tcp, (void *)&sa, &n));
    assert(!bind(udp, (void *)&sa, n));
    config = (struct dnssd_config){
        .hosts = hostpath, .resolv = confpath, .dns_port = ntohs(sa.sin_port), .timeout_ms = 500};
    unixfd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sun = {.sun_family = AF_UNIX};
    assert(strlen(proxypath) < sizeof(sun.sun_path));
    strcpy(sun.sun_path, proxypath);
    assert(unixfd >= 0 && !bind(unixfd, (void *)&sun, sizeof(sun)) && !listen(unixfd, 8));
    pthread_t t;
    assert(!pthread_create(&t, 0, server_thread, 0));
    return t;
}
static int resolve(const char *name, unsigned prot, const struct dnssd_config *cfg,
                   struct dnssd_answer *a) {
    struct dnssd_request r = {.protocols = prot};
    assert(strlen(name) < sizeof(r.name));
    strcpy(r.name, name);
    return dnssd_resolve(&r, cfg, 0, a);
}

/* Many concurrent A and AAAA lookups against a dnsproxyd that answers each
 * connection on its own thread after a random delay, in arbitrary order. Every
 * lookup must get its own name's address for its own family, promptly; a
 * mismatched or lost reply would show up as a wrong address or a timeout. */
static char stress_path[300];
static void *stress_conn(void *arg) {
    int fd = (int)(intptr_t)arg;
    char cmd[320];
    unsigned n = 0;
    do {
        assert(n < sizeof(cmd));
        read_exact(fd, cmd + n, 1);
    } while (cmd[n++]);
    unsigned id, fam;
    assert(sscanf(cmd, "getaddrinfo s%u.stress ^ 0 %u 1 6 0", &id, &fam) == 2);
    /* id 99: netd answering after its first 5 s retransmission. */
    usleep(id == 99 ? 5300000u : (unsigned)(rand() % 40000));
    write_exact(fd, "222", 4);
    uint8_t row[128];
    char ip[48];
    if (fam == AF_INET6 || fam == AF_UNSPEC) {
        snprintf(ip, sizeof(ip), "2001:db8::%x", id);
        size_t nr = proxy_row(row, AF_INET6, ip, 0, NULL);
        write_exact(fd, row, nr);
    }
    if (fam == AF_INET || fam == AF_UNSPEC) {
        snprintf(ip, sizeof(ip), "198.51.100.%u", id);
        size_t nr = proxy_row(row, AF_INET, ip, 0, NULL);
        write_exact(fd, row, nr);
    }
    uint32_t zero = 0;
    write_exact(fd, &zero, 4);
    close(fd);
    return NULL;
}
static int stress_listener;
static void *stress_server(void *unused) {
    (void)unused;
    for (;;) {
        int fd = accept(stress_listener, 0, 0);
        if (fd < 0) return NULL;
        pthread_t t;
        assert(!pthread_create(&t, NULL, stress_conn, (void *)(intptr_t)fd));
        pthread_detach(t);
    }
}
struct stress_job { unsigned id, prot; int rc; struct dnssd_answer a; };
static const struct dnssd_config *stress_cfg;
static void *stress_lookup(void *arg) {
    struct stress_job *j = arg;
    char name[40];
    snprintf(name, sizeof(name), "s%u.stress", j->id);
    j->rc = resolve(name, j->prot, stress_cfg, &j->a);
    return NULL;
}
static void concurrent_proxy_lookups(const struct dnssd_config *base) {
    snprintf(stress_path, sizeof(stress_path), "%s/stress", dir);
    stress_listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    strcpy(sa.sun_path, stress_path);
    assert(stress_listener >= 0 && !bind(stress_listener, (void *)&sa, sizeof(sa)) && !listen(stress_listener, 128));
    pthread_t server;
    assert(!pthread_create(&server, NULL, stress_server, NULL));
    struct dnssd_config cfg = *base;
    cfg.proxy = stress_path;
    cfg.timeout_ms = 3000;
    stress_cfg = &cfg;
    /* Default deadline (timeout_ms 0) on the Android proxy path. */
    struct dnssd_config slow_cfg = cfg;
    slow_cfg.timeout_ms = 0;
    struct stress_job slow = {.id = 99, .prot = 1};
    pthread_t slow_t;
    const struct dnssd_config *saved = stress_cfg;
    stress_cfg = &slow_cfg;
    assert(!pthread_create(&slow_t, NULL, stress_lookup, &slow));
    usleep(20000);
    stress_cfg = saved;
    enum { NAMES = 24 };
    static struct stress_job jobs[NAMES * 3];
    pthread_t t[NAMES * 3];
    int64_t start = now_ms();
    for (unsigned i = 0; i < NAMES * 3; i++) {
        jobs[i] = (struct stress_job){.id = i / 3 + 1, .prot = i % 3 + 1};
        assert(!pthread_create(&t[i], NULL, stress_lookup, &jobs[i]));
    }
    for (unsigned i = 0; i < NAMES * 3; i++) assert(!pthread_join(t[i], NULL));
    int64_t ms = now_ms() - start;
    for (unsigned i = 0; i < NAMES * 3; i++) {
        struct stress_job *j = &jobs[i];
        assert(!j->rc);
        unsigned v4 = 0, v6 = 0;
        for (unsigned r = 0; r < j->a.count; r++) {
            const struct dnssd_record *rec = &j->a.records[r];
            assert(!rec->error);
            if (rec->type == 1) {
                assert(rec->data[0] == 198 && rec->data[1] == 51 && rec->data[2] == 100 && rec->data[3] == j->id);
                v4++;
            } else {
                assert(rec->type == 28 && rec->data[0] == 0x20 && rec->data[1] == 0x01 && rec->data[15] == j->id);
                v6++;
            }
        }
        assert(v4 == ((j->prot & 1) ? 1u : 0u) && v6 == ((j->prot & 2) ? 1u : 0u));
    }
    printf("concurrent proxy lookups: %u in %lld ms\n", NAMES * 3, (long long)ms);
    assert(ms < 1500);
    assert(!pthread_join(slow_t, NULL));
    assert(!slow.rc && slow.a.count == 1 && !slow.a.records[0].error && slow.a.records[0].data[3] == 99);
    shutdown(stress_listener, SHUT_RDWR);
    close(stress_listener);
    pthread_join(server, NULL);
    unlink(stress_path);
}

static int parse_params(const char *name, uint64_t index, uint64_t flags, const char *extra,
                        struct dnssd_request *q) {
    uint8_t bytes[1024], uuid[16] = {1};
    xw_builder b;
    xw_builder_init(&b, bytes, sizeof(bytes));
    xw_dict_begin(&b);
    xw_dict_add_uint64(&b, "interface_index", index); /* name may follow scope */
    xw_dict_add_uint64(&b, "flags", flags);
    xw_dict_add_string(&b, "hostname", name);
    xw_dict_add_string(&b, "account_id", "fixture");
    xw_dict_add_uuid(&b, "delegate_id", uuid);
    xw_dict_add_array_begin(&b, "resolver_uuids"); xw_add_uuid(&b, uuid); xw_array_end(&b);
    xw_dict_add_dict_begin(&b, "fallback_config"); xw_dict_end(&b);
    xw_dict_add_data(&b, "validation_data", uuid, sizeof(uuid));
    xw_dict_add_bool(&b, "prohibit_encrypted_dns", 0);
    if (extra) xw_dict_add_bool(&b, extra, 1);
    xw_dict_end(&b);
    xw_reader rd; xw_value root;
    assert(!xw_reader_init(&rd, bytes, b.len, NULL, 0) && !xw_reader_root(&rd, &root));
    memset(q, 0, sizeof(*q));
    return request_fields(&root, q);
}

static void check_query_policy(void) {
    struct dnssd_request q;
    struct dnssd_answer a;
    unsigned lo = if_nametoindex("lo");
    assert(lo && !parse_params("tcp.test", lo, DNS_POLICY_FLAGS, NULL, &q));
    assert(!dnssd_resolve(&q, &config, NULL, &a) && a.count && a.records[0].protocol == 2);
    assert(!parse_params("answer.test", lo, 0, "use_cache_only", &q));
    assert(!dnssd_resolve(&q, &config, NULL, &a) && a.count && a.records[0].error == DNS_NO_RECORD);
    assert(!parse_params("localhost", UINT32_MAX, 0, NULL, &q));
    assert(!dnssd_resolve(&q, &config, NULL, &a) && a.count && !a.records[0].error);
    /* Local-only: hosts file only, a typed negative per family, no network. */
    assert(!parse_params("answer.test", UINT32_MAX, 0, NULL, &q));
    assert(!dnssd_resolve(&q, &config, NULL, &a) && a.count == 2 &&
           a.records[0].error == DNS_NO_RECORD && a.records[1].error == DNS_NO_RECORD);
    assert(parse_params("answer.test", INT32_MAX, 0, NULL, &q) == DNS_UNSUPPORTED);
    assert(parse_params("localhost", 0, 0x400 /* multicast */, NULL, &q) == DNS_UNSUPPORTED);
    assert(parse_params("localhost", 0, 0x200000 /* DNSSEC */, NULL, &q) == DNS_UNSUPPORTED);
    assert(parse_params("localhost", 0, 0, "need_encryption", &q) == DNS_UNSUPPORTED);
    assert(parse_params("localhost", 0, 0, "account_id", &q) == DNS_BAD_PARAM);
    assert(parse_params("localhost", 0, 0, "unexpected", &q) == DNS_UNSUPPORTED);

    uint8_t uds[23] = {0};
    wire32(uds + 1, DNS_POLICY_FLAGS);
    wire32(uds + 5, lo);
    memcpy(uds + 9, "localhost", 10);
    put16(uds + 19, 1); put16(uds + 21, 1);
    assert(!uds_query(uds, sizeof(uds), &q) && q.ifindex == lo);
    wire32(uds + 5, INT32_MAX);
    assert(uds_query(uds, sizeof(uds), &q) == DNS_UNSUPPORTED);
}
static void check_big_hosts(void) {
    /* Android ad-block hosts file: 200k lines must not eat the lookup deadline. */
    char big[300];
    snprintf(big, sizeof(big), "%s/hosts-big", dir);
    FILE *f = fopen(big, "w");
    assert(f);
    fputs("# ad block\n0.0.0.0 ads.example.test\n", f);
    for (int i = 0; i < 200000; i++) fprintf(f, "0.0.0.0 ad%d.tracker%d.test\n", i, i % 977);
    fputs("0.0.0.0 xexample.test example.test.evil # example.test\n", f);
    fputs("198.51.100.7 Example.TEST. www.example.test\n", f);
    fclose(f);
    struct dnssd_config c = config;
    c.hosts = big;
    struct dnssd_answer a;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int k = 0; k < 20; k++)
        assert(!resolve("example.test", 1, &c, &a) && a.count == 1 && a.records[0].data[0] == 198 &&
               a.records[0].data[3] == 7);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    assert(ms < 20 * 250.0);
    assert(!resolve("ad199999.tracker691.test", 1, &c, &a) && a.count == 1 && a.records[0].data[0] == 0);
    assert(!resolve("www.example.test", 1, &c, &a) && a.count == 1 && a.records[0].data[3] == 7);
    printf("dnssd: 200k-line hosts lookup %.2f ms avg\n", ms / 20);
    unlink(big);
}
static void check_results(void) {
    struct dnssd_answer a;
    uint8_t ip[16];
    assert(!resolve("localhost", 1, NULL, &a) && a.count >= 1 &&
           a.records[0].index == if_nametoindex("lo"));
    assert(!memcmp(a.records[0].data, (uint8_t[]){127, 0, 0, 1}, 4));
    assert(!resolve("alias.host.test", 1, &config, &a) && a.count == 1 && a.records[0].data[3] == 33);
    assert(!resolve("answer.test", 0, &config, &a) && a.count == 2 && a.records[0].type == 1 &&
           a.records[1].type == 28);
    inet_pton(AF_INET6, "2001:db8::4", ip);
    assert(!memcmp(a.records[1].data, ip, 16));
    assert(!resolve("alias.test", 1, &config, &a) && a.count == 1 &&
           same(a.records[0].owner, "answer.test"));
    assert(!resolve("chain.test", 2, &config, &a) && a.count == 1 && a.records[0].type == 28);
    assert(!resolve("alias.test", 0, &config, &a) && a.count == 2 &&
           same(a.records[0].owner, "answer.test") && same(a.records[1].owner, "answer.test"));
    assert(resolve("loop1.test", 1, &config, &a) == DNS_TRANSIENT && !a.count);
    assert(__atomic_load_n(&loop_queries, __ATOMIC_RELAXED) == 2);
    assert(!resolve("tcp.test", 1, &config, &a) && a.records[0].protocol == 2);
    assert(!resolve("id.test", 1, &config, &a) && a.count == 1 && a.records[0].data[3] == 4);
    assert(!resolve("absent.test", 0, &config, &a) && a.count == 2 && a.records[0].error == DNS_NO_RECORD &&
           a.records[1].error == DNS_NO_RECORD);
    assert(resolve("failure.test", 1, &config, &a) == DNS_TRANSIENT && !a.count);
    assert(resolve("cycle.test", 1, &config, &a) == DNS_TRANSIENT && !a.count);
    assert(resolve("mismatch.test", 1, &config, &a) == DNS_TRANSIENT && !a.count);
    assert(resolve("short.test", 1, &config, &a) == DNS_TRANSIENT && !a.count);
    struct dnssd_config c = config;
    c.timeout_ms = 90;
    assert(resolve("timeout.test", 1, &c, &a) == DNS_TIMEOUT && !a.count);
    c = config;
    c.proxy = proxypath;
    assert(!resolve("answer.test", 0, &c, &a) && a.count == 2 && !memcmp(a.records[1].data, ip, 16));
    assert(!resolve("scoped.test", 2, &c, &a) && a.count == 1 && a.records[0].index == 7 &&
           a.records[0].type == 28 && same(a.records[0].owner, "answer.test"));
    const char *bad[] = {"failure.test", "bad-marker.test", "bad-len.test", "bad-family.test",
                         "short-row.test", "bad-canon.test", "missing-end.test"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        assert(resolve(bad[i], 0, &c, &a) == DNS_TRANSIENT && !a.count);
    assert(!resolve("absent.test", 1, &c, &a) && a.count == 1 && a.records[0].error == DNS_NO_RECORD);
    assert(!resolve("nodata6.test", 2, &c, &a) && a.count == 1 && a.records[0].error == DNS_NO_RECORD);
    assert(resolve("again6.test", 2, &c, &a) == DNS_TRANSIENT);
    c.proxy = "/no/such/dnsproxyd";
    assert(resolve("answer.test", 0, &c, &a) == DNS_TRANSIENT && !a.count);
}
static void handshake(unsigned c, unsigned s) {
    struct {
        mach_msg_base_t b;
        mach_msg_port_descriptor_t ports[2];
    } w = {.b = {{.msgh_id = DNSSD_WOOT, .msgh_size = sizeof(w), .msgh_bits = MACH_MSGH_BITS_COMPLEX}, {2}},
           .ports = {{.name = c, .disposition = MACH_MSG_TYPE_PORT_RECEIVE},
                     {.name = s, .disposition = MACH_MSG_TYPE_PORT_SEND}}};
    accept_peer(&w.b.header);
}
static int issue(unsigned slot, uint64_t id, const char *name) {
    union message m;
    xw_builder b;
    xw_builder_init(&b, m.bytes + sizeof(m.h), sizeof(m) - sizeof(m.h));
    xw_dict_begin(&b);
    xw_dict_add_string(&b, "command", name ? "getaddrinfo" : "stop");
    xw_dict_add_uint64(&b, "id", id);
    if (name) {
        xw_dict_add_dict_begin(&b, "params");
        xw_dict_add_string(&b, "hostname", name);
        xw_dict_add_uint64(&b, "protocols", 0);
        xw_dict_add_uint64(&b, "flags", 0xc000d000);
        xw_dict_add_uint64(&b, "interface_index", 0);
        xw_dict_add_string(&b, "service_scheme", "_443._https");
        xw_dict_add_bool(&b, "use_failover", 1);
        xw_dict_add_int64(&b, "log_privacy_level", 0);
        xw_dict_end(&b);
    }
    xw_dict_end(&b);
    m.h = (mach_msg_header_t){.msgh_id = XW_MSGH_ID_XPC,
                              .msgh_size = sizeof(m.h) + b.len,
                              .msgh_bits = MACH_MSG_TYPE_PORT_SEND_ONCE,
                              .msgh_remote_port = 900 + slot};
    unsigned before = sends;
    command(slot, &m.h);
    assert(sends == before + 1);
    assert(sent.h.msgh_remote_port == 900 + slot && sent.h.msgh_id == XW_MSGH_ID_XPC_REPLY);
    xw_reader r;
    xw_value v;
    assert(!xw_reader_init(&r, sent.bytes + sizeof(m.h), sent.h.msgh_size - sizeof(m.h), 0, 0));
    assert(!xw_dict_find(&r, "error", &v) && v.type == XW_TYPE_INT64);
    return (int)v.i64;
}
static struct job *await_phase(unsigned slot, unsigned id, unsigned families, enum phase phase) {
    int64_t deadline = now_ms() + 1800;
    do {
        lock_jobs();
        struct job *match = NULL;
        for (unsigned i = 0; i < DNSSD_JOBS; i++) {
            struct job *j = service.jobs + i;
            if (j->peer_slot != slot || j->id != id) continue;
            unsigned found = 0;
            for (unsigned k = 0; k < 2; k++)
                if (j->lookups[k].phase == phase) found |= j->lookups[k].protocols;
            if ((found & families) == families) match = j;
        }
        unlock_jobs();
        if (match)
            return match;
        usleep(1000);
    } while (now_ms() < deadline);
    assert(!"worker phase timeout");
    return NULL;
}
static void verify_wire(struct job *j, unsigned dest, unsigned families, const char *fqdn,
                        unsigned negative, uint8_t address_byte) {
    assert(publish(j));
    assert(!publish(j));
    assert(sent.h.msgh_remote_port == dest && sent.h.msgh_id == XW_MSGH_ID_XPC);
    xw_reader r;
    xw_value v, item, arr;
    assert(!xw_reader_init(&r, sent.bytes + sizeof(sent.h), sent.h.msgh_size - sizeof(sent.h), 0, 0));
    assert(!xw_dict_find(&r, "id", &v) && v.type == XW_TYPE_UINT64 && v.u64 == j->id);
    uint32_t count;
    assert(!xw_dict_find(&r, "results", &arr) && !xw_array_len_v(&arr, &count));
    assert(count == (families == 3 ? 2u : 1u));
    unsigned seen = 0;
    for (unsigned i = 0; i < count; ++i) {
        assert(!xw_array_at_v(&arr, i, &item));
        assert(!xw_dict_find_v(&item, "flags", &v) && v.type == XW_TYPE_UINT64 &&
               v.u64 == (i + 1 < count ? 3u : 2u));
        assert(!xw_dict_find_v(&item, "rname", &v) && v.type == XW_TYPE_STRING &&
               same((const char *)v.ptr, fqdn));
        assert(!xw_dict_find_v(&item, "rtype", &v) && v.type == XW_TYPE_UINT64 && (v.u64 == 1 || v.u64 == 28));
        unsigned family = v.u64 == 1 ? 1 : 2;
        seen |= family;
        assert(!xw_dict_find_v(&item, "rdata", &v) && v.type == XW_TYPE_DATA &&
               v.len == ((negative & family) ? 0u : family == 2 ? 16u : 4u));
        if (negative & family)
            assert(!xw_dict_find_v(&item, "error", &v) && v.type == XW_TYPE_INT64 &&
                   v.i64 == DNS_NO_RECORD);
        else assert(v.ptr[v.len - 1] == address_byte);
    }
    assert(seen == families);
}
static void verify_error(int error) {
    xw_reader rd;
    xw_value v;
    assert(!xw_reader_init(&rd, sent.bytes + sizeof(sent.h), sent.h.msgh_size - sizeof(sent.h), 0, 0));
    assert(!xw_dict_find(&rd, "error", &v) && v.type == XW_TYPE_INT64 && v.i64 == error);
    assert(xw_dict_find(&rd, "results", &v));
}
static void concurrent_feeds(void) {
    /* Different feed and thumbnail hostnames on two peers with overlapping
     * request IDs. Queue all of them before consuming any event. */
    char name[32];
    for (unsigned i = 0; i < 12; i++) {
        snprintf(name, sizeof(name), "feed%u.test", i);
        assert(!issue(i % 2, 20 + i / 2, name));
    }
    for (unsigned i = 0; i < 12; i++) {
        snprintf(name, sizeof(name), "feed%u.test.", i);
        struct job *j = await_phase(i % 2, 20 + i / 2, 3, COMPLETE);
        verify_wire(j, 201 + i % 2, 3, name, 0, i);
        assert(!issue(i % 2, 20 + i / 2, NULL));
    }
}
static void completion_wakeup(void) {
    /* No polling timeout: a completion before FUTEX_WAIT returns EAGAIN;
     * a completion after it must wake us. The guard only bounds failures. */
    unsigned seq = __atomic_load_n(&service.pump_seq, __ATOMIC_ACQUIRE);
    assert(!issue(0, 61, "answer.test"));
    struct linux_time guard = {1, 0};
    long rc = io(futex, &service.pump_seq, 128, seq, &guard, 0, 0);
    assert(rc == 0 || rc == -11);
    assert(__atomic_load_n(&service.pump_seq, __ATOMIC_ACQUIRE) != seq);
    verify_wire(await_phase(0, 61, 3, COMPLETE), 201, 3, "answer.test.", 0, 4);
    assert(!issue(0, 61, NULL));
}
static void start_workers(pthread_t ts[WORKERS]) {
    service.halt = 0;
    for (unsigned i = 0; i < WORKERS; i++)
        assert(!pthread_create(ts + i, NULL, thread_entry, (void *)(uintptr_t)i));
}
static void stop_workers(pthread_t ts[WORKERS]) {
    disconnect_peer(1);
    disconnect_peer(0);
    lock_jobs();
    service.halt = 1;
    wake_workers();
    unlock_jobs();
    for (unsigned i = 0; i < WORKERS; i++) pthread_join(ts[i], NULL);
    for (unsigned i = 0; i < DNSSD_JOBS; i++) assert(job_free(service.jobs + i));
}
static void engine(void) {
    service.send = capture_send;
    service.config = &config;
    service.listener = 77;
    handshake(101, 201);
    handshake(102, 202);
    assert(service.peers[0].send == 201 && service.peers[1].send == 202);
    unsigned seq = service.pump_seq;
    dnssd_machport_notify(77);   /* listener */
    dnssd_machport_notify(102);  /* peer's receive port */
    dnssd_machport_notify(202);  /* unrelated to pump receives */
    assert(service.pump_seq == seq + 2);
    fail_send = 1;
    assert(!issue(0, 7, "answer.test"));
    fail_send = 0;
    assert(!issue(0, 7, "timeout.test"));
    assert(issue(0, 7, "timeout.test") == DNS_DUPLICATE);
    assert(!issue(1, 7, "answer.test"));
    assert(!issue(1, 8, "absent.test"));
    pthread_t ts[WORKERS];
    start_workers(ts);
    await_phase(0, 7, 3, RUNNING);
    assert(!issue(0, 7, NULL));
    assert(issue(0, 7, NULL) == DNS_BAD_REF);
    struct job *j = await_phase(1, 7, 3, COMPLETE);
    /* A transient send failure on this shared endpoint must retain both
     * this result and the independent pending request 8 on the same peer. */
    fail_send = MACH_SEND_NO_BUFFER;
    assert(!publish(j));
    fail_send = MACH_SEND_TIMED_OUT;
    assert(!publish(j));
    fail_send = 0;
    verify_wire(j, 202, 3, "answer.test.", 0, 4);
    j = await_phase(1, 8, 3, COMPLETE);
    verify_wire(j, 202, 3, "absent.test.", 3, 0);
    j->submitted -= 60000;
    assert(!publish(j) && !job_free(j));
    j->request.flags |= 0x10000u; /* kDNSServiceFlagsTimeout */
    assert(publish(j) && job_free(j));
    verify_error(DNS_TIMEOUT);
    assert(!issue(0, 10, "ipv4-only.test"));
    verify_wire(await_phase(0, 10, 3, COMPLETE), 201, 3, "ipv4-only.test.", 2, 4);
    assert(!issue(0, 11, "ipv6-only.test"));
    verify_wire(await_phase(0, 11, 3, COMPLETE), 201, 3, "ipv6-only.test.", 1, 4);
    concurrent_feeds();
    completion_wakeup();
    /* The other family must still be in flight when the useful event arrives.
     * A pending family is not a MoreComing promise. Exercise both orderings. */
    for (unsigned fast = 1; fast <= 2; fast++) {
        const char *host = fast == 1 ? "slow6.test" : "slow4.test";
        unsigned id = 40 + fast;
        assert(!issue(0, id, host));
        j = await_phase(0, id, fast, COMPLETE);
        await_phase(0, id, 3 ^ fast, RUNNING);
        char name[32];
        snprintf(name, sizeof(name), "%s.", host);
        verify_wire(j, 201, fast, name, 0, 4);
        if (fast == 1) {
            /* The eventual AAAA timeout must not revoke the A address. */
            await_phase(0, id, 2, COMPLETE);
            assert(!publish(j));
        }
        assert(!issue(0, id, NULL));
        await_phase(0, id, 3, FREE);
        assert(!publish(j));
    }
    assert(!issue(0, 32, "failure.test"));
    assert(publish(await_phase(0, 32, 3, COMPLETE)));
    verify_error(DNS_TRANSIENT);
    assert(!issue(0, 33, "timeout.test"));
    assert(publish(await_phase(0, 33, 3, COMPLETE)));
    verify_error(DNS_TIMEOUT);
    assert(!issue(1, 9, "timeout.test"));
    await_phase(1, 9, 3, RUNNING);
    stop_workers(ts);
    assert(released == 2 && destroyed == 2);
    struct dnssd_config android = config;
    android.proxy = proxypath;
    service.config = &android;
    handshake(101, 201);
    handshake(102, 202);
    start_workers(ts);
    concurrent_feeds();
    stop_workers(ts);
    service.config = NULL;
    assert(released == 4 && destroyed == 4);
}
static unsigned fdcount(void) {
    DIR *d = opendir("/proc/self/fd");
    assert(d);
    unsigned n = 0;
    while (readdir(d))
        ++n;
    closedir(d);
    return n;
}
/* Reproduce the pinned client's two-stream exchange, including the final
 * byte sent via SCM_RIGHTS and libinfo's wait-then-recheck under its mutex. */
static void send_legacy_query(int client, const char *name, unsigned type, const char context[8]) {
    uint8_t h[28] = {0}, body[512] = {0}, status[4];
    wire32(body + 1, 0x15000);
    strcpy((char *)body + 9, name);
    size_t n = 10 + strlen(name);
    put16(body + n, type);
    put16(body + n + 2, 1);
    n += 4;
    const uint8_t allow_failover[] = {0,3,0,4,0,0,0,0, 0,4,0,4,0,0,0,1, 0,6,0,4,0,0,0,0};
    memcpy(body + n, allow_failover, sizeof(allow_failover));
    n += sizeof(allow_failover);
    wire32(h, 1); wire32(h + 4, n); wire32(h + 8, 2); wire32(h + 12, 8);
    memcpy(h + 16, context, 8);
    write_exact(client, h, sizeof(h));
    write_exact(client, body, n - 1);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    union { struct cmsghdr align; uint8_t bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct iovec vec = {body + n - 1, 1};
    struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1, .msg_control = control.bytes, .msg_controllen = sizeof(control)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_len = CMSG_LEN(sizeof(int)); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), pair + 1, sizeof(int));
    assert(sendmsg(client, &m, 0) == 1);
    close(pair[1]);
    read_exact(pair[0], status, 4);
    assert(be32(status) == 0);
    assert(!close(pair[0]));
}

/* Reads one complete answer (all MoreComing records) for any of `n`
 * outstanding requests and returns its index in *which. Requests sharing a
 * connection are resolved concurrently, so their answers may arrive in
 * either order; records of one answer are never interleaved. */
static unsigned read_legacy_any(int client, int kq, const char *const context[], const unsigned type[], unsigned n_ctx,
                                int expected_error, unsigned *which) {
    uint8_t h[28], body[512];
    struct dnssd_kevent event;
    const int64_t timeout[2] = {5, 0};
    unsigned records = 0, w = n_ctx;
    do {
        assert(dnssd_uds_kevent(kq, NULL, &event, timeout) == 1 && event.filter == -1 && event.ident == (unsigned)client);
        read_exact(client, h, sizeof(h));
        assert(be32(h) == 1 && be32(h + 12) == 68);
        if (w == n_ctx)
            for (w = 0; w < n_ctx && memcmp(h + 16, context[w], 8); w++) {}
        assert(w < n_ctx && !memcmp(h + 16, context[w], 8));
        size_t n = be32(h + 4);
        assert(n <= sizeof(body)); read_exact(client, body, n);
        assert((int32_t)be32(body + 8) == expected_error);
        const uint8_t *rr = body + 13 + strlen((char *)body + 12);
        assert(be16(rr) == type[w] && be16(rr + 2) == 1 && be16(rr + 4) == (expected_error ? 0u : type[w] == 1 ? 4u : 16u));
        assert(rr + 10 + be16(rr + 4) == body + n);
        records++;
    } while (be32(body) & 1);
    if (which) *which = w;
    return records;
}
static unsigned read_legacy_answer(int client, int kq, const char context[8], unsigned type, int expected_error) {
    const char *const c[1] = {context};
    return read_legacy_any(client, kq, c, &type, 1, expected_error, NULL);
}

/* A local hosts-file hit on another libinfo client needs neither a DNS worker
 * nor the silent IPv6 server. It should complete while that AAAA is pending. */
static int legacy_progress(int slow, const uint8_t *addr, socklen_t size) {
    int fast = socket(AF_UNIX, SOCK_STREAM, 0), kq = epoll_create1(EPOLL_CLOEXEC);
    assert(fast >= 0 && kq >= 0 && !connect(fast, (const void *)addr, size));
    uint8_t h[28] = {0}, status[4];
    wire32(h, 1); wire32(h + 12, 1);
    write_exact(fast, h, sizeof(h));
    read_exact(fast, status, sizeof(status));
    assert(!be32(status));
    struct dnssd_kevent add = {.ident = (unsigned)fast, .filter = -1, .flags = 1};
    assert(!dnssd_uds_kevent(kq, &add, NULL, NULL));

    send_legacy_query(fast, "host.test", 1, "baseline");
    assert(read_legacy_answer(fast, kq, "baseline", 1, 0) == 1);
    send_legacy_query(slow, "slow6.test", 28, "slowAAAA"); /* ACK before upstream lookup */
    int64_t start = now_ms();
    send_legacy_query(fast, "host.test", 1, "localhit");
    int64_t ack_ms = now_ms() - start;
    assert(read_legacy_answer(fast, kq, "localhit", 1, 0) == 1);
    struct pollfd slow_reply = {.fd = slow, .events = POLLIN};
    int ready = poll(&slow_reply, 1, 0);
    assert(ready >= 0);
    printf("UDS local A: ACK %lld ms; silent AAAA already completed=%d\n", (long long)ack_ms, ready);
    close(fast); close(kq);
    return !ready;
}

static int legacy_connection(const struct dnssd_config *cfg, int probe_progress) {
    int progress = 1;
    unsigned initial_fds = fdcount();
    uint8_t guest[106] = {106, 1}, addr[128] = {0};
    strcpy((char *)guest + 2, "/var/run/mDNSResponder");
    unsigned len = darwin_to_linux_sockaddr(guest, sizeof(guest), addr, sizeof(addr));
    assert(dnssd_uds_redirect(addr, len) == len && addr[2] == '/');
    service.config = cfg;
    assert(!uds_start() && dnssd_uds_active());
    size_t end = 2 + strlen((char *)guest + 2);
    addr[end] = '2'; /* A longer pathname must still go to the original destination. */
    assert(dnssd_uds_redirect(addr, len) == len && addr[2] == '/');
    addr[end] = 0;
    long size = dnssd_uds_redirect(addr, len);
    assert(size > 3 && size <= (long)sizeof(struct sockaddr_un) && !addr[2]);
    uint8_t short_addr[128];
    darwin_to_linux_sockaddr(guest, end, short_addr, sizeof(short_addr));
    assert(dnssd_uds_redirect(short_addr, end) == size && !memcmp(short_addr, addr, size));
    int client = socket(AF_UNIX, SOCK_STREAM, 0), kq = epoll_create1(EPOLL_CLOEXEC);
    assert(client >= 0 && kq >= 0 && !connect(client, (void *)addr, size));
    uint8_t h[28] = {0}, status[4];
    wire32(h, 1); wire32(h + 12, 1);
    write_exact(client, h, sizeof(h));
    read_exact(client, status, 4); assert(!be32(status));
    struct dnssd_kevent add = {.ident = (unsigned)client, .filter = -1, .flags = 1};
    struct dnssd_kevent trigger = {.ident = 1, .filter = -10, .fflags = 0x01000000}, event;
    const int64_t zero[2] = {0};
    assert(!dnssd_uds_kevent(kq, &add, NULL, NULL));
    assert(!dnssd_uds_kevent(kq, &trigger, NULL, NULL));
    assert(dnssd_uds_kevent(kq, NULL, &event, zero) == 1 && event.filter == -10 && event.ident == 1);
    assert(!dnssd_uds_kevent(kq, NULL, &event, zero));
    if (probe_progress) {
        progress = legacy_progress(client, addr, size);
        assert(read_legacy_answer(client, kq, "slowAAAA", 28, DNS_TIMEOUT) == 1);
    } else if (!cfg) {
        send_legacy_query(client, "www.speedtest.net", 1, "external");
        printf("system DNS www.speedtest.net: %u A records via shared UDS\n",
               read_legacy_answer(client, kq, "external", 1, 0));
    } else {
        /* Both requests are outstanding on one shared fd before reading either reply. */
        send_legacy_query(client, "alias.test", 1, "contextA");
        send_legacy_query(client, "alias.test", 28, "context6");
        const char *const both[2] = {"contextA", "context6"};
        const unsigned types[2] = {1, 28};
        unsigned first;
        read_legacy_any(client, kq, both, types, 2, 0, &first);
        read_legacy_answer(client, kq, both[!first], types[!first], 0);
        send_legacy_query(client, "absent.test", 1, "negative");
        read_legacy_answer(client, kq, "negative", 1, DNS_NO_RECORD);
    }
    wire32(h + 12, 63);
    write_exact(client, h, sizeof(h));
    assert(!shutdown(uds_listener, SHUT_RDWR));
    for (unsigned i = 0; i < 2000 && __atomic_load_n(&service.tids[WORKERS + 1], __ATOMIC_ACQUIRE); i++) usleep(1000);
    assert(!dnssd_uds_active() && uds_wakeup == -1);
    close(kq); close(client);
    client = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(client >= 0 && connect(client, (void *)addr, size) == -1 && errno == ECONNREFUSED);
    close(client);
    /* A lookup worker closes its dup of the peer fd after its last write.
     * The baseline may include a transient fd of an earlier phase's
     * resolver worker that has closed since: only growth is a leak. */
    for (unsigned i = 0; i < 2000 && fdcount() > initial_fds; i++) usleep(1000);
    assert(fdcount() <= initial_fds);
    service.config = NULL;
    return progress;
}

int main(int argc, char **argv) {
    int scoped = argc == 2 && !strcmp(argv[1], "--scoped-netid");
    if (argc == 2 && !strcmp(argv[1], "--external")) {
        struct dnssd_answer a;
        int r = resolve("example.com", 0, NULL, &a);
        unsigned ipv4 = 0, ipv6 = 0;
        for (unsigned i = 0; i < a.count; i++)
            if (!a.records[i].error) {
                if (a.records[i].type == 1)
                    ++ipv4;
                else if (a.records[i].type == 28)
                    ++ipv6;
            }
        printf("system resolver example.com: status=%d A=%u AAAA=%u\n", r, ipv4, ipv6);
        return r || !(ipv4 && ipv6);
    }
    int external = argc == 2 && !strcmp(argv[1], "--external-uds");
    int probe_progress = argc == 2 && !strcmp(argv[1], "--uds-progress");
    assert(argc == 1 || external || scoped || probe_progress);
    alarm(25);
    unsigned initial = fdcount();
    pthread_t s = start_servers();
    if (scoped) {
        /* Runner supplies a private netns with Android's explicit-network
         * fwmark rule for lo. Fixture accepts only netId 101 for this name. */
        struct dnssd_config proxy = config;
        proxy.proxy = proxypath;
        struct dnssd_request q = {.name = "scoped-net.test", .protocols = 1, .ifindex = if_nametoindex("lo")};
        struct dnssd_answer a;
        assert(q.ifindex && !dnssd_resolve(&q, &proxy, NULL, &a) && a.count == 1 && !a.records[0].error);
    }
    int passed = 1;
    if (probe_progress) {
        config.timeout_ms = 1500;
        passed = legacy_connection(&config, 1);
    } else {
        check_query_policy();
        legacy_connection(external ? NULL : &config, 0);
        struct dnssd_config android = config;
        android.proxy = proxypath;
        legacy_connection(&android, 0);
        check_results();
        concurrent_proxy_lookups(&config);
        check_big_hosts();
        engine();
        /* Regression: a silent AAAA on one libinfo client must not hold
         * another client's hosts-file hit behind its upstream deadline. */
        config.timeout_ms = 1500;
        assert(legacy_connection(&config, 1));
    }
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    pthread_join(s, NULL);
    close(unixfd);
    close(udp);
    close(tcp);
    unlink(proxypath);
    unlink(confpath);
    unlink(hostpath);
    assert(!rmdir(dir));
    assert(fdcount() == initial);
    if (probe_progress) return !passed;
    puts(
        "PASS: concurrent multi-host A/AAAA, single-family progress, CNAME chains/loops, NXDOMAIN, SERVFAIL, "
        "timeout/cancel, dnsproxyd framing, MoreComing, ACK/event, peer lifetime and fd cleanup");
}
