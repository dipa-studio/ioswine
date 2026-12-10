/*
 * Host-test stub for <android/choreographer.h>.
 * Count regular frame callbacks; delayed callbacks are driven by the test.
 */
#ifndef TEST_STUB_ANDROID_CHOREOGRAPHER_H
#define TEST_STUB_ANDROID_CHOREOGRAPHER_H

#include <stdint.h>

typedef struct AChoreographer AChoreographer;
typedef int64_t AVsyncId;
typedef struct AChoreographerFrameCallbackData AChoreographerFrameCallbackData;
typedef void (*AChoreographer_vsyncCallback)(const AChoreographerFrameCallbackData *, void *);

struct AChoreographer {
    int unused;
};

typedef void (*AChoreographer_frameCallback64)(int64_t frameTimeNanos,
                                               void *data);

AChoreographer *AChoreographer_getInstance(void);
void AChoreographer_postFrameCallback64(AChoreographer *choreographer,
                                        AChoreographer_frameCallback64 callback,
                                        void *data);
void AChoreographer_postFrameCallbackDelayed64(AChoreographer *choreographer,
                                               AChoreographer_frameCallback64 callback,
                                               void *data, uint32_t delayMillis);
extern uint32_t test_delayed_frame_ms;
void test_run_delayed_frame(void);

#endif
