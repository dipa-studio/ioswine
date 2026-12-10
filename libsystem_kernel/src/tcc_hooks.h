/*
 * tcc_hooks.h - unified permission / attestation hooks (Wave 13).
 *
 * 23G90 has no tccd, devicecheckd, usernotifications, coreauthd,
 * contactsd, calaccessd or storekitd. The framework entry points below
 * would wait on those daemons, so they are answered locally with a
 * deterministic Denied / Unsupported result.
 *
 * iOS async callback invariants:
 *   I1 every call produces exactly one completion, also on repeated calls;
 *   I2 the completion runs on a dispatch queue, never in the caller's frame;
 *   I3 blocks are _Block_copy'd across the hop, objects are retained;
 *   I4 without libdispatch / Blocks runtime no hook is installed at all.
 *
 * IOSWINE_NO_TCC_HOOKS=1 disables every hook.
 */
#ifndef IOSWINE_TCC_HOOKS_H
#define IOSWINE_TCC_HOOKS_H

#include <stddef.h>
#include <stdint.h>

/* Hook bits reported by tcc_hooks_installed_mask(). */
#define TCC_HOOK_DC_SUPPORTED        (1ull << 0)  /* -[DCDevice isSupported] */
#define TCC_HOOK_DC_TOKEN            (1ull << 1)  /* -[DCDevice generateTokenWithCompletionHandler:] */
#define TCC_HOOK_AA_SUPPORTED        (1ull << 2)  /* -[DCAppAttestService isSupported] */
#define TCC_HOOK_AA_GENKEY           (1ull << 3)  /* generateKeyWithCompletionHandler: */
#define TCC_HOOK_AA_ATTEST           (1ull << 4)  /* attestKey:clientDataHash:completionHandler: */
#define TCC_HOOK_AA_ASSERT           (1ull << 5)  /* generateAssertion:clientDataHash:completionHandler: */
#define TCC_HOOK_UN_REQUEST          (1ull << 6)  /* requestAuthorizationWithOptions:completionHandler: */
#define TCC_HOOK_UN_SETTINGS         (1ull << 7)  /* getNotificationSettingsWithCompletionHandler: */
#define TCC_HOOK_UN_SETTINGS_STATUS  (1ull << 8)  /* -[UNNotificationSettings authorizationStatus] */
#define TCC_HOOK_UN_ADD              (1ull << 9)  /* addNotificationRequest:withCompletionHandler: */
#define TCC_HOOK_UN_PENDING          (1ull << 10) /* getPendingNotificationRequestsWithCompletionHandler: */
#define TCC_HOOK_UN_DELIVERED        (1ull << 11) /* getDeliveredNotificationsWithCompletionHandler: */
#define TCC_HOOK_APNS_REGISTER       (1ull << 12) /* -[UIApplication registerForRemoteNotifications] */
#define TCC_HOOK_AV_STATUS           (1ull << 13) /* +[AVCaptureDevice authorizationStatusForMediaType:] */
#define TCC_HOOK_AV_REQUEST          (1ull << 14) /* +[AVCaptureDevice requestAccessForMediaType:completionHandler:] */
#define TCC_HOOK_AS_RECORD_PERM      (1ull << 15) /* -[AVAudioSession recordPermission] */
#define TCC_HOOK_AS_RECORD_REQ       (1ull << 16) /* -[AVAudioSession requestRecordPermission:] */
#define TCC_HOOK_AA_RECORD_PERM      (1ull << 17) /* -[AVAudioApplication recordPermission] */
#define TCC_HOOK_AA_RECORD_REQ       (1ull << 18) /* +[AVAudioApplication requestRecordPermissionWithCompletionHandler:] */
#define TCC_HOOK_LA_CAN_EVAL         (1ull << 19) /* -[LAContext canEvaluatePolicy:error:] */
#define TCC_HOOK_LA_EVAL             (1ull << 20) /* -[LAContext evaluatePolicy:localizedReason:reply:] */
#define TCC_HOOK_LA_BIOMETRY         (1ull << 21) /* -[LAContext biometryType] */
#define TCC_HOOK_CN_STATUS           (1ull << 22) /* +[CNContactStore authorizationStatusForEntityType:] */
#define TCC_HOOK_CN_REQUEST          (1ull << 23) /* -[CNContactStore requestAccessForEntityType:completionHandler:] */
#define TCC_HOOK_EK_STATUS           (1ull << 24) /* +[EKEventStore authorizationStatusForEntityType:] */
#define TCC_HOOK_EK_REQUEST          (1ull << 25) /* requestAccessToEntityType:completion: */
#define TCC_HOOK_EK_FULL_EVENTS      (1ull << 26) /* requestFullAccessToEventsWithCompletion: */
#define TCC_HOOK_EK_WRITE_EVENTS     (1ull << 27) /* requestWriteOnlyAccessToEventsWithCompletion: */
#define TCC_HOOK_EK_FULL_REMINDERS   (1ull << 28) /* requestFullAccessToRemindersWithCompletion: */
#define TCC_HOOK_SK_CAN_PAY          (1ull << 29) /* +[SKPaymentQueue canMakePayments] */
#define TCC_HOOK_COUNT               30
#define TCC_HOOK_ALL                 ((1ull << TCC_HOOK_COUNT) - 1ull)

/* Values reported to apps. */
#define TCC_STATUS_DENIED            2   /* AV / CN / EK authorization status */
#define TCC_UN_STATUS_DENIED         1   /* UNAuthorizationStatusDenied */
#define TCC_RECORD_PERMISSION_DENY   0x64656e79u /* 'deny' */
#define TCC_DC_ERROR_DOMAIN          "com.apple.devicecheck.error"
#define TCC_DC_ERROR_UNSUPPORTED     1   /* DCErrorFeatureUnsupported */
#define TCC_LA_ERROR_DOMAIN          "com.apple.LocalAuthentication"
#define TCC_LA_ERROR_BIOMETRY_NA     (-6) /* LAErrorBiometryNotAvailable */
#define TCC_LA_ERROR_PASSCODE_NOT_SET (-5) /* LAErrorPasscodeNotSet */
#define TCC_APNS_ERROR_DOMAIN        "NSCocoaErrorDomain"
#define TCC_APNS_ERROR_CODE          3010 /* remote notifications unsupported */

/* Install every hook whose class is loaded now; register an
 * objc_addLoadImageFunc watcher that retries when a target framework
 * loads later. Safe to call repeatedly. Returns 0 when at least one hook
 * is installed, -1 when disabled, unresolved or nothing is loaded yet. */
int tcc_hooks_install(void);

/* Bitmask of TCC_HOOK_* installed so far. */
uint64_t tcc_hooks_installed_mask(void);

/* ------------------------------------------------------------------ *
 * Native iOS permission prompts (W15).
 *
 * When an app asks for a permission that was never decided, a real
 * UIAlertController with the stock iOS wording is shown. Prompts are
 * serialized in a FIFO (one alert at a time) and the decision is stored
 * in <home>/Library/Preferences/ioswine-tcc-choices.txt (0600).
 *
 * Prompts are enabled only when IOSWINE_TCC_DIALOGS != "0",
 * IOSWINE_TCC_AUTO != "1", IOSWINE_TOUCH == "1" and IOSWINE_CA_LAYERS or
 * IOSWINE_SNAPSHOT == "1". Otherwise every hook keeps the old instant
 * Denied reply (PlatformCTS, host tests, daemons).
 * ------------------------------------------------------------------ */
enum {
    TCC_PROMPT_NOTIFICATIONS = 0,
    TCC_PROMPT_LOCATION,
    TCC_PROMPT_TRACKING,
    TCC_PROMPT_CAMERA,
    TCC_PROMPT_MICROPHONE,
    TCC_PROMPT_PHOTOS,
    TCC_PROMPT_CONTACTS,
    TCC_PROMPT_CALENDAR,
    TCC_PROMPT_REMINDERS,
    TCC_PROMPT_FACEID,
    TCC_PROMPT_KIND_COUNT
};

/* Decisions passed to the done callback / returned by the store. */
#define TCC_CHOICE_UNKNOWN   (-1) /* not asked yet */
#define TCC_CHOICE_FALLBACK  (-2) /* no alert could be shown: use headless reply */
#define TCC_CHOICE_DENY      0
#define TCC_CHOICE_ALLOW     1
#define TCC_CHOICE_ONCE      2    /* location "Allow Once": not persisted */

#define TCC_CHOICES_FILENAME "ioswine-tcc-choices.txt"
#define TCC_PROMPT_QUEUE_CAP 16u

typedef void (*tcc_prompt_done_fn)(void *ctx, int choice);

/* 1 when the environment allows interactive prompts (gates 1 and 2). */
int tcc_prompt_dialogs_enabled(void);
/* Stored decision for kind, or TCC_CHOICE_UNKNOWN. */
int tcc_prompt_stored_choice(int kind);
/* Queue a prompt. Returns -1 when prompts are disabled or the queue is
 * full (caller keeps its headless behavior; done is NOT called). Returns
 * 0 otherwise: done(ctx, choice) then runs exactly once on the main queue,
 * with TCC_CHOICE_FALLBACK when no window could present the alert. */
int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx);

/* Choice file codec (pure, exposed for tests). */
int tcc_choices_parse(const char *buf, size_t len, int out[TCC_PROMPT_KIND_COUNT]);
size_t tcc_choices_format(const int in[TCC_PROMPT_KIND_COUNT], char *buf, size_t cap);

#ifdef TCC_HOST_TEST
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    void (*log_fn)(const char *msg, size_t len);
    const char *(*home_fn)(void); /* optional: prefs root for choices file */
} tcc_ops_t;

/* Reset all state and use ops for symbol / env lookups. */
void tcc_hooks_test_configure(const tcc_ops_t *ops);
/* Feed a Mach-O header to the image-load watcher. */
void tcc_hooks_test_simulate_image_load(const void *mh);
/* Deferred-callback contexts currently in flight. */
unsigned tcc_hooks_test_ctx_in_use(void);
#endif

#endif /* IOSWINE_TCC_HOOKS_H */
