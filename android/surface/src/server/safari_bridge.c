#include "safari_bridge.h"
#include "protocol.h"
#include <jni.h>
#include <string.h>

bool safari_bridge_open(ANativeActivity *activity, int64_t ticket,
                        uint64_t request_id, const char *url) {
    if (!activity || !activity->vm || !activity->clazz || !url || !*url)
        return false;
    JNIEnv *env = NULL;
    JavaVM *vm = activity->vm;
    bool attach = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attach && (*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return false;
    if (!env) return false;
    jclass cls = (*env)->GetObjectClass(env, activity->clazz);
    jmethodID open = (cls && !(*env)->ExceptionCheck(env))
        ? (*env)->GetMethodID(env, cls, "openSafariUrl", "(JJLjava/lang/String;)V")
        : NULL;
    jstring jurl = (open && !(*env)->ExceptionCheck(env))
        ? (*env)->NewStringUTF(env, url)
        : NULL;
    bool ok = false;
    if (open && jurl && !(*env)->ExceptionCheck(env)) {
        (*env)->CallVoidMethod(env, activity->clazz, open,
                               (jlong)ticket, (jlong)request_id, jurl);
        ok = !(*env)->ExceptionCheck(env);
    }
    if (!ok) (*env)->ExceptionClear(env);
    if (jurl) (*env)->DeleteLocalRef(env, jurl);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attach) (*vm)->DetachCurrentThread(vm);
    return ok;
}

bool auth_bridge_open(ANativeActivity *activity, int64_t ticket,
                      uint64_t request_id, uint32_t flags,
                      uint8_t callback_type, const char *url,
                      const char *callback_a, const char *callback_b) {
    if (!activity || !activity->vm || !activity->clazz ||
        !url || !*url || !callback_a || !*callback_a)
        return false;
    JNIEnv *env = NULL;
    JavaVM *vm = activity->vm;
    bool attach = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attach && (*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return false;
    if (!env) return false;
    jclass cls = (*env)->GetObjectClass(env, activity->clazz);
    jmethodID open = (cls && !(*env)->ExceptionCheck(env))
        ? (*env)->GetMethodID(env, cls, "openAuthTab",
                              "(JJIILjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V")
        : NULL;
    jstring jurl = (open && !(*env)->ExceptionCheck(env))
        ? (*env)->NewStringUTF(env, url)
        : NULL;
    jstring jca = (jurl && !(*env)->ExceptionCheck(env))
        ? (*env)->NewStringUTF(env, callback_a)
        : NULL;
    jstring jcb = (jca && callback_b && *callback_b && !(*env)->ExceptionCheck(env))
        ? (*env)->NewStringUTF(env, callback_b)
        : NULL;
    bool ok = false;
    if (open && jurl && jca && !(*env)->ExceptionCheck(env)) {
        (*env)->CallVoidMethod(env, activity->clazz, open,
                               (jlong)ticket, (jlong)request_id,
                               (jint)flags, (jint)callback_type,
                               jurl, jca, jcb);
        ok = !(*env)->ExceptionCheck(env);
    }
    if (!ok) (*env)->ExceptionClear(env);
    if (jcb) (*env)->DeleteLocalRef(env, jcb);
    if (jca) (*env)->DeleteLocalRef(env, jca);
    if (jurl) (*env)->DeleteLocalRef(env, jurl);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attach) (*vm)->DetachCurrentThread(vm);
    return ok;
}

#define SAFARI_ENTRY(method) JNICALL Java_org_ioswine_surface_PresenterActivity_##method

JNIEXPORT jboolean SAFARI_ENTRY(safariValid)(JNIEnv *env, jclass cls, jlong ticket) {
    (void)env; (void)cls;
    return safari_bridge_valid((int64_t)ticket);
}

JNIEXPORT jboolean SAFARI_ENTRY(finishSafari)(JNIEnv *env, jclass cls, jlong ticket, jint status) {
    (void)env; (void)cls;
    return safari_bridge_finish((int64_t)ticket, (uint32_t)status);
}

JNIEXPORT jboolean SAFARI_ENTRY(authValid)(JNIEnv *env, jclass cls, jlong ticket) {
    (void)env; (void)cls;
    return auth_bridge_valid((int64_t)ticket);
}

JNIEXPORT jboolean SAFARI_ENTRY(finishAuth)(JNIEnv *env, jclass cls,
                                            jlong ticket, jint status, jstring jurl) {
    (void)cls;
    const char *url = NULL;
    uint32_t st = (uint32_t)status;
    if (jurl) {
        jsize utf_len = (*env)->GetStringUTFLength(env, jurl);
        url = (*env)->GetStringUTFChars(env, jurl, NULL);
        if (!url) {
            (*env)->ExceptionClear(env);
            return auth_bridge_finish((int64_t)ticket, ISWS_AUTH_STATUS_ERROR, NULL);
        }
        /* Reject embedded NULs truncated by Modified UTF-8 -> C string. */
        if (utf_len < 0 || (size_t)utf_len != strlen(url)) {
            (*env)->ReleaseStringUTFChars(env, jurl, url);
            return auth_bridge_finish((int64_t)ticket, ISWS_AUTH_STATUS_ERROR, NULL);
        }
    }
    bool ok = auth_bridge_finish((int64_t)ticket, st, url);
    if (url) (*env)->ReleaseStringUTFChars(env, jurl, url);
    return ok;
}
