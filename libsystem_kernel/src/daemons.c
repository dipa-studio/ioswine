/*
 * daemons.c: in-process fake system services for ioswine (task 009).
 *
 * daemons_init() wires the daemon services in the order fixed by
 * the service contract: svchost first, then cfprefsd, notifyd, mg, lsd.
 * Container layout and csops/entitlements have no service and need
 * no init call. The first error stops the sequence and is returned.
 *
 * No em dashes are used in this file.
 */
#include "daemons.h"
#include "containermanager.h"
#include "dnssd.h"
#include "trust_bridge.h"
#include "audio_remoteio.h"
#include "secitem.h"
#include "audiosession.h"

int svchost_register_sbusernotification(void);

static int extkit_svchost_handler(xw_reader *msg, xw_builder *reply, void *ctx) {
    (void)msg; (void)reply; (void)ctx;
    return SVCHOST_ERR_UNKNOWN_MESSAGE;
}

int daemons_init(void) {
    int rc = svchost_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = cfprefsd_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = notifyd_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = mg_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = lsd_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = containermanager_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = dnssd_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = trust_bridge_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = secitem_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = audiosession_init();
    if (rc != KERN_SUCCESS) return rc;
    rc = audio_remoteio_init();
    if (rc != KERN_SUCCESS) return rc;
    /* CFUserNotification alerts get an immediate cancel instead of a hang. */
    rc = svchost_register_sbusernotification();
    if (rc != KERN_SUCCESS) return rc;
    /* Register com.apple.extensionkitservice so BSServiceConnectionEndpoint
     * returns a non-nil endpoint and ExtensionFoundation configures
     * remoteObjectInterface before hitting the XPC error handler (YouTube). */
    return svchost_register("com.apple.extensionkitservice",
                            extkit_svchost_handler, NULL, NULL);
}
