/*
 * sysinfo.h - Device status, storage, installed build, and launcher actions
 *             for the ioswine-surface presenter.
 *
 * Pure C11 + POSIX; host-testable (probe parser + formatters need no Android).
 */
#ifndef IOSWINE_SYSINFO_H
#define IOSWINE_SYSINFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(ISWS_TEST_SESSION_DIR) && !defined(__ANDROID__)
#define ISWS_IOSWINE_DIR ISWS_TEST_SESSION_DIR
#else
#define ISWS_IOSWINE_DIR "/data/local/tmp/ioswine"
#endif
#define ISWS_LAUNCH_SCRIPT ISWS_IOSWINE_DIR "/launch.sh"
#define ISWS_LAST_LOG "/data/local/tmp/ioswine/last-run.log"

typedef enum {
    ISWS_APP_AIDOKU = 0, /* launcher default */
    ISWS_APP_YATTEE,
    ISWS_APP_FEATHER,
    ISWS_APP_COUNT
} isws_app_t;

/* Presenter Settings for one launch. Every field selects a fixed string;
 * nothing user-typed reaches the su command line. */
typedef enum {
    ISWS_RENDERER_GPU = 0, /* GPU classic when an operator-selected candidate exists */
    ISWS_RENDERER_CPU,     /* classic CPU renderer, even with a GPU candidate selected */
    ISWS_RENDERER_COUNT
} isws_renderer_t;

typedef enum {
    ISWS_SCREEN_1440X3200 = 0, /* @4x, guest default */
    ISWS_SCREEN_1080X2400,     /* @3x */
    ISWS_SCREEN_COUNT
} isws_screen_t;

typedef struct {
    isws_renderer_t renderer;
    isws_screen_t screen;
    uint8_t credits;   /* 1 or 2 AHB scanout credits (GPU only) */
    bool liquid_glass; /* SwiftUI/Solarium, CPU renderer only */
    bool trustd;
    bool playback;     /* Yattee GLES2 video + AAudio helpers (GPU only) */
    bool clipboard;    /* general pasteboard in the verified GPU runtime */
} isws_launch_opts_t;

#define ISWS_MAX_STAGED_BUNDLES 32
#define ISWS_BUNDLE_NAME_MAX 128

typedef struct {
    bool exists;
    int64_t size_bytes;
    int64_t mtime_sec;
    char sha256[65];
} isws_file_info_t;

typedef struct {
    bool probed;
    bool root_available;
    char selinux[32];

    /* Storage in KiB (-1 if unknown / missing). */
    isws_app_t storage_app; /* ISWS_APP_COUNT until a selection has been measured */
    int64_t bundle_kb;
    int64_t persistent_kb; /* Documents + Library, excluding Library/Caches */
    int64_t purgeable_kb;
    int64_t shared_runtime_kb; /* DSC, sysroot, loader, kernel shim and TLS sites */
    int64_t data_total_kb;
    int64_t data_avail_kb;

    /* Installed artifacts in /data/local/tmp/ioswine. */
    isws_file_info_t loader_info;
    isws_file_info_t dylib_info;
    char release_txt[1024];

    /* Loader runtime state. */
    bool loader_running;
    int32_t loader_pid;
    bool launch_sh_running, trustd_running, metal_helper_running, av_helper_running;
    int32_t launch_sh_pid, trustd_pid;
    int64_t session_age_s;
    int64_t log_start_epoch;

    /* Operator-selected GPU candidate (classic-gpu/selected), "" if none. */
    char gpu_selected[65];
    /* Bundle directory names found in the runtime directory ("Name.app"). */
    uint32_t staged_count;
    char staged[ISWS_MAX_STAGED_BUNDLES][ISWS_BUNDLE_NAME_MAX + 1];

    /* Last run parsed from last-run.log (plus presenter session fallback). */
    bool has_last_run;
    int32_t last_exit_code;  /* -1 if unknown */
    int64_t last_duration_s; /* -1 if unknown */
    int64_t last_frames;     /* -1 if unknown from log */
    char last_crash[160];
    char last_app[ISWS_BUNDLE_NAME_MAX + 8]; /* includes the dynamic "bundle-" prefix */
    char last_settings[192]; /* launch.sh "settings: ..." line, without the prefix */
    bool last_gpu_session;   /* "classic GPU scanout requested" */
    bool last_trustd_active; /* "trustd broker active" */
    bool last_playback_ready; /* "Yattee playback helpers ready" */
    bool last_playback_failed; /* a GLES or AAudio helper failed or exited */
    bool last_clipboard_ready; /* guest loader confirmed the NSXPC listener */
    int32_t clipboard_guest_pid; /* verified launch's PID, matched against the ISWS peer */
    char log_tail[12288];
} isws_sysinfo_t;

/* Reset struct to unknown defaults. */
void isws_sysinfo_init(isws_sysinfo_t *info);

/* Parse captured stdout of the probe shell command into *out. */
void isws_sysinfo_parse_probe(isws_sysinfo_t *out, const char *probe_output);

/* Collect device stats and selected app usage (each su command has a 5s
 * timeout; falls back to direct getenforce + statvfs without root). */
void isws_sysinfo_collect(isws_sysinfo_t *out, isws_app_t app);
/* Refresh just session processes, log metadata and the bounded tail, preserving storage/build data. */
bool isws_sysinfo_collect_live(isws_sysinfo_t *info);

/* Fixed display name, launch.sh key and default su command for each app;
 * NULL for invalid IDs. */
const char *isws_app_name(isws_app_t app);
const char *isws_app_key(isws_app_t app);
const char *isws_launch_cmd(isws_app_t app);

/* Launch Settings: defaults, validation, and their fixed launch.sh spellings. */
void isws_launch_opts_default(isws_launch_opts_t *opts);
bool isws_launch_opts_valid(const isws_launch_opts_t *opts);
const char *isws_renderer_name(isws_renderer_t renderer); /* "gpu" / "cpu" */
const char *isws_screen_name(isws_screen_t screen);       /* "1440x3200@4" / "1080x2400@3" */

/* su command exporting the validated Settings, then exec launch.sh <app>.
 * False for invalid input or a short buffer (buf is then empty). */
bool isws_format_launch_cmd(isws_app_t app, const isws_launch_opts_t *opts,
                            char *buf, size_t cap);

/* Run the formatted command via `su -c`. Blocks until the launched script
 * exits. Returns child exit code (0 on success, -1 on spawn/su failure or
 * invalid Settings). */
int isws_launch_app_blocking(isws_app_t app, const isws_launch_opts_t *opts, int cancel_fd, const char *gate,
                             char *err_buf, size_t err_cap);

/* Stop the staged session and restore SELinux Enforcing via `su -c`.
 * Returns 0 on success, -1 on failure. */
int isws_stop_loader(char *err_buf, size_t err_cap);

/* Empty the app's Library/Caches and tmp with the APK's storage helper
 * (never following links or crossing mounts). Only call with the guest
 * stopped. Returns 0 on success; *freed_kb is -1 when unknown. */
int isws_purge_app_cache(isws_app_t app, int64_t *freed_kb);

/* App icons of staged bundles. A bundle name is [A-Za-z0-9._-]+ ending in
 * ".app", at most 128 bytes, not starting with '.' or '-' and without "..". */
#define ISWS_APP_ICON_MAX (256u * 1024u)
bool isws_app_bundle_name_valid(const char *bundle_name);

/* Shell command printing "ICON_BEGIN", the base64 of the bundle's best home
 * screen icon (a regular file of at most ISWS_APP_ICON_MAX bytes, never a
 * symlink), then "ICON_END". False for an invalid name or a short buffer. */
bool isws_format_icon_cmd(const char *dir, const char *bundle_name, char *buf, size_t cap);

/* Decode that command's output into a PNG of at most cap bytes. */
bool isws_parse_icon_output(const char *output, uint8_t *out, size_t cap, size_t *out_len);

/* Read the icon from ISWS_IOSWINE_DIR/<bundle_name>/ via `su -c` (5s timeout).
 * Blocks; never call it on a UI thread. */
bool isws_sysinfo_read_app_icon(const char *bundle_name, uint8_t *out, size_t cap, size_t *out_len);

/* Formatting helpers (always NUL-terminated). */
void isws_fmt_kb(int64_t kb, char *buf, size_t cap);
void isws_fmt_bytes(int64_t bytes, char *buf, size_t cap);
void isws_fmt_epoch(int64_t epoch_sec, char *buf, size_t cap);
void isws_fmt_duration(int64_t sec, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_SYSINFO_H */
