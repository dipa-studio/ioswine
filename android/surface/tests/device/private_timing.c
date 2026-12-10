/* Linked only into the opt-in private trace fixture. The Java source derives
 * id and mode from the owned VirtualDisplay; never label it physical. */
#include <jni.h>
#include "scanout.h"

JNIEXPORT void JNICALL Java_org_ioswine_tests_surface_PrivateTiming_publish(
        JNIEnv *env, jclass cls, jint display, jint mode, jlong period) {
    (void)env; (void)cls;
    scanout_display(2, display, mode, period, false);
}

/* Witness the receiver's own live generation, after it accepted a second
 * buffer. One startup clear is not enough to pin the timing fixture. */
JNIEXPORT jlong JNICALL Java_org_ioswine_tests_surface_ClassicTimingDisplay_activeGeneration(
        JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    struct scanout_stats stats;
    scanout_get_stats(&stats);
    return stats.active && stats.last_frame >= 2 ? (jlong)stats.generation : 0;
}
