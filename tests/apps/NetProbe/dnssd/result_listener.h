/* Force-include only when compiling the private copy of launchd.o. Keep
 * its existing single-listener claim, port ownership and peer validation. */
#include "launchd.h"
const char *netprobe_result_listener_name(void);
#undef LAUNCHD_TEST_LISTENER
#define LAUNCHD_TEST_LISTENER netprobe_result_listener_name()
