/*
 * document_picker_delivery.c - Guest-side UIDocumentPickerViewController URL
 * delivery validation, per-request Inbox cleanup, and single-callback state
 * machine (081).
 *
 * Freestanding C11 for libsystem_kernel.dylib (arm64e, no libc, no malloc).
 * Under -DDOCPICK_HOST_TEST=1 uses host POSIX syscalls so the exact same
 * validation and state-machine code runs natively on x86_64/arm64 hosts.
 */
#ifdef DOCPICK_HOST_TEST
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include "linux.h"
#endif

#include "document_picker_delivery.h"
#include "container.h"
#include "protocol.h"

/* ------------------------------------------------------------------ */
/* Freestanding string helpers (no libc dependency)                   */
/* ------------------------------------------------------------------ */

static size_t dp_strnlen(const char *s, size_t max_len) {
    size_t n = 0;
    if (!s) return 0;
    while (n < max_len && s[n] != '\0') n++;
    return n;
}

static int dp_memeq(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return 0;
    }
    return 1;
}

static void dp_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void dp_memzero(void *dst, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = 0;
}

/* ------------------------------------------------------------------ */
/* Platform filesystem primitives (arm64 raw syscalls vs host POSIX)  */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t dev;
    uint32_t mode;
    uint64_t nlink;
    int64_t  size;
} dp_stat_t;

#define DP_S_IFMT   0170000u
#define DP_S_IFDIR  0040000u
#define DP_S_IFREG  0100000u
#define DP_S_IWGRP  0000020u
#define DP_S_IWOTH  0000002u
#define DP_WRITE_ANY 0000222u

#ifdef DOCPICK_HOST_TEST

static int dp_open_dir(int dirfd, const char *name) {
    return openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static int dp_open_reg(int dirfd, const char *name) {
    return openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
}

static int dp_fstat(int fd, dp_stat_t *out) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    out->dev = (uint64_t)st.st_dev;
    out->mode = (uint32_t)st.st_mode;
    out->nlink = (uint64_t)st.st_nlink;
    out->size = (int64_t)st.st_size;
    return 0;
}

static void dp_close(int fd) {
    if (fd >= 0) close(fd);
}

static void dp_unlink_children(int req_fd) {
    /* dup so closedir does not close req_fd owned by caller. */
    int dup_fd = fcntl(req_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return;
    DIR *d = fdopendir(dup_fd);
    if (!d) {
        close(dup_fd);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
            continue;
        /* Only unlink non-directory entries directly inside req_fd; never recurse. */
        (void)unlinkat(req_fd, name, 0);
    }
    closedir(d);
}

static void dp_rmdir_at(int parent_fd, const char *name) {
    (void)unlinkat(parent_fd, name, AT_REMOVEDIR);
}

#else /* arm64e freestanding libsystem_kernel */

/* Linux aarch64 openat flags (distinct from x86_64!). */
#define DP_ARM64_O_DIRECTORY 00040000
#define DP_ARM64_O_NOFOLLOW  00100000
#define DP_ARM64_O_NONBLOCK  00004000
#define DP_ARM64_O_CLOEXEC   02000000
#define DP_AT_REMOVEDIR      0x200

struct dp_arm64_stat {
    unsigned long  st_dev;
    unsigned long  st_ino;
    unsigned int   st_mode;
    unsigned int   st_nlink;
    unsigned int   st_uid;
    unsigned int   st_gid;
    unsigned long  st_rdev;
    unsigned long  __pad1;
    long           st_size;
    int            st_blksize;
    int            __pad2;
    long           st_blocks;
    long           st_atime;
    unsigned long  st_atimensec;
    long           st_mtime;
    unsigned long  st_mtimensec;
    long           st_ctime;
    unsigned long  st_ctimensec;
    unsigned int   __pad3[2];
};

struct dp_linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

static int dp_open_dir(int dirfd, const char *name) {
    long r = sys4(SYS_openat, dirfd, name,
                  O_RDONLY | DP_ARM64_O_DIRECTORY | DP_ARM64_O_NOFOLLOW | DP_ARM64_O_CLOEXEC,
                  0);
    return r < 0 ? -1 : (int)r;
}

static int dp_open_reg(int dirfd, const char *name) {
    long r = sys4(SYS_openat, dirfd, name,
                  O_RDONLY | DP_ARM64_O_NOFOLLOW | DP_ARM64_O_NONBLOCK | DP_ARM64_O_CLOEXEC,
                  0);
    return r < 0 ? -1 : (int)r;
}

static int dp_fstat(int fd, dp_stat_t *out) {
    struct dp_arm64_stat st;
    long r = sys2(SYS_fstat, fd, &st);
    if (r < 0) return -1;
    out->dev = (uint64_t)st.st_dev;
    out->mode = (uint32_t)st.st_mode;
    out->nlink = (uint64_t)st.st_nlink;
    out->size = (int64_t)st.st_size;
    return 0;
}

static void dp_close(int fd) {
    if (fd >= 0) (void)sys1(SYS_close, fd);
}

static void dp_unlink_children(int req_fd) {
    uint8_t buf[2048];
    for (;;) {
        long n = sys3(SYS_getdents64, req_fd, buf, sizeof(buf));
        if (n <= 0) break;
        long off = 0;
        while (off < n) {
            struct dp_linux_dirent64 *ent = (struct dp_linux_dirent64 *)(buf + off);
            if (ent->d_reclen == 0 || off + ent->d_reclen > n) break;
            const char *name = ent->d_name;
            if (!(name[0] == '.' &&
                  (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))) {
                (void)sys3(SYS_unlinkat, req_fd, name, 0);
            }
            off += ent->d_reclen;
        }
    }
}

static void dp_rmdir_at(int parent_fd, const char *name) {
    (void)sys3(SYS_unlinkat, parent_fd, name, DP_AT_REMOVEDIR);
}

#endif /* DOCPICK_HOST_TEST */

/* ------------------------------------------------------------------ */
/* Staged file validation and cleanup                                 */
/* ------------------------------------------------------------------ */

static const char *dp_resolve_home(void) {
    const char *home = container_home();
    if (!home) {
        (void)container_setup();
        home = container_home();
    }
    return home;
}

int docpick_validate_staged_file(uint64_t request_id,
                                 const char *subdir,
                                 const char *leaf,
                                 uint32_t reply_flags,
                                 char *out_path,
                                 size_t out_cap) {
    char expected_subdir[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    char rel[10 + ISWS_DOCPICKER_SUBDIR_LEN + 1 + ISWS_DOCPICKER_MAX_LEAF + 1];
    char joined[CONTAINER_MAX_PATH];
    size_t subdir_len, leaf_len, pos = 0, joined_len;
    const char *home;
    int home_fd = -1, tmp_fd = -1, inbox_fd = -1, req_fd = -1, file_fd = -1;
    dp_stat_t home_st, st;
    int rc = DOCPICK_ERR_INVALID;

    if (request_id == 0 || !subdir || !leaf || !out_path || out_cap == 0)
        return DOCPICK_ERR_INVALID;
    if ((reply_flags & ~ISWS_DOCPICKER_REPLY_FLAG_KNOWN_MASK) != 0u)
        return DOCPICK_ERR_INVALID;

    subdir_len = dp_strnlen(subdir, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    if (subdir_len != ISWS_DOCPICKER_SUBDIR_LEN) return DOCPICK_ERR_INVALID;
    if (isws_docpicker_format_subdir(request_id, expected_subdir) != 0)
        return DOCPICK_ERR_INVALID;
    if (!isws_docpicker_subdir_valid(subdir, subdir_len))
        return DOCPICK_ERR_INVALID;
    if (!dp_memeq(subdir, expected_subdir, ISWS_DOCPICKER_SUBDIR_LEN))
        return DOCPICK_ERR_INVALID;

    leaf_len = dp_strnlen(leaf, ISWS_DOCPICKER_MAX_LEAF + 1);
    if (!isws_docpicker_leaf_valid(leaf, leaf_len)) return DOCPICK_ERR_INVALID;

    home = dp_resolve_home();
    if (!home) return DOCPICK_ERR_NO_CONTAINER;

    /* Build canonical container-relative path: tmp/Inbox/<subdir>/<leaf> */
    dp_memcpy(rel + pos, "tmp/Inbox/", 10); pos += 10;
    dp_memcpy(rel + pos, subdir, subdir_len); pos += subdir_len;
    rel[pos++] = '/';
    dp_memcpy(rel + pos, leaf, leaf_len); pos += leaf_len;
    rel[pos] = '\0';

    if (container_join(rel, joined, sizeof(joined)) != XW_OK)
        return DOCPICK_ERR_NOSPACE;
    joined_len = dp_strnlen(joined, sizeof(joined));
    if (joined_len + 1 > out_cap) return DOCPICK_ERR_NOSPACE;

    /* Strict O_NOFOLLOW walk anchored at this app's container root. */
    home_fd = dp_open_dir(AT_FDCWD, home);
    if (home_fd < 0) { rc = DOCPICK_ERR_OPEN; goto out; }
    if (dp_fstat(home_fd, &home_st) != 0 || (home_st.mode & DP_S_IFMT) != DP_S_IFDIR) {
        rc = DOCPICK_ERR_STAT; goto out;
    }

    tmp_fd = dp_open_dir(home_fd, "tmp");
    if (tmp_fd < 0) { rc = DOCPICK_ERR_OPEN; goto out; }
    if (dp_fstat(tmp_fd, &st) != 0 || (st.mode & DP_S_IFMT) != DP_S_IFDIR ||
        st.dev != home_st.dev) {
        rc = DOCPICK_ERR_STAT; goto out;
    }
    if ((st.mode & (DP_S_IWGRP | DP_S_IWOTH)) != 0u) {
        rc = DOCPICK_ERR_PERMS; goto out;
    }

    inbox_fd = dp_open_dir(tmp_fd, "Inbox");
    if (inbox_fd < 0) { rc = DOCPICK_ERR_OPEN; goto out; }
    if (dp_fstat(inbox_fd, &st) != 0 || (st.mode & DP_S_IFMT) != DP_S_IFDIR ||
        st.dev != home_st.dev) {
        rc = DOCPICK_ERR_STAT; goto out;
    }
    if ((st.mode & (DP_S_IWGRP | DP_S_IWOTH)) != 0u) {
        rc = DOCPICK_ERR_PERMS; goto out;
    }

    req_fd = dp_open_dir(inbox_fd, subdir);
    if (req_fd < 0) { rc = DOCPICK_ERR_OPEN; goto out; }
    if (dp_fstat(req_fd, &st) != 0 || (st.mode & DP_S_IFMT) != DP_S_IFDIR ||
        st.dev != home_st.dev) {
        rc = DOCPICK_ERR_STAT; goto out;
    }
    if ((st.mode & (DP_S_IWGRP | DP_S_IWOTH)) != 0u) {
        rc = DOCPICK_ERR_PERMS; goto out;
    }

    file_fd = dp_open_reg(req_fd, leaf);
    if (file_fd < 0) { rc = DOCPICK_ERR_OPEN; goto out; }
    if (dp_fstat(file_fd, &st) != 0 || (st.mode & DP_S_IFMT) != DP_S_IFREG ||
        st.dev != home_st.dev || st.nlink != 1u) {
        rc = DOCPICK_ERR_STAT; goto out;
    }
    if ((st.mode & (DP_S_IWGRP | DP_S_IWOTH)) != 0u) {
        rc = DOCPICK_ERR_PERMS; goto out;
    }
    if ((reply_flags & ISWS_DOCPICKER_REPLY_FLAG_READONLY) != 0u &&
        (st.mode & DP_WRITE_ANY) != 0u) {
        rc = DOCPICK_ERR_PERMS; goto out;
    }
    if (st.size < 0 || (uint64_t)st.size > DOCPICK_MAX_FILE_BYTES) {
        rc = DOCPICK_ERR_SIZE; goto out;
    }

    dp_memcpy(out_path, joined, joined_len + 1);
    rc = DOCPICK_OK;

out:
    dp_close(file_fd);
    dp_close(req_fd);
    dp_close(inbox_fd);
    dp_close(tmp_fd);
    dp_close(home_fd);
    return rc;
}

void docpick_cleanup_request_dir(uint64_t request_id) {
    char subdir[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    const char *home;
    int home_fd = -1, tmp_fd = -1, inbox_fd = -1, req_fd = -1;
    dp_stat_t home_st, st;

    if (request_id == 0) return;
    if (isws_docpicker_format_subdir(request_id, subdir) != 0) return;
    home = dp_resolve_home();
    if (!home) return;

    home_fd = dp_open_dir(AT_FDCWD, home);
    if (home_fd < 0) goto out;
    if (dp_fstat(home_fd, &home_st) != 0 || (home_st.mode & DP_S_IFMT) != DP_S_IFDIR)
        goto out;

    tmp_fd = dp_open_dir(home_fd, "tmp");
    if (tmp_fd < 0) goto out;
    if (dp_fstat(tmp_fd, &st) != 0 || st.dev != home_st.dev) goto out;

    inbox_fd = dp_open_dir(tmp_fd, "Inbox");
    if (inbox_fd < 0) goto out;
    if (dp_fstat(inbox_fd, &st) != 0 || st.dev != home_st.dev) goto out;

    req_fd = dp_open_dir(inbox_fd, subdir);
    if (req_fd < 0) goto out;
    if (dp_fstat(req_fd, &st) != 0 || st.dev != home_st.dev) goto out;

    dp_unlink_children(req_fd);
    dp_close(req_fd);
    req_fd = -1;
    dp_rmdir_at(inbox_fd, subdir);

out:
    dp_close(req_fd);
    dp_close(inbox_fd);
    dp_close(tmp_fd);
    dp_close(home_fd);
}

/* ------------------------------------------------------------------ */
/* Presentation & single-callback state machine                       */
/* ------------------------------------------------------------------ */

#define DOCPICK_DELIVERED_RING 16u

static docpick_session_t g_session;
static uint64_t g_next_request_id;
static uint64_t g_delivered_ids[DOCPICK_DELIVERED_RING];
static uint32_t g_delivered_pos;

/* Object lifetime guard. UIKit holds the picker's delegate weakly, and a
 * delegate may dismiss and drop the last reference to itself (and the picker)
 * from inside didPickDocumentsAtURLs:/WasCancelled. The caller registers
 * objc_retain/objc_release once; the tracked picker is retained for the
 * lifetime of its session, and objects touched by a callback are held until
 * the next tick, after the callback and the dismissal have both run. */
typedef void *(*docpick_retain_fn)(void *);
typedef void (*docpick_release_fn)(void *);

#define DOCPICK_HELD_MAX 8u

static docpick_retain_fn g_retain;
static docpick_release_fn g_release;
static void *g_session_ref;
static void *g_held[DOCPICK_HELD_MAX];
static uint32_t g_nheld;

void docpick_set_object_hooks(docpick_retain_fn retain, docpick_release_fn release);
void docpick_set_object_hooks(docpick_retain_fn retain, docpick_release_fn release) {
    if (!retain || !release) retain = NULL, release = NULL;
    g_retain = retain;
    g_release = release;
}

/* Retain obj until docpick_release_held(). Returns 1 if obj is now held. */
int docpick_hold_for_callback(void *obj);
int docpick_hold_for_callback(void *obj) {
    if (!obj || !g_retain || !g_release || g_nheld >= DOCPICK_HELD_MAX) return 0;
    g_held[g_nheld++] = g_retain(obj);
    return 1;
}

void docpick_release_held(void);
void docpick_release_held(void) {
    /* Pop before releasing: a dealloc may re-enter the picker code. */
    while (g_nheld > 0) {
        void *obj = g_held[--g_nheld];
        g_held[g_nheld] = NULL;
        if (obj && g_release) g_release(obj);
    }
}

static void dp_session_clear(void) {
    void *ref = g_session_ref;
    g_session_ref = NULL;
    dp_memzero(&g_session, sizeof(g_session));
    if (ref && g_release) g_release(ref);
}

static int dp_was_delivered(uint64_t request_id) {
    if (request_id == 0) return 0;
    for (uint32_t i = 0; i < DOCPICK_DELIVERED_RING; i++) {
        if (g_delivered_ids[i] == request_id) return 1;
    }
    return 0;
}

static void dp_record_delivered(uint64_t request_id) {
    if (request_id == 0) return;
    g_delivered_ids[g_delivered_pos % DOCPICK_DELIVERED_RING] = request_id;
    g_delivered_pos++;
}

void docpick_reset(void) {
    docpick_release_held();
    dp_session_clear();
    g_next_request_id = 0;
    dp_memzero(g_delivered_ids, sizeof(g_delivered_ids));
    g_delivered_pos = 0;
}

void docpick_get_session(docpick_session_t *out) {
    if (!out) return;
    *out = g_session;
}

void docpick_sync_presentation(void *picker, void *presentation,
                               uint64_t current_session_gen) {
    /* A new tick: callbacks from the previous drain have returned. */
    docpick_release_held();
    if (!g_session.active) return;
    if (!picker || !presentation ||
        g_session.picker != picker || g_session.presentation != presentation) {
        if (!g_session.callback_delivered && !dp_was_delivered(g_session.request_id)) {
            docpick_cleanup_request_dir(g_session.request_id);
        }
        dp_session_clear();
        return;
    }
    if (!g_session.callback_delivered && !g_session.unsupported_mode &&
        g_session.presenter_epoch != 0 && current_session_gen != g_session.presenter_epoch) {
        g_session.presenter_lost = 1;
        if (!dp_was_delivered(g_session.request_id)) {
            docpick_cleanup_request_dir(g_session.request_id);
        }
    }
}

int docpick_begin_presentation(void *picker, void *presentation,
                               uint32_t mode, uint32_t req_flags,
                               uint64_t presenter_epoch,
                               isws_docpicker_req_t *out_req) {
    if (!picker || !presentation) return 0;
    if (g_session.active && g_session.picker == picker &&
        g_session.presentation == presentation) {
        return 0; /* already tracked for this presentation */
    }
    if (g_session.active) {
        if (!g_session.callback_delivered && !dp_was_delivered(g_session.request_id)) {
            docpick_cleanup_request_dir(g_session.request_id);
        }
        dp_session_clear();
    }

    g_next_request_id++;
    if (g_next_request_id == 0) g_next_request_id = 1;

    g_session.picker = picker;
    g_session.presentation = presentation;
    g_session.request_id = g_next_request_id;
    g_session.presenter_epoch = presenter_epoch;
    g_session.mode = mode;
    g_session.req_flags = req_flags & ISWS_DOCPICKER_REQ_FLAG_KNOWN_MASK;
    g_session.active = 1;
    if (g_retain && g_release) g_session_ref = g_retain(picker);

    if (mode != ISWS_DOCPICKER_MODE_IMPORT) {
        /* Open-in-place (asCopy:NO) cannot be fulfilled honestly by copy-only SAF. */
        g_session.unsupported_mode = 1;
        return -1;
    }

    if (out_req) {
        dp_memzero(out_req, sizeof(*out_req));
        out_req->request_id = g_session.request_id;
        out_req->mode = ISWS_DOCPICKER_MODE_IMPORT;
        out_req->flags = g_session.req_flags;
        out_req->mime_len = 3u;
        out_req->mime[0] = '*';
        out_req->mime[1] = '/';
        out_req->mime[2] = '*';
        out_req->mime[3] = '\0';
    }
    return 1;
}

docpick_action_t docpick_handle_reply(const isws_docpicker_reply_t *reply,
                                      void *active_picker,
                                      void *active_presentation,
                                      uint64_t current_session_gen,
                                      char *out_path,
                                      size_t out_cap) {
    if (!reply || reply->request_id == 0) return DOCPICK_ACTION_NONE;

    /* Reject stale, mismatched, or already-completed replies without firing
     * any callback. Clean up orphaned staging unless that ID was already
     * delivered to the guest app (which may still be reading it). */
    if (!g_session.active || !active_picker || !active_presentation ||
        g_session.picker != active_picker ||
        g_session.presentation != active_presentation ||
        g_session.request_id != reply->request_id ||
        g_session.callback_delivered) {
        if (!dp_was_delivered(reply->request_id)) {
            docpick_cleanup_request_dir(reply->request_id);
        }
        return DOCPICK_ACTION_NONE;
    }

    /* Presenter disconnected/reconnected mid-pick: reject reply for old epoch. */
    if (g_session.presenter_lost ||
        (g_session.presenter_epoch != 0 && current_session_gen != g_session.presenter_epoch)) {
        if (!dp_was_delivered(reply->request_id)) {
            docpick_cleanup_request_dir(reply->request_id);
        }
        return DOCPICK_ACTION_NONE;
    }

    /* Open-in-place honesty: never deliver a copy URL to an open-in-place picker. */
    if (g_session.unsupported_mode || g_session.mode != ISWS_DOCPICKER_MODE_IMPORT) {
        docpick_cleanup_request_dir(reply->request_id);
        g_session.callback_delivered = 1;
        (void)docpick_hold_for_callback(active_picker);
        return DOCPICK_ACTION_CANCEL;
    }

    /* Cancel / Error / Unsupported: clean up and cancel cleanly. */
    if (reply->status != ISWS_DOCPICKER_STATUS_OK) {
        docpick_cleanup_request_dir(reply->request_id);
        g_session.callback_delivered = 1;
        (void)docpick_hold_for_callback(active_picker);
        return DOCPICK_ACTION_CANCEL;
    }

    /* OK: independently validate staged file inside this guest's container. */
    if (docpick_validate_staged_file(reply->request_id, reply->subdir,
                                     reply->leaf, reply->flags,
                                     out_path, out_cap) != DOCPICK_OK) {
        docpick_cleanup_request_dir(reply->request_id);
        g_session.callback_delivered = 1;
        (void)docpick_hold_for_callback(active_picker);
        return DOCPICK_ACTION_CANCEL;
    }

    dp_record_delivered(reply->request_id);
    g_session.callback_delivered = 1;
    g_session.delivered_url = 1;
    (void)docpick_hold_for_callback(active_picker);
    return DOCPICK_ACTION_DELIVER_URL;
}

int docpick_mark_local_cancel(void *picker, void *presentation) {
    if (!picker || !presentation) return 0;
    if (g_session.active && g_session.picker == picker &&
        g_session.presentation == presentation) {
        if (g_session.callback_delivered) return 0;
        g_session.callback_delivered = 1;
        (void)docpick_hold_for_callback(picker);
        if (!dp_was_delivered(g_session.request_id)) {
            docpick_cleanup_request_dir(g_session.request_id);
        }
        return 1;
    }
    return 1;
}
