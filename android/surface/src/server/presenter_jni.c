/*
 * presenter_jni.c - PresenterActivity's native methods: a standard
 * Activity with one guest SurfaceView drives the presenter core
 * (server.c) through presenter.h. Android only.
 */
#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "presenter.h"

#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "ioswine-surface", __VA_ARGS__)
#define ENTRY(method) JNICALL Java_org_ioswine_surface_PresenterActivity_##method

static struct isws_host g_host = {.mutex = PTHREAD_MUTEX_INITIALIZER, .insets_exact = true};
static ANativeActivity g_activity;
static JavaVM *g_vm;
static jclass g_class;            /* process lifetime: static callbacks only */
static jmethodID g_state_changed; /* static void onNativeStateChanged() */

/* Any presenter thread, no locks held. Only a static method: it is safe
 * even while an Activity is being destroyed or recreated. */
static void state_listener(void) {
    JNIEnv *env = NULL;
    if (!g_vm || !g_class || !g_state_changed) return;
    jint got = (*g_vm)->GetEnv(g_vm, (void **)&env, JNI_VERSION_1_6);
    bool attached = false;
    if (got == JNI_EDETACHED) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK) return;
        attached = true;
    } else if (got != JNI_OK) {
        return;
    }
    (*env)->CallStaticVoidMethod(env, g_class, g_state_changed);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (attached) (*g_vm)->DetachCurrentThread(g_vm);
}

/* Guest reader thread; the Activity posts to its UI thread. */
static void soft_input(struct isws_host *host, bool show) {
    ANativeActivity *activity = host ? host->activity : NULL;
    if (!activity || !activity->vm || !activity->clazz) return;
    JavaVM *vm = activity->vm;
    JNIEnv *env = NULL;
    bool attached = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attached && (*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return;
    if (!env) return;
    jclass cls = (*env)->GetObjectClass(env, activity->clazz);
    jmethodID mid = cls ? (*env)->GetMethodID(env, cls, "requestSoftInput", "(Z)V") : NULL;
    if (mid) (*env)->CallVoidMethod(env, activity->clazz, mid, (jboolean)show);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attached) (*vm)->DetachCurrentThread(vm);
}

static void set_config(jint density, jboolean landscape) {
    if (!g_host.config) g_host.config = AConfiguration_new();
    if (!g_host.config) return;
    AConfiguration_setDensity(g_host.config, density > 0 && density < 65535 ? density : 0);
    AConfiguration_setOrientation(g_host.config, landscape ? ACONFIGURATION_ORIENTATION_LAND
                                                           : ACONFIGURATION_ORIENTATION_PORT);
}

JNIEXPORT jboolean ENTRY(nativeAttach)(JNIEnv *env, jobject thiz, jint density, jboolean landscape) {
    if (g_activity.clazz) return JNI_FALSE; /* the previous Activity has not detached */
    if (!g_class) {
        jclass cls = (*env)->GetObjectClass(env, thiz);
        g_class = cls ? (*env)->NewGlobalRef(env, cls) : NULL;
        if (cls) (*env)->DeleteLocalRef(env, cls);
        g_state_changed = g_class ? (*env)->GetStaticMethodID(env, g_class, "onNativeStateChanged", "()V") : NULL;
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            g_state_changed = NULL;
        }
    }
    if ((*env)->GetJavaVM(env, &g_vm) != JNI_OK) return JNI_FALSE;
    g_activity = (ANativeActivity){.vm = g_vm, .clazz = (*env)->NewGlobalRef(env, thiz)};
    if (!g_activity.clazz) return JNI_FALSE;
    set_config(density, landscape);
    g_host.activity = &g_activity;
    g_host.soft_input = soft_input;
    presenter_set_listener(state_listener);
    if (!presenter_attach(&g_host)) {
        g_host.activity = NULL;
        (*env)->DeleteGlobalRef(env, g_activity.clazz);
        g_activity = (ANativeActivity){0};
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

static void drop_window(void) {
    if (!g_host.window) return;
    presenter_command(APP_CMD_TERM_WINDOW);
    ANativeWindow_release(g_host.window);
    g_host.window = NULL;
}

JNIEXPORT void ENTRY(nativeDetach)(JNIEnv *env, jobject thiz) {
    (void)thiz;
    if (!g_activity.clazz) return;
    drop_window();
    presenter_command(APP_CMD_DESTROY);
    presenter_detach(); /* joins every thread that calls the Activity instance */
    g_host.activity = NULL;
    (*env)->DeleteGlobalRef(env, g_activity.clazz);
    g_activity = (ANativeActivity){0};
}

JNIEXPORT void ENTRY(nativeSurfaceChanged)(JNIEnv *env, jobject thiz, jobject surface, jint width, jint height) {
    (void)thiz;
    if (!g_activity.clazz || !surface || width <= 0 || height <= 0) return;
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (!window) return;
    pthread_mutex_lock(&g_host.mutex);
    g_host.contentRect = (ARect){0, 0, width, height}; /* the view already avoids every inset */
    pthread_mutex_unlock(&g_host.mutex);
    if (window == g_host.window) {
        ANativeWindow_release(window);
        presenter_command(APP_CMD_WINDOW_RESIZED);
        return;
    }
    drop_window();
    g_host.window = window;
    presenter_command(APP_CMD_INIT_WINDOW);
}

JNIEXPORT void ENTRY(nativeSurfaceDestroyed)(JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    drop_window();
}

/* The viewer runs edge to edge: top/bottom are the stable status and
 * navigation bar heights (pixels) drawn over the guest SurfaceView. */
JNIEXPORT void ENTRY(nativeSystemBars)(JNIEnv *env, jobject thiz, jint top, jint bottom) {
    (void)env; (void)thiz;
    if (!g_activity.clazz) return;
    pthread_mutex_lock(&g_host.mutex);
    bool changed = !g_host.edge_to_edge || g_host.bars_top != top || g_host.bars_bottom != bottom;
    g_host.edge_to_edge = true;
    g_host.bars_top = top > 0 ? top : 0;
    g_host.bars_bottom = bottom > 0 ? bottom : 0;
    pthread_mutex_unlock(&g_host.mutex);
    if (changed && g_host.window) presenter_command(APP_CMD_CONTENT_RECT_CHANGED);
}

JNIEXPORT void ENTRY(nativeConfig)(JNIEnv *env, jobject thiz, jint density, jboolean landscape) {
    (void)env; (void)thiz;
    if (!g_activity.clazz) return;
    set_config(density, landscape);
    presenter_command(APP_CMD_CONFIG_CHANGED);
}

JNIEXPORT void ENTRY(nativeLifecycle)(JNIEnv *env, jobject thiz, jint cmd) {
    (void)env; (void)thiz;
    if (!g_activity.clazz) return;
    switch (cmd) {
        case APP_CMD_START: case APP_CMD_RESUME: case APP_CMD_PAUSE: case APP_CMD_STOP:
        case APP_CMD_GAINED_FOCUS: case APP_CMD_LOST_FOCUS:
            presenter_command(cmd);
            break;
        default:
            LOGW("ignored lifecycle command %d", (int)cmd);
            break;
    }
}

JNIEXPORT void ENTRY(nativeViewerVisible)(JNIEnv *env, jclass cls, jboolean visible) {
    (void)env; (void)cls;
    presenter_set_viewer_visible(visible);
}

/* xy and history: x, y pairs per pointer; history samples oldest first. */
JNIEXPORT jboolean ENTRY(nativeTouch)(JNIEnv *env, jclass cls, jint action, jint count, jintArray ids,
                                      jfloatArray xy, jfloatArray pressure, jint history, jfloatArray hxy,
                                      jlongArray times_ns) {
    (void)cls;
    if (count <= 0 || !ids || !xy || !pressure || !times_ns || history < 0 || history > (jint)TI_MAX_HISTORY ||
        (*env)->GetArrayLength(env, times_ns) < history + 1) return JNI_FALSE;
    jsize n = count < (jint)ISWS_MAX_POINTERS ? count : (jsize)ISWS_MAX_POINTERS;
    jint id[ISWS_MAX_POINTERS];
    jfloat pos[2 * ISWS_MAX_POINTERS], force[ISWS_MAX_POINTERS];
    jlong times[TI_MAX_HISTORY + 1];
    if ((*env)->GetArrayLength(env, ids) < n || (*env)->GetArrayLength(env, xy) < 2 * n ||
        (*env)->GetArrayLength(env, pressure) < n) return JNI_FALSE;
    (*env)->GetIntArrayRegion(env, ids, 0, n, id);
    (*env)->GetFloatArrayRegion(env, xy, 0, 2 * n, pos);
    (*env)->GetFloatArrayRegion(env, pressure, 0, n, force);
    (*env)->GetLongArrayRegion(env, times_ns, 0, history + 1, times);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return JNI_FALSE;
    }
    ti_motion_t m;
    memset(&m, 0, sizeof(m));
    m.timestamp_ns = times[history];
    m.pointer_count = (uint32_t)n;
    for (jsize i = 0; i < n; ++i) {
        m.pointers[i] = (ti_pointer_t){(uint32_t)id[i], pos[2 * i], pos[2 * i + 1], force[i]};
    }
    if (history && hxy && (*env)->GetArrayLength(env, hxy) >= (int64_t)history * 2 * count) {
        jfloat past[2 * ISWS_MAX_POINTERS];
        for (jsize h = 0; h < history; ++h) {
            (*env)->GetFloatArrayRegion(env, hxy, h * 2 * count, 2 * n, past);
            m.hist_time_ns[h] = times[h];
            for (jsize i = 0; i < n; ++i) {
                m.hist_x[h][i] = past[2 * i];
                m.hist_y[h][i] = past[2 * i + 1];
            }
        }
        m.history_count = (uint32_t)history;
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return JNI_FALSE;
    }
    return presenter_motion(action, &m);
}

JNIEXPORT jboolean ENTRY(nativeKey)(JNIEnv *env, jclass cls, jint code, jint action, jint repeat) {
    (void)env; (void)cls;
    return presenter_key(code, action, repeat);
}

JNIEXPORT jboolean ENTRY(nativeSelectApp)(JNIEnv *env, jclass cls, jint app) {
    (void)env; (void)cls;
    return presenter_select_app((isws_app_t)app);
}

JNIEXPORT jboolean ENTRY(nativeLaunch)(JNIEnv *env, jclass cls, jint app, jint renderer, jint screen,
                                       jint credits, jboolean glass, jboolean trustd, jboolean playback, jboolean clipboard) {
    (void)env; (void)cls;
    if (renderer < 0 || renderer >= ISWS_RENDERER_COUNT || screen < 0 || screen >= ISWS_SCREEN_COUNT ||
        credits < 1 || credits > 2 || clipboard > JNI_TRUE) return JNI_FALSE;
    isws_launch_opts_t opts = {
        .renderer = (isws_renderer_t)renderer, .screen = (isws_screen_t)screen, .credits = (uint8_t)credits,
        .liquid_glass = glass, .trustd = trustd, .playback = playback, .clipboard = clipboard == JNI_TRUE,
    };
    return presenter_launch((isws_app_t)app, &opts);
}

JNIEXPORT jboolean ENTRY(nativeStop)(JNIEnv *env, jclass cls, jboolean force) {
    (void)env; (void)cls;
    return presenter_stop(force);
}

JNIEXPORT void ENTRY(nativeProbeLaunch)(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    presenter_probe_launch();
}

JNIEXPORT void ENTRY(nativeRefresh)(JNIEnv *env, jclass cls, jint storage_mask) {
    (void)env; (void)cls;
    presenter_refresh((uint32_t)storage_mask);
}

JNIEXPORT jboolean ENTRY(nativePurgeCache)(JNIEnv *env, jclass cls, jint app) {
    (void)env; (void)cls;
    return presenter_purge_cache((isws_app_t)app);
}

/* Blocking su read: AppIcons calls it from its worker thread only. */
JNIEXPORT jbyteArray ENTRY(nativeReadAppIcon)(JNIEnv *env, jclass cls, jstring bundle) {
    (void)cls;
    char name[129];
    if (!bundle) return NULL;
    jsize utf = (*env)->GetStringUTFLength(env, bundle);
    if (utf <= 0 || utf >= (jsize)sizeof(name)) return NULL;
    (*env)->GetStringUTFRegion(env, bundle, 0, (*env)->GetStringLength(env, bundle), name);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return NULL;
    }
    name[utf] = '\0';
    if (!isws_app_bundle_name_valid(name)) return NULL;
    uint8_t *png = malloc(ISWS_APP_ICON_MAX);
    size_t len = 0;
    jbyteArray out = NULL;
    if (png && isws_sysinfo_read_app_icon(name, png, ISWS_APP_ICON_MAX, &len) && len > 0) {
        out = (*env)->NewByteArray(env, (jsize)len);
        if (out) (*env)->SetByteArrayRegion(env, out, 0, (jsize)len, (const jbyte *)png);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            out = NULL;
        }
    }
    free(png);
    return out;
}

static jstring json_string(JNIEnv *env, size_t (*fill)(char *, size_t), size_t cap) {
    char *buf = malloc(cap);
    if (!buf) return NULL;
    jstring out = fill(buf, cap) ? (*env)->NewStringUTF(env, buf) : NULL; /* ASCII-only */
    free(buf);
    return out;
}

JNIEXPORT jstring ENTRY(nativeState)(JNIEnv *env, jclass cls) {
    (void)cls;
    return json_string(env, presenter_state_json, 32768);
}

JNIEXPORT jstring ENTRY(nativeLog)(JNIEnv *env, jclass cls) {
    (void)cls;
    return json_string(env, presenter_log_json, 98304); /* 12 KiB tail, escaped */
}
