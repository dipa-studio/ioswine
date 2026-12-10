#pragma once

#include <stdint.h>
#include "fakeboard_names.h"

/* BKS's main-screen reply, MobileGestalt and both FBS display
 * configurations describe the same display. Keep the optional
 * WxH@scale override in that one unit.
 *
 * The guest is an iPhone17,3 (iPhone 16): 393x852 pt, safe area
 * {59, 0, 34, 0} in portrait, 54 pt status bar. The launcher presets
 * 1080x2400@3 and 1440x3200@4 are named after Android panels and would
 * divide out to 360x800 pt, narrower than any modern iPhone; they keep
 * their scale and get the iPhone's point size (1179x2556@3,
 * 1572x3408@4). The presenter letterboxes the difference. Any other
 * spec is taken literally. */
typedef struct {
    double width_px, height_px, scale;
} screen_geometry_t;

static inline double screen_decimal(const char **cursor) {
    const char *p = *cursor;
    double value = 0;
    while (*p >= '0' && *p <= '9') value = value * 10 + (*p++ - '0');
    if (*p == '.') {
        double place = 0.1;
        p++;
        while (*p >= '0' && *p <= '9') {
            value += place * (*p++ - '0');
            place *= 0.1;
        }
    }
    *cursor = p;
    return value;
}

static inline screen_geometry_t screen_geometry(const char *spec) {
    screen_geometry_t g = {FB_DISPLAY_WIDTH_PX, FB_DISPLAY_HEIGHT_PX, FB_DISPLAY_SCALE};
    if (!spec) return g;
    double w = screen_decimal(&spec);
    if (*spec != 'x' && *spec != 'X') return g;
    spec++;
    double h = screen_decimal(&spec);
    /* FBSDisplayMode encodes pixel dimensions and preferredScale as u64. */
    if (w >= 1 && w < 0x1p64 && h >= 1 && h < 0x1p64) {
        g.width_px = w;
        g.height_px = h;
    }
    if (*spec == '@') {
        spec++;
        double scale = screen_decimal(&spec);
        if (scale >= __FLT_MIN__ && scale < 0x1p64) g.scale = scale;
    }
    if (g.width_px == SCREEN_LEGACY_WIDTH_PT * g.scale &&
        g.height_px == SCREEN_LEGACY_HEIGHT_PT * g.scale) {
        g.width_px = FB_DISPLAY_WIDTH_PT * g.scale;
        g.height_px = FB_DISPLAY_HEIGHT_PT * g.scale;
    }
    return g;
}

static inline uint64_t screen_preferred_scale(screen_geometry_t g) {
    return g.scale < 1 ? 1 : (uint64_t)g.scale;
}

static inline double screen_scale_override(screen_geometry_t g) {
    return g.scale == (double)screen_preferred_scale(g) ? 0 : g.scale;
}
