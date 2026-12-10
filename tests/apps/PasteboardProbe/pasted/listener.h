/* Only force-included in the private build of launchd.c and its host test. */
#include "launchd.h"
#undef LAUNCHD_TEST_LISTENER
#define LAUNCHD_TEST_LISTENER "com.apple.pasteboard.pasted"
