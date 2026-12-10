/*
 * clipboard_bridge_jni.c - Native peer-authenticated Unix socket server and
 * optional Android JNI binding for the IWPB v1 clipboard bridge.
 *
 * Security & privacy invariants:
 *   - Authenticates SO_PEERCRED.uid immediately on accept() before reading any bytes.
 *   - Enforces payload_len <= 256 KiB before allocating or reading payload data.
 *   - Rejects truncated headers/payloads, invalid UTF-8, and unknown flags/opcodes.
 *   - Zeroes reusable text buffers after each request and on teardown.
 *   - NEVER logs clipboard text contents anywhere.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "clipboard_bridge_server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef IOSWINE_CLIPBOARD_JNI
#include <jni.h>
#include <android/log.h>
#endif

static void secure_zero(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    size_t i;
    if (!v) return;
    for (i = 0; i < n; i++) v[i] = 0u;
}

static int64_t srv_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static int srv_remaining_ms(int64_t deadline) {
    int64_t rem = deadline - srv_now_ms();
    if (rem <= 0) return 0;
    if (rem > 600000) return 600000;
    return (int)rem;
}

static void srv_log(const iwpb_server_t *srv,
                    const char *event,
                    uint16_t op,
                    uint16_t status,
                    uint32_t payload_len,
                    uint64_t change_count,
                    uint32_t peer_uid) {
    if (srv && srv->log_fn) {
        srv->log_fn(srv->log_ctx, event, op, status, payload_len, change_count, peer_uid);
    }
}

static int srv_peer_uid_allowed(const iwpb_server_t *srv, uint32_t peer_uid) {
    if (peer_uid == srv->presenter_uid) return 1;
    /* launch.sh guests that are not root: shell (2000) or the WebKit UID (2990). */
    if (srv->allow_shell && (peer_uid == IWPB_UID_SHELL || peer_uid == IWPB_UID_GUEST)) return 1;
    if (srv->allow_root && peer_uid == IWPB_UID_ROOT) return 1;
    return 0;
}

static int srv_poll_fd_or_wake(int fd, int wake_rd, short events, int timeout_ms,
                               int *woke_out) {
    struct pollfd pfds[2];
    int r;
    if (woke_out) *woke_out = 0;
    pfds[0].fd = fd;
    pfds[0].events = events;
    pfds[0].revents = 0;
    pfds[1].fd = wake_rd;
    pfds[1].events = POLLIN;
    pfds[1].revents = 0;
    for (;;) {
        r = poll(pfds, 2, timeout_ms);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return r;
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (woke_out) *woke_out = 1;
            return 0;
        }
        return r;
    }
}

static int srv_send_all(int fd, int wake_rd, const uint8_t *buf, size_t len, int64_t deadline) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int rem = srv_remaining_ms(deadline);
            int woke = 0;
            int pr;
            if (rem <= 0) return -1;
            pr = srv_poll_fd_or_wake(fd, wake_rd, POLLOUT, rem, &woke);
            if (woke || pr <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

/*
 * Reads exact `len` bytes.
 * Returns:
 *   1  -> full buffer received
 *   0  -> clean 0-byte EOF before first byte (or shutdown wake)
 *  -1  -> truncated stream, timeout, or socket error
 */
static int srv_recv_exact(int fd, int wake_rd, uint8_t *buf, size_t len, int64_t deadline) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, buf + got, len - got, MSG_DONTWAIT);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) {
            return (got == 0u) ? 0 : -1;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int rem = srv_remaining_ms(deadline);
            int woke = 0;
            int pr;
            if (rem <= 0) return (got == 0u) ? 0 : -1;
            pr = srv_poll_fd_or_wake(fd, wake_rd, POLLIN, rem, &woke);
            if (woke) return 0;
            if (pr == 0) return (got == 0u) ? 0 : -1;
            if (pr < 0) return -1;
            continue;
        }
        return -1;
    }
    return 1;
}

static void srv_send_error_frame(int fd, int wake_rd, uint16_t status, int64_t deadline) {
    iwpb_hdr_t err;
    uint8_t hbuf[IWPB_HDR_SIZE];
    memset(&err, 0, sizeof(err));
    err.version = IWPB_VERSION;
    err.op = IWPB_OP_ERROR;
    err.status = status;
    iwpb_encode_hdr(hbuf, &err);
    (void)srv_send_all(fd, wake_rd, hbuf, IWPB_HDR_SIZE, deadline);
}

static void srv_handle_client(iwpb_server_t *srv, int cfd) {
    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    uint32_t peer_uid = 0xffffffffu;

    /* Authenticate peer credentials BEFORE reading any untrusted bytes. */
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred_len != sizeof(cred) ||
        !srv_peer_uid_allowed(srv, (uint32_t)cred.uid)) {
        if (cred_len == sizeof(cred)) peer_uid = (uint32_t)cred.uid;
        pthread_mutex_lock(&srv->stats_mu);
        srv->stats.rejected_peers++;
        pthread_mutex_unlock(&srv->stats_mu);
        srv_log(srv, "peer_rejected", 0u, IWPB_STATUS_UNAUTHORIZED, 0u, 0u, peer_uid);
        {
            iwpb_hdr_t err;
            uint8_t hbuf[IWPB_HDR_SIZE];
            memset(&err, 0, sizeof(err));
            err.version = IWPB_VERSION;
            err.op = IWPB_OP_ERROR;
            err.status = IWPB_STATUS_UNAUTHORIZED;
            iwpb_encode_hdr(hbuf, &err);
            /* Non-blocking best-effort rejection frame; never block on unauthorized peer. */
            (void)send(cfd, hbuf, IWPB_HDR_SIZE, MSG_DONTWAIT | MSG_NOSIGNAL);
        }
        close(cfd);
        return;
    }

    peer_uid = (uint32_t)cred.uid;
    pthread_mutex_lock(&srv->stats_mu);
    srv->stats.accepted_peers++;
    pthread_mutex_unlock(&srv->stats_mu);
    srv_log(srv, "peer_accepted", 0u, IWPB_STATUS_OK, 0u, 0u, peer_uid);

    for (;;) {
        uint8_t hbuf[IWPB_HDR_SIZE];
        iwpb_hdr_t req;
        iwpb_hdr_t rep;
        int64_t deadline = srv_now_ms() + (int64_t)srv->io_timeout_ms;
        int r = srv_recv_exact(cfd, srv->wake_rd, hbuf, IWPB_HDR_SIZE, deadline);
        if (r == 0) {
            break; /* Clean EOF or shutdown wake. */
        }
        if (r < 0) {
            pthread_mutex_lock(&srv->stats_mu);
            srv->stats.proto_errors++;
            pthread_mutex_unlock(&srv->stats_mu);
            srv_log(srv, "truncated_header", 0u, IWPB_STATUS_BAD_REQUEST, 0u, 0u, peer_uid);
            break;
        }

        int dec = iwpb_decode_hdr(hbuf, IWPB_HDR_SIZE, &req);
        if (dec == IWPB_ERR_TOO_LARGE) {
            pthread_mutex_lock(&srv->stats_mu);
            srv->stats.proto_errors++;
            pthread_mutex_unlock(&srv->stats_mu);
            srv_log(srv, "oversize_request", 0u, IWPB_STATUS_TOO_LARGE, 0u, 0u, peer_uid);
            srv_send_error_frame(cfd, srv->wake_rd, IWPB_STATUS_TOO_LARGE, deadline);
            break;
        }
        if (dec != IWPB_OK || iwpb_validate_request_hdr(&req) != IWPB_OK) {
            pthread_mutex_lock(&srv->stats_mu);
            srv->stats.proto_errors++;
            pthread_mutex_unlock(&srv->stats_mu);
            srv_log(srv, "bad_request", req.op, IWPB_STATUS_BAD_REQUEST, req.payload_len, 0u, peer_uid);
            srv_send_error_frame(cfd, srv->wake_rd, IWPB_STATUS_BAD_REQUEST, deadline);
            break;
        }

        memset(&rep, 0, sizeof(rep));
        rep.version = IWPB_VERSION;

        if (req.op == IWPB_OP_GET_TEXT) {
            size_t out_len = 0;
            uint64_t count = 0;
            uint16_t flags = 0;
            uint16_t status = IWPB_STATUS_UNAVAILABLE;

            pthread_mutex_lock(&srv->stats_mu);
            srv->stats.get_requests++;
            pthread_mutex_unlock(&srv->stats_mu);

            if (srv->ops.get_text) {
                status = srv->ops.get_text(srv->ops_ctx,
                                           srv->scratch, IWPB_MAX_TEXT_BYTES,
                                           &out_len, &count, &flags);
            }
            if (status == IWPB_STATUS_OK) {
                if (out_len == 0u) {
                    status = IWPB_STATUS_EMPTY;
                } else if (out_len > IWPB_MAX_TEXT_BYTES) {
                    status = IWPB_STATUS_TOO_LARGE;
                    out_len = 0u;
                } else if (!iwpb_utf8_valid(srv->scratch, out_len)) {
                    status = IWPB_STATUS_INTERNAL;
                    out_len = 0u;
                }
            } else {
                out_len = 0u;
            }

            rep.op = IWPB_OP_GET_TEXT_REPLY;
            rep.status = status;
            rep.flags = (uint16_t)(flags & IWPB_FLAG_VALID_MASK);
            rep.change_count = count;
            rep.payload_len = (uint32_t)out_len;

            srv_log(srv, "get_text", rep.op, rep.status, rep.payload_len, rep.change_count, peer_uid);
            iwpb_encode_hdr(hbuf, &rep);
            if (srv_send_all(cfd, srv->wake_rd, hbuf, IWPB_HDR_SIZE, deadline) != 0) {
                secure_zero(srv->scratch, out_len);
                break;
            }
            if (out_len > 0u) {
                int s = srv_send_all(cfd, srv->wake_rd, srv->scratch, out_len, deadline);
                secure_zero(srv->scratch, out_len);
                if (s != 0) break;
            }
        } else if (req.op == IWPB_OP_SET_TEXT) {
            uint64_t count = 0;
            uint16_t flags = 0;
            uint16_t status = IWPB_STATUS_UNAVAILABLE;

            pthread_mutex_lock(&srv->stats_mu);
            srv->stats.set_requests++;
            pthread_mutex_unlock(&srv->stats_mu);

            if (req.payload_len > 0u) {
                int pr = srv_recv_exact(cfd, srv->wake_rd, srv->scratch,
                                        req.payload_len, deadline);
                if (pr != 1) {
                    secure_zero(srv->scratch, req.payload_len);
                    pthread_mutex_lock(&srv->stats_mu);
                    srv->stats.proto_errors++;
                    pthread_mutex_unlock(&srv->stats_mu);
                    srv_log(srv, "truncated_payload", req.op, IWPB_STATUS_BAD_REQUEST,
                            req.payload_len, 0u, peer_uid);
                    break;
                }
            }

            if (!iwpb_utf8_valid(srv->scratch, req.payload_len)) {
                status = IWPB_STATUS_BAD_UTF8;
            } else if (srv->ops.set_text) {
                status = srv->ops.set_text(srv->ops_ctx,
                                           srv->scratch, req.payload_len,
                                           &count, &flags);
            }
            if (req.payload_len > 0u) {
                secure_zero(srv->scratch, req.payload_len);
            }

            rep.op = IWPB_OP_SET_TEXT_REPLY;
            rep.status = status;
            rep.flags = (uint16_t)(flags & IWPB_FLAG_VALID_MASK);
            rep.change_count = count;
            rep.payload_len = 0u;

            srv_log(srv, "set_text", rep.op, rep.status, req.payload_len, rep.change_count, peer_uid);
            iwpb_encode_hdr(hbuf, &rep);
            if (srv_send_all(cfd, srv->wake_rd, hbuf, IWPB_HDR_SIZE, deadline) != 0) {
                break;
            }
        } else if (req.op == IWPB_OP_GET_META) {
            uint64_t count = 0;
            uint16_t flags = 0;
            uint16_t status = IWPB_STATUS_UNAVAILABLE;

            pthread_mutex_lock(&srv->stats_mu);
            srv->stats.meta_requests++;
            pthread_mutex_unlock(&srv->stats_mu);

            if (srv->ops.get_meta) {
                status = srv->ops.get_meta(srv->ops_ctx, &count, &flags);
            }

            rep.op = IWPB_OP_GET_META_REPLY;
            rep.status = status;
            rep.flags = (uint16_t)(flags & IWPB_FLAG_VALID_MASK);
            rep.change_count = count;
            rep.payload_len = 0u;

            srv_log(srv, "get_meta", rep.op, rep.status, 0u, rep.change_count, peer_uid);
            iwpb_encode_hdr(hbuf, &rep);
            if (srv_send_all(cfd, srv->wake_rd, hbuf, IWPB_HDR_SIZE, deadline) != 0) {
                break;
            }
        }
    }

    close(cfd);
}

static void *srv_thread_main(void *arg) {
    iwpb_server_t *srv = (iwpb_server_t *)arg;
    for (;;) {
        int woke = 0;
        int pr = srv_poll_fd_or_wake(srv->listen_fd, srv->wake_rd, POLLIN, -1, &woke);
        if (woke || pr < 0) break;
        for (;;) {
            int cfd = accept4(srv->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                break;
            }
            srv_handle_client(srv, cfd);
        }
    }
    return NULL;
}

int iwpb_server_start(iwpb_server_t *srv, const iwpb_server_cfg_t *cfg) {
    struct sockaddr_un sa;
    const char *path;
    size_t len;
    socklen_t alen;
    int wake[2] = { -1, -1 };

    if (!srv || !cfg) return -1;
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = -1;
    srv->wake_rd = -1;
    srv->wake_wr = -1;

    path = (cfg->socket_path && cfg->socket_path[0] != '\0')
        ? cfg->socket_path : IWPB_DEFAULT_SOCKET;
    len = strlen(path);
    if (len == 0u || len >= sizeof(srv->socket_path)) return -1;
    if (path[0] == '@' && len < 2u) return -1;
    memcpy(srv->socket_path, path, len + 1u);
    srv->is_abstract = (path[0] == '@') ? 1 : 0;

    srv->io_timeout_ms = (cfg->io_timeout_ms > 0) ? cfg->io_timeout_ms : 2000;
    if (cfg->use_explicit_uid) {
        srv->presenter_uid = cfg->presenter_uid;
        srv->allow_shell = cfg->allow_shell ? 1 : 0;
        srv->allow_root = cfg->allow_root ? 1 : 0;
    } else {
        srv->presenter_uid = (uint32_t)geteuid();
        srv->allow_shell = 1;
        srv->allow_root = 1;
    }
    srv->ops = cfg->ops;
    srv->ops_ctx = cfg->ops_ctx;
    srv->log_fn = cfg->log_fn;
    srv->log_ctx = cfg->log_ctx;

    srv->scratch = (uint8_t *)calloc(1u, IWPB_MAX_TEXT_BYTES);
    if (!srv->scratch) return -1;

    if (pipe2(wake, O_NONBLOCK | O_CLOEXEC) != 0) {
        free(srv->scratch);
        srv->scratch = NULL;
        return -1;
    }
    srv->wake_rd = wake[0];
    srv->wake_wr = wake[1];

    srv->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (srv->listen_fd < 0) {
        close(srv->wake_rd);
        close(srv->wake_wr);
        free(srv->scratch);
        srv->scratch = NULL;
        return -1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (srv->is_abstract) {
        size_t nlen = len - 1u;
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + nlen);
    } else {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
            (void)unlink(path);
        }
        memcpy(sa.sun_path, path, len + 1u);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1u);
    }

    if (bind(srv->listen_fd, (const struct sockaddr *)&sa, alen) != 0 ||
        listen(srv->listen_fd, 8) != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        close(srv->wake_rd);
        close(srv->wake_wr);
        srv->wake_rd = -1;
        srv->wake_wr = -1;
        free(srv->scratch);
        srv->scratch = NULL;
        return -1;
    }

    pthread_mutex_init(&srv->stats_mu, NULL);
    srv->running = 1;
    if (pthread_create(&srv->thread, NULL, srv_thread_main, srv) != 0) {
        srv->running = 0;
        pthread_mutex_destroy(&srv->stats_mu);
        close(srv->listen_fd);
        srv->listen_fd = -1;
        if (!srv->is_abstract) (void)unlink(srv->socket_path);
        close(srv->wake_rd);
        close(srv->wake_wr);
        srv->wake_rd = -1;
        srv->wake_wr = -1;
        free(srv->scratch);
        srv->scratch = NULL;
        return -1;
    }
    return 0;
}

void iwpb_server_stop(iwpb_server_t *srv) {
    uint8_t b = 1u;
    if (!srv) return;
    if (srv->running) {
        if (srv->wake_wr >= 0) {
            ssize_t ignored = write(srv->wake_wr, &b, 1u);
            (void)ignored;
        }
        pthread_join(srv->thread, NULL);
        srv->running = 0;
        pthread_mutex_destroy(&srv->stats_mu);
    }
    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (!srv->is_abstract && srv->socket_path[0] != '\0') {
        struct stat st;
        if (lstat(srv->socket_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
            (void)unlink(srv->socket_path);
        }
    }
    if (srv->wake_rd >= 0) {
        close(srv->wake_rd);
        srv->wake_rd = -1;
    }
    if (srv->wake_wr >= 0) {
        close(srv->wake_wr);
        srv->wake_wr = -1;
    }
    if (srv->scratch) {
        secure_zero(srv->scratch, IWPB_MAX_TEXT_BYTES);
        free(srv->scratch);
        srv->scratch = NULL;
    }
}

void iwpb_server_get_stats(iwpb_server_t *srv, iwpb_server_stats_t *out) {
    if (!srv || !out) return;
    if (srv->running) {
        pthread_mutex_lock(&srv->stats_mu);
        *out = srv->stats;
        pthread_mutex_unlock(&srv->stats_mu);
    } else {
        *out = srv->stats;
    }
}

/* ------------------------------------------------------------------ */
/* Focus-aware reference clipboard store (Android 10+ model)          */
/* ------------------------------------------------------------------ */

static int focus_store_cache_matches(const iwpb_focus_store_t *s,
                                     int empty, int non_text,
                                     const uint8_t *buf, size_t len) {
    if (!s->cache_valid || s->cache_sensitive) return 0;
    if (s->cache_empty != empty || s->cache_non_text != non_text) return 0;
    if (empty) return 1;
    if (s->cache_len != len) return 0;
    if (len == 0u) return 1;
    return memcmp(s->cache_buf, buf, len) == 0;
}

static void focus_store_drop_cache_locked(iwpb_focus_store_t *s) {
    if (s->cache_len > 0u) secure_zero(s->cache_buf, s->cache_len);
    s->cache_len = 0u;
    s->cache_valid = 0;
    s->cache_empty = 0;
    s->cache_non_text = 0;
    s->cache_sensitive = 0;
    s->dirty = 1;
}

static uint16_t focus_store_cached_status_locked(const iwpb_focus_store_t *s) {
    if (s->cache_sensitive) return IWPB_STATUS_UNAUTHORIZED;
    return s->cache_empty ? IWPB_STATUS_EMPTY : IWPB_STATUS_OK;
}

static uint16_t focus_store_refresh_locked(iwpb_focus_store_t *s) {
    /* Caller guarantees s->window_focused != 0 and s->foreground != 0. */
    if (s->backend_unavailable) return IWPB_STATUS_UNAVAILABLE;
    s->sys_read_calls++;
    if (s->sys_oversize) {
        focus_store_drop_cache_locked(s);
        s->dirty = 0;
        return IWPB_STATUS_TOO_LARGE;
    }
    if (s->sys_has_clip && s->sys_sensitive) {
        /* Android 13+ EXTRA_IS_SENSITIVE: never copy the text into the bridge. */
        if (!(s->cache_valid && s->cache_sensitive)) s->change_count++;
        if (s->cache_len > 0u) secure_zero(s->cache_buf, s->cache_len);
        s->cache_len = 0u;
        s->cache_empty = 0;
        s->cache_non_text = 0;
        s->cache_sensitive = 1;
        s->cache_valid = 1;
        s->dirty = 0;
        return IWPB_STATUS_UNAUTHORIZED;
    }
    if (!s->sys_has_clip || s->sys_non_text || s->sys_len == 0u) {
        int non_text = (s->sys_has_clip && s->sys_non_text) ? 1 : 0;
        if (!focus_store_cache_matches(s, 1, non_text, NULL, 0u)) {
            if (s->cache_valid && (!s->cache_empty || s->cache_sensitive)) {
                s->change_count++;
            } else if (!s->cache_valid && non_text) {
                s->change_count++;
            }
            if (s->cache_len > 0u) secure_zero(s->cache_buf, s->cache_len);
            s->cache_len = 0u;
            s->cache_empty = 1;
            s->cache_non_text = non_text;
            s->cache_sensitive = 0;
            s->cache_valid = 1;
        }
        s->dirty = 0;
        return IWPB_STATUS_EMPTY;
    }
    if (!focus_store_cache_matches(s, 0, 0, s->sys_buf, s->sys_len)) {
        s->change_count++;
        if (s->cache_len > 0u) secure_zero(s->cache_buf, s->cache_len);
        memcpy(s->cache_buf, s->sys_buf, s->sys_len);
        s->cache_len = s->sys_len;
        s->cache_empty = 0;
        s->cache_non_text = 0;
        s->cache_sensitive = 0;
        s->cache_valid = 1;
    }
    s->dirty = 0;
    return IWPB_STATUS_OK;
}

/* Shared by GET_TEXT and GET_META: UNAVAILABLE/TOO_LARGE/UNAUTHORIZED or the cache state. */
static uint16_t focus_store_readable_locked(iwpb_focus_store_t *s, uint16_t *flags) {
    if (!s->foreground) return IWPB_STATUS_UNAVAILABLE;
    if (s->window_focused) {
        if (s->dirty || !s->cache_valid) {
            uint16_t status = focus_store_refresh_locked(s);
            if (status == IWPB_STATUS_TOO_LARGE || status == IWPB_STATUS_UNAVAILABLE) return status;
        }
    } else {
        /* Android 10+: NEVER read ClipboardManager when unfocused! */
        if (!s->cache_valid) return IWPB_STATUS_UNAVAILABLE;
        *flags |= IWPB_FLAG_CACHED;
    }
    if (s->cache_sensitive) *flags |= IWPB_FLAG_SENSITIVE;
    return focus_store_cached_status_locked(s);
}

static uint16_t focus_store_get_text_cb(void *ctx,
                                        uint8_t *out_buf, size_t out_cap,
                                        size_t *out_len,
                                        uint64_t *out_change_count,
                                        uint16_t *out_flags) {
    iwpb_focus_store_t *s = (iwpb_focus_store_t *)ctx;
    uint16_t flags = 0u;
    uint16_t status;

    pthread_mutex_lock(&s->mu);
    status = focus_store_readable_locked(s, &flags);
    *out_len = 0u;
    *out_change_count = s->change_count;
    if (status == IWPB_STATUS_TOO_LARGE || status == IWPB_STATUS_UNAVAILABLE) {
        *out_flags = 0u;
        pthread_mutex_unlock(&s->mu);
        return status;
    }
    if (status == IWPB_STATUS_UNAUTHORIZED) {
        *out_flags = flags;
        pthread_mutex_unlock(&s->mu);
        return status;
    }
    if (s->cache_empty) {
        if (s->cache_non_text) flags |= IWPB_FLAG_NON_TEXT;
        *out_flags = flags;
        pthread_mutex_unlock(&s->mu);
        return IWPB_STATUS_EMPTY;
    }
    if (s->cache_len > out_cap) {
        *out_flags = 0u;
        pthread_mutex_unlock(&s->mu);
        return IWPB_STATUS_TOO_LARGE;
    }
    memcpy(out_buf, s->cache_buf, s->cache_len);
    *out_len = s->cache_len;
    if (iwpb_is_http_url(s->cache_buf, s->cache_len)) flags |= IWPB_FLAG_IS_URL;
    *out_flags = flags;
    pthread_mutex_unlock(&s->mu);
    return IWPB_STATUS_OK;
}

static uint16_t focus_store_set_text_cb(void *ctx,
                                        const uint8_t *utf8, size_t len,
                                        uint64_t *out_change_count,
                                        uint16_t *out_flags) {
    iwpb_focus_store_t *s = (iwpb_focus_store_t *)ctx;
    uint16_t flags = 0u;

    if (len > IWPB_MAX_TEXT_BYTES) {
        *out_change_count = 0u;
        *out_flags = 0u;
        return IWPB_STATUS_TOO_LARGE;
    }
    if (!iwpb_utf8_valid(utf8, len)) {
        *out_change_count = 0u;
        *out_flags = 0u;
        return IWPB_STATUS_BAD_UTF8;
    }

    pthread_mutex_lock(&s->mu);
    if (s->backend_unavailable || !s->foreground) {
        /* A stopped presenter never lets a guest replace the Android clipboard. */
        *out_change_count = s->change_count;
        *out_flags = 0u;
        pthread_mutex_unlock(&s->mu);
        return IWPB_STATUS_UNAVAILABLE;
    }

    /* Idempotent repeat write check: when clean and identical, do not advance changeCount. */
    if (!s->dirty && focus_store_cache_matches(s, (len == 0u) ? 1 : 0, 0, utf8, len)) {
        flags |= IWPB_FLAG_UNCHANGED;
        if (len > 0u && iwpb_is_http_url(utf8, len)) flags |= IWPB_FLAG_IS_URL;
        *out_change_count = s->change_count;
        *out_flags = flags;
        pthread_mutex_unlock(&s->mu);
        return IWPB_STATUS_OK;
    }

    /* Write through to simulated Android ClipboardManager. */
    s->sys_write_calls++;
    s->sys_oversize = 0;
    s->sys_non_text = 0;
    s->sys_sensitive = 0;
    if (s->sys_len > 0u) secure_zero(s->sys_buf, s->sys_len);
    if (len == 0u) {
        s->sys_has_clip = 0;
        s->sys_len = 0u;
    } else {
        memcpy(s->sys_buf, utf8, len);
        s->sys_has_clip = 1;
        s->sys_len = len;
    }

    /* Advance changeCount monotonically only if actual value changed (or was unknown/dirty). */
    if (s->dirty || !focus_store_cache_matches(s, (len == 0u) ? 1 : 0, 0, utf8, len)) {
        s->change_count++;
    } else {
        flags |= IWPB_FLAG_UNCHANGED;
    }
    if (s->cache_len > 0u) secure_zero(s->cache_buf, s->cache_len);
    if (len == 0u) {
        s->cache_len = 0u;
        s->cache_empty = 1;
    } else {
        memcpy(s->cache_buf, utf8, len);
        s->cache_len = len;
        s->cache_empty = 0;
        if (iwpb_is_http_url(utf8, len)) flags |= IWPB_FLAG_IS_URL;
    }
    s->cache_non_text = 0;
    s->cache_sensitive = 0;
    s->cache_valid = 1;
    s->dirty = 0;

    *out_change_count = s->change_count;
    *out_flags = flags;
    pthread_mutex_unlock(&s->mu);
    return IWPB_STATUS_OK;
}

static uint16_t focus_store_get_meta_cb(void *ctx,
                                        uint64_t *out_change_count,
                                        uint16_t *out_flags) {
    iwpb_focus_store_t *s = (iwpb_focus_store_t *)ctx;
    uint16_t flags = 0u;
    uint16_t status;

    pthread_mutex_lock(&s->mu);
    status = focus_store_readable_locked(s, &flags);
    *out_change_count = s->change_count;
    if (status == IWPB_STATUS_TOO_LARGE || status == IWPB_STATUS_UNAVAILABLE) {
        *out_flags = 0u;
        pthread_mutex_unlock(&s->mu);
        return status;
    }
    if (status == IWPB_STATUS_OK) {
        if (iwpb_is_http_url(s->cache_buf, s->cache_len)) flags |= IWPB_FLAG_IS_URL;
    } else if (status == IWPB_STATUS_EMPTY && s->cache_non_text) {
        flags |= IWPB_FLAG_NON_TEXT;
    }
    *out_flags = flags;
    pthread_mutex_unlock(&s->mu);
    return status;
}

int iwpb_focus_store_init(iwpb_focus_store_t *s) {
    if (!s) return -1;
    memset(s, 0, sizeof(*s));
    s->sys_buf = (uint8_t *)calloc(1u, IWPB_MAX_TEXT_BYTES);
    s->cache_buf = (uint8_t *)calloc(1u, IWPB_MAX_TEXT_BYTES);
    if (!s->sys_buf || !s->cache_buf) {
        free(s->sys_buf);
        free(s->cache_buf);
        s->sys_buf = NULL;
        s->cache_buf = NULL;
        return -1;
    }
    pthread_mutex_init(&s->mu, NULL);
    return 0;
}

void iwpb_focus_store_destroy(iwpb_focus_store_t *s) {
    if (!s) return;
    pthread_mutex_destroy(&s->mu);
    if (s->sys_buf) {
        secure_zero(s->sys_buf, IWPB_MAX_TEXT_BYTES);
        free(s->sys_buf);
        s->sys_buf = NULL;
    }
    if (s->cache_buf) {
        secure_zero(s->cache_buf, IWPB_MAX_TEXT_BYTES);
        free(s->cache_buf);
        s->cache_buf = NULL;
    }
    s->sys_len = 0u;
    s->cache_len = 0u;
}

void iwpb_focus_store_set_focus(iwpb_focus_store_t *s, int focused) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    if (focused) {
        s->foreground = 1;
        if (!s->window_focused) s->dirty = 1;
    }
    s->window_focused = focused ? 1 : 0;
    pthread_mutex_unlock(&s->mu);
}

void iwpb_focus_store_set_foreground(iwpb_focus_store_t *s, int started) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    if (started) {
        if (!s->foreground) s->dirty = 1;
        s->foreground = 1;
    } else {
        s->foreground = 0;
        s->window_focused = 0;
        focus_store_drop_cache_locked(s);
    }
    pthread_mutex_unlock(&s->mu);
}

int iwpb_focus_store_holds_text(iwpb_focus_store_t *s) {
    int held;
    if (!s) return 0;
    pthread_mutex_lock(&s->mu);
    held = s->cache_len > 0u;
    pthread_mutex_unlock(&s->mu);
    return held;
}

void iwpb_focus_store_set_unavailable(iwpb_focus_store_t *s, int unavailable) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->backend_unavailable = unavailable ? 1 : 0;
    pthread_mutex_unlock(&s->mu);
}

int iwpb_focus_store_set_android_text(iwpb_focus_store_t *s,
                                      const uint8_t *utf8, size_t len,
                                      int sensitive) {
    if (!s || (len > 0u && !utf8) || len > IWPB_MAX_TEXT_BYTES) return -1;
    if (!iwpb_utf8_valid(utf8, len)) return -1;
    pthread_mutex_lock(&s->mu);
    if (s->sys_len > 0u) secure_zero(s->sys_buf, s->sys_len);
    if (len > 0u) memcpy(s->sys_buf, utf8, len);
    s->sys_len = len;
    s->sys_has_clip = (len > 0u) ? 1 : 0;
    s->sys_non_text = 0;
    s->sys_oversize = 0;
    s->sys_sensitive = sensitive ? 1 : 0;
    s->dirty = 1;
    pthread_mutex_unlock(&s->mu);
    return 0;
}

void iwpb_focus_store_set_android_empty(iwpb_focus_store_t *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    if (s->sys_len > 0u) secure_zero(s->sys_buf, s->sys_len);
    s->sys_len = 0u;
    s->sys_has_clip = 0;
    s->sys_non_text = 0;
    s->sys_oversize = 0;
    s->sys_sensitive = 0;
    s->dirty = 1;
    pthread_mutex_unlock(&s->mu);
}

void iwpb_focus_store_set_android_non_text(iwpb_focus_store_t *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    if (s->sys_len > 0u) secure_zero(s->sys_buf, s->sys_len);
    s->sys_len = 0u;
    s->sys_has_clip = 1;
    s->sys_non_text = 1;
    s->sys_oversize = 0;
    s->sys_sensitive = 0;
    s->dirty = 1;
    pthread_mutex_unlock(&s->mu);
}

void iwpb_focus_store_set_android_oversize(iwpb_focus_store_t *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    if (s->sys_len > 0u) secure_zero(s->sys_buf, s->sys_len);
    s->sys_len = 0u;
    s->sys_has_clip = 1;
    s->sys_non_text = 0;
    s->sys_oversize = 1;
    s->sys_sensitive = 0;
    s->dirty = 1;
    pthread_mutex_unlock(&s->mu);
}

void iwpb_focus_store_snapshot_android(iwpb_focus_store_t *s,
                                       uint8_t *out_buf, size_t out_cap,
                                       size_t *out_len,
                                       uint64_t *out_reads,
                                       uint64_t *out_writes) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    if (out_len) *out_len = s->sys_len;
    if (out_buf && out_cap > 0u && s->sys_len > 0u) {
        size_t n = (s->sys_len < out_cap) ? s->sys_len : out_cap;
        memcpy(out_buf, s->sys_buf, n);
    }
    if (out_reads) *out_reads = s->sys_read_calls;
    if (out_writes) *out_writes = s->sys_write_calls;
    pthread_mutex_unlock(&s->mu);
}

iwpb_backend_ops_t iwpb_focus_store_ops(void) {
    iwpb_backend_ops_t ops;
    ops.get_text = focus_store_get_text_cb;
    ops.set_text = focus_store_set_text_cb;
    ops.get_meta = focus_store_get_meta_cb;
    return ops;
}

/* ------------------------------------------------------------------ */
/* Optional Android JNI binding (org.ioswine.surface.ClipboardBridge) */
/* ------------------------------------------------------------------ */
#ifdef IOSWINE_CLIPBOARD_JNI

typedef struct {
    JavaVM       *vm;
    jobject       bridge_global;
    jmethodID     mid_dispatch;
    iwpb_server_t server;
} jni_clipboard_ctx_t;

static void jni_metadata_log(void *ctx, const char *event,
                             uint16_t op, uint16_t status,
                             uint32_t payload_len, uint64_t change_count,
                             uint32_t peer_uid) {
    (void)ctx;
    /* Strict privacy: log ONLY numeric metadata, NEVER clipboard text. */
    __android_log_print(ANDROID_LOG_INFO, "ioswine-clipboard",
                        "%s op=0x%x status=%u len=%u count=%llu uid=%u",
                        event ? event : "event",
                        (unsigned)op, (unsigned)status,
                        (unsigned)payload_len,
                        (unsigned long long)change_count,
                        (unsigned)peer_uid);
}

static int jni_attach_env(JavaVM *vm, JNIEnv **env_out, int *attached_out) {
    jint rc = (*vm)->GetEnv(vm, (void **)env_out, JNI_VERSION_1_6);
    if (rc == JNI_OK) {
        *attached_out = 0;
        return 0;
    }
    if (rc == JNI_EDETACHED) {
        if ((*vm)->AttachCurrentThread(vm, env_out, NULL) == JNI_OK) {
            *attached_out = 1;
            return 0;
        }
    }
    *attached_out = 0;
    return -1;
}

static uint16_t jni_dispatch_op(jni_clipboard_ctx_t *jctx,
                                uint16_t op,
                                const uint8_t *in_buf, size_t in_len,
                                uint8_t *out_buf, size_t out_cap,
                                size_t *out_len,
                                uint64_t *out_change_count,
                                uint16_t *out_flags) {
    JNIEnv *env = NULL;
    int attached = 0;
    jbyteArray j_in = NULL;
    jbyteArray j_rep = NULL;
    uint16_t status = IWPB_STATUS_INTERNAL;

    if (out_len) *out_len = 0u;
    if (out_change_count) *out_change_count = 0u;
    if (out_flags) *out_flags = 0u;

    if (jni_attach_env(jctx->vm, &env, &attached) != 0) {
        return IWPB_STATUS_UNAVAILABLE;
    }

    if (in_len > 0u && in_buf) {
        j_in = (*env)->NewByteArray(env, (jsize)in_len);
        if (!j_in) goto done;
        (*env)->SetByteArrayRegion(env, j_in, 0, (jsize)in_len, (const jbyte *)in_buf);
    }

    j_rep = (jbyteArray)(*env)->CallObjectMethod(
        env, jctx->bridge_global, jctx->mid_dispatch, (jint)op, j_in);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        status = IWPB_STATUS_INTERNAL;
        goto done;
    }
    if (!j_rep) {
        status = IWPB_STATUS_UNAVAILABLE;
        goto done;
    }

    {
        jsize rep_len = (*env)->GetArrayLength(env, j_rep);
        if (rep_len < (jsize)IWPB_HDR_SIZE) {
            status = IWPB_STATUS_INTERNAL;
            goto done;
        }
        uint8_t hbuf[IWPB_HDR_SIZE];
        iwpb_hdr_t hdr;
        (*env)->GetByteArrayRegion(env, j_rep, 0, (jsize)IWPB_HDR_SIZE, (jbyte *)hbuf);
        if (iwpb_decode_hdr(hbuf, IWPB_HDR_SIZE, &hdr) != IWPB_OK) {
            status = IWPB_STATUS_INTERNAL;
            goto done;
        }
        if ((jsize)(IWPB_HDR_SIZE + hdr.payload_len) != rep_len) {
            status = IWPB_STATUS_INTERNAL;
            goto done;
        }
        status = hdr.status;
        if (out_change_count) *out_change_count = hdr.change_count;
        if (out_flags) *out_flags = hdr.flags;
        if (hdr.payload_len > 0u) {
            if (!out_buf || hdr.payload_len > out_cap) {
                status = IWPB_STATUS_TOO_LARGE;
            } else {
                (*env)->GetByteArrayRegion(env, j_rep, (jsize)IWPB_HDR_SIZE,
                                           (jsize)hdr.payload_len, (jbyte *)out_buf);
                if (out_len) *out_len = hdr.payload_len;
            }
        }
    }

done:
    if (j_in) (*env)->DeleteLocalRef(env, j_in);
    if (j_rep) (*env)->DeleteLocalRef(env, j_rep);
    if (attached) (*jctx->vm)->DetachCurrentThread(jctx->vm);
    return status;
}

static uint16_t jni_get_text_cb(void *ctx, uint8_t *out_buf, size_t out_cap,
                                size_t *out_len, uint64_t *out_count, uint16_t *out_flags) {
    return jni_dispatch_op((jni_clipboard_ctx_t *)ctx, IWPB_OP_GET_TEXT,
                           NULL, 0u, out_buf, out_cap, out_len, out_count, out_flags);
}

static uint16_t jni_set_text_cb(void *ctx, const uint8_t *utf8, size_t len,
                                uint64_t *out_count, uint16_t *out_flags) {
    return jni_dispatch_op((jni_clipboard_ctx_t *)ctx, IWPB_OP_SET_TEXT,
                           utf8, len, NULL, 0u, NULL, out_count, out_flags);
}

static uint16_t jni_get_meta_cb(void *ctx, uint64_t *out_count, uint16_t *out_flags) {
    return jni_dispatch_op((jni_clipboard_ctx_t *)ctx, IWPB_OP_GET_META,
                           NULL, 0u, NULL, 0u, NULL, out_count, out_flags);
}

JNIEXPORT jlong JNICALL
Java_org_ioswine_surface_ClipboardBridge_nativeStartServer(
    JNIEnv *env, jobject thiz, jstring j_socket_path, jint timeout_ms) {
    jni_clipboard_ctx_t *jctx = (jni_clipboard_ctx_t *)calloc(1u, sizeof(*jctx));
    const char *sock_cstr = NULL;
    iwpb_server_cfg_t cfg;
    jclass cls;

    if (!jctx) return 0;
    if ((*env)->GetJavaVM(env, &jctx->vm) != JNI_OK) {
        free(jctx);
        return 0;
    }
    jctx->bridge_global = (*env)->NewGlobalRef(env, thiz);
    if (!jctx->bridge_global) {
        free(jctx);
        return 0;
    }
    cls = (*env)->GetObjectClass(env, thiz);
    jctx->mid_dispatch = (*env)->GetMethodID(env, cls, "dispatchFromNative", "(I[B)[B");
    (*env)->DeleteLocalRef(env, cls);
    if (!jctx->mid_dispatch) {
        (*env)->DeleteGlobalRef(env, jctx->bridge_global);
        free(jctx);
        return 0;
    }

    if (j_socket_path) {
        sock_cstr = (*env)->GetStringUTFChars(env, j_socket_path, NULL);
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_path = sock_cstr;
    cfg.io_timeout_ms = (int)timeout_ms;
    cfg.ops.get_text = jni_get_text_cb;
    cfg.ops.set_text = jni_set_text_cb;
    cfg.ops.get_meta = jni_get_meta_cb;
    cfg.ops_ctx = jctx;
    cfg.log_fn = jni_metadata_log;

    {
        int rc = iwpb_server_start(&jctx->server, &cfg);
        if (sock_cstr) (*env)->ReleaseStringUTFChars(env, j_socket_path, sock_cstr);
        if (rc != 0) {
            (*env)->DeleteGlobalRef(env, jctx->bridge_global);
            free(jctx);
            return 0;
        }
    }
    return (jlong)(uintptr_t)jctx;
}

JNIEXPORT void JNICALL
Java_org_ioswine_surface_ClipboardBridge_nativeStopServer(
    JNIEnv *env, jclass cls, jlong handle) {
    jni_clipboard_ctx_t *jctx = (jni_clipboard_ctx_t *)(uintptr_t)handle;
    (void)cls;
    if (!jctx) return;
    iwpb_server_stop(&jctx->server);
    if (jctx->bridge_global) {
        (*env)->DeleteGlobalRef(env, jctx->bridge_global);
        jctx->bridge_global = NULL;
    }
    free(jctx);
}

#endif /* IOSWINE_CLIPBOARD_JNI */
