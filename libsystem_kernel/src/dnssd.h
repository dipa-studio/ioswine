#pragma once
#include "ipc.h"
#include "xpcwire.h"

/* One address service per process. The caller owns a bootstrap-registered
 * plain receive right and transfers its use to a single serial Mach pump.
 * DNS I/O runs outside IPC locks in a fixed-size worker pool. */
typedef int (*dnssd_send_fn)(mach_msg_header_t *, uint32_t);
int dnssd_start(mach_port_name_t listener, dnssd_send_fn send);

#define DNSSD_SERVICE_NAME "com.apple.dnssd.service"
int dnssd_init(void);

/* Classic (non-QoS) kevent ABI used by libinfo's shared DNS socket. */
struct dnssd_kevent { uint64_t ident; int16_t filter; uint16_t flags; uint32_t fflags; int64_t data; uint64_t udata; };
int dnssd_uds_active(void);
/* Rewrite a copied Linux sockaddr only for the guest mDNSResponder endpoint. */
long dnssd_uds_redirect(uint8_t addr[128], unsigned len);
int dnssd_uds_kevent(int kq, const struct dnssd_kevent *change, struct dnssd_kevent *event,
                     const int64_t timeout[2]);
int dnssd_uds_kevent_ex(int kq, const struct dnssd_kevent *change, struct dnssd_kevent *event,
                        const int64_t timeout[2], int *claimed);

#define DNSSD_WOOT 0x77303074u
#define DNSSD_PEERS 16
#define DNSSD_JOBS 32
#define DNSSD_RECORDS 32
#define DNSSD_NAMELEN 254
enum {
    DNS_BAD_PARAM = -65540,
    DNS_BAD_REF = -65541,
    DNS_UNSUPPORTED = -65544,
    DNS_DUPLICATE = -65547,
    DNS_NO_RECORD = -65554,
    DNS_TRANSIENT = -65562,
    DNS_TIMEOUT = -65568,
    DNS_DENIED = -65570,
    DNS_NO_MEMORY = -65539
};

struct dnssd_request {
    char name[DNSSD_NAMELEN]; /* Lower-case, no final dot. */
    unsigned protocols;
    uint32_t ifindex, flags;
    int cache_only, prohibit_encrypted;
};
struct dnssd_record {
    char owner[DNSSD_NAMELEN];
    uint32_t index, ttl, protocol;
    uint8_t type, data[16];
    int error;
};
struct dnssd_answer {
    unsigned count;
    struct dnssd_record records[DNSSD_RECORDS];
};

/* NULL selects the platform defaults. The test fixture supplies paths to its
 * own resolver configuration/listener; there is no guest environment override. */
struct dnssd_config {
    const char *hosts, *resolv, *proxy;
    unsigned dns_port, timeout_ms;
};
int dnssd_resolve(const struct dnssd_request *, const struct dnssd_config *, const unsigned *cancelled,
                  struct dnssd_answer *);
