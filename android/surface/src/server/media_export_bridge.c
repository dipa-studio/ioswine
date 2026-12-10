/*
 * media_export_bridge.c - presenter side of FILE_EXPORT_OPEN, SHARE_OPEN,
 * PHOTO_PICK_OPEN and MEDIA_SAVE (see media_export_bridge.h).
 *
 * Lock order: server.c's g_s.lock may be held while meb_busy()/meb_reset()
 * take g_lock; nothing here calls back into server.c with g_lock held.
 */
#include "media_export_bridge.h"

#include <pthread.h>
#include <string.h>

#define MEB_RECENT 16u

typedef struct {
    int kind;
    int64_t ticket;
    uint64_t request_id;
    int fd;
    isws_app_t app;
    uint8_t filter, limit;  /* PHOTO_PICK_OPEN */
    uint16_t item_count;    /* FILE_EXPORT_OPEN */
} meb_slot_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static meb_slot_t g_slot;
static int64_t g_next_ticket; /* process lifetime: never reused across Activities or sessions */
static struct { int kind; uint64_t id; } g_recent[MEB_RECENT];
static unsigned g_recent_next;

static void remember_locked(int kind, uint64_t id) {
    g_recent[g_recent_next].kind = kind;
    g_recent[g_recent_next].id = id;
    g_recent_next = (g_recent_next + 1u) % MEB_RECENT;
}

static bool recent_locked(int kind, uint64_t id) {
    for (unsigned i = 0; i < MEB_RECENT; ++i)
        if (g_recent[i].kind == kind && g_recent[i].id == id) return true;
    return false;
}

static bool take(int64_t ticket, int kind, meb_slot_t *out) {
    if (!ticket) return false;
    pthread_mutex_lock(&g_lock);
    bool ok = g_slot.ticket == ticket && g_slot.kind == kind;
    if (ok) {
        *out = g_slot;
        remember_locked(kind, g_slot.request_id);
        memset(&g_slot, 0, sizeof(g_slot));
        g_slot.fd = -1;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

static void send_export_result(int fd, uint64_t id, uint32_t status, uint16_t exported) {
    esb_export_result_t r = {.request_id = id, .status = status,
                             .exported = status == ESB_STATUS_OK ? exported : 0};
    uint8_t buf[ESB_EXPORT_RESULT_SIZE];
    size_t n = esb_encode_export_result(buf, sizeof(buf), &r);
    if (!n) {
        r.status = ESB_STATUS_ERROR;
        r.exported = 0;
        n = esb_encode_export_result(buf, sizeof(buf), &r);
    }
    if (n) meb_send(fd, ISWS_MSG_FILE_EXPORT_RESULT, buf, (uint32_t)n);
}

static void send_share_result(int fd, uint64_t id, uint32_t status) {
    esb_share_result_t r = {.request_id = id,
                            .status = status <= ESB_STATUS_UNAVAILABLE ? status : ESB_STATUS_ERROR};
    uint8_t buf[ESB_SHARE_RESULT_SIZE];
    size_t n = esb_encode_share_result(buf, sizeof(buf), &r);
    if (n) meb_send(fd, ISWS_MSG_SHARE_RESULT, buf, (uint32_t)n);
}

/* PHOTO_PICK_RESULT (items only with OK) or MEDIA_SAVE_RESULT. */
static void send_photo_result(int fd, uint16_t type, uint64_t id, uint32_t status,
                              unsigned count, const photo_item *items) {
    static const size_t cap = 16u + PHOTO_MAX_ITEMS * (6u + PHOTO_MAX_LEAF);
    photo_message m;
    uint8_t buf[16u + PHOTO_MAX_ITEMS * (6u + PHOTO_MAX_LEAF)];
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.id = id;
    m.status = (uint8_t)(status <= PHOTO_IO ? status : PHOTO_IO);
    if (m.status == PHOTO_OK && type == ISWS_MSG_PHOTO_PICK_RESULT) {
        m.count = (uint8_t)count;
        memcpy(m.items, items, count * sizeof(*items));
    }
    size_t n = photos_encode(&m, buf, cap);
    if (!n) {
        m.status = PHOTO_INVALID;
        m.count = 0;
        n = photos_encode(&m, buf, cap);
    }
    if (n) meb_send(fd, type, buf, (uint32_t)n);
}

static void reply_unavailable(int fd, int kind, uint64_t id) {
    switch (kind) {
        case MEB_KIND_EXPORT: send_export_result(fd, id, ESB_STATUS_UNAVAILABLE, 0); break;
        case MEB_KIND_SHARE: send_share_result(fd, id, ESB_STATUS_UNAVAILABLE); break;
        case MEB_KIND_PHOTO_PICK:
            send_photo_result(fd, ISWS_MSG_PHOTO_PICK_RESULT, id, PHOTO_UNAVAILABLE, 0, NULL);
            break;
        case MEB_KIND_MEDIA_SAVE:
            send_photo_result(fd, ISWS_MSG_MEDIA_SAVE_RESULT, id, PHOTO_UNAVAILABLE, 0, NULL);
            break;
        default: break;
    }
}

int meb_handle(int fd, uint16_t type, uint16_t flags, const uint8_t *payload, uint32_t len,
               isws_app_t app, ANativeActivity *activity) {
    int kind;
    switch (type) {
        case ISWS_MSG_FILE_EXPORT_OPEN: kind = MEB_KIND_EXPORT; break;
        case ISWS_MSG_SHARE_OPEN: kind = MEB_KIND_SHARE; break;
        case ISWS_MSG_PHOTO_PICK_OPEN: kind = MEB_KIND_PHOTO_PICK; break;
        case ISWS_MSG_MEDIA_SAVE: kind = MEB_KIND_MEDIA_SAVE; break;
        default: return 0;
    }
    if (flags || !payload) return -1;
    esb_export_open_t ex;
    esb_share_open_t sh;
    photo_message pm;
    uint64_t id;
    ex.item_count = 0;
    pm.filter = pm.limit = 0;
    if (kind == MEB_KIND_EXPORT) {
        if (esb_decode_export_open(payload, len, &ex) != 0) return -1;
        id = ex.request_id;
    } else if (kind == MEB_KIND_SHARE) {
        if (esb_decode_share_open(payload, len, &sh) != 0) return -1;
        id = sh.request_id;
    } else {
        if (!photos_decode(type, payload, len, &pm)) return -1;
        id = pm.id;
    }

    int64_t ticket = 0;
    pthread_mutex_lock(&g_lock);
    if ((g_slot.ticket && g_slot.fd == fd && g_slot.kind == kind && g_slot.request_id == id) ||
        recent_locked(kind, id)) {
        /* A retransmission of the open request or of an answered one: the
         * guest already has, or will get, exactly one result. */
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (activity && app < ISWS_APP_COUNT && !g_slot.ticket) {
        if (++g_next_ticket <= 0) g_next_ticket = 1;
        ticket = g_next_ticket;
        g_slot = (meb_slot_t){
            .kind = kind, .ticket = ticket, .request_id = id, .fd = fd, .app = app,
            .filter = kind == MEB_KIND_PHOTO_PICK ? pm.filter : 0,
            .limit = kind == MEB_KIND_PHOTO_PICK ? pm.limit : 0,
            .item_count = kind == MEB_KIND_EXPORT ? ex.item_count : 0,
        };
    } else {
        remember_locked(kind, id);
    }
    pthread_mutex_unlock(&g_lock);
    if (!ticket) {
        reply_unavailable(fd, kind, id);
        return 1;
    }

    bool opened = false;
    switch (kind) {
        case MEB_KIND_EXPORT: opened = meb_open_export(activity, ticket, app, &ex); break;
        case MEB_KIND_SHARE: opened = meb_open_share(activity, ticket, app, &sh); break;
        case MEB_KIND_PHOTO_PICK:
            opened = meb_open_photo_pick(activity, ticket, app, id, pm.filter, pm.limit);
            break;
        default: opened = meb_open_media_save(activity, ticket, app, &pm); break;
    }
    if (!opened) {
        meb_slot_t s;
        if (take(ticket, kind, &s)) reply_unavailable(s.fd, kind, s.request_id);
    }
    return 1;
}

bool meb_busy(void) {
    pthread_mutex_lock(&g_lock);
    bool busy = g_slot.ticket != 0;
    pthread_mutex_unlock(&g_lock);
    return busy;
}

int meb_current_kind(void) {
    pthread_mutex_lock(&g_lock);
    int kind = g_slot.ticket ? g_slot.kind : MEB_KIND_NONE;
    pthread_mutex_unlock(&g_lock);
    return kind;
}

void meb_reset(void) {
    pthread_mutex_lock(&g_lock);
    memset(&g_slot, 0, sizeof(g_slot));
    g_slot.fd = -1;
    memset(g_recent, 0, sizeof(g_recent));
    g_recent_next = 0;
    pthread_mutex_unlock(&g_lock);
}

bool meb_valid(int64_t ticket) {
    if (!ticket) return false;
    pthread_mutex_lock(&g_lock);
    bool ok = g_slot.ticket == ticket;
    int fd = g_slot.fd;
    pthread_mutex_unlock(&g_lock);
    return ok && meb_client_live(fd);
}

bool meb_finish_export(int64_t ticket, uint32_t status, uint16_t exported) {
    meb_slot_t s;
    if (!take(ticket, MEB_KIND_EXPORT, &s)) return false;
    if (status > ESB_STATUS_UNAVAILABLE) status = ESB_STATUS_ERROR;
    /* The guest delivers only a complete export; never claim more than asked. */
    if (status == ESB_STATUS_OK && (exported == 0 || exported > s.item_count)) status = ESB_STATUS_ERROR;
    send_export_result(s.fd, s.request_id, status, exported);
    return true;
}

bool meb_finish_share(int64_t ticket, uint32_t status) {
    meb_slot_t s;
    if (!take(ticket, MEB_KIND_SHARE, &s)) return false;
    send_share_result(s.fd, s.request_id, status);
    return true;
}

bool meb_finish_photo_pick(int64_t ticket, uint32_t status, unsigned count, const photo_item *items) {
    meb_slot_t s;
    if (!take(ticket, MEB_KIND_PHOTO_PICK, &s)) return false;
    if (status == PHOTO_OK) {
        if (!items || count == 0 || count > s.limit) {
            status = PHOTO_INVALID;
        } else {
            for (unsigned i = 0; i < count; ++i) {
                unsigned need = items[i].format == PHOTO_MP4 ? PHOTO_VIDEOS : PHOTO_IMAGES;
                if (!(s.filter & need)) status = PHOTO_INVALID;
            }
        }
    }
    send_photo_result(s.fd, ISWS_MSG_PHOTO_PICK_RESULT, s.request_id, status, count, items);
    return true;
}

bool meb_finish_media_save(int64_t ticket, uint32_t status) {
    meb_slot_t s;
    if (!take(ticket, MEB_KIND_MEDIA_SAVE, &s)) return false;
    send_photo_result(s.fd, ISWS_MSG_MEDIA_SAVE_RESULT, s.request_id, status, 0, NULL);
    return true;
}

#ifndef MEB_NO_JNI
/* ------------------------------------------------------------------ */
/* Activity hand-off and MediaExportBridge natives                     */
/* ------------------------------------------------------------------ */
#include <jni.h>

typedef struct {
    JavaVM *vm;
    JNIEnv *env;
    bool attached;
    jobject bridge;
    jclass cls;
} meb_jni_t;

static void jni_end(meb_jni_t *j) {
    if (j->env) {
        if ((*j->env)->ExceptionCheck(j->env)) (*j->env)->ExceptionClear(j->env);
        if (j->bridge) (*j->env)->DeleteLocalRef(j->env, j->bridge);
        if (j->cls) (*j->env)->DeleteLocalRef(j->env, j->cls);
    }
    if (j->attached) (*j->vm)->DetachCurrentThread(j->vm);
}

/* The Activity's current MediaExportBridge (one per Activity instance). */
static bool jni_begin(ANativeActivity *activity, meb_jni_t *j) {
    memset(j, 0, sizeof(*j));
    if (!activity || !activity->vm || !activity->clazz) return false;
    j->vm = activity->vm;
    if ((*j->vm)->GetEnv(j->vm, (void **)&j->env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        if ((*j->vm)->AttachCurrentThread(j->vm, &j->env, NULL) != JNI_OK) return false;
        j->attached = true;
    }
    if (!j->env) { jni_end(j); return false; }
    JNIEnv *env = j->env;
    jclass acls = (*env)->GetObjectClass(env, activity->clazz);
    jmethodID get = acls ? (*env)->GetMethodID(env, acls, "mediaBridge",
                                               "()Lorg/ioswine/surface/MediaExportBridge;") : NULL;
    if (get && !(*env)->ExceptionCheck(env)) j->bridge = (*env)->CallObjectMethod(env, activity->clazz, get);
    if (acls) (*env)->DeleteLocalRef(env, acls);
    if (j->bridge && !(*env)->ExceptionCheck(env)) j->cls = (*env)->GetObjectClass(env, j->bridge);
    if (!j->cls || (*env)->ExceptionCheck(env)) { jni_end(j); return false; }
    return true;
}

static jmethodID jni_method(meb_jni_t *j, const char *name, const char *sig) {
    jmethodID m = (*j->env)->GetMethodID(j->env, j->cls, name, sig);
    return (*j->env)->ExceptionCheck(j->env) ? NULL : m;
}

static jbyteArray jni_bytes(JNIEnv *env, const void *data, size_t len) {
    jbyteArray a = (*env)->NewByteArray(env, (jsize)len);
    if (a && len) (*env)->SetByteArrayRegion(env, a, 0, (jsize)len, (const jbyte *)data);
    return (*env)->ExceptionCheck(env) ? NULL : a;
}

/* Names and text travel as UTF-8 byte arrays: NewStringUTF expects modified
 * UTF-8 and would mangle a 4-byte sequence such as an emoji. */
bool meb_open_export(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                     const esb_export_open_t *req) {
    meb_jni_t j;
    if (!req || !jni_begin(activity, &j)) return false;
    JNIEnv *env = j.env;
    jmethodID m = jni_method(&j, "requestExport", "(JIJI[[B[Ljava/lang/String;[J)V");
    jclass bytes_cls = m ? (*env)->FindClass(env, "[B") : NULL;
    jclass string_cls = bytes_cls ? (*env)->FindClass(env, "java/lang/String") : NULL;
    jobjectArray leaves = string_cls ? (*env)->NewObjectArray(env, req->item_count, bytes_cls, NULL) : NULL;
    jobjectArray mimes = leaves ? (*env)->NewObjectArray(env, req->item_count, string_cls, NULL) : NULL;
    jlongArray sizes = mimes ? (*env)->NewLongArray(env, req->item_count) : NULL;
    bool built = sizes && !(*env)->ExceptionCheck(env);
    for (uint16_t i = 0; built && i < req->item_count; ++i) {
        const esb_export_item_t *it = &req->items[i];
        jbyteArray leaf = jni_bytes(env, it->leaf, it->leaf_len);
        jstring mime = leaf ? (*env)->NewStringUTF(env, it->mime) : NULL; /* validated ASCII */
        jlong size = (jlong)it->size;
        built = mime && !(*env)->ExceptionCheck(env);
        if (built) {
            (*env)->SetObjectArrayElement(env, leaves, i, leaf);
            (*env)->SetObjectArrayElement(env, mimes, i, mime);
            (*env)->SetLongArrayRegion(env, sizes, i, 1, &size);
            built = !(*env)->ExceptionCheck(env);
        }
        if (leaf) (*env)->DeleteLocalRef(env, leaf);
        if (mime) (*env)->DeleteLocalRef(env, mime);
    }
    if (built) (*env)->CallVoidMethod(env, j.bridge, m, (jlong)ticket, (jint)app, (jlong)req->request_id,
                                      (jint)req->mode, leaves, mimes, sizes);
    bool ok = built && !(*env)->ExceptionCheck(env);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    {
        if (sizes) (*env)->DeleteLocalRef(env, sizes);
        if (mimes) (*env)->DeleteLocalRef(env, mimes);
        if (leaves) (*env)->DeleteLocalRef(env, leaves);
        if (string_cls) (*env)->DeleteLocalRef(env, string_cls);
        if (bytes_cls) (*env)->DeleteLocalRef(env, bytes_cls);
    }
    jni_end(&j);
    return ok;
}

bool meb_open_share(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                    const esb_share_open_t *req) {
    meb_jni_t j;
    if (!req || !jni_begin(activity, &j)) return false;
    JNIEnv *env = j.env;
    jmethodID m = jni_method(&j, "requestShare", "(JIJ[I[[B[Ljava/lang/String;[J)V");
    jclass bytes_cls = m ? (*env)->FindClass(env, "[B") : NULL;
    jclass string_cls = bytes_cls ? (*env)->FindClass(env, "java/lang/String") : NULL;
    jintArray kinds = string_cls ? (*env)->NewIntArray(env, req->item_count) : NULL;
    jobjectArray data = kinds ? (*env)->NewObjectArray(env, req->item_count, bytes_cls, NULL) : NULL;
    jobjectArray mimes = data ? (*env)->NewObjectArray(env, req->item_count, string_cls, NULL) : NULL;
    jlongArray sizes = mimes ? (*env)->NewLongArray(env, req->item_count) : NULL;
    bool built = sizes && !(*env)->ExceptionCheck(env);
    for (uint16_t i = 0; built && i < req->item_count; ++i) {
        const esb_share_item_t *it = &req->items[i];
        jbyteArray item = jni_bytes(env, req->data + it->data_off, it->data_len);
        jstring mime = item && it->mime_len ? (*env)->NewStringUTF(env, it->mime) : NULL;
        jint kind = it->kind;
        jlong size = (jlong)it->size;
        built = item && (mime || !it->mime_len) && !(*env)->ExceptionCheck(env);
        if (built) {
            (*env)->SetIntArrayRegion(env, kinds, i, 1, &kind);
            (*env)->SetObjectArrayElement(env, data, i, item);
            (*env)->SetObjectArrayElement(env, mimes, i, mime);
            (*env)->SetLongArrayRegion(env, sizes, i, 1, &size);
            built = !(*env)->ExceptionCheck(env);
        }
        if (item) (*env)->DeleteLocalRef(env, item);
        if (mime) (*env)->DeleteLocalRef(env, mime);
    }
    if (built) (*env)->CallVoidMethod(env, j.bridge, m, (jlong)ticket, (jint)app, (jlong)req->request_id,
                                      kinds, data, mimes, sizes);
    bool ok = built && !(*env)->ExceptionCheck(env);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    {
        if (sizes) (*env)->DeleteLocalRef(env, sizes);
        if (mimes) (*env)->DeleteLocalRef(env, mimes);
        if (data) (*env)->DeleteLocalRef(env, data);
        if (kinds) (*env)->DeleteLocalRef(env, kinds);
        if (string_cls) (*env)->DeleteLocalRef(env, string_cls);
        if (bytes_cls) (*env)->DeleteLocalRef(env, bytes_cls);
    }
    jni_end(&j);
    return ok;
}

bool meb_open_photo_pick(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                         uint64_t request_id, unsigned filter, unsigned limit) {
    meb_jni_t j;
    if (!jni_begin(activity, &j)) return false;
    jmethodID m = jni_method(&j, "requestPhotoPick", "(JIJII)V");
    if (m) (*j.env)->CallVoidMethod(j.env, j.bridge, m, (jlong)ticket, (jint)app, (jlong)request_id,
                                    (jint)filter, (jint)limit);
    bool ok = m && !(*j.env)->ExceptionCheck(j.env);
    jni_end(&j);
    return ok;
}

bool meb_open_media_save(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                         const photo_message *req) {
    meb_jni_t j;
    if (!req || req->count != 1 || !jni_begin(activity, &j)) return false;
    JNIEnv *env = j.env;
    const photo_item *it = &req->items[0];
    jmethodID m = jni_method(&j, "requestMediaSave", "(JIJI[BJ[B)V");
    jbyteArray leaf = m ? jni_bytes(env, it->leaf, strlen(it->leaf)) : NULL;
    jbyteArray inline_bytes = leaf && req->bytes ? jni_bytes(env, req->bytes, req->bytes_len) : NULL;
    bool built = leaf && (inline_bytes || !req->bytes);
    if (built) (*env)->CallVoidMethod(env, j.bridge, m, (jlong)ticket, (jint)app, (jlong)req->id,
                                      (jint)it->format, leaf, (jlong)it->size, inline_bytes);
    bool ok = built && !(*env)->ExceptionCheck(env);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    {
        if (inline_bytes) (*env)->DeleteLocalRef(env, inline_bytes);
        if (leaf) (*env)->DeleteLocalRef(env, leaf);
    }
    jni_end(&j);
    return ok;
}

#define MEB_ENTRY(method) JNICALL Java_org_ioswine_surface_MediaExportBridge_##method

JNIEXPORT jboolean MEB_ENTRY(nativeValid)(JNIEnv *env, jclass cls, jlong ticket) {
    (void)env; (void)cls;
    return meb_valid((int64_t)ticket);
}

JNIEXPORT jboolean MEB_ENTRY(nativeFinishExport)(JNIEnv *env, jclass cls, jlong ticket, jint status,
                                                 jint exported) {
    (void)env; (void)cls;
    if (status < 0 || exported < 0 || exported > (jint)ESB_MAX_ITEMS) {
        status = ESB_STATUS_ERROR;
        exported = 0;
    }
    return meb_finish_export((int64_t)ticket, (uint32_t)status, (uint16_t)exported);
}

JNIEXPORT jboolean MEB_ENTRY(nativeFinishShare)(JNIEnv *env, jclass cls, jlong ticket, jint status) {
    (void)env; (void)cls;
    return meb_finish_share((int64_t)ticket, status < 0 ? ESB_STATUS_ERROR : (uint32_t)status);
}

JNIEXPORT jboolean MEB_ENTRY(nativeFinishPhotoPick)(JNIEnv *env, jclass cls, jlong ticket, jint status,
                                                    jintArray formats, jobjectArray leaves, jintArray sizes) {
    (void)cls;
    photo_item items[PHOTO_MAX_ITEMS];
    unsigned count = 0;
    memset(items, 0, sizeof(items));
    if (status == PHOTO_OK) {
        jsize n = formats ? (*env)->GetArrayLength(env, formats) : 0;
        bool ok = n > 0 && n <= (jsize)PHOTO_MAX_ITEMS && leaves && sizes &&
                  (*env)->GetArrayLength(env, leaves) == n && (*env)->GetArrayLength(env, sizes) == n;
        jint f[PHOTO_MAX_ITEMS], s[PHOTO_MAX_ITEMS];
        if (ok) {
            (*env)->GetIntArrayRegion(env, formats, 0, n, f);
            (*env)->GetIntArrayRegion(env, sizes, 0, n, s);
            ok = !(*env)->ExceptionCheck(env);
        }
        for (jsize i = 0; ok && i < n; ++i) {
            jstring leaf = (jstring)(*env)->GetObjectArrayElement(env, leaves, i);
            jsize utf = leaf ? (*env)->GetStringUTFLength(env, leaf) : 0;
            ok = leaf && utf > 0 && utf <= (jsize)PHOTO_MAX_LEAF && f[i] > 0 && f[i] <= PHOTO_MP4 && s[i] > 0;
            if (ok) {
                (*env)->GetStringUTFRegion(env, leaf, 0, (*env)->GetStringLength(env, leaf), items[i].leaf);
                items[i].leaf[utf] = '\0';
                items[i].format = (uint8_t)f[i];
                items[i].size = (uint32_t)s[i];
                ok = !(*env)->ExceptionCheck(env);
            }
            if (leaf) (*env)->DeleteLocalRef(env, leaf);
        }
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (ok) count = (unsigned)n;
        else status = PHOTO_INVALID;
    }
    return meb_finish_photo_pick((int64_t)ticket, status < 0 ? PHOTO_IO : (uint32_t)status, count, items);
}

JNIEXPORT jboolean MEB_ENTRY(nativeFinishMediaSave)(JNIEnv *env, jclass cls, jlong ticket, jint status) {
    (void)env; (void)cls;
    return meb_finish_media_save((int64_t)ticket, status < 0 ? PHOTO_IO : (uint32_t)status);
}
#endif /* !MEB_NO_JNI */
