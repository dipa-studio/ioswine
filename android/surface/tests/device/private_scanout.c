/* SPDX-License-Identifier: MIT
 * app_process fixture: supply the isolated parent's real ANativeWindow and
 * logical guest mapping. All transport, import, transactions and fences are
 * the same scanout.c that ships in the opt-in presenter. No window is created
 * here and there is no default-display or public APK fallback. */
#include <android/native_window_jni.h>
#include "scanout.h"

JNIEXPORT jboolean JNICALL Java_org_ioswine_tests_surface_PrivateScanout_attach(
        JNIEnv *env, jclass cls, jobject parent, jint guest_pid, jint width, jint height) {
    (void)cls;
    if (!parent || guest_pid <= 0 || width <= 0 || height <= 0 ||
        (uint32_t)width > ISWS_MAX_WIDTH || (uint32_t)height > ISWS_MAX_HEIGHT) return JNI_FALSE;
    ANativeWindow *window = ANativeWindow_fromSurface(env, parent);
    if (!window) return JNI_FALSE;
    int32_t sw = ANativeWindow_getWidth(window), sh = ANativeWindow_getHeight(window);
    isws_info_t map;
    /* The fixture owns the entire virtual surface: it has no navigation insets. */
    bool ready = sw > 0 && sh > 0 && isws_compute_mapping(sw, sh, width, height, 0, &map) == 0 && scanout_start();
    if (ready) scanout_target(window, guest_pid, &map);
    ANativeWindow_release(window); /* target acquired its own reference */
    return ready ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_org_ioswine_tests_surface_PrivateScanout_stop(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    scanout_stop();
}
