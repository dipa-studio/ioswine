/*
 * export_share_wiring_test.c - Host test for the 083 wiring of the 082 file
 * export / share bridge and the 082 bridge transport.
 *
 * Links the real production modules: snapshot.c (+ export_share_wiring.h),
 * present.c, protocol.c, export_share_bridge.c (ESB_HOST_TEST) and
 * container.c, against a fake presenter on a real abstract Unix socket and a
 * mock Objective-C runtime.
 *
 * Covers: READY flags and send gating (-2), the four result mailboxes
 * (session generation, overflow, unadvertised drop, zero id / bad length /
 * nonzero header flags are protocol errors), export (mode 2) delivery,
 * move (mode 3) cancel, folder honest cancel, import/open left to the 081
 * bridge, no-presenter cancel, share text+URL completion exactly once, share
 * of a refused scheme, stale share result, and the share dismiss watchdog.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "present.h"
#include "protocol.h"
#include "container.h"

#define SNAPSHOT_HOST_TEST 1
#include "snapshot.c"

extern void present_test_set_socket_name(const char *name);

const char *lsk_getenv(const char *name) { return name ? getenv(name) : NULL; }
uint32_t _getuid(void) { return 501u; }

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Fake presenter                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    int listen_fd;
    int fd;
    uint32_t flags;
    pthread_t thread;
    pthread_mutex_t mu;
    int ready_sent;
    int export_opens;
    int share_opens;
    int other_bridge;
    uint8_t last_export[ESB_EXPORT_OPEN_MAX_SIZE];
    size_t last_export_len;
    uint8_t last_share[ESB_SHARE_OPEN_MAX_SIZE];
    size_t last_share_len;
} fake_t;

static fake_t g_fake;

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int fake_send_flags(uint16_t type, uint16_t flags, const void *body, uint32_t len) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    int rc;
    isws_encode_header(hdr, type, flags, len);
    pthread_mutex_lock(&g_fake.mu);
    rc = send_all(g_fake.fd, hdr, sizeof(hdr));
    if (rc == 0 && len) rc = send_all(g_fake.fd, body, len);
    pthread_mutex_unlock(&g_fake.mu);
    return rc;
}

static int fake_send(uint16_t type, const void *body, uint32_t len) {
    return fake_send_flags(type, 0, body, len);
}

static void *fake_thread(void *arg) {
    (void)arg;
    int fd = accept(g_fake.listen_fd, NULL, NULL);
    if (fd < 0) return NULL;
    g_fake.fd = fd;
    for (;;) {
        uint8_t hdr[ISWS_HEADER_SIZE];
        uint8_t cbuf[CMSG_SPACE(sizeof(int))];
        struct iovec iov = { .iov_base = hdr, .iov_len = sizeof(hdr) };
        struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf,
                             .msg_controllen = sizeof(cbuf) };
        ssize_t n = recvmsg(fd, &mh, MSG_WAITALL);
        if (n != (ssize_t)sizeof(hdr)) break;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            int passed;
            memcpy(&passed, CMSG_DATA(c), sizeof(passed));
            close(passed);
        }
        uint16_t type, flags;
        uint32_t len;
        static uint8_t body[ISWS_MAX_PAYLOAD];
        if (isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) != 0) break;
        if (len && recv_all(fd, body, len) != 0) break;
        if (type == ISWS_MSG_HELLO) {
            isws_ready_t rd = { .version = ISWS_VERSION, .flags = g_fake.flags,
                                .max_in_flight = ISWS_MAX_IN_FLIGHT };
            uint8_t rb[ISWS_READY_PAYLOAD_SIZE];
            size_t rn = isws_encode_ready(rb, sizeof(rb), &rd);
            fake_send(ISWS_MSG_READY, rb, (uint32_t)rn);
            g_fake.ready_sent = 1;
        } else if (type == ISWS_MSG_FILE_EXPORT_OPEN) {
            pthread_mutex_lock(&g_fake.mu);
            memcpy(g_fake.last_export, body, len);
            g_fake.last_export_len = len;
            g_fake.export_opens++;
            pthread_mutex_unlock(&g_fake.mu);
        } else if (type == ISWS_MSG_SHARE_OPEN) {
            pthread_mutex_lock(&g_fake.mu);
            memcpy(g_fake.last_share, body, len);
            g_fake.last_share_len = len;
            g_fake.share_opens++;
            pthread_mutex_unlock(&g_fake.mu);
        } else if (type == ISWS_MSG_PHOTO_PICK_OPEN || type == ISWS_MSG_MEDIA_SAVE) {
            pthread_mutex_lock(&g_fake.mu);
            g_fake.other_bridge++;
            pthread_mutex_unlock(&g_fake.mu);
        }
    }
    close(fd);
    return NULL;
}

static int fake_start(uint32_t flags, const char *name) {
    struct sockaddr_un addr;
    memset(&g_fake, 0, sizeof(g_fake));
    pthread_mutex_init(&g_fake.mu, NULL);
    g_fake.flags = flags;
    g_fake.fd = -1;
    g_fake.listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path + 1, name, strlen(name));
    if (bind(g_fake.listen_fd, (struct sockaddr *)&addr,
             (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name))) != 0 ||
        listen(g_fake.listen_fd, 1) != 0)
        return -1;
    present_test_set_socket_name(name);
    if (pthread_create(&g_fake.thread, NULL, fake_thread, NULL) != 0) return -1;
    return present_init_timeout(64, 64, 5000);
}

static void fake_stop(void) {
    present_shutdown();
    if (g_fake.fd >= 0) shutdown(g_fake.fd, SHUT_RDWR);
    pthread_join(g_fake.thread, NULL);
    close(g_fake.listen_fd);
    present_test_set_socket_name(NULL);
}

static int fake_count(const int *counter) {
    int v;
    pthread_mutex_lock(&g_fake.mu);
    v = *counter;
    pthread_mutex_unlock(&g_fake.mu);
    return v;
}

static int wait_count(const int *counter, int want) {
    for (int i = 0; i < 2000 && fake_count(counter) < want; i++) usleep(1000);
    return fake_count(counter);
}

static void result16(uint8_t out[16], uint64_t id, uint32_t status, uint32_t tail) {
    isws_wr_u64le(out, id);
    isws_wr_u32le(out + 8, status);
    isws_wr_u32le(out + 12, tail);
}

/* ------------------------------------------------------------------ */
/* Mock Objective-C runtime                                            */
/* ------------------------------------------------------------------ */

enum { K_PLAIN, K_STR, K_URL, K_ARRAY };
typedef struct mobj {
    int kind;
    const char *s;             /* K_STR text, K_URL absoluteString / path */
    struct mobj **items;       /* K_ARRAY */
    unsigned count;
} mobj_t;

static mobj_t m_window, m_root, m_view, m_presentation, m_browser, m_container, m_waiting;
static mobj_t m_picker, m_avc;
static mobj_t *m_top;          /* presented controller, or NULL */
static int m_presented;
static uint64_t m_mode;
static mobj_t m_folder_type = { K_STR, "public.folder", NULL, 0 };
static mobj_t *m_types_items[1] = { &m_folder_type };
static mobj_t m_types = { K_ARRAY, NULL, m_types_items, 1 };
static mobj_t m_url_a = { K_URL, NULL, NULL, 0 };
static mobj_t *m_upload_items[1] = { &m_url_a };
static mobj_t m_upload = { K_ARRAY, NULL, m_upload_items, 1 };
static mobj_t m_share_text = { K_STR, "Check this out", NULL, 0 };
static mobj_t m_share_url = { K_URL, "https://example.com/video?id=7", NULL, 0 };
static mobj_t *m_share_items_arr[2] = { &m_share_text, &m_share_url };
static mobj_t m_share_items = { K_ARRAY, NULL, m_share_items_arr, 2 };
static mobj_t m_tmp_str[16];
static unsigned m_tmp_next;
static int m_cancel_taps, m_delivers, m_dismisses, m_share_cancels, m_reports, m_last_success;
static int m_share_cancel_dismisses = 1;
static void *m_delivered_arg;

static void *m_lookup(const char *name) { return (void *)name; }

static const char *m_class_name(void *obj) {
    if (obj == &m_picker) return "UIDocumentPickerViewController";
    if (obj == &m_avc) return "UIActivityViewController";
    if (obj == &m_browser) return "UIDocumentBrowserViewController";
    if (obj == &m_container) return "DOCRemoteContainerViewController";
    return "Other";
}

static char m_types_ivar;
static void *m_ivar_named(void *cls, const char *name) {
    return !strcmp(cls, "UIDocumentPickerViewController") && !strcmp(name, "_documentTypes") ? &m_types_ivar : NULL;
}
static void *m_ivar_value(void *obj, void *ivar) {
    return obj == &m_picker && ivar == &m_types_ivar ? &m_types : NULL;
}
static void *m_resolve(const char *name) {
    if (!strcmp(name, "class_getInstanceVariable")) return m_ivar_named;
    if (!strcmp(name, "object_getIvar")) return m_ivar_value;
    return NULL;
}

static mobj_t *m_string(const char *s) {
    mobj_t *o = &m_tmp_str[m_tmp_next++ % 16];
    o->kind = K_STR;
    o->s = s;
    return o;
}

static int m_kind_of(void *obj, const char *cls) {
    mobj_t *o = obj;
    if (!strcmp(cls, "UIDocumentPickerViewController")) return obj == &m_picker;
    if (!strcmp(cls, "UIActivityViewController")) return obj == &m_avc;
    if (!strcmp(cls, "NSString")) return o->kind == K_STR;
    if (!strcmp(cls, "NSURL")) return o->kind == K_URL;
    return 0;
}

static void m_dismiss(void) {
    m_presented = 0;
}

static uintptr_t m_msg_send(void *obj, const char *sel, ...) {
    mobj_t *o = obj;
    uintptr_t r = 0;
    va_list args;
    if (!obj) return 0;
    va_start(args, sel);
    if (!strcmp(sel, "respondsToSelector:")) {
        const char *q = va_arg(args, const char *);
        r = strcmp(q, "documentInteractionActivityDelegate") != 0 &&
            strcmp(q, "activityViewController:itemForActivityType:") != 0;
    } else if (!strcmp(sel, "isKindOfClass:")) {
        r = (uintptr_t)m_kind_of(obj, va_arg(args, const char *));
    } else if (!strcmp(sel, "rootViewController")) {
        r = (uintptr_t)&m_root;
    } else if (!strcmp(sel, "presentedViewController")) {
        if ((obj == &m_root || obj == &m_presentation) && m_presented) r = (uintptr_t)m_top;
    } else if (!strcmp(sel, "presentingViewController")) {
        if (obj == m_top && m_presented) r = (uintptr_t)&m_root;
    } else if (!strcmp(sel, "presentationController")) {
        r = (uintptr_t)&m_presentation;
    } else if (!strcmp(sel, "viewIfLoaded")) {
        r = (uintptr_t)&m_view;
    } else if (!strcmp(sel, "window")) {
        r = (uintptr_t)&m_window;
    } else if (!strcmp(sel, "documentPickerMode")) {
        r = (uintptr_t)m_mode;
    } else if (!strcmp(sel, "count")) {
        r = o->kind == K_ARRAY ? o->count : 0;
    } else if (!strcmp(sel, "objectAtIndex:")) {
        uint64_t i = va_arg(args, uint64_t);
        r = (o->kind == K_ARRAY && i < o->count) ? (uintptr_t)o->items[i] : 0;
    } else if (!strcmp(sel, "firstObject")) {
        r = (o->kind == K_ARRAY && o->count) ? (uintptr_t)o->items[0] : 0;
    } else if (!strcmp(sel, "UTF8String")) {
        r = (uintptr_t)(o->kind == K_STR ? o->s : NULL);
    } else if (!strcmp(sel, "lengthOfBytesUsingEncoding:")) {
        r = o->kind == K_STR && o->s ? strlen(o->s) : 0;
    } else if (!strcmp(sel, "path") || !strcmp(sel, "absoluteString")) {
        r = o->kind == K_URL ? (uintptr_t)m_string(o->s) : 0;
    } else if (!strcmp(sel, "stringWithUTF8String:")) {
        r = (uintptr_t)m_string(va_arg(args, const char *));
    } else if (!strcmp(sel, "_childViewController")) {
        r = (uintptr_t)&m_browser;
    } else if (!strcmp(sel, "parentViewController")) {
        r = obj == &m_browser ? (uintptr_t)&m_picker : 0;
    } else if (!strcmp(sel, "remoteViewController")) {
        r = obj == &m_browser ? (uintptr_t)&m_container : 0;
    } else if (!strcmp(sel, "waitingController") || !strcmp(sel, "containedViewController")) {
        r = (uintptr_t)&m_waiting;
    } else if (!strcmp(sel, "uploadURLs")) {
        r = (uintptr_t)&m_upload;
    } else if (!strcmp(sel, "activityItems")) {
        r = (uintptr_t)&m_share_items;
    } else if (!strcmp(sel, "_didTapCancel")) {
        m_cancel_taps++;
        m_dismiss();
    } else if (!strcmp(sel, "_callDelegateWithSelectedURLsAndDismiss:")) {
        m_delivered_arg = va_arg(args, void *);
        m_delivers++;
        m_dismiss();
    } else if (!strcmp(sel, "dismissViewControllerAnimated:completion:")) {
        m_dismisses++;
        m_dismiss();
    } else if (!strcmp(sel, "_cancel")) {
        m_share_cancels++;
        if (m_share_cancel_dismisses) m_dismiss();
    } else if (!strcmp(sel, "mainPresenter:didCompleteActivity:withSuccess:returnedItems:error:")) {
        (void)va_arg(args, void *);
        (void)va_arg(args, void *);
        m_last_success = va_arg(args, int);
        m_reports++;
    }
    /* extension, remoteViewController of the container, serviceExtension,
     * isHidden, isBeingDismissed, _remoteSheet, ...: nil / NO. */
    va_end(args);
    return r;
}

static void init_mock_runtime(void) {
    static snapshot_test_ops_t ops = { .dlsym_default = m_resolve };
    snapshot_test_reset();
    g_test_ops = &ops;
    g_syms.objc_msgSend = m_msg_send;
    g_syms.sel_registerName = g_syms.objc_getClass = m_lookup;
    g_syms.object_getClassName = m_class_name;
    g_syms.sel_rootViewController = m_lookup("rootViewController");
    g_syms.sel_presentedViewController = m_lookup("presentedViewController");
    g_syms.sel_respondsToSelector = m_lookup("respondsToSelector:");
    g_syms.sel_isHidden = m_lookup("isHidden");
    g_syms.sel_isKindOfClass = m_lookup("isKindOfClass:");
    g_syms.sel_count = m_lookup("count");
    g_syms.sel_objectAtIndex = m_lookup("objectAtIndex:");
}

static void present_vc(mobj_t *vc) {
    m_top = vc;
    m_presented = 1;
    m_cancel_taps = m_delivers = m_dismisses = m_share_cancels = m_reports = 0;
    m_last_success = -1;
    m_delivered_arg = NULL;
}

static void settle(int ticks) {
    for (int i = 0; i < ticks; i++) {
        g_frame_no++;
        snap_nav_settle(&m_window);
        usleep(500);
    }
}

static void settle_until(const int *counter, int want) {
    for (int i = 0; i < 2000 && *counter < want; i++) settle(1);
}

/* ------------------------------------------------------------------ */
/* Container                                                           */
/* ------------------------------------------------------------------ */

static char g_root_dir[PATH_MAX], g_home[PATH_MAX + 32], g_file[PATH_MAX + 64];

static void setup_container(void) {
    char cmd[PATH_MAX * 2];
    snprintf(g_root_dir, sizeof(g_root_dir), "build/tests/host/esw-XXXXXX");
    snprintf(cmd, sizeof(cmd), "mkdir -p build/tests/host");
    if (system(cmd) != 0 || !mkdtemp(g_root_dir)) exit(2);
    char real[PATH_MAX];
    if (!realpath(g_root_dir, real)) exit(2);
    snprintf(g_home, sizeof(g_home), "%s/home", real);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s/Documents' '%s/tmp'", g_home, g_home);
    if (system(cmd) != 0) exit(2);
    snprintf(g_file, sizeof(g_file), "%s/Documents/Backup 2026.aib", g_home);
    FILE *f = fopen(g_file, "w");
    if (!f) exit(2);
    fputs("{\"library\":[]}\n", f);
    fclose(f);
    if (container_set_home(g_home) != XW_OK) exit(2);
    m_url_a.s = g_file;
}

static void cleanup_container(void) {
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "chmod -R u+rwx '%s' 2>/dev/null; rm -rf '%s'", g_root_dir, g_root_dir);
    if (system(cmd) != 0) fprintf(stderr, "warning: cleanup failed\n");
}

static int outbox_exists(uint64_t id) {
    char p[PATH_MAX + 128];
    struct stat st;
    snprintf(p, sizeof(p), "%s/tmp/Outbox/r%016llx", g_home, (unsigned long long)id);
    return stat(p, &st) == 0;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static void test_transport(void) {
    char name[64];
    present_bridge_result_t r;
    uint8_t body[16];
    uint8_t open16[32] = { 1 };
    snprintf(name, sizeof(name), "ioswine-esw-t-%d", (int)getpid());
    CHECK(fake_start(ISWS_READY_FLAG_FILE_EXPORT | ISWS_READY_FLAG_PHOTO_PICK, name) == 0);
    CHECK(present_peer_ready_flags() == (ISWS_READY_FLAG_FILE_EXPORT | ISWS_READY_FLAG_PHOTO_PICK));
    CHECK(present_peer_supports_file_export() == 1);
    CHECK(present_peer_supports_share() == 0);
    CHECK(present_peer_supports_photo_pick() == 1);
    CHECK(present_peer_supports_media_save() == 0);

    /* Send gating: unadvertised -> -2 (session kept), bad body -> -1. */
    CHECK(present_send_share_open(open16, ISWS_SHARE_OPEN_MIN_SIZE) == -2);
    CHECK(present_send_media_save(open16, ISWS_MEDIA_SAVE_MIN_SIZE) == -2);
    CHECK(present_send_photo_pick_open(open16, 15) == -1);
    memset(open16, 0, 8);
    CHECK(present_send_photo_pick_open(open16, 16) == -1); /* request_id 0 */
    open16[0] = 5;
    CHECK(present_send_photo_pick_open(open16, 16) == 0);
    CHECK(wait_count(&g_fake.other_bridge, 1) == 1);
    CHECK(present_connected() == 1);

    /* Mailboxes: unadvertised share result is dropped, others queue with
     * the session generation; overflow keeps the newest four. */
    uint64_t gen = present_session_gen();
    result16(body, 9, 0, 0);
    CHECK(fake_send(ISWS_MSG_SHARE_RESULT, body, 16) == 0);
    for (uint64_t id = 1; id <= 6; id++) {
        result16(body, id, 0, 1);
        CHECK(fake_send(ISWS_MSG_FILE_EXPORT_RESULT, body, 16) == 0);
    }
    result16(body, 77, 1, 0);
    CHECK(fake_send(ISWS_MSG_PHOTO_PICK_RESULT, body, 16) == 0);
    int pumped = 0;
    for (int i = 0; i < 50; i++) {
        pumped |= present_pump();
        usleep(1000);
    }
    CHECK(pumped == 0 && present_connected() == 1);
    CHECK(present_poll_share_result(&r) == 0);
    for (uint64_t id = 3; id <= 6; id++) {
        CHECK(present_poll_file_export_result(&r) == 1 && r.len == 16 &&
              isws_rd_u64le(r.body) == id && r.session_gen == gen);
    }
    CHECK(present_poll_file_export_result(&r) == 0);
    CHECK(present_poll_photo_pick_result(&r) == 1 && isws_rd_u64le(r.body) == 77 && r.len == 16);
    CHECK(present_poll_media_save_result(&r) == 0);

    /* A zero request_id is a protocol error. */
    result16(body, 0, 0, 1);
    CHECK(fake_send(ISWS_MSG_FILE_EXPORT_RESULT, body, 16) == 0);
    int dead = 0;
    for (int i = 0; i < 500 && !dead; i++) {
        dead = present_pump() != 0;
        usleep(1000);
    }
    CHECK(dead && present_connected() == 0 && present_session_gen() == 0);
    fake_stop();

    /* Bad length and nonzero header flags are protocol errors too; a
     * reconnect starts with empty mailboxes. */
    snprintf(name, sizeof(name), "ioswine-esw-u-%d", (int)getpid());
    CHECK(fake_start(ISWS_READY_FLAG_SHARE, name) == 0);
    result16(body, 3, 0, 0);
    CHECK(fake_send(ISWS_MSG_SHARE_RESULT, body, 15) == 0);
    dead = 0;
    for (int i = 0; i < 500 && !dead; i++) {
        dead = present_pump() != 0;
        usleep(1000);
    }
    CHECK(dead);
    fake_stop();
    snprintf(name, sizeof(name), "ioswine-esw-v-%d", (int)getpid());
    CHECK(fake_start(ISWS_READY_FLAG_SHARE, name) == 0);
    CHECK(present_poll_file_export_result(&r) == 0);
    CHECK(fake_send_flags(ISWS_MSG_SHARE_RESULT, 1, body, 16) == 0);
    dead = 0;
    for (int i = 0; i < 500 && !dead; i++) {
        dead = present_pump() != 0;
        usleep(1000);
    }
    CHECK(dead);
    fake_stop();
}

static void test_no_presenter(void) {
    /* Not connected: an export picker and a share sheet cancel at once. */
    present_vc(&m_picker);
    m_mode = ESB_UIKIT_MODE_EXPORT;
    settle(1);
    CHECK(m_cancel_taps == 1 && m_delivers == 0);
    settle(3);
    CHECK(m_cancel_taps == 1);

    present_vc(&m_avc);
    settle(ESB_SHARE_GRACE_TICKS + 2);
    CHECK(m_share_cancels == 1 && m_reports == 0);
    present_vc(NULL);
    settle(2);
}

static void test_export_flow(void) {
    char name[64];
    snprintf(name, sizeof(name), "ioswine-esw-e-%d", (int)getpid());
    CHECK(fake_start(ISWS_READY_FLAG_FILE_EXPORT | ISWS_READY_FLAG_SHARE, name) == 0);

    /* Export (asCopy:YES, mode 2): staged, sent, delivered once on OK. */
    present_vc(&m_picker);
    m_mode = ESB_UIKIT_MODE_EXPORT;
    settle(1);
    CHECK(m_cancel_taps == 0);
    CHECK(wait_count(&g_fake.export_opens, 1) == 1);
    esb_export_open_t open;
    pthread_mutex_lock(&g_fake.mu);
    int ok = esb_decode_export_open(g_fake.last_export, g_fake.last_export_len, &open) == 0;
    pthread_mutex_unlock(&g_fake.mu);
    CHECK(ok && open.mode == ESB_EXPORT_MODE_COPY && open.item_count == 1);
    CHECK(strcmp(open.items[0].leaf, "Backup 2026.aib") == 0 &&
          strcmp(open.items[0].mime, "application/json") == 0 && open.items[0].size == 15);
    CHECK(outbox_exists(open.request_id));
    uint8_t body[16];
    isws_wr_u64le(body, open.request_id);
    isws_wr_u32le(body + 8, ESB_STATUS_OK);
    isws_wr_u16le(body + 12, 1);
    isws_wr_u16le(body + 14, 0);
    CHECK(fake_send(ISWS_MSG_FILE_EXPORT_RESULT, body, 16) == 0);
    settle_until(&m_delivers, 1);
    CHECK(m_delivers == 1 && m_delivered_arg == &m_upload && m_cancel_taps == 0);
    CHECK(!outbox_exists(open.request_id));
    CHECK(fake_send(ISWS_MSG_FILE_EXPORT_RESULT, body, 16) == 0); /* duplicate */
    settle(20);
    CHECK(m_delivers == 1 && m_cancel_taps == 0 && present_connected() == 1);
    present_vc(NULL);
    settle(1);

    /* Move (one-argument initForExportingURLs:, mode 3): Android cancel. */
    present_vc(&m_picker);
    m_mode = ESB_UIKIT_MODE_MOVE;
    settle(1);
    CHECK(wait_count(&g_fake.export_opens, 2) == 2);
    pthread_mutex_lock(&g_fake.mu);
    ok = esb_decode_export_open(g_fake.last_export, g_fake.last_export_len, &open) == 0;
    pthread_mutex_unlock(&g_fake.mu);
    CHECK(ok && open.mode == ESB_EXPORT_MODE_MOVE);
    isws_wr_u64le(body, open.request_id);
    isws_wr_u32le(body + 8, ESB_STATUS_CANCELLED);
    isws_wr_u16le(body + 12, 0);
    CHECK(fake_send(ISWS_MSG_FILE_EXPORT_RESULT, body, 16) == 0);
    settle_until(&m_cancel_taps, 1);
    CHECK(m_cancel_taps == 1 && m_delivers == 0);
    present_vc(NULL);
    settle(1);

    /* Folder pick: honest cancel, nothing on the wire. */
    present_vc(&m_picker);
    m_mode = ESB_UIKIT_MODE_OPEN;
    m_types.count = 1;
    settle(1);
    CHECK(m_cancel_taps == 1 && esb_last_reason() == ESB_REASON_FOLDER);
    usleep(20000);
    CHECK(fake_count(&g_fake.export_opens) == 2);
    present_vc(NULL);
    settle(1);

    /* Open-in-place / import stay with the 081 bridge. */
    present_vc(&m_picker);
    m_types.count = 0;
    settle(3);
    CHECK(m_cancel_taps == 0 && m_delivers == 0);
    m_mode = ESB_UIKIT_MODE_IMPORT;
    settle(3);
    CHECK(m_cancel_taps == 0 && m_delivers == 0 && fake_count(&g_fake.export_opens) == 2);
    present_vc(NULL);
    settle(1);

    /* Share: text + https URL after the grace period, completed once. */
    present_vc(&m_avc);
    settle(ESB_SHARE_GRACE_TICKS - 2);
    CHECK(fake_count(&g_fake.share_opens) == 0);
    settle(4);
    CHECK(wait_count(&g_fake.share_opens, 1) == 1);
    esb_share_open_t share;
    pthread_mutex_lock(&g_fake.mu);
    ok = esb_decode_share_open(g_fake.last_share, g_fake.last_share_len, &share) == 0;
    pthread_mutex_unlock(&g_fake.mu);
    CHECK(ok && share.item_count == 2);
    CHECK(share.items[0].kind == ESB_SHARE_KIND_TEXT &&
          memcmp(share.data + share.items[0].data_off, "Check this out", 14) == 0);
    CHECK(share.items[1].kind == ESB_SHARE_KIND_URL &&
          memcmp(share.data + share.items[1].data_off, "https://example.com/video?id=7", 30) == 0);
    result16(body, share.request_id + 100, ESB_STATUS_OK, 0); /* stale id */
    CHECK(fake_send(ISWS_MSG_SHARE_RESULT, body, 16) == 0);
    settle(20);
    CHECK(m_reports == 0 && m_share_cancels == 0);
    result16(body, share.request_id, ESB_STATUS_OK, 0);
    CHECK(fake_send(ISWS_MSG_SHARE_RESULT, body, 16) == 0);
    settle_until(&m_reports, 1);
    CHECK(m_reports == 1 && m_last_success == 1 && m_share_cancels == 1);
    CHECK(fake_send(ISWS_MSG_SHARE_RESULT, body, 16) == 0);
    settle(20);
    CHECK(m_reports == 1 && m_share_cancels == 1);
    present_vc(NULL);
    settle(1);

    /* A refused scheme cancels the whole share without sending it. */
    m_share_url.s = "javascript:alert(1)";
    present_vc(&m_avc);
    settle(ESB_SHARE_GRACE_TICKS + 2);
    CHECK(m_share_cancels == 1 && m_reports == 0 && esb_last_reason() == ESB_REASON_BAD_ITEM);
    usleep(20000);
    CHECK(fake_count(&g_fake.share_opens) == 1);
    present_vc(NULL);
    settle(1);

    /* Android cancel, and _cancel that does not take the sheet down: one
     * forced dismissal after the watchdog, reported as not completed. */
    m_share_url.s = "https://example.com/a";
    m_share_cancel_dismisses = 0;
    present_vc(&m_avc);
    settle(ESB_SHARE_GRACE_TICKS + 2);
    CHECK(wait_count(&g_fake.share_opens, 2) == 2);
    pthread_mutex_lock(&g_fake.mu);
    ok = esb_decode_share_open(g_fake.last_share, g_fake.last_share_len, &share) == 0;
    pthread_mutex_unlock(&g_fake.mu);
    CHECK(ok);
    result16(body, share.request_id, ESB_STATUS_CANCELLED, 0);
    CHECK(fake_send(ISWS_MSG_SHARE_RESULT, body, 16) == 0);
    settle_until(&m_share_cancels, 1);
    CHECK(m_share_cancels == 1 && m_reports == 0 && m_presented == 1);
    settle(ESB_DISMISS_WATCHDOG_TICKS + 5);
    CHECK(m_dismisses == 1 && m_reports == 1 && m_last_success == 0 && m_presented == 0);
    m_share_cancel_dismisses = 1;
    present_vc(NULL);
    settle(1);

    fake_stop();
}

int main(void) {
    setup_container();
    init_mock_runtime();
    test_transport();
    test_no_presenter();
    test_export_flow();
    cleanup_container();
    printf("export_share_wiring_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
