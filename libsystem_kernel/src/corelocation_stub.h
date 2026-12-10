/*
 * corelocation_stub.h - CoreLocation & background-GPS compatibility layer.
 *
 * Hooks CLLocationManager in 23G90 CoreLocation.framework so apps that query
 * location services, enable allowsBackgroundLocationUpdates, or request
 * WhenInUse / Always authorization do not crash with
 * NSInternalInconsistencyException or hang on missing locationd XPC services.
 *
 * Real GPS fixes are not synthesized: location returns nil and single-shot
 * requestLocation asynchronously reports kCLErrorLocationUnknown (0) via
 * locationManager:didFailWithError: while continuous startUpdatingLocation
 * stays quiet.
 *
 * No em dashes are used in this file.
 */
#ifndef IOSWINE_CORELOCATION_STUB_H
#define IOSWINE_CORELOCATION_STUB_H

#include <stddef.h>
#include <stdint.h>

/* CLAuthorizationStatus values (Apple SDK). */
#define CL_AUTH_NOT_DETERMINED       0
#define CL_AUTH_RESTRICTED           1
#define CL_AUTH_DENIED               2
#define CL_AUTH_AUTHORIZED_ALWAYS    3
#define CL_AUTH_AUTHORIZED_WHENINUSE 4

/* CLAccuracyAuthorization values (Apple SDK). */
#define CL_ACCURACY_FULL             0
#define CL_ACCURACY_REDUCED          1

/* CLError code for transient unavailable fix. */
#define CL_ERROR_LOCATION_UNKNOWN    0

/* Hook bitmask bits reported by corelocation_installed_mask(). */
#define CL_HOOK_CLS_SERVICES_ENABLED (1u << 0)
#define CL_HOOK_INST_SERVICES_EN     (1u << 1)
#define CL_HOOK_CLS_AUTH_STATUS      (1u << 2)
#define CL_HOOK_INST_AUTH_STATUS     (1u << 3)
#define CL_HOOK_ACCURACY_AUTH        (1u << 4)
#define CL_HOOK_SET_ALLOWS_BG        (1u << 5)
#define CL_HOOK_GET_ALLOWS_BG        (1u << 6)
#define CL_HOOK_SET_PAUSES           (1u << 7)
#define CL_HOOK_GET_PAUSES           (1u << 8)
#define CL_HOOK_SET_SHOWS_BG_IND     (1u << 9)
#define CL_HOOK_GET_SHOWS_BG_IND     (1u << 10)
#define CL_HOOK_REQ_WHEN_IN_USE      (1u << 11)
#define CL_HOOK_REQ_ALWAYS           (1u << 12)
#define CL_HOOK_START_LOC            (1u << 13)
#define CL_HOOK_STOP_LOC             (1u << 14)
#define CL_HOOK_REQ_LOCATION         (1u << 15)
#define CL_HOOK_START_SIG            (1u << 16)
#define CL_HOOK_STOP_SIG             (1u << 17)
#define CL_HOOK_START_HEADING        (1u << 18)
#define CL_HOOK_STOP_HEADING         (1u << 19)
#define CL_HOOK_START_REGION         (1u << 20)
#define CL_HOOK_STOP_REGION          (1u << 21)
#define CL_HOOK_GET_LOCATION         (1u << 22)
#define CL_HOOK_GET_REGIONS          (1u << 23)
#define CL_HOOK_ALL                  ((1u << 24) - 1u)

/* Install hooks on CLLocationManager if CoreLocation is loaded, and register
 * a lazy image-load watcher if not yet loaded. Safe to call repeatedly;
 * disabled by IOSWINE_NO_CORELOCATION=1. Returns 0 when at least one hook is
 * installed, -1 otherwise. */
int corelocation_install_hooks(void);

/* Diagnostic bitmask of installed hooks (CL_HOOK_*). */
unsigned corelocation_installed_mask(void);

/* Status file codec helpers. */
int corelocation_parse_status_file(const char *buf, size_t len, int32_t *status_out);
int corelocation_format_status_file(int32_t status, char *out, size_t cap, size_t *len_out);

#ifdef CL_HOST_TEST
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    const char *(*home_dir_fn)(void);
    void (*log_fn)(const char *msg, size_t len);
} cl_ops_t;

void corelocation_test_configure(const cl_ops_t *ops);
void corelocation_test_reset(void);
void corelocation_test_reset_memory_state(void);
int32_t corelocation_test_get_status(void);
void *corelocation_test_hook_imp(unsigned hook_bit);
void corelocation_test_simulate_image_load(const void *mh);
#endif /* CL_HOST_TEST */

#endif /* IOSWINE_CORELOCATION_STUB_H */
