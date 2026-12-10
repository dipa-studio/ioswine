#include "svchost.h"
#include "launchd.h"

static int netprobe_result_active;
static int equal(const char *a, const char *b) {
    if (!a) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

const char *netprobe_result_listener_name(void) {
    return netprobe_result_active ? "com.apple.dnssd.service" : LAUNCHD_TEST_LISTENER;
}

int netprobe_result_init(void) {
    int r = svchost_init();
    const char *mode = lsk_getenv("IOSWINE_DNSSD_RESULT");
    if (r || (!equal(mode,"address") && !equal(mode,"short")) || netprobe_result_active) return r;
    if (svchost_lookup_port("com.apple.dnssd.service")) return r;
    r = service_register("org.ioswine.test.dnssd-result-marker",svchost_ping_handler);
    if (!r) netprobe_result_active = 1;
    return r;
}
