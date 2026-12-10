/* Test instrumentation, API 33+. Call on the transaction that sets this buffer.
 * Use the validated IWC1 FRAME header. The separate Vulkan receipt maps it to
 * guest content. Never mark DRAIN, COMPLETE or a previous release fence. */
#pragma once
#include <android/choreographer.h>
#include <android/surface_control.h>
#include <android/trace.h>
#include <inttypes.h>
#include <stdio.h>

static inline void iw_mark_buffer(ASurfaceTransaction *transaction, AVsyncId vsync,
                                  uint64_t generation, uint64_t frame,
                                  int display, unsigned width, unsigned height,
                                  unsigned stride_px, int64_t mode_period_ns) {
    if (!generation || !frame || vsync <= 0) return;
    ASurfaceTransaction_setFrameTimeline(transaction, vsync);
    if (!ATrace_isEnabled()) return;
    char name[128]; /* atrace section length limit: 127 bytes */
    int n = snprintf(name, sizeof(name), "IWBUF/%016" PRIx64 "/%" PRIu64 "/%" PRId64
                     "/%d/%u/%u/%u/%" PRId64, generation, frame, vsync, display,
                     width, height, stride_px, mode_period_ns);
    if (n < 0 || (size_t)n >= sizeof(name)) return;
    ATrace_beginSection(name);
    ATrace_endSection();
}
