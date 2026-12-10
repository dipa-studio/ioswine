/* Yattee 1.5.1 (174), Settings > Browsing, in the recorded 360 x 800 pt window.
 * Start on the label side of “Show channel avatars in videos lists”. Move up
 * through the expanded title once; keep one contact on the list thereafter.
 * Separately lifting on every reversal would introduce tap slop and flings. */
#pragma once
#include <stdint.h>

#define SCROLL_X_PT 76
#define SCROLL_DOWN_PT 500
#define SCROLL_TOP_PT 300
#define SCROLL_BOTTOM_PT 410
#define SCROLL_SECOND INT64_C(1000000000)

static inline double scroll_finger_y(int64_t elapsed) {
    if (elapsed <= SCROLL_SECOND)
        return SCROLL_DOWN_PT - (SCROLL_DOWN_PT - SCROLL_TOP_PT) * ((double)elapsed / SCROLL_SECOND);
    elapsed -= SCROLL_SECOND;
    double fraction = (double)(elapsed % SCROLL_SECOND) / SCROLL_SECOND;
    if ((elapsed / SCROLL_SECOND) % 2) fraction = 1.0 - fraction;
    return SCROLL_TOP_PT + (SCROLL_BOTTOM_PT - SCROLL_TOP_PT) * fraction;
}
