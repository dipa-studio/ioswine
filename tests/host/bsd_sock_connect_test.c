/* All four exported connect aliases must reach the same DNS redirect. */
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef int connect_fn(int, const void *, unsigned);
extern connect_fn public_connect __asm__("_connect");
extern connect_fn private_connect __asm__("___connect");
extern connect_fn public_nocancel __asm__("_connect$NOCANCEL");
extern connect_fn private_nocancel __asm__("___connect_nocancel");

static int listener;
void set_errno(int e) { errno = e; }
int linux_to_darwin_errno(long r) { return r < 0 ? (int)-r : 0; }

long dnssd_uds_redirect(uint8_t addr[128], unsigned len) {
    assert(addr[0] == AF_UNIX && addr[1] == 0);
    assert(len == 2 + sizeof("/var/run/mDNSResponder"));
    assert(!strcmp((char *)addr + 2, "/var/run/mDNSResponder"));
    socklen_t capacity = 128;
    assert(getsockname(listener, (struct sockaddr *)addr, &capacity) == 0);
    return capacity;
}

int main(void) {
    connect_fn *const aliases[] = {public_connect, private_connect, public_nocancel, private_nocancel};
    const struct { uint8_t len, family; char path[sizeof("/var/run/mDNSResponder")]; }
        addr = {sizeof(addr), AF_UNIX, "/var/run/mDNSResponder"};
    struct sockaddr_un local = {.sun_family = AF_UNIX};
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0 && !bind(listener, (void *)&local, offsetof(struct sockaddr_un, sun_path)));
    assert(!listen(listener, 1));
    for (unsigned i = 0; i < sizeof(aliases) / sizeof(*aliases); i++) {
        int client = socket(AF_UNIX, SOCK_STREAM, 0);
        assert(client >= 0 && !aliases[i](client, &addr, sizeof(addr)));
        int peer = accept(listener, NULL, NULL);
        assert(peer >= 0);
        close(peer);
        close(client);
    }
    close(listener);
    return 0;
}
