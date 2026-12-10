#include "launchd.h"
const char *dnssd_live_listener_name(void);
#undef LAUNCHD_TEST_LISTENER
#define LAUNCHD_TEST_LISTENER dnssd_live_listener_name()
