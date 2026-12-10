/*
 * bg_urlsession.h - in-process background NSURLSession shim (Radar #15).
 *
 * 23G90 CFNetwork routes a session to __NSURLBackgroundSession (and the
 * missing com.apple.nsurlsessiond daemon) only when
 * -[NSURLSessionConfiguration disposition] equals the background
 * disposition (see +[NSURLSession _sessionWithConfiguration:delegate:
 * delegateQueue:delegateDispatchQueue:]).
 *
 * Meanwhile, +[AVAssetDownloadURLSession sessionWithConfiguration:
 * assetDownloadDelegate:delegateQueue:] explicitly validates that the
 * supplied configuration still has the background disposition and throws
 * NSInvalidArgumentException otherwise (observed on YouTube 21.49.5).
 *
 * Therefore we leave +[NSURLSessionConfiguration
 * backgroundSessionConfigurationWithIdentifier:] untouched so genuine
 * background configurations keep their disposition for inspection and
 * AVAssetDownloadURLSession, and instead swizzle NSURLSession's own
 * session factories (+sessionWithConfiguration:delegate:delegateQueue:
 * and +_sessionWithConfiguration:delegate:delegateDispatchQueue:) to
 * pass a copied configuration with default disposition and
 * backgroundSession=NO whenever self == NSURLSession and the config is
 * a non-AV background configuration. Every app-set property (identifier,
 * headers, timeouts, cookies, TLS, etc.) is preserved on the copy, and
 * the caller's original configuration is never mutated.
 *
 * No em dashes are used in this file.
 */
#ifndef IOSWINE_BG_URLSESSION_H
#define IOSWINE_BG_URLSESSION_H

#include <stddef.h>
#include <stdint.h>

#define BGUS_HOOK_SESSION_DELEGATE  (1u << 0)
#define BGUS_HOOK_SESSION_DISPATCH  (1u << 1)
#define BGUS_HOOK_ALL               ((1u << 2) - 1u)

/* Install the hooks if CFNetwork's NSURLSession is loaded and arm an
 * objc_addLoadImageFunc watcher otherwise. Idempotent and non-blocking.
 * IOSWINE_NO_BG_URLSESSION=1 disables it. Returns 0 when at least one
 * hook is installed, -1 otherwise. */
int bg_urlsession_install_hooks(void);

/* Diagnostic bitmask of installed hooks (BGUS_HOOK_*). */
unsigned bg_urlsession_installed_mask(void);

/* Number of background configurations converted so far. */
unsigned bg_urlsession_converted_count(void);

#ifdef BGUS_HOST_TEST
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    void (*log_fn)(const char *s, size_t n);
} bgus_ops_t;

/* Reset all state and route platform calls through ops. */
void bg_urlsession_test_configure(const bgus_ops_t *ops);
#endif

#endif
