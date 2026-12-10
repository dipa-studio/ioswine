/* Host test for the opt-in network trace (libsystem_kernel/src/net_trace.c). */
#include "net_trace.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static char g_out[65536];
static size_t g_len;
static unsigned g_lines;
static uint64_t g_t = 1000;

static int capture(const char *b, size_t n) {
    assert(n > 0 && b[n - 1] == '\n');
    assert(memchr(b, '\n', n) == b + n - 1); /* one line per write */
    if (g_len + n < sizeof(g_out)) {
        memcpy(g_out + g_len, b, n);
        g_len += n;
        g_out[g_len] = 0;
    }
    g_lines++;
    return (int)n;
}
static uint64_t clock_ms(void) { return g_t; }
static void reset(void) { g_len = 0; g_out[0] = 0; g_lines = 0; }
static int has(const char *s) { return strstr(g_out, s) != NULL; }
static unsigned count(const char *s) {
    unsigned n = 0;
    for (const char *p = g_out; (p = strstr(p, s)); p++) n++;
    return n;
}

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n--- output ---\n%s\n", __FILE__, __LINE__, #x, g_out); } } while (0)

static void sockaddr4(uint8_t a[16], unsigned port, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
    memset(a, 0, 16);
    a[0] = 2; a[2] = (uint8_t)(port >> 8); a[3] = (uint8_t)port;
    a[4] = b0; a[5] = b1; a[6] = b2; a[7] = b3;
}

int main(void) {
    /* Off: nothing is recorded or written. */
    nt_host_init(0, capture, clock_ms);
    CHECK(!nt_on());
    reset();

    nt_host_init(1, capture, clock_ms);
    CHECK(nt_on());

    /* TCP: nonblocking connect, establishment via SO_ERROR, traffic, close. */
    uint8_t sa[16];
    sockaddr4(sa, 443, 151, 101, 1, 140);
    nt_socket(40, 2, 1 | 0x800, 0);
    CHECK(has("socket fd=40 tcp"));
    nt_connect(40, sa, 16, -115, 210);
    CHECK(has("connect fd=40 tcp dst=151.101.1.140:443 rc=EINPROGRESS us=210"));
    g_t += 35;
    nt_soerror(40, 0);
    CHECK(has("established fd=40 tcp dst=151.101.1.140:443 ms=35"));
    nt_io(40, 1, 517, 0, 0);
    nt_io(40, 0, -11, 0, 0);
    nt_wake(40, -1, 0, 0);
    g_t += 40;
    nt_io(40, 0, 4000, 0, 0);
    g_t += 2000;
    nt_io(40, 0, 1000, 0, 0); /* 2 s since the last report: one io line */
    CHECK(count(" io fd=40") == 1 && has("drx=5000 dtx=517"));
    nt_close(40);
    CHECK(has("close fd=40 tcp dst=151.101.1.140:443 rx=5000 tx=517"));
    CHECK(has("first_rx_ms=75") && has("eagain_r=1") && has("wake_r=1"));
    nt_close(40); /* already closed: silent */
    CHECK(count("close fd=40") == 1);

    /* Refused connection reported through SO_ERROR. */
    reset();
    nt_socket(41, 10, 1, 6);
    uint8_t sa6[28] = {10, 0, 0x01, 0xbb};
    sa6[8] = 0x2a; sa6[9] = 0x04; sa6[23] = 1;
    nt_connect(41, sa6, 28, -115, 5);
    CHECK(has("connect fd=41 tcp6 dst=[2a04:0:0:0:0:0:0:1]:443 rc=EINPROGRESS"));
    g_t += 3;
    nt_soerror(41, 111);
    CHECK(has("connect-fail fd=41") && has("err=ECONNREFUSED"));
    nt_close(41);
    CHECK(has("close fd=41") && has("err=ECONNREFUSED"));

    /* UDP (QUIC-like): sent, never answered -> one stall line, re-armed by a reply. */
    reset();
    nt_socket(42, 2, 2, 0);
    sockaddr4(sa, 443, 142, 250, 1, 1);
    nt_io(42, 1, 1200, sa, 16); /* unconnected sendto learns the peer */
    g_t += 4000;
    nt_tick();
    CHECK(!has("stall"));
    g_t += 1500;
    nt_tick();
    CHECK(has("stall fd=42 udp dst=142.250.1.1:443 waiting=reply") && has("tx=1200") && has("rx=0"));
    g_t += 1500;
    nt_tick();
    CHECK(count("stall fd=42") == 1);
    nt_io(42, 0, 30, 0, 0);
    nt_io(42, 1, 100, 0, 0);
    g_t += 6000;
    nt_tick();
    CHECK(count("stall fd=42") == 2);
    nt_close(42);

    /* A connect that never completes is a stall too. */
    reset();
    nt_socket(43, 2, 1, 0);
    nt_connect(43, sa, 16, -115, 1);
    g_t += 5001;
    nt_tick();
    CHECK(has("stall fd=43") && has("waiting=connect"));
    nt_close(43);
    CHECK(has("state=connecting"));

    /* Receive errors and EOF. */
    reset();
    nt_socket(44, 2, 1, 0);
    nt_connect(44, sa, 16, 0, 1);
    nt_io(44, 0, -104, 0, 0);
    CHECK(has("recv-error fd=44") && has("err=ECONNRESET"));
    nt_io(44, 0, 0, 0, 0);
    CHECK(has("eof fd=44"));
    nt_wake(44, -1, 1, 54);
    nt_close(44);

    /* Unix-domain sockets stay quiet unless they connect somewhere. */
    reset();
    nt_socket(45, 1, 1, 0);
    nt_io(45, 1, 10, 0, 0);
    nt_close(45);
    CHECK(g_lines == 0);
    nt_socket(46, 1, 1, 0);
    uint8_t un[20] = {1, 0, 0, 'm', 'D', 'N', 'S'};
    nt_connect(46, un, 7, 0, 1);
    CHECK(has("connect fd=46 unix path=@mDNS rc=0"));
    nt_close(46);

    /* DNS answers. */
    reset();
    uint8_t addrs[3][16] = {{93, 184, 216, 34}, {0x26, 0x06, 0x28, 0, 0x02, 0x20, 0, 1}};
    uint8_t alen[3] = {4, 16};
    nt_dns("mach", "gql.reddit.com", 0, 2, (const uint8_t (*)[16])addrs, alen, 0, 23);
    CHECK(has("dns via=mach name=gql.reddit.com type=any n=2 err=0 ms=23 addr=93.184.216.34,[2606:2800:220:1:0:0:0:0]"));
    nt_dns("uds", "nx.example", 28, 0, (const uint8_t (*)[16])addrs, alen, -65554, 5000);
    CHECK(has("dns via=uds name=nx.example type=AAAA n=0 err=-65554 ms=5000"));

    /* Rate limit: a burst of non-essential lines is capped and the drop counted. */
    reset();
    for (int i = 0; i < 1000; i++) {
        nt_socket(100 + (i % 50), 2, 1, 0);
    }
    CHECK(g_lines <= 400);
    g_t += 1000;
    nt_socket(200, 2, 1, 0);
    CHECK(has("dropped_before="));

    /* Stall lines carry the kernel's view: a connect the kernel completed but
     * the application never noticed, and a reply queued but never read. */
    reset();
    int lst = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in lo = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t lolen = sizeof(lo);
    assert(lst >= 0 && !bind(lst, (void *)&lo, lolen) && !listen(lst, 1) && !getsockname(lst, (void *)&lo, &lolen));
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(c >= 0);
    int rc = connect(c, (void *)&lo, lolen);
    assert(rc == 0 || errno == EINPROGRESS);
    nt_socket(c, 2, 1, 0);
    uint8_t la[16];
    memcpy(la, &lo, 16);
    nt_connect(c, la, 16, -115, 1);
    usleep(50000);
    g_t += 6000;
    nt_tick();
    CHECK(has("waiting=connect") && has("k_state=ESTABLISHED"));
    nt_close(c);
    close(c);
    close(lst);

    reset();
    int u = socket(AF_INET, SOCK_DGRAM, 0), peer = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ua = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, pa = ua;
    socklen_t ul = sizeof(ua), pl = sizeof(pa);
    assert(!bind(u, (void *)&ua, ul) && !getsockname(u, (void *)&ua, &ul));
    assert(!bind(peer, (void *)&pa, pl) && !getsockname(peer, (void *)&pa, &pl));
    nt_socket(u, 2, 2, 0);
    memcpy(la, &pa, 16);
    assert(sendto(u, "ping", 4, 0, (void *)&pa, pl) == 4);
    nt_io(u, 1, 4, la, 16);
    char buf[8];
    assert(recv(peer, buf, sizeof(buf), 0) == 4 && sendto(peer, "pong!", 5, 0, (void *)&ua, ul) == 5);
    usleep(20000);
    g_t += 6000;
    nt_tick();
    CHECK(has("waiting=reply") && has("k_inq=5"));
    nt_close(u);
    close(u);
    close(peer);

    /* Knote notes: only for traced inet sockets still waiting for data. */
    reset();
    nt_note(300, "kq-add", -13, 0x801);
    CHECK(g_lines == 0); /* not a traced socket */
    nt_socket(300, 2, 1, 0);
    nt_note(300, "kq-add", -13, 0x801);
    CHECK(has("note fd=300 what=kq-add a=-13 b=2049"));
    nt_io(300, 0, 10, 0, 0);
    reset();
    nt_note(300, "kq-add", -1, 0);
    CHECK(g_lines == 0);
    nt_close(300);

    /* Out-of-range descriptors are ignored. */
    nt_socket(-1, 2, 1, 0);
    nt_io(5000, 0, 10, 0, 0);
    nt_close(99999);

    printf("net_trace_test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
