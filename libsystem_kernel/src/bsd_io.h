#pragma once
#include <stddef.h>
#include <stdint.h>

long lsk_copy_bytes(void *dst, const void *src, size_t size);
long lsk_copy_sockaddr(uint8_t out[128], const void *addr, unsigned len);
__attribute__((visibility("hidden"))) long lsk_bind_socket_interface(int fd, uint32_t index);
int lsk_connect(int fd, const void *addr, unsigned int len) __asm__("_connect");
long lsk_socket_write(int fd, const void *buf, size_t count, int vectored);
void lsk_sock_fd_invalidate(int fd);
void lsk_sock_fd_mark_nonsock(int fd);
#if defined(__aarch64__) && !defined(__linux__)
void lsk_uaccess_enable(void);
int lsk_uaccess_fixup(uintptr_t pc, uint64_t *mc_pc);
#endif

static inline int darwin_to_linux_af(int af) {
    return af == 30 ? 10 : af; /* AF_INET6 */
}

static inline int linux_to_darwin_af(int af) {
    return af == 10 ? 30 : af; /* AF_INET6 */
}

static inline unsigned int darwin_to_linux_sockaddr(const void *addr, unsigned int len,
                                                    uint8_t *out, unsigned int out_max) {
    if (!addr || len == 0 || out_max < 2) return 0;
    unsigned int count = len < out_max ? len : out_max;
    const uint8_t *in = addr;
    for (unsigned int i = 0; i < count; i++) out[i] = in[i];
    uint8_t b0 = in[0];
    uint8_t b1 = len > 1 ? in[1] : 0;
    int af = b1 == 0 && (b0 == 1 || b0 == 2 || b0 == 30) ? b0 : b1;
    out[0] = (uint8_t)darwin_to_linux_af(af);
    out[1] = 0;
    return count;
}

static inline void linux_to_darwin_sockaddr(const uint8_t *in, unsigned int len, void *addr) {
    if (!addr || len < 2) return;
    uint8_t *out = (uint8_t *)addr;
    uint16_t linux_family;
    __builtin_memcpy(&linux_family, in, sizeof(linux_family));
    uint8_t darwin_family = (uint8_t)linux_to_darwin_af(linux_family);
    out[0] = (uint8_t)len; /* sa_len */
    out[1] = darwin_family; /* sa_family */
}

enum {
    D_MSG_OOB       = 0x00001,
    D_MSG_PEEK      = 0x00002,
    D_MSG_DONTROUTE = 0x00004,
    D_MSG_EOR       = 0x00008,
    D_MSG_TRUNC     = 0x00010,
    D_MSG_CTRUNC    = 0x00020,
    D_MSG_WAITALL   = 0x00040,
    D_MSG_DONTWAIT  = 0x00080,
    D_MSG_NOSIGNAL  = 0x80000,
};

static inline int darwin_to_linux_msg_flags(int flags, int *out_linux_flags) {
    int common = D_MSG_OOB | D_MSG_PEEK | D_MSG_DONTROUTE;
    /* Only the datagram recvmsg path enables TRUNC after pinning the fd and
     * checking its type. Linux MSG_TRUNC can consume TCP bytes without copying. */
    int allowed = common | D_MSG_EOR | D_MSG_WAITALL | D_MSG_DONTWAIT | D_MSG_NOSIGNAL;
    if (flags & ~allowed) return -95; /* EOPNOTSUPP */
    int lf = flags & common;
    if (flags & D_MSG_EOR)      lf |= 0x80;   /* Linux MSG_EOR */
    if (flags & D_MSG_WAITALL)  lf |= 0x100;  /* Linux MSG_WAITALL */
    if (flags & D_MSG_DONTWAIT) lf |= 0x40;   /* Linux MSG_DONTWAIT */
    if (flags & D_MSG_NOSIGNAL) lf |= 0x4000; /* Linux MSG_NOSIGNAL */
    *out_linux_flags = lf;
    return 0;
}
