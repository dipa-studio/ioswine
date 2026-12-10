/* Private, one-shot named NSURLSession diagnostic. The listener is an actual
 * libxpc peer, not a svchost reply pretending to be an address update. */
#import "../FixtureAPI.h"
#include "result_state.h"
#include "result_xpc.h"

#define LOG(fmt, ...) do { printf("[dnssd-result] " fmt "\n", ##__VA_ARGS__); fflush(NULL); } while (0)
extern dispatch_queue_t dispatch_queue_create(const char *, void *);
extern void dispatch_after_f(uint64_t, dispatch_queue_t, void *, void (*)(void *));
extern int usleep(unsigned int);
extern uint32_t bootstrap_port, mach_task_self_;
extern int bootstrap_look_up(uint32_t, const char *, uint32_t *);
extern int mach_port_deallocate(uint32_t, uint32_t);

static struct query query;
static xobj listener, peer;
static dispatch_queue_t queue;
static dispatch_semaphore_t done;
static unsigned ifindex;
static uint32_t address;
static int short_record, result;
static int event_submitted; /* Serial peer queue; survives stop and expiry. */
static char port_scheme[24];

static int eq(const char *s, const char *label) { return s && !strcmp(s, label); }
static int has_type(xobj d, const char *key, void *type) {
    xobj v = xpc_dictionary_get_value(d, key);
    return v && xpc_get_type(v) == type;
}

/* Reject all other names, extra policy, bindings, encryption demands and
 * delegation. A fresh interface address alone cannot establish any of them. */
static const char *fixture_params_rejection(xobj p) {
    if (!p || xpc_get_type(p) != &_xpc_type_dictionary) return "params-type";
    if (xpc_dictionary_get_count(p) != 7) return "params-count";
    if (!has_type(p, "hostname", &_xpc_type_string) || !eq(xpc_dictionary_get_string(p,"hostname"),"localhost")) return "hostname";
    if (!has_type(p, "flags", &_xpc_type_uint64) || xpc_dictionary_get_uint64(p,"flags") != UINT32_C(0xc000d000)) return "flags";
    if (!has_type(p, "interface_index", &_xpc_type_uint64) || xpc_dictionary_get_uint64(p,"interface_index")) return "interface_index";
    if (!has_type(p, "protocols", &_xpc_type_uint64) || xpc_dictionary_get_uint64(p,"protocols")) return "protocols";
    if (!has_type(p, "use_failover", &_xpc_type_bool) || !xpc_dictionary_get_bool(p,"use_failover")) return "use_failover";
    if (!has_type(p, "log_privacy_level", &_xpc_type_int64)) return "log_privacy_level";
    if (!has_type(p, "service_scheme", &_xpc_type_string)) return "service_scheme";
    const char *scheme = xpc_dictionary_get_string(p,"service_scheme");
    return eq(scheme, "_443._https") || eq(scheme, port_scheme) ? NULL : "service_scheme";
}

static int local_address(void) {
    int (*list_if)(struct ifaddrs **) = dlsym(RTLD_DEFAULT,"getifaddrs");
    void (*free_if)(struct ifaddrs *) = dlsym(RTLD_DEFAULT,"freeifaddrs");
    unsigned (*name_index)(const char *) = dlsym(RTLD_DEFAULT,"if_nametoindex");
    int (*resolve)(const char *,const char *,const struct addrinfo *,struct addrinfo **) = dlsym(RTLD_DEFAULT,"getaddrinfo");
    void (*free_ai)(struct addrinfo *) = dlsym(RTLD_DEFAULT,"freeaddrinfo");
    if (!list_if || !free_if || !name_index || !resolve || !free_ai) return 0;
    struct addrinfo hints = {.ai_family=AF_INET, .ai_socktype=SOCK_STREAM}, *answers = NULL;
    if (resolve("localhost",NULL,&hints,&answers)) return 0;
    int resolved = 0;
    for (struct addrinfo *a=answers; a; a=a->ai_next) {
        if (a->ai_family == AF_INET && a->ai_addr && a->ai_addrlen == sizeof(struct sockaddr_in) &&
            ((struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr == __builtin_bswap32(0x7f000001u)) resolved = 1;
    }
    free_ai(answers);
    struct ifaddrs *list = NULL;
    if (!resolved || list_if(&list)) return 0;
    for (struct ifaddrs *i=list; i; i=i->ifa_next) {
        if ((i->ifa_flags & (IFF_UP | IFF_LOOPBACK)) != (IFF_UP | IFF_LOOPBACK)) continue;
        if (!i->ifa_name || !i->ifa_addr || i->ifa_addr->sa_family != AF_INET || i->ifa_addr->sa_len != sizeof(struct sockaddr_in)) continue;
        uint32_t ip = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr;
        if (ip == __builtin_bswap32(0x7f000001u) && (ifindex = name_index(i->ifa_name))) { address = ip; break; }
    }
    free_if(list);
    return ifindex != 0;
}

static void expire(void *unused) {
    (void)unused;
    if (!retire_active_query(&query)) return;
    xobj event = xpc_dictionary_create_empty();
    xpc_dictionary_set_uint64(event,"id",query.id);
    xpc_dictionary_set_int64(event,"error",-65568); /* kDNSServiceErr_Timeout */
    xpc_connection_send_message(peer,event);
    xpc_release(event);
    LOG("expired id=%llu",(unsigned long long)query.id);
}

static void deliver(void *unused) {
    (void)unused;
    if (!send_record(&query)) return; /* Stop/disconnect won on the serial queue. */
    xobj entry = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(entry,"rname","localhost.");
    xpc_dictionary_set_uint64(entry,"rtype",1); /* A */
    xpc_dictionary_set_uint64(entry,"flags",2); /* Add, not expired/from cache. */
    xpc_dictionary_set_uint64(entry,"interface_index",ifindex);
    xpc_dictionary_set_uint64(entry,"rprotocol",0); /* No DNS transport used. */
    xpc_dictionary_set_data(entry,"rdata",&address,short_record ? 3 : 4);
    xobj array = xpc_array_create(&entry,1);
    xobj event = xpc_dictionary_create_empty();
    xpc_dictionary_set_uint64(event,"id",query.id);
    xpc_dictionary_set_value(event,"results",array);
    xpc_connection_send_message(peer,event);
    event_submitted = 1;
    xpc_release(event); xpc_release(array); xpc_release(entry);
    LOG("separate event id=%llu ifindex=%u A-bytes=%u",(unsigned long long)query.id,ifindex,short_record ? 3u : 4u);
}

static void command(xobj message) {
    void *type = xpc_get_type(message);
    if (type != &_xpc_type_dictionary) {
        LOG("message type=%s count=na command=na has_reply=0", type == &_xpc_type_error ? "error" : "other");
        if (type == &_xpc_type_error) {
            query.phase = RETIRED;
            if (peer) { xpc_release(peer); peer = NULL; }
        }
        return;
    }
    xobj reply = xpc_dictionary_create_reply(message);
    size_t count = xpc_dictionary_get_count(message);
    const char *cmd = xpc_dictionary_get_string(message, "command");
    int start = eq(cmd, "getaddrinfo"), stop = eq(cmd, "stop");
    LOG("message type=dictionary count=%zu command=%s has_reply=%d", count,
        start ? "getaddrinfo" : stop ? "stop" : cmd ? "other" : "missing-or-wrong-type", reply != NULL);
    int error = -65544;
    if (has_type(message,"id",&_xpc_type_uint64)) {
        uint64_t id = xpc_dictionary_get_uint64(message,"id");
        if (stop && count == 2) {
            error = stop_query(&query,id) ? 0 : -65541;
            LOG("stop id=%llu error=%d",(unsigned long long)id,error);
        } else if (start && count == 3) {
            const char *reason = fixture_params_rejection(xpc_dictionary_get_value(message, "params"));
            if (reason) LOG("rejected params: %s", reason);
            else if (reply) error = start_query(&query,id) ? 0 : -65547;
        }
    } else {
        LOG("rejected envelope: id-type");
    }
    if (!reply) return;
    xpc_dictionary_set_int64(reply,"error",error);
    xpc_connection_send_message(peer,reply);
    xpc_release(reply);
    LOG("command reply error=%d",error);
    if (!error && query.phase == ACKED) {
        /* Wait for the send barrier, then return to the peer's serial queue.
         * Both pending callbacks own no guest XPC object or reusable ID. */
        xpc_connection_send_barrier(peer, ^{ dispatch_async_f(queue,NULL,deliver); });
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),queue,NULL,expire);
    }
}

static int start_listener(void) {
    queue = dispatch_queue_create("org.ioswine.netprobe.dnssd",NULL);
    if (!queue) return 0;
    listener = xpc_connection_create_mach_service("com.apple.dnssd.service",queue,1 /* LISTENER */);
    if (!listener) return 0;
    xpc_connection_set_event_handler(listener, ^(xobj incoming) {
        void *type = xpc_get_type(incoming);
        if (type != &_xpc_type_connection) {
            LOG("listener event type=%s", type == &_xpc_type_error ? "error" : "other");
            return;
        }
        if (peer || query.phase == RETIRED) {
            LOG("additional peer refused");
            xpc_connection_cancel(incoming);
            return;
        }
        peer = xpc_retain(incoming); /* Released on the peer's terminal error. */
        xpc_connection_set_target_queue(peer,queue);
        xpc_connection_set_event_handler(peer, ^(xobj msg) { command(msg); });
        xpc_connection_resume(peer);
        LOG("peer accepted");
    });
    xpc_connection_resume(listener);
    /* Resume can return before libxpc has completed its bootstrap check-in. */
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        uint32_t port = 0;
        int status = bootstrap_look_up(bootstrap_port, "com.apple.dnssd.service", &port);
        if (!status && port) {
            mach_port_deallocate(mach_task_self_, port);
            return 1;
        }
        if (status != 1102 /* BOOTSTRAP_UNKNOWN_SERVICE */) break;
        usleep(10000);
    }
    return 0;
}

static void finish(void *unused) {
    (void)unused;
    if (!event_submitted) {
        LOG("no address event submitted");
        if (!result) result = 8;
    }
    dispatch_semaphore_signal(done);
}

int main(void) {
    @autoreleasepool {
        const char *url = getenv("IOSWINE_NET_FIXTURE_URL"), *mode = getenv("IOSWINE_DNSSD_RESULT");
        if (!eq(mode,"address") && !eq(mode,"short")) return 2;
        short_record = eq(mode,"short");
        if (!url || strncmp(url,"https://localhost:",18)) return 2;
        unsigned port = 0; const char *p = url+18;
        if (*p < '1' || *p > '9') return 2;
        while (*p >= '0' && *p <= '9') { port = 10*port + *p++ - '0'; if (port > 65535) return 2; }
        if (!eq(p,"/fixture.json")) return 2;
        snprintf(port_scheme,sizeof(port_scheme),"_%u._https",port);
        /* Require the private shim marker; never try to publish a real OS service. */
        uint32_t marker = 0;
        if (bootstrap_look_up(bootstrap_port,"org.ioswine.test.dnssd-result-marker",&marker) || !marker) {
            LOG("private runtime required"); return 3;
        }
        mach_port_deallocate(mach_task_self_,marker);
        if (!local_address() || !start_listener()) { LOG("local address/listener unavailable"); return 4; }
        LOG("fixture localhost=127.0.0.1 ifindex=%u mode=%s",ifindex,mode);
        done = dispatch_semaphore_create(0);
        if (!done) return 5;
        NSURLSessionConfiguration *config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        [config setConnectionProxyDictionary:[NSDictionary dictionary]];
        [config setTimeoutIntervalForResource:12];
        NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:nil delegateQueue:nil];
        NSURLSessionDataTask *task = [session dataTaskWithURL:[NSURL URLWithString:[NSString stringWithUTF8String:url]]
            completionHandler:^(NSData *data, NSURLResponse *response, NSError *err) {
                (void)data; (void)response;
                LOG("URLSession completion domain=%s code=%ld",[[err domain] UTF8String] ?: "none",[err code]);
                /* No trust overrides. Local record insertion needs independent
                 * proof via the Network.framework probe and listener receipt. */
                result = [[err domain] isEqual:@"NSURLErrorDomain"] && [err code] == (short_record ? -1003 : -1202) ? 0 : 7;
                dispatch_async_f(queue, NULL, finish);
            }];
        if (!task) return 5;
        [task resume];
        long timed_out = dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC));
        [session invalidateAndCancel];
        if (timed_out) LOG("URLSession timeout");
        return timed_out ? 6 : result;
    }
}
