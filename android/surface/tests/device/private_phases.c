/* Only the isolated app_process target links this JNI method. PacedDisplay
 * first verifies PRIVATE + OWN_CONTENT_ONLY, non-default id and layer stack. */
#include <jni.h>
#include "scanout_phases.h"

JNIEXPORT void JNICALL Java_org_ioswine_tests_surface_PacedDisplay_setPhaseDisplay(
        JNIEnv *env, jclass cls, jint id) {
    (void)env; (void)cls;
    phase_private_display(id);
}
