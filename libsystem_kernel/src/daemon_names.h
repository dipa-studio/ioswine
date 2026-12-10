/*
 * daemon_names.h: the ONE wire-string table for the daemon services.
 *
 * Same pattern as fakeboard_names.h: every service name, selector,
 * message name and reply key the daemon services use lives in a
 * *_names.h table and nowhere else, so a wrong string can be
 * corrected after the first device trace without touching any
 * logic. Each service lane owns its own *_names.h file and nothing
 * else's:
 *
 *   cfprefs_names.h  S1 lane (cfprefsd)
 *   notifyd_names.h  S2 lane (notifyd)
 *   mg_names.h       S3 lane (MobileGestalt)
 *   lsd_names.h      S4 lane (LaunchServices)
 *   csops_names.h    S6 lane (entitlements)
 *
 * The per-service files do not exist yet; the wave-2 service lanes
 * create them. This header does not compile until they do, which is
 * expected: no service .c file includes it before its own
 * *_names.h exists.
 *
 * The one key shared by every service is defined here: svchost
 * handlers put their error code under "error" (see the handler
 * contract in svchost.h).
 *
 * No em dashes are used in this file.
 */
#pragma once

/* [src: svchost.h] (handler return contract: any non-zero handler
 * return goes verbatim into the reply dict's "error" key). */
#define DAEMON_KEY_ERROR "error"

#include "cfprefs_names.h"  /* S1 lane owns this file */
#include "notifyd_names.h"  /* S2 lane owns this file */
#include "mg_names.h"       /* S3 lane owns this file */
#include "lsd_names.h"      /* S4 lane owns this file */
#include "csops_names.h"    /* S6 lane owns this file */
