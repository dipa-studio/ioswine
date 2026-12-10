/* Private-display control. The receiver is the same scanout.c used by the APK.
 * The test producer submits a completed Android GPU-rendered AHB, not Metal. */
#define _GNU_SOURCE
#include "scanout_wire.h"
#include <android/hardware_buffer_jni.h>
#include <jni.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static int peer = -1;

JNIEXPORT void JNICALL Java_org_ioswine_tests_surface_PrivateDisplay_closeProducer(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    if (peer >= 0) { close(peer); peer = -1; }
}

JNIEXPORT jboolean JNICALL Java_org_ioswine_tests_surface_PrivateDisplay_presentBuffer(
        JNIEnv *env, jclass cls, jobject hardware_buffer) {
    (void)cls;
    AHardwareBuffer *buffer = AHardwareBuffer_fromHardwareBuffer(env, hardware_buffer);
    if (!buffer) return JNI_FALSE;
    AHardwareBuffer_Desc d;
    AHardwareBuffer_describe(buffer, &d);
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "\0" IWSC_SOCKET};
    peer = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    struct timeval timeout = {.tv_sec = 3};
    if (peer < 0 || setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        connect(peer, (struct sockaddr *)&addr, offsetof(struct sockaddr_un, sun_path) + sizeof(IWSC_SOCKET)))
        return JNI_FALSE;
    struct ucred cred;
    socklen_t size = sizeof(cred);
    if (getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &cred, &size) || size != sizeof(cred) ||
        cred.uid != getuid() || cred.pid != getpid()) return JNI_FALSE;
    struct iwsc_hello hello = {.h = {.magic = IWSC_MAGIC, .op = IWSC_HELLO, .value = IWSC_AHB},
        .guest_pid = (uint32_t)getpid(), .width = d.width, .height = d.height, .format = d.format};
    struct iwsc_reply ready;
    if (send(peer, &hello, sizeof(hello), MSG_NOSIGNAL) != sizeof(hello) ||
        recv(peer, &ready, sizeof(ready), MSG_TRUNC) != sizeof(ready) || ready.h.magic != IWSC_MAGIC ||
        ready.h.op != IWSC_READY || ready.h.value != IWSC_AHB || !ready.h.generation || ready.h.fd_count ||
        ready.canvas_width != d.width || ready.canvas_height != d.height) return JNI_FALSE;
    struct iwsc_frame frame = {.h = {.magic = IWSC_MAGIC, .op = IWSC_FRAME, .generation = ready.h.generation, .frame = 1},
        .width = d.width, .height = d.height, .format = d.format, .planes = 1, .stride_px = d.stride,
        .modifier = IWSC_OPAQUE_MODIFIER, .crop = {0, 0, d.width, d.height}, .destination = {0, 0, d.width, d.height}};
    /* No acquire FD: the producer has already checked its GPU completion fence.
     * Keep the allocation immutable and the session alive until the independent
     * display consumer observes its colors. No buffer is recycled in this test. */
    return send(peer, &frame, sizeof(frame), MSG_NOSIGNAL) == sizeof(frame) &&
           AHardwareBuffer_sendHandleToUnixSocket(buffer, peer) == 0;
}
