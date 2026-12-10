/*
 * presenter_host.h - What the presenter core (server.c) needs from its
 * Android Activity. presenter_jni.c fills it from a standard Activity
 * hosting one SurfaceView; host tests fill it directly.
 *
 * The lifecycle command names match the NativeActivity glue this
 * replaces, so the tested window/geometry/visibility state machine in
 * server.c is unchanged.
 */
#ifndef ISWS_PRESENTER_HOST_H
#define ISWS_PRESENTER_HOST_H

#include <android/configuration.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/rect.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

enum {
    APP_CMD_INIT_WINDOW = 1,
    APP_CMD_TERM_WINDOW,
    APP_CMD_WINDOW_RESIZED,
    APP_CMD_CONTENT_RECT_CHANGED,
    APP_CMD_GAINED_FOCUS,
    APP_CMD_LOST_FOCUS,
    APP_CMD_CONFIG_CHANGED,
    APP_CMD_START,
    APP_CMD_RESUME,
    APP_CMD_PAUSE,
    APP_CMD_STOP,
    APP_CMD_DESTROY,
};

struct isws_host {
    /* Only vm and clazz (a global reference to the current Activity) are
     * used: requestDocument, requestGuestDocument, openSafariUrl and
     * View.performHapticFeedback are ordinary Java calls on it. */
    ANativeActivity *activity;
    AConfiguration *config;     /* density and orientation */
    ANativeWindow *window;      /* the guest SurfaceView's window, or NULL */
    ARect contentRect;          /* window pixels clear of system bars; guarded by mutex */
    bool insets_exact;          /* the Activity measured every inset: no gesture guess */
    /* The window runs under translucent system bars (guarded by mutex):
     * the portrait guest is placed so its own safe area, not its content,
     * sits under bars_top / bars_bottom pixels of status and navigation bar. */
    bool edge_to_edge;
    int32_t bars_top, bars_bottom;
    pthread_mutex_t mutex;
    /* Optional Activity hooks. Called without presenter locks held. */
    void (*soft_input)(struct isws_host *host, bool show);
};

#endif
