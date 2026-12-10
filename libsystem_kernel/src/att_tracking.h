/*
 * att_tracking.h - AppTrackingTransparency & AdSupport runtime bridge.
 *
 * Hooks ATTrackingManager, ATTrackingEnforcementManager, and
 * ASIdentifierManager in 23G90 AppTrackingTransparency.framework and
 * AdSupport.framework so iOS apps requesting tracking permission get:
 *   1. Persisted per-app authorization status and IDFA UUID stored in
 *      <container_home>/Library/Preferences/ioswine-att-status.txt (0600).
 *   2. A native iOS-style UIAlertController prompt when status is
 *      NotDetermined (0) and an active presenter VC is available.
 *   3. Bounded main-queue retry and non-hanging headless fallback when
 *      called before a window/VC exists or headlessly, plus
 *      IOSWINE_ATT_DEFAULT override and IOSWINE_NO_ATT=1 kill-switch.
 *   4. Apple-contract IDFA behavior: persisted per-app RFC 4122 v4 UUID
 *      when Authorized (3), all-zeros UUID otherwise.
 *
 * No em dashes are used in this file.
 */
#ifndef IOSWINE_ATT_TRACKING_H
#define IOSWINE_ATT_TRACKING_H

#include <stddef.h>
#include <stdint.h>

/* ATTrackingManagerAuthorizationStatus values (Apple SDK). */
#define ATT_STATUS_NOT_DETERMINED 0ULL
#define ATT_STATUS_RESTRICTED     1ULL
#define ATT_STATUS_DENIED         2ULL
#define ATT_STATUS_AUTHORIZED     3ULL

/* Hook bitmask reported by att_tracking_installed_mask(). */
#define ATT_HOOK_TM_STATUS          (1u << 0)
#define ATT_HOOK_TM_INTERNAL_STATUS (1u << 1)
#define ATT_HOOK_TM_REQUEST         (1u << 2)
#define ATT_HOOK_ENFORCEMENT        (1u << 3)
#define ATT_HOOK_AS_ID              (1u << 4)
#define ATT_HOOK_AS_ENABLED         (1u << 5)
#define ATT_HOOK_ALL                ((1u << 6) - 1u)

/* Install hooks on any currently loaded ATT / AdSupport classes, and
 * register a lazy image-load watcher if either framework is not loaded
 * yet. Safe to call repeatedly; no-ops cleanly when frameworks are not
 * loaded or when IOSWINE_NO_ATT=1 is set. Returns 0 when at least one
 * hook is installed (or already installed), -1 otherwise. */
int att_tracking_install_hooks(void);

/* Diagnostic bitmask of installed hooks (ATT_HOOK_*). */
unsigned att_tracking_installed_mask(void);

/* Status file codec and UUID validation helpers. */
int att_tracking_validate_uuid(const char *s, char norm_out[37]);
int att_tracking_parse_status_file(const char *buf, size_t len,
                                   uint64_t *status_out,
                                   char uuid_out[37], int *has_uuid_out);
int att_tracking_format_status_file(uint64_t status, const char *uuid,
                                    char *out, size_t cap, size_t *len_out);

#ifdef ATT_HOST_TEST
/* Host-test backend operations. On device, these resolve directly to
 * dyld4::gAPIs dlsym, lsk_getenv, container_home, Linux syscalls, and
 * stderr logging. */
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    const char *(*home_dir_fn)(void);
    int (*is_main_thread_fn)(void);
    int (*random_bytes_fn)(uint8_t *buf, size_t len);
    void (*log_fn)(const char *msg, size_t len);
} att_ops_t;

void att_tracking_test_configure(const att_ops_t *ops);
void att_tracking_test_reset(void);
void att_tracking_test_reset_memory_state(void);
uint64_t att_tracking_test_get_status(void);
int att_tracking_test_get_uuid(char out[37]);
int att_tracking_test_prompt_active(void);
unsigned att_tracking_test_pending_count(void);
void *att_tracking_test_hook_imp(unsigned hook_bit);
void att_tracking_test_simulate_image_load(const void *mh);
#endif /* ATT_HOST_TEST */

#endif /* IOSWINE_ATT_TRACKING_H */
