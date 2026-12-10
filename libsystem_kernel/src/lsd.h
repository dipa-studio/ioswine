/*
 * lsd.h: fake LaunchServices daemon for ioswine (task 009, S4 lane).
 *
 * Serves the running app's own bundle record (bundle id, bundle
 * URL, container URLs, the Info.plist values the app reads through
 * LS) over the three registered Mach services com.apple.lsd.xpc,
 * com.apple.lsd.mapdb and com.apple.lsd.modifydb, so that
 * UIApplicationMain and the first UIKit/Foundation calls that
 * resolve the app's own identity do not block. There is exactly one
 * app on the device as far as ioswine is concerned; everything else
 * (listings of other apps, URL-scheme handlers for other schemes,
 * icon fetching, database writes) answers empty or with an error,
 * and never hangs.
 *
 * The request keys, operation codes and reply shape are
 * PLACEHOLDERS (all
 * values in lsd_names.h, marked [guess]): no published trace gives
 * the real LS wire format, and the raw-dict vs NSXPC question is
 * unresolved. The handler tries both parsings (plain dict first,
 * then a raw-byte scan for the bundle id) and logs every incoming
 * message verbatim with bsxpc_log_dict("[lsd]") when tracing is
 * enabled, so the first device trace corrects the table with a
 * small diff. Do not present the host-test-only shape as the real
 * protocol.
 *
 * The other Mach names from the macOS plist (open, openurl, plugin,
 * icons, advertisingidentifiers, diagnostics, dissemination) are
 * deliberately NOT registered: a lookup for one of them fails fast
 * at the launchd shim instead of hanging, and a request for one of
 * those functions arriving on the xpc service is logged verbatim
 * and answered with an error, never dropped.
 *
 * Style: freestanding C, same as svchost.c / fakeboard.c. No libc.
 * Handlers are pure dict transforms: no ipc_lock takers, no
 * blocking, no allocation. All state lives in static tables.
 *
 * No em dashes are used in this file.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "svchost.h"
#include "csops.h"

/* lsd-specific error codes (values of the reply "error" key, in
 * addition to the SVCHOST_ERR_* codes in svchost.h). */
#define LSD_ERR_NO_HANDLER 2  /* no app handles this URL scheme [guess] */

/* Read Info.plist next to the main executable named in the Darwin apple
 * vector. Call before lsd_init; the record is immutable once registered.
 * A missing or unreadable bundle leaves the service with no app record. */
void lsd_load_main_bundle(const char *const apple[]);

/* Borrow the immutable CFBundleIdentifier once lsd_init has published the
 * main bundle record. NULL if there is no published record. */
const char *lsd_main_bundle_id(void);

/* The running app's parsed Info.plist (set by lsd_load_main_bundle
 * when the executable matches CFBundleExecutable), or NULL. Used by
 * uttype_registry.c for UTExported/UTImportedTypeDeclarations. */
const bp_value *lsd_main_info_plist(void);
/* 1 when the main bundle's CFBundleURLTypes claim the scheme of url (the
 * text before the first ':', or all of it), compared case-insensitively. */
int lsd_main_bundle_handles_url(const char *url);

/*
 * Register the three services (xpc, mapdb, modifydb) with
 * svchost_register. Idempotent; call once at startup, after
 * ipc_init() + svchost_init(). Returns KERN_SUCCESS (0) or the
 * registration error. Container URLs are included only if the launcher
 * has assigned the corresponding roots; the .app URL comes from the
 * directory containing the loaded Info.plist.
 */
int lsd_init(void);

/*
 * Kobject entry point, same shape as svchost_process_msg /
 * fakeboard_process_msg. Dispatches by destination port among the
 * three lsd ports, parses the incoming XPC message, runs the
 * handler, and builds the reply in reply_buf (header + XPC dict
 * body, msgh_id 0x20000000, reply on hdr->msgh_local_port with
 * MOVE_SEND_ONCE). Returns 1 if a reply was built (*out_reply_size
 * set, 0 for a one-way message with no reply port) or 0 only if no
 * reply could be built at all. A return of 1 with a reply port
 * always means a reply dict was built (never silently drop a
 * send-once reply).
 */
int lsd_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                    uint8_t *reply_buf, uint32_t max_reply_size,
                    uint32_t *out_reply_size);

/*
 * svchost handler (registered by lsd_init for all three services).
 * ctx is a pointer to the service index (0 xpc, 1 mapdb,
 * 2 modifydb) or NULL. Follows the handler contract in svchost.h:
 * return 0 means the reply was built in the builder; any other
 * value goes verbatim into the reply dict's "error" key.
 */
int lsd_svchost_handler(xw_reader *msg, xw_builder *reply, void *ctx);

/*
 * Supply the running app's parsed code signature (from the S6 csops
 * lane) so the record can carry teamID and the entitlements dict.
 * Pass NULL to clear it; with no info set the record omits those
 * two fields. Additive; does not change the fixed service pattern.
 * The pointer must stay alive while lsd serves replies (the info
 * is read, not copied, on every record reply).
 */
void lsd_set_csops_info(const csops_info *info);
int lsd_csops_self(int pid, uint32_t ops, void *useraddr, size_t usersize,
                   const void *token, int *err_out);

/* ------------------------------------------------------------------ */
/* 082: WebKit helper extension records (opt-in).                      */
/* ------------------------------------------------------------------ */

/* One WebKit auxiliary process extension known to the fake LS. All
 * strings are static and immutable. bundle_path is the directory the
 * record advertises (not required to exist on disk). */
typedef struct {
    const char *bundle_id;       /* com.apple.WebKit.WebContent, ... */
    const char *extension_point; /* com.apple.web-browser-engine.* */
    const char *executable;      /* CFBundleExecutable */
    const char *bundle_path;     /* <WebKit.framework>/XPCServices/<id>.xpc */
} lsd_appex_info;

#define LSD_WEBKIT_HELPER_COUNT 3

/* Non-zero when the WebKit helper records are served: a test override
 * set with lsd_webkit_helper_set_override wins, otherwise the
 * environment value of IOSWINE_WEBKIT_HELPER must be exactly "1".
 * Off by default; with it off lsd answers exactly as before. */
int lsd_webkit_helper_enabled(void);

/* on > 0 forces on, on == 0 forces off, on < 0 returns to the env. */
void lsd_webkit_helper_set_override(int on);

/* Registry access. These ignore the opt-in switch so a caller (fakerb)
 * can describe a helper it was asked to launch; callers that answer
 * clients must check lsd_webkit_helper_enabled first. NULL when the id
 * is not one of the three helpers or idx is out of range. */
const lsd_appex_info *lsd_webkit_helper_at(unsigned idx);
const lsd_appex_info *lsd_webkit_helper_lookup(const char *bundle_id);

/* First helper whose bundle id occurs in buf as a whole identifier
 * (not followed by another identifier character), or NULL. Used for
 * NSXPC bodies and opaque identity blobs. */
const lsd_appex_info *lsd_webkit_helper_find_in(const uint8_t *buf, size_t len);
