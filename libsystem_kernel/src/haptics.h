/*
 * haptics.h - Guest-side iOS haptics observer and presenter bridge.
 *
 * Roadmap Stage 5 #30: translates iOS feedback generator calls
 * (UIImpactFeedbackGenerator, UISelectionFeedbackGenerator,
 * UINotificationFeedbackGenerator), haptic AudioServices system sound
 * IDs, and CoreHaptics transient events into a versioned 32-byte wire
 * packet for the Android presenter (ISWS_MSG_HAPTIC).
 *
 * Verified against the pinned 23G90 dyld shared cache:
 *   - UIImpactFeedbackGenerator._style ivar offset 0xa8 (0..4: Light,
 *     Medium, Heavy, Soft, Rigid); dynamically resolved via
 *     class_getInstanceVariable/ivar_getOffset, falling back to 0xa8
 *     only when the mapped DSC UUID matches pinned 23G90.
 *   - UISelectionFeedbackGenerator -selectionChanged tail-calls
 *     -selectionChangedAtLocation: via objc_msgSend; configuration
 *     minimumInterval is 0.04 s (40 ms).
 *   - UINotificationFeedbackGenerator -notificationOccurred: and
 *     -notificationOccurred:atLocation: dispatch types 0/1/2
 *     (Success/Warning/Error).
 *   - CoreHaptics and UIKit gate support on MobileGestalt keys
 *     DeviceSupportsClosedLoopHaptics (gqDnklGQnpv5ilgh5uHckw) and
 *     DeviceSupportsHaptics (cBy4BcYs5YWtFHbBpt4C6A). Hooking the
 *     public UIKit entry points intercepts app haptics even when
 *     UIDevice._feedbackSupportLevel is 0 and before com.apple.audio.hapticd
 *     is running.
 *
 * Freestanding C11 for libsystem_kernel.dylib (arm64e, no libc beyond
 * <stdint.h>/<stddef.h>, no malloc, no __thread, no static
 * function-pointer tables).
 *
 * No em dashes are used in this file.
 */
#ifndef IOSWINE_HAPTICS_H
#define IOSWINE_HAPTICS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Wire format constants                                               */
/* ------------------------------------------------------------------ */

/* ioswine-surface client -> server message type (matches ISWS_MSG_HAPTIC
 * in android/surface/src/common/protocol.h). */
#define HAPTICS_ISWS_MSG_TYPE           5u

/* Standalone versioned haptic payload framing (little-endian).
 * 0x43545048 in little-endian encodes ASCII bytes 'H','P','T','C'. */
#define HAPTICS_WIRE_MAGIC              0x43545048u /* LE ASCII "HPTC" */
#define HAPTICS_WIRE_VERSION            1u
#define HAPTICS_WIRE_SIZE               32u
#define HAPTICS_MAX_DURATION_MS         1000u

/* Event flags (uint16_t bitfield on wire). */
#define HAPTICS_FLAG_FALLBACK                0x0001u /* effect substituted for unsupported requested_effect */
#define HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS 0x0002u /* host must honor Android system haptic settings (required) */
#define HAPTICS_FLAG_FROM_SYSTEM_SOUND       0x0004u /* originated from AudioServicesPlaySystemSound* */
#define HAPTICS_FLAG_KNOWN_MASK              0x0007u

/* Wire decoder error codes (all negative). */
#define HAPTICS_WIRE_OK                 0
#define HAPTICS_WIRE_ERR_ARGS           (-1)
#define HAPTICS_WIRE_ERR_LENGTH         (-2)
#define HAPTICS_WIRE_ERR_MAGIC          (-3)
#define HAPTICS_WIRE_ERR_VERSION        (-4)
#define HAPTICS_WIRE_ERR_FLAGS          (-5)
#define HAPTICS_WIRE_ERR_RESERVED       (-6)
#define HAPTICS_WIRE_ERR_EFFECT         (-7)
#define HAPTICS_WIRE_ERR_SOURCE         (-8)
#define HAPTICS_WIRE_ERR_INTENSITY      (-9)
#define HAPTICS_WIRE_ERR_DURATION       (-10)
#define HAPTICS_WIRE_ERR_TIMESTAMP      (-11)

/* ------------------------------------------------------------------ */
/* Effects, sources, capabilities, and status codes                    */
/* ------------------------------------------------------------------ */

/* Canonical cross-platform haptic effect identifiers. */
typedef enum {
    HAPTICS_EFFECT_NONE           = 0,
    HAPTICS_EFFECT_IMPACT_LIGHT   = 1,  /* UIImpactFeedbackStyleLight (0) */
    HAPTICS_EFFECT_IMPACT_MEDIUM  = 2,  /* UIImpactFeedbackStyleMedium (1) */
    HAPTICS_EFFECT_IMPACT_HEAVY   = 3,  /* UIImpactFeedbackStyleHeavy (2) */
    HAPTICS_EFFECT_IMPACT_SOFT    = 4,  /* UIImpactFeedbackStyleSoft (3) */
    HAPTICS_EFFECT_IMPACT_RIGID   = 5,  /* UIImpactFeedbackStyleRigid (4) */
    HAPTICS_EFFECT_SELECTION      = 6,  /* UISelectionFeedbackGenerator */
    HAPTICS_EFFECT_NOTIFY_SUCCESS = 7,  /* UINotificationFeedbackTypeSuccess (0) */
    HAPTICS_EFFECT_NOTIFY_WARNING = 8,  /* UINotificationFeedbackTypeWarning (1) */
    HAPTICS_EFFECT_NOTIFY_ERROR   = 9,  /* UINotificationFeedbackTypeError (2) */
    HAPTICS_EFFECT_LEGACY_PEEK    = 10, /* AudioServicesPlaySystemSound(1519) */
    HAPTICS_EFFECT_LEGACY_POP     = 11, /* AudioServicesPlaySystemSound(1520) */
    HAPTICS_EFFECT_LEGACY_NOPE    = 12, /* AudioServicesPlaySystemSound(1521) */
    HAPTICS_EFFECT_LEGACY_VIBRATE = 13  /* AudioServicesPlaySystemSound(4095) */
} haptics_effect_t;

#define HAPTICS_EFFECT_MAX 13u

/* Origin API of a haptic event. */
typedef enum {
    HAPTICS_SOURCE_NONE         = 0,
    HAPTICS_SOURCE_IMPACT       = 1,
    HAPTICS_SOURCE_SELECTION    = 2,
    HAPTICS_SOURCE_NOTIFICATION = 3,
    HAPTICS_SOURCE_SYSTEM_SOUND = 4,
    HAPTICS_SOURCE_CORE_HAPTICS = 5,
    HAPTICS_SOURCE_DIRECT       = 6
} haptics_source_t;

#define HAPTICS_SOURCE_MAX 6u

/* Standard iOS UIImpactFeedbackStyle / UINotificationFeedbackType /
 * AudioServices SystemSoundID values (verified against 23G90). */
#define HAPTICS_UI_IMPACT_LIGHT     0
#define HAPTICS_UI_IMPACT_MEDIUM    1
#define HAPTICS_UI_IMPACT_HEAVY     2
#define HAPTICS_UI_IMPACT_SOFT      3
#define HAPTICS_UI_IMPACT_RIGID     4

#define HAPTICS_UI_NOTIFY_SUCCESS   0
#define HAPTICS_UI_NOTIFY_WARNING   1
#define HAPTICS_UI_NOTIFY_ERROR     2

#define HAPTICS_SSID_PEEK           1519u
#define HAPTICS_SSID_POP            1520u
#define HAPTICS_SSID_NOPE           1521u
#define HAPTICS_SSID_VIBRATE        4095u

/* Host capability bitmask helpers: bit N corresponds to effect N. */
#define HAPTICS_CAP_BIT(eff)        (1u << (uint32_t)(eff))
#define HAPTICS_CAP_NONE            0u
#define HAPTICS_CAP_ALL             (((1u << (HAPTICS_EFFECT_MAX + 1u)) - 1u) & ~1u)

/* Typical Android API 29+ device supporting VibrationEffect.createPredefined
 * (EFFECT_TICK / EFFECT_CLICK / EFFECT_HEAVY_CLICK / EFFECT_DOUBLE_CLICK)
 * plus one-shot fallback, without composition primitives for Soft/Rigid
 * or custom multi-pulse Warning/Error waveforms. */
#define HAPTICS_CAP_ANDROID_PREDEFINED \
    (HAPTICS_CAP_BIT(HAPTICS_EFFECT_IMPACT_LIGHT)  | \
     HAPTICS_CAP_BIT(HAPTICS_EFFECT_IMPACT_MEDIUM) | \
     HAPTICS_CAP_BIT(HAPTICS_EFFECT_IMPACT_HEAVY)  | \
     HAPTICS_CAP_BIT(HAPTICS_EFFECT_SELECTION)     | \
     HAPTICS_CAP_BIT(HAPTICS_EFFECT_NOTIFY_SUCCESS)| \
     HAPTICS_CAP_BIT(HAPTICS_EFFECT_LEGACY_VIBRATE))

/* Minimal Android device with a basic motor only (no predefined effects). */
#define HAPTICS_CAP_BASIC_VIBRATOR \
    (HAPTICS_CAP_BIT(HAPTICS_EFFECT_LEGACY_VIBRATE))

/* Default rate-limiting constants. */
#define HAPTICS_DEFAULT_MIN_INTERVAL_NS       15000000ULL /* 15 ms global */
#define HAPTICS_DEFAULT_SELECTION_INTERVAL_NS 40000000ULL /* 40 ms (matches 23G90) */
#define HAPTICS_DEFAULT_MAX_PER_SEC           20u         /* burst cap per 1 s */
#define HAPTICS_BURST_RING_CAP                64u

/* Result of triggering or resolving a haptic event. */
typedef enum {
    HAPTICS_STATUS_OK           = 0,  /* physically transmitted exact effect */
    HAPTICS_STATUS_FALLBACK     = 1,  /* physically transmitted supported fallback */
    HAPTICS_STATUS_DISABLED     = 2,  /* guest or host haptics disabled */
    HAPTICS_STATUS_RATE_LIMITED = 3,  /* suppressed by rate limiter */
    HAPTICS_STATUS_UNSUPPORTED  = 4,  /* host lacks effect and all fallbacks */
    HAPTICS_STATUS_OBSERVED     = 5,  /* observe-only capture (no vibration sent) */
    HAPTICS_STATUS_INVALID      = -1, /* invalid style, effect, source, or flags */
    HAPTICS_STATUS_SEND_ERROR   = -2, /* transport sink failed to accept packet */
    HAPTICS_STATUS_NO_TRANSPORT = -3  /* active mode with no connected transport */
} haptics_status_t;

/* 2D point matching CoreGraphics CGPoint on 64-bit iOS (HFA in d0/d1). */
typedef struct haptics_point {
    double x;
    double y;
} haptics_point_t;

/* Host-side API representation of a haptic event packet. Field-by-field
 * encoded onto the wire by haptics_encode_event(). */
typedef struct {
    uint32_t magic;            /* HAPTICS_WIRE_MAGIC */
    uint16_t version;          /* HAPTICS_WIRE_VERSION */
    uint16_t flags;            /* HAPTICS_FLAG_* */
    uint8_t  effect;           /* effective resolved haptics_effect_t */
    uint8_t  requested_effect; /* original iOS haptics_effect_t */
    uint8_t  source;           /* haptics_source_t */
    uint8_t  reserved;         /* must be 0 */
    float    intensity;        /* clamped to [0.0f, 1.0f] */
    uint32_t duration_ms;      /* hint for Android one-shot fallback */
    uint32_t seq;              /* monotonically increasing sequence number */
    int64_t  timestamp_ns;     /* CLOCK_MONOTONIC ns (>= 0) */
} haptics_event_t;

/* Diagnostic counters (zero-initialized in .bss).
 * emitted_count counts only packets physically accepted by a live transport;
 * observe-only captures increment observed_count separately. */
typedef struct {
    uint64_t emitted_count;
    uint64_t observed_count;
    uint64_t fallback_count;
    uint64_t rate_limited_count;
    uint64_t unsupported_count;
    uint64_t disabled_count;
    uint64_t invalid_count;
    uint64_t send_error_count;
    uint64_t no_transport_count;
    uint64_t per_effect[HAPTICS_EFFECT_MAX + 1u];
} haptics_stats_t;

/* Optional transport sink callback registered at runtime (never in a
 * static function-pointer table on arm64e). Returns 0 on success, -1 on
 * error. */
typedef int (*haptics_sink_fn)(const uint8_t *wire_buf, size_t wire_len,
                               const haptics_event_t *ev, void *ctx);

/* ------------------------------------------------------------------ */
/* Lifecycle and configuration                                         */
/* ------------------------------------------------------------------ */

/* Initialize the haptics bridge according to environment variables:
 *   IOSWINE_NO_HAPTICS=1 or IOSWINE_HAPTICS=0 -> disabled (no hooks).
 *   IOSWINE_HAPTICS=1         -> enabled; installs UIKit generator hooks.
 *   IOSWINE_HAPTICS_OBSERVE=1 -> observe-only; installs hooks, counts/logs
 *                                into observed_count without sending packets.
 *   IOSWINE_HAPTICS_TRACE=1   -> logs each haptic event to stderr (fd 2).
 * Safe to call repeatedly: retries hook installation until UIKit classes
 * appear when opt-in is active; instant no-op once installed or disabled.
 * Returns 0 if hooks are installed, -1 if disabled or classes not yet loaded. */
int haptics_init(void);

/* Install UIKit generator ObjC hooks directly (safe to retry once UIKitCore
 * classes are registered). Respects IOSWINE_NO_HAPTICS=1 and
 * IOSWINE_HAPTICS=0. Returns 0 when installed (or already installed), -1
 * when disabled or runtime symbols/classes are unavailable. */
int haptics_install_hooks(void);

/* Active-presenter lifecycle callbacks invoked by present.c (076):
 *   haptics_on_presenter_ready()        - records peer READY.flags capabilities
 *                                         and attempts opt-in haptics_init().
 *   haptics_on_presenter_disconnected() - clears presenter transport availability.
 *   haptics_tick()                      - cheap retry hook called on present/pump
 *                                         ticks until hooks install or disabled. */
void haptics_on_presenter_ready(uint32_t ready_flags);
void haptics_on_presenter_disconnected(void);
void haptics_tick(void);

/* 1 if at least one UIKit generator hook is installed, else 0. */
int haptics_hooks_installed(void);

/* Enable or disable guest haptic emission at runtime (default follows
 * haptics_init / 1 for direct API callers after reset). */
void haptics_set_enabled(int enabled);
int haptics_is_enabled(void);

/* Mirror Android host haptic availability / Settings.System toggle
 * (0 = Android disabled haptics or device has no vibrator). */
void haptics_set_host_enabled(int enabled);
int haptics_host_enabled(void);

/* Configure the bitmask of effects supported by the host/Android device
 * (default HAPTICS_CAP_ALL). */
void haptics_set_host_caps(uint32_t caps_mask);
uint32_t haptics_get_host_caps(void);

/* Configure rate limiting. Passing 0 for an interval disables that interval
 * check; passing 0 for max_per_sec disables the 1-second sliding burst cap.
 * Values above HAPTICS_BURST_RING_CAP are clamped to HAPTICS_BURST_RING_CAP. */
void haptics_set_rate_limit(uint64_t min_interval_ns,
                            uint64_t selection_interval_ns,
                            uint32_t max_per_sec);

/* Register (or clear with NULL) a runtime packet transport sink. */
void haptics_set_sink(haptics_sink_fn sink, void *ctx);

/* ------------------------------------------------------------------ */
/* Translation, clamping, capability resolution, and triggering        */
/* ------------------------------------------------------------------ */

/* Clamp intensity to canonical [0.0f, 1.0f]. NaN, -Inf, negative values,
 * and -0.0 become +0.0f; +Inf and values > 1.0 become 1.0f. */
float haptics_clamp_intensity(double intensity);

/* Map iOS enums and AudioServices SystemSoundIDs to haptics_effect_t.
 * Returns HAPTICS_EFFECT_NONE for unknown/non-haptic values. */
haptics_effect_t haptics_from_ui_impact_style(int64_t ui_style);
haptics_effect_t haptics_from_ui_notification_type(int64_t ui_type);
haptics_effect_t haptics_from_system_sound_id(uint32_t sound_id);

/* Suggested one-shot fallback duration in milliseconds (0 for invalid). */
uint32_t haptics_default_duration_ms(haptics_effect_t effect);

/* Static ASCII name for logging/diagnostics ("none" for invalid). */
const char *haptics_effect_name(haptics_effect_t effect);

/* Resolve a requested effect against host_caps using a deterministic
 * fallback chain. Returns:
 *   HAPTICS_STATUS_OK          - requested directly supported
 *   HAPTICS_STATUS_FALLBACK    - substituted supported fallback in *resolved_out
 *   HAPTICS_STATUS_UNSUPPORTED - no supported fallback in host_caps
 *   HAPTICS_STATUS_INVALID     - requested is not a valid effect */
haptics_status_t haptics_resolve_effect(haptics_effect_t requested,
                                        uint32_t host_caps,
                                        haptics_effect_t *resolved_out,
                                        int *used_fallback_out);

/* Core trigger entry point: validates, checks enabled/host_enabled,
 * resolves against host_caps, verifies transport availability in active
 * mode, applies rate limiting, clamps intensity, encodes wire packet,
 * updates stats, and forwards to sink/presenter. In observe-only mode
 * returns HAPTICS_STATUS_OBSERVED without vibrating. If emitted_out is
 * non-NULL and a packet was constructed, writes the event to *emitted_out. */
haptics_status_t haptics_trigger(haptics_effect_t effect,
                                 double intensity,
                                 haptics_source_t source,
                                 uint16_t extra_flags,
                                 haptics_event_t *emitted_out);

/* Convenience APIs matching iOS entry points. */
haptics_status_t haptics_trigger_impact(int64_t ui_style, double intensity);
haptics_status_t haptics_trigger_selection(void);
haptics_status_t haptics_trigger_notification(int64_t ui_type);
haptics_status_t haptics_trigger_system_sound(uint32_t sound_id);
haptics_status_t haptics_trigger_corehaptics_transient(double intensity,
                                                       double sharpness);

/* ------------------------------------------------------------------ */
/* Wire codec (freestanding, unaligned-safe, little-endian)            */
/* ------------------------------------------------------------------ */

/* Encode *ev into out[0..HAPTICS_WIRE_SIZE-1]. Validates all fields.
 * Returns HAPTICS_WIRE_SIZE (32) on success, 0 on error. */
size_t haptics_encode_event(uint8_t *out, size_t cap,
                            const haptics_event_t *ev);

/* Decode buf[0..len-1] into *out. Strictly validates length, magic,
 * version, flags (including RESPECT_SYSTEM_SETTINGS and FROM_SYSTEM_SOUND
 * consistency), reserved byte, effect/requested consistency, source,
 * IEEE-754 intensity in [+0.0f, 1.0f], duration_ms, and timestamp_ns >= 0.
 * Returns HAPTICS_WIRE_OK (0) on success, or HAPTICS_WIRE_ERR_* (< 0). */
int haptics_decode_event(const uint8_t *buf, size_t len,
                         haptics_event_t *out);

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

void haptics_get_stats(haptics_stats_t *out);
void haptics_reset_stats(void);

#ifdef HAPTICS_HOST_TEST
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    int64_t (*now_ns_fn)(void);
    int (*send_packet_fn)(const uint8_t *wire_buf, size_t wire_len,
                          const haptics_event_t *ev);
    void (*log_fn)(const char *msg, size_t len);
    uint64_t (*tid_fn)(void);
    int (*dsc_uuid_matches_23g90_fn)(void);
} haptics_test_ops_t;

void haptics_test_configure(const haptics_test_ops_t *ops);
void haptics_test_reset(void);

/* Installed hook IMP accessors so host tests can invoke swizzled methods
 * with exact matching signatures. */
void *haptics_test_imp_impact(void);
void *haptics_test_imp_impact_intensity(void);
void *haptics_test_imp_impact_location(void);
void *haptics_test_imp_impact_intensity_location(void);
void *haptics_test_imp_selection(void);
void *haptics_test_imp_selection_location(void);
void *haptics_test_imp_notification(void);
void *haptics_test_imp_notification_location(void);
#endif /* HAPTICS_HOST_TEST */

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_HAPTICS_H */
