/* SPDX-License-Identifier: MIT */
#include "wire.h"
#ifdef __APPLE__ /* SDK-free Darwin LP64; sendto takes Darwin flags. */
struct sockaddr_un {
    uint8_t sun_len, sun_family;
    char sun_path[104];
};
extern int socket(int, int, int), connect(int, const void *, unsigned), close(int);
extern long sendto(int, const void *, size_t, int, const void *, unsigned), read(int, void *, size_t);
extern int setsockopt(int, int, int, const void *, unsigned), *__error(void);
extern void *realloc(void *, size_t), free(void *);
extern size_t strlen(const char *);
#define ERRNO (*__error())
#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOL_SOCKET 0xffff
#define SO_SNDTIMEO 0x1005
#define SO_RCVTIMEO 0x1006
#define MSG_NOSIGNAL 0x80000
#define EINTR 4
struct timeval {
    long tv_sec;
    int tv_usec;
};
#else
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#define ERRNO errno
#endif

bool iw_append(IWBytes *b, const void *p, size_t n) {
    if (!n)
        return true;
    if (!p || n > IW_MAX_MESSAGE - b->size)
        return false;
    size_t need = b->size + n;
    if (need > b->capacity) {
        size_t cap = b->capacity ? 2 * b->capacity : 128;
        if (cap < need)
            cap = need;
        if (cap > IW_MAX_MESSAGE)
            cap = IW_MAX_MESSAGE;
        void *v = realloc(b->data, cap);
        if (!v)
            return false;
        b->data = v;
        b->capacity = cap;
    }
    __builtin_memcpy(b->data + b->size, p, n);
    b->size = need;
    return true;
}
void iw_free(IWBytes *b) {
    free(b->data);
    *b = (IWBytes){0};
}
void iw_close(IWClient *c) {
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}
static bool fail(IWClient *c, const char *s) {
    size_t n = strlen(s);
    if (n >= sizeof(c->error))
        n = sizeof(c->error) - 1;
    __builtin_memcpy(c->error, s, n);
    c->error[n] = 0;
    return false;
}
bool iw_connect(IWClient *c, const char *path) {
    c->fd = -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (!path || !*path || strlen(path) >= sizeof(a.sun_path))
        return fail(c, "Invalid helper socket path");
    size_t n = strlen(path) + 1;
    __builtin_memcpy(a.sun_path, path, n);
    unsigned len = (unsigned)(offsetof(struct sockaddr_un, sun_path) + n);
#ifdef __APPLE__
    a.sun_len = len;
#endif
    c->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct timeval t = {.tv_sec = 120};
    if (c->fd < 0 || setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t)) ||
        setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t)) || connect(c->fd, (const void *)&a, len)) {
        iw_close(c);
        return fail(c, "Cannot connect to Metal helper");
    }
    return true;
}
static bool transfer(int fd, void *p, size_t n, bool send) {
    uint8_t *bytes = p;
    while (n) {
        long r = send ? sendto(fd, bytes, n, MSG_NOSIGNAL, NULL, 0) : read(fd, bytes, n);
        if (r < 0 && ERRNO == EINTR)
            continue;
        if (r <= 0)
            return false;
        bytes += r;
        n -= (size_t)r;
    }
    return true;
}
bool iw_rpc_op(IWClient *c, uint32_t op, const void *p, size_t n, IWBytes *result) {
    if (n > IW_MAX_MESSAGE || (!p && n))
        return fail(c, "Invalid Metal request length");
    uint32_t version = op >= IW_PIPELINE2 ? 2 : 1, magic = version == 1 ? IW_MAGIC : IW_MAGIC2;
    IWHeader h = {magic, version, op, (uint32_t)n, 0, 0};
    if (c->fd < 0 || !transfer(c->fd, &h, sizeof(h), true) || !transfer(c->fd, (void *)p, n, true) ||
        !transfer(c->fd, &h, sizeof(h), false) || h.magic != magic || h.version != version ||
        h.op != op || h.flags || h.size > IW_MAX_MESSAGE)
        goto lost;
    uint8_t *reply = realloc(result->data, (size_t)h.size + 1);
    if (!reply)
        goto lost;
    result->data = reply;
    result->size = 0;
    result->capacity = h.size;
    if (!transfer(c->fd, reply, h.size, false))
        goto lost;
    reply[h.size] = 0;
    if (h.status)
        return fail(c, (const char *)reply);
    result->size = h.size;
    c->error[0] = 0;
    return true;
lost:
    iw_close(c);
    return fail(c, "Metal helper disconnected or invalid reply");
}
bool iw_rpc(IWClient *c, enum IWOpcode op, const void *p, size_t n, IWBytes *result) {
    return iw_rpc_op(c, (uint32_t)op, p, n, result);
}
bool iw_render(IWClient *c, IWImage image, IWPass pass, const IWBytes *draws) {
    return iw_render_pass(c, image, pass, draws, false);
}
bool iw_texture_packet(IWBytes *request, IWImage image, uint32_t format) {
    if (!iw_image_valid(image) || image.width > 16384 || image.height > 16384 ||
        image.width * 4 > (IW_MAX_MESSAGE - 12) / image.height || (format != 70 && format != 80)) return false;
    uint32_t header[] = {format, (uint32_t)image.width, (uint32_t)image.height};
    if (!iw_append(request,header,sizeof(header))) return false;
    for (size_t y = 0; y < image.height; ++y)
        if (!iw_append(request,image.bytes + y * image.stride,image.width * 4)) return false;
    return true;
}
bool iw_render_pass(IWClient *c, IWImage image, IWPass pass, const IWBytes *draws, bool extended) {
    if (!iw_image_valid(image) || pass.width != image.width || pass.height != image.height ||
        image.width > IW_MAX_MESSAGE / 4 / image.height)
        return fail(c, "Invalid drawable extent");
    size_t row = 4 * image.width;
    IWBytes req = {0}, reply = {0};
    bool ok = iw_append(&req, &pass, sizeof(pass));
    if (pass.load == 1)
        for (size_t y = 0; ok && y < image.height; ++y)
            ok = iw_append(&req, image.bytes + y * image.stride, row);
    ok = ok && iw_append(&req, draws->data, draws->size) && iw_rpc(c, extended ? IW_PASS2 : IW_PASS, req.data, req.size, &reply);
    if (ok && reply.size != (pass.store ? row * image.height : 0))
        ok = fail(c, "Wrong completed image size");
    if (ok && pass.store)
        for (size_t y = 0; y < image.height; ++y)
            __builtin_memcpy(image.bytes + y * image.stride, reply.data + y * row, row);
    iw_free(&req);
    iw_free(&reply);
    return ok;
}
enum IWStatus iw_wait_queue(IWClient *c) {
    IWBytes reply = {0};
    bool ok = iw_rpc(c, IW_SYNC, NULL, 0, &reply) && !reply.size;
    iw_free(&reply);
    return ok ? IWCompleted : IWError;
}
bool iw_scanout_pass(IWClient *c, IWPass pass, const IWBytes *draws, const IWImage *image, uint32_t *deferred) {
    uint32_t readback = image ? 1 : deferred ? 2 : 0;
    if (pass.load != 2 || pass.store != 1 || !pass.width || !pass.height || pass.width > 4096 || pass.height > 4096 ||
        (image && (!iw_image_valid(*image) || image->width != pass.width || image->height != pass.height)))
        return fail(c, "Invalid AHB clear/store or readback");
    IWBytes req = {0}, reply = {0};
    bool ok = iw_append(&req, &readback, sizeof(readback)) && iw_append(&req, &pass, sizeof(pass)) &&
              iw_append(&req, draws->data, draws->size) && iw_rpc(c, IW_SCANOUT_PASS, req.data, req.size, &reply);
    size_t row = (size_t)pass.width * 4;
    if (ok && reply.size != (image ? row * pass.height : deferred ? sizeof(*deferred) : 0)) ok = fail(c,"Wrong AHB completion size");
    if (ok && deferred) { __builtin_memcpy(deferred,reply.data,sizeof(*deferred)); ok = *deferred != 0; }
    if (ok && image) for (size_t y = 0; y < pass.height; ++y)
        __builtin_memcpy(image->bytes + y * image->stride, reply.data + y * row, row);
    iw_free(&req); iw_free(&reply);
    return ok;
}
