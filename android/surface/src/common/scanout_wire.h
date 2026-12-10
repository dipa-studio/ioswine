/* SPDX-License-Identifier: MIT
 * Helper -> Android presenter only, not the IWM command stream or ISWS v1.
 * Each struct is one AF_UNIX/SOCK_SEQPACKET record. The opaque NDK handle
 * is a separate record following FRAME. */
#pragma once

#include <stdint.h>

#ifndef IWSC_SOCKET
#define IWSC_SOCKET "ioswine-scanout" /* abstract, no trailing NUL */
#endif
#define IWSC_MAGIC UINT32_C(0x31435749) /* bytes "IWC1" */
#define IWSC_AHB 4u /* IWM2 PRESENT_CAPS: IW_AHARDWAREBUFFER */
#define IWSC_TWO_CREDITS 0x100u /* optional HELLO/READY bit; helper has three distinct AHBs */
#define IWSC_MAX_DIM 4096u
#define IWSC_MAX_BYTES (64u << 20)
#define IWSC_OPAQUE_MODIFIER UINT64_MAX /* layout is owned by gralloc */

enum iwsc_op {
    IWSC_HELLO = 1, IWSC_FRAME = 2, IWSC_DRAIN = 3,
    IWSC_READY = 0x81, IWSC_COMPLETE = 0x82, IWSC_DECLINED = 0x83
};
#define IWSC_RELEASE_FD 1u /* COMPLETE value bits; SCM_RIGHTS order: release, present */
#define IWSC_PRESENT_FD 2u

/* Both endpoints are little-endian. No pointers, implicit padding or OS
 * structs are wire values. Other architectures must serialize fields LE. */
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "serialize IWC1 fields little-endian on this architecture"
#endif
struct iwsc_header {
    uint32_t magic, op;
    uint64_t generation, frame;
    uint32_t fd_count, value;
};
struct iwsc_hello {
    struct iwsc_header h;
    uint32_t guest_pid, width, height, format;
};
struct iwsc_rect { uint32_t left, top, right, bottom; }; /* half-open */
struct iwsc_frame {
    struct iwsc_header h;
    uint32_t width, height, format, planes, stride_px, offset;
    uint64_t modifier;
    struct iwsc_rect crop, destination; /* buffer px, then v1 client px */
};
struct iwsc_reply {
    struct iwsc_header h;
    uint64_t released; /* frame displaced by this transaction, zero if none */
    uint32_t canvas_width, canvas_height; /* READY only */
    int64_t latch_ns; /* COMPLETE only; not the physical present time */
};
_Static_assert(sizeof(struct iwsc_header) == 32 && sizeof(struct iwsc_hello) == 48 &&
               sizeof(struct iwsc_frame) == 96 && sizeof(struct iwsc_reply) == 56, "IWC1 layout");
