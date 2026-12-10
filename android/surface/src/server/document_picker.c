#include "document_picker.h"
#include <jni.h>

bool document_picker_open(ANativeActivity *activity, int64_t ticket, isws_app_t app) {
    if (!activity || !activity->vm || !activity->clazz) return false;
    JNIEnv *env = NULL;
    JavaVM *vm = activity->vm;
    bool attach = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attach && (*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return false;
    if (!env) return false;
    jclass cls = (*env)->GetObjectClass(env, activity->clazz);
    jmethodID open = cls ? (*env)->GetMethodID(env, cls, "requestDocument", "(JI)V") : NULL;
    if (open) (*env)->CallVoidMethod(env, activity->clazz, open, (jlong)ticket, (jint)app);
    bool ok = open && !(*env)->ExceptionCheck(env);
    if (!ok) (*env)->ExceptionClear(env);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attach) (*vm)->DetachCurrentThread(vm);
    return ok;
}

bool document_picker_open_guest(ANativeActivity *activity, int64_t ticket,
                                isws_app_t app, uint64_t request_id, const char *mime) {
    if (!activity || !activity->vm || !activity->clazz) return false;
    JNIEnv *env = NULL;
    JavaVM *vm = activity->vm;
    bool attach = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attach && (*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return false;
    if (!env) return false;
    jclass cls = (*env)->GetObjectClass(env, activity->clazz);
    jmethodID open = cls ? (*env)->GetMethodID(env, cls, "requestGuestDocument", "(JIJLjava/lang/String;)V") : NULL;
    jstring jmime = open ? (*env)->NewStringUTF(env, (mime && *mime) ? mime : "*/*") : NULL;
    bool ok = false;
    if (open && jmime && !(*env)->ExceptionCheck(env)) {
        (*env)->CallVoidMethod(env, activity->clazz, open, (jlong)ticket, (jint)app, (jlong)request_id, jmime);
        ok = !(*env)->ExceptionCheck(env);
    }
    if (!ok) (*env)->ExceptionClear(env);
    if (jmime) (*env)->DeleteLocalRef(env, jmime);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attach) (*vm)->DetachCurrentThread(vm);
    return ok;
}

#define ENTRY(method) JNICALL Java_org_ioswine_surface_PresenterActivity_##method
JNIEXPORT jint ENTRY(importTarget)(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    return document_import_target();
}
JNIEXPORT jboolean ENTRY(startImport)(JNIEnv *env, jclass cls, jint app) {
    (void)env; (void)cls;
    return document_import_start((isws_app_t)app);
}
JNIEXPORT jboolean ENTRY(importValid)(JNIEnv *env, jclass cls, jlong ticket) {
    (void)env; (void)cls;
    return document_import_valid(ticket);
}
JNIEXPORT jboolean ENTRY(finishImport)(JNIEnv *env, jclass cls, jlong ticket, jstring message) {
    (void)cls;
    if (!message) return false;
    const char *text = (*env)->GetStringUTFChars(env, message, NULL);
    if (!text) return false;
    bool accepted = document_import_finish(ticket, text);
    (*env)->ReleaseStringUTFChars(env, message, text);
    return accepted;
}
JNIEXPORT jboolean ENTRY(guestImportValid)(JNIEnv *env, jclass cls, jlong ticket) {
    (void)env; (void)cls;
    return document_guest_import_valid(ticket);
}
JNIEXPORT jboolean ENTRY(finishGuestImport)(JNIEnv *env, jclass cls, jlong ticket, jint status,
                                            jstring subdir, jstring leaf, jstring message) {
    (void)cls;
    const char *sub_c = subdir ? (*env)->GetStringUTFChars(env, subdir, NULL) : NULL;
    const char *leaf_c = leaf ? (*env)->GetStringUTFChars(env, leaf, NULL) : NULL;
    const char *msg_c = message ? (*env)->GetStringUTFChars(env, message, NULL) : NULL;
    bool accepted = false;
    if ((!subdir || sub_c) && (!leaf || leaf_c) && (!message || msg_c)) {
        accepted = document_guest_import_finish(ticket, (uint32_t)status, sub_c, leaf_c, msg_c);
    }
    if (msg_c) (*env)->ReleaseStringUTFChars(env, message, msg_c);
    if (leaf_c) (*env)->ReleaseStringUTFChars(env, leaf, leaf_c);
    if (sub_c) (*env)->ReleaseStringUTFChars(env, subdir, sub_c);
    return accepted;
}
