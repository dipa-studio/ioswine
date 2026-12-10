/*
 * presenter.h - Activity-facing API of the presenter core (server.c).
 *
 * presenter_jni.c is the only production caller. Unless noted, call from
 * the Activity's UI thread (a Looper thread: AChoreographer and the
 * FrameTimeline owner are bound to it).
 */
#ifndef ISWS_PRESENTER_H
#define ISWS_PRESENTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "presenter_host.h"
#include "sysinfo.h"
#include "touch_input.h"

/* Start the socket servers, scanout listener, probe and vsync for this
 * Activity. False if another Activity is still attached. */
bool presenter_attach(struct isws_host *host);
/* Stop and join every worker that may call into the Activity. The host and
 * its activity reference may be released afterwards. */
void presenter_detach(void);
/* One APP_CMD_* lifecycle/window command for the attached host. */
void presenter_command(int32_t cmd);

/* Raw Android action (MotionEvent.getAction()) plus the decoded motion.
 * Returns true when the event reached the guest mapper. */
bool presenter_motion(int32_t android_action, const ti_motion_t *motion);
/* KeyEvent code/action/repeat. True when consumed for the guest. */
bool presenter_key(int32_t keycode, int32_t action, int32_t repeat);
/* The Java launcher covers the guest view (false) or reveals it (true). */
void presenter_set_viewer_visible(bool visible);

bool presenter_select_app(isws_app_t app);
bool presenter_launch(isws_app_t app, const isws_launch_opts_t *opts);
bool presenter_stop(bool force);
void presenter_probe_launch(void);
/* Re-probe device state; storage_mask (1 << isws_app_t) also re-measures apps. */
void presenter_refresh(uint32_t storage_mask);
bool presenter_purge_cache(isws_app_t app);

/* NUL-terminated ASCII JSON (non-ASCII escaped); returns the length, or 0
 * if cap is too small. */
size_t presenter_state_json(char *buf, size_t cap);
size_t presenter_log_json(char *buf, size_t cap);

/* Called (from any presenter thread, no locks held) after a state change
 * the launcher should show without waiting for its next poll. */
void presenter_set_listener(void (*listener)(void));

#endif
