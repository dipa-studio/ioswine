/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Main queue only. resolve returns callable, arm64e-signed functions. One
 * return means a new scene was accepted, zero an unchanged or declined tick. */
int ca_layer_capture(void *(*resolve)(const char *), void *const *roots, size_t count,
                     uint32_t w, uint32_t h, double scale);
void ca_layer_capture_shutdown(void);

#define CA_CAPTURE_INTERVAL_NS (1000000000LL / 60)

/* Presenter timeline (CLOCK_MONOTONIC ns) from the latest op20 reply of a
 * helper offering scanout-timing-v1: the newest IWC1 latch, the latch cadence
 * (0 = unknown), when the reply arrived, and frames the presenter held out of
 * its credits right after that submit. Safe from any thread; returns 0 until
 * the first such reply. */
typedef struct {
    int64_t latch_ns, period_ns, reply_ns;
    uint32_t held, credits;
} ca_presenter_timing;
int ca_layer_presenter_timing(ca_presenter_timing *out);
/* 1 while every presenter credit is held and no latch can have freed one yet:
 * a capture now would only wait for the presenter (and block main). */
int ca_layer_presenter_busy(int64_t now_ns);
