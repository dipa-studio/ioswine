/*
 * Implementations for the host-test Android stubs (see stubs/android/).
 * Test-only: never compiled into the APK.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "android/log.h"
#include "android/native_window.h"
#include "android/configuration.h"
#include "android/native_activity.h"
#include "android/choreographer.h"
#include "presenter_host.h"
#include "protocol.h"
#include "document_picker.h"
#include "safari_bridge.h"
#include "media_export_bridge.h"

/* ------------------------------------------------------------------ */
/* Log capture                                                        */
/* ------------------------------------------------------------------ */

static char g_log_buf[65536];
static size_t g_log_len;

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    char line[1024];
    va_list ap;
    int n;
    (void)prio;
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    fprintf(stderr, "[%s] %s\n", tag ? tag : "?", line);
    /* Keep a searchable copy (truncate, never overflow). */
    if (g_log_len < sizeof(g_log_buf) - 1) {
        size_t avail = sizeof(g_log_buf) - 1 - g_log_len;
        size_t w = (size_t)n < avail ? (size_t)n : avail;
        memcpy(g_log_buf + g_log_len, line, w);
        g_log_len += w;
        g_log_buf[g_log_len] = '\0';
        if (g_log_len + 1 < sizeof(g_log_buf)) {
            g_log_buf[g_log_len++] = '\n';
            g_log_buf[g_log_len] = '\0';
        }
    }
    return n;
}

void test_log_reset(void) {
    g_log_len = 0;
    g_log_buf[0] = '\0';
}

int test_log_contains(const char *substr) {
    return strstr(g_log_buf, substr) != NULL;
}

/* ------------------------------------------------------------------ */
/* Fake window                                                        */
/* ------------------------------------------------------------------ */

ANativeWindow *test_window_create(int32_t width, int32_t height) {
    ANativeWindow *win = (ANativeWindow *)calloc(1, sizeof(*win));
    if (!win) return NULL;
    win->width = width;
    win->height = height;
    win->format = WINDOW_FORMAT_RGBA_8888;
    win->refcount = 1;
    return win;
}

void test_window_resize(ANativeWindow *window, int32_t width, int32_t height) {
    if (!window) return;
    window->width = width;
    window->height = height;
}

void test_window_destroy(ANativeWindow *window) {
    if (!window) return;
    free(window->bits);
    free(window);
}

int32_t ANativeWindow_getWidth(ANativeWindow *window) {
    return window ? window->width : 0;
}

int32_t ANativeWindow_getHeight(ANativeWindow *window) {
    return window ? window->height : 0;
}

int32_t ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width,
                                         int32_t height, int32_t format) {
    if (!window) return -1;
    window->buf_w = width;
    window->buf_h = height;
    window->format = format;
    return 0;
}

int32_t ANativeWindow_lock(ANativeWindow *window, ANativeWindow_Buffer *outBuffer,
                           void *inOutDirtyBounds) {
    size_t need;
    (void)inOutDirtyBounds;
    if (!window || !outBuffer) return -1;
    int32_t width = window->buf_w ? window->buf_w : window->width;
    int32_t height = window->buf_h ? window->buf_h : window->height;
    need = (size_t)(width > 0 ? width : 1) * (size_t)(height > 0 ? height : 1);
    if (need > window->bits_cap) {
        uint32_t *nb = (uint32_t *)realloc(window->bits, need * sizeof(uint32_t));
        if (!nb) return -1;
        memset(nb + window->bits_cap, 0xcc, (need - window->bits_cap) * sizeof(*nb));
        window->bits = nb;
        window->bits_cap = need;
    }
    outBuffer->bits = window->bits;
    outBuffer->width = width;
    outBuffer->height = height;
    outBuffer->stride = width;
    outBuffer->format = WINDOW_FORMAT_RGBA_8888;
    return 0;
}

int32_t ANativeWindow_unlockAndPost(ANativeWindow *window) {
    (void)window;
    return 0;
}

void ANativeWindow_acquire(ANativeWindow *window) {
    if (window) window->refcount++;
}

void ANativeWindow_release(ANativeWindow *window) {
    if (window && window->refcount > 0) window->refcount--;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                      */
/* ------------------------------------------------------------------ */

AConfiguration *test_config_create(int32_t orientation) {
    AConfiguration *cfg = (AConfiguration *)calloc(1, sizeof(*cfg));
    if (!cfg) return NULL;
    cfg->orientation = orientation;
    return cfg;
}

int32_t AConfiguration_getOrientation(AConfiguration *config) {
    return config ? config->orientation : ACONFIGURATION_ORIENTATION_PORT;
}

int32_t AConfiguration_getDensity(AConfiguration *config) {
    return config ? config->density : 0;
}

/* ------------------------------------------------------------------ */
/* Choreographer (counting stub)                                      */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Fake JNI VM / View.performHapticFeedback stub (076 host test)       */
/* ------------------------------------------------------------------ */

static test_jni_haptic_state_t *g_jni_st;
static int g_jni_tok_activity_obj;
static int g_jni_tok_activity_cls;
static int g_jni_tok_window_obj;
static int g_jni_tok_window_cls;
static int g_jni_tok_decor_obj;
static int g_jni_tok_view_cls;
static int g_jni_tok_mid_get_window;
static int g_jni_tok_mid_peek_decor;
static int g_jni_tok_mid_perform;
static int g_jni_pending_exc;

static jclass stub_get_object_class(JNIEnv *env, jobject obj) {
    (void)env;
    if (!g_jni_st) return NULL;
    if (obj == &g_jni_tok_activity_obj) {
        g_jni_st->local_refs_outstanding++;
        return &g_jni_tok_activity_cls;
    }
    if (obj == &g_jni_tok_window_obj) {
        g_jni_st->local_refs_outstanding++;
        return &g_jni_tok_window_cls;
    }
    if (obj == &g_jni_tok_decor_obj) {
        g_jni_st->local_refs_outstanding++;
        return &g_jni_tok_view_cls;
    }
    return NULL;
}

static jmethodID stub_get_method_id(JNIEnv *env, jclass cls,
                                    const char *name, const char *sig) {
    (void)env;
    if (!name || !sig) return NULL;
    if (cls == &g_jni_tok_activity_cls &&
        strcmp(name, "getWindow") == 0 &&
        strcmp(sig, "()Landroid/view/Window;") == 0) {
        return &g_jni_tok_mid_get_window;
    }
    if (cls == &g_jni_tok_window_cls &&
        strcmp(name, "peekDecorView") == 0 &&
        strcmp(sig, "()Landroid/view/View;") == 0) {
        return &g_jni_tok_mid_peek_decor;
    }
    if (cls == &g_jni_tok_view_cls &&
        strcmp(name, "performHapticFeedback") == 0 &&
        strcmp(sig, "(I)Z") == 0) {
        return &g_jni_tok_mid_perform;
    }
    return NULL;
}

static jobject stub_call_object_method(JNIEnv *env, jobject obj,
                                       jmethodID mid, ...) {
    (void)env;
    if (!g_jni_st) return NULL;
    if (obj == &g_jni_tok_activity_obj && mid == &g_jni_tok_mid_get_window) {
        g_jni_st->local_refs_outstanding++;
        return &g_jni_tok_window_obj;
    }
    if (obj == &g_jni_tok_window_obj && mid == &g_jni_tok_mid_peek_decor) {
        if (g_jni_st->peek_decor_returns_null) return NULL;
        g_jni_st->local_refs_outstanding++;
        return &g_jni_tok_decor_obj;
    }
    return NULL;
}

static jboolean stub_call_boolean_method(JNIEnv *env, jobject obj,
                                         jmethodID mid, ...) {
    va_list ap;
    jint arg;
    (void)env;
    if (!g_jni_st || obj != &g_jni_tok_decor_obj ||
        mid != &g_jni_tok_mid_perform) {
        return JNI_FALSE;
    }
    va_start(ap, mid);
    arg = va_arg(ap, jint);
    va_end(ap);
    g_jni_st->perform_calls++;
    g_jni_st->last_feedback_const = (int)arg;
    if (g_jni_st->throw_on_perform) {
        g_jni_pending_exc = 1;
        return JNI_FALSE;
    }
    return g_jni_st->perform_return_val ? JNI_TRUE : JNI_FALSE;
}

static jboolean stub_exception_check(JNIEnv *env) {
    (void)env;
    return g_jni_pending_exc ? JNI_TRUE : JNI_FALSE;
}

static void stub_exception_clear(JNIEnv *env) {
    (void)env;
    if (g_jni_pending_exc && g_jni_st) g_jni_st->exceptions_cleared++;
    g_jni_pending_exc = 0;
}

static void stub_delete_local_ref(JNIEnv *env, jobject ref) {
    (void)env;
    if (ref && g_jni_st) g_jni_st->local_refs_outstanding--;
}

static const struct JNINativeInterface_ g_stub_jni_iface = {
    .GetObjectClass = stub_get_object_class,
    .GetMethodID = stub_get_method_id,
    .CallObjectMethod = stub_call_object_method,
    .CallBooleanMethod = stub_call_boolean_method,
    .ExceptionCheck = stub_exception_check,
    .ExceptionClear = stub_exception_clear,
    .DeleteLocalRef = stub_delete_local_ref,
};

static JNIEnv g_stub_jni_env = &g_stub_jni_iface;

static jint stub_attach_thread(JavaVM *vm, JNIEnv **p_env, void *thr_args) {
    (void)vm;
    (void)thr_args;
    if (g_jni_st) g_jni_st->attach_count++;
    if (p_env) *p_env = &g_stub_jni_env;
    return JNI_OK;
}

static jint stub_detach_thread(JavaVM *vm) {
    (void)vm;
    if (g_jni_st) g_jni_st->detach_count++;
    return JNI_OK;
}

static jint stub_get_env(JavaVM *vm, void **env, jint version) {
    (void)vm;
    (void)version;
    if (g_jni_st && g_jni_st->get_env_returns_detached) {
        if (env) *env = NULL;
        return JNI_EDETACHED;
    }
    if (env) *env = &g_stub_jni_env;
    return JNI_OK;
}

static const struct JNIInvokeInterface_ g_stub_vm_iface = {
    .AttachCurrentThread = stub_attach_thread,
    .DetachCurrentThread = stub_detach_thread,
    .GetEnv = stub_get_env,
};

static JavaVM g_stub_java_vm = &g_stub_vm_iface;

void test_jni_haptic_init(ANativeActivity *act, test_jni_haptic_state_t *st) {
    g_jni_st = st;
    g_jni_pending_exc = 0;
    if (st) {
        memset(st, 0, sizeof(*st));
        st->get_env_returns_detached = 1;
        st->perform_return_val = JNI_TRUE;
        st->last_feedback_const = -999;
    }
    if (act) {
        act->vm = &g_stub_java_vm;
        act->env = &g_stub_jni_env;
        act->clazz = &g_jni_tok_activity_obj;
    }
}

static AChoreographer g_choreographer;

AChoreographer *AChoreographer_getInstance(void) {
    return &g_choreographer;
}

int test_vsync_posts;
void AChoreographer_postFrameCallback64(AChoreographer *choreographer,
                                        AChoreographer_frameCallback64 callback,
                                        void *data) {
    (void)choreographer;
    (void)callback;
    (void)data;
    ++test_vsync_posts;
}

static AChoreographer_frameCallback64 delayed_frame;
static void *delayed_frame_data;
uint32_t test_delayed_frame_ms;

void AChoreographer_postFrameCallbackDelayed64(AChoreographer *choreographer,
                                               AChoreographer_frameCallback64 callback,
                                               void *data, uint32_t delayMillis) {
    (void)choreographer;
    if (delayed_frame || !delayMillis) abort();
    delayed_frame = callback;
    delayed_frame_data = data;
    test_delayed_frame_ms = delayMillis;
}

void test_run_delayed_frame(void) {
    AChoreographer_frameCallback64 callback = delayed_frame;
    if (!callback) abort();
    delayed_frame = NULL;
    test_delayed_frame_ms = 0;
    callback(0, delayed_frame_data);
}
int64_t test_picker_ticket;
isws_app_t test_picker_app;
bool document_picker_open(ANativeActivity *activity, int64_t ticket, isws_app_t app) {
    (void)activity;
    test_picker_ticket = ticket;
    test_picker_app = app;
    return true;
}

int64_t test_guest_picker_ticket;
isws_app_t test_guest_picker_app;
uint64_t test_guest_picker_req_id;
char test_guest_picker_mime[130];
int test_guest_picker_calls;
bool test_guest_picker_fail;
bool document_picker_open_guest(ANativeActivity *activity, int64_t ticket,
                                isws_app_t app, uint64_t request_id, const char *mime) {
    (void)activity;
    test_guest_picker_calls++;
    test_guest_picker_ticket = ticket;
    test_guest_picker_app = app;
    test_guest_picker_req_id = request_id;
    snprintf(test_guest_picker_mime, sizeof(test_guest_picker_mime), "%s", mime ? mime : "");
    return !test_guest_picker_fail;
}

int64_t test_safari_ticket;
uint64_t test_safari_req_id;
char test_safari_url[ISWS_SAFARI_MAX_URL + 1];
int test_safari_calls;
bool test_safari_fail;
bool safari_bridge_open(ANativeActivity *activity, int64_t ticket,
                        uint64_t request_id, const char *url) {
    (void)activity;
    test_safari_calls++;
    test_safari_ticket = ticket;
    test_safari_req_id = request_id;
    snprintf(test_safari_url, sizeof(test_safari_url), "%s", url ? url : "");
    return !test_safari_fail;
}

int64_t test_auth_ticket;
uint64_t test_auth_req_id;
uint32_t test_auth_flags;
uint8_t test_auth_cb_type;
char test_auth_url[ISWS_AUTH_MAX_URL + 1];
char test_auth_cb_a[ISWS_AUTH_MAX_HOST + 1];
char test_auth_cb_b[ISWS_AUTH_MAX_PATH + 1];
int test_auth_calls;
bool test_auth_fail;
bool auth_bridge_open(ANativeActivity *activity, int64_t ticket,
                      uint64_t request_id, uint32_t flags,
                      uint8_t callback_type, const char *url,
                      const char *callback_a, const char *callback_b) {
    (void)activity;
    test_auth_calls++;
    test_auth_ticket = ticket;
    test_auth_req_id = request_id;
    test_auth_flags = flags;
    test_auth_cb_type = callback_type;
    snprintf(test_auth_url, sizeof(test_auth_url), "%s", url ? url : "");
    snprintf(test_auth_cb_a, sizeof(test_auth_cb_a), "%s", callback_a ? callback_a : "");
    snprintf(test_auth_cb_b, sizeof(test_auth_cb_b), "%s", callback_b ? callback_b : "");
    return !test_auth_fail;
}

/* media_export_bridge.c is linked for real; only its Activity hand-off is faked. */
int test_media_opens;
int64_t test_media_ticket;
isws_app_t test_media_app;
bool meb_open_export(ANativeActivity *activity, int64_t ticket, isws_app_t app, const esb_export_open_t *req) {
    (void)activity; (void)req;
    test_media_ticket = ticket;
    test_media_app = app;
    test_media_opens++;
    return true;
}
bool meb_open_share(ANativeActivity *activity, int64_t ticket, isws_app_t app, const esb_share_open_t *req) {
    (void)activity; (void)req;
    test_media_ticket = ticket;
    test_media_app = app;
    test_media_opens++;
    return true;
}
bool meb_open_photo_pick(ANativeActivity *activity, int64_t ticket, isws_app_t app, uint64_t request_id,
                         unsigned filter, unsigned limit) {
    (void)activity; (void)request_id; (void)filter; (void)limit;
    test_media_ticket = ticket;
    test_media_app = app;
    test_media_opens++;
    return true;
}
bool meb_open_media_save(ANativeActivity *activity, int64_t ticket, isws_app_t app, const photo_message *req) {
    (void)activity; (void)req;
    test_media_ticket = ticket;
    test_media_app = app;
    test_media_opens++;
    return true;
}
