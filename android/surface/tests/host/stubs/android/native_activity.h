/*
 * Host-test stub for <android/native_activity.h>: the ANativeActivity
 * carrier (vm, clazz) and the minimal JNI C API subset used by server.c's
 * View.performHapticFeedback path.
 * Test-only: never compiled into the APK.
 */
#ifndef TEST_STUB_ANDROID_NATIVE_ACTIVITY_H
#define TEST_STUB_ANDROID_NATIVE_ACTIVITY_H

#include <stdint.h>

typedef int32_t jint;
typedef uint8_t jboolean;
typedef void *jobject;
typedef void *jclass;
typedef void *jmethodID;

#define JNI_FALSE       0u
#define JNI_TRUE        1u
#define JNI_OK          0
#define JNI_EDETACHED   (-2)
#define JNI_VERSION_1_6 0x00010006

typedef const struct JNINativeInterface_ *JNIEnv;
typedef const struct JNIInvokeInterface_ *JavaVM;

struct JNINativeInterface_ {
    jclass (*GetObjectClass)(JNIEnv *env, jobject obj);
    jmethodID (*GetMethodID)(JNIEnv *env, jclass cls, const char *name, const char *sig);
    jobject (*CallObjectMethod)(JNIEnv *env, jobject obj, jmethodID methodID, ...);
    jboolean (*CallBooleanMethod)(JNIEnv *env, jobject obj, jmethodID methodID, ...);
    jboolean (*ExceptionCheck)(JNIEnv *env);
    void (*ExceptionClear)(JNIEnv *env);
    void (*DeleteLocalRef)(JNIEnv *env, jobject ref);
};

struct JNIInvokeInterface_ {
    jint (*AttachCurrentThread)(JavaVM *vm, JNIEnv **p_env, void *thr_args);
    jint (*DetachCurrentThread)(JavaVM *vm);
    jint (*GetEnv)(JavaVM *vm, void **env, jint version);
};

typedef struct ANativeActivity ANativeActivity;

struct ANativeActivity {
    JavaVM *vm;
    JNIEnv *env;
    jobject clazz;
};

/* Host-test fake JNI helpers for verifying View.performHapticFeedback. */
typedef struct {
    int get_env_returns_detached;
    int peek_decor_returns_null;
    int perform_return_val;        /* JNI_TRUE or JNI_FALSE (system setting off) */
    int throw_on_perform;
    int attach_count;
    int detach_count;
    int perform_calls;
    int last_feedback_const;
    int local_refs_outstanding;
    int exceptions_cleared;
} test_jni_haptic_state_t;

void test_jni_haptic_init(ANativeActivity *act, test_jni_haptic_state_t *st);

#endif
