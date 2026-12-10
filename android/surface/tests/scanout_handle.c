/* SPDX-License-Identifier: MIT
 * Android-only private transport control. No Activity, EGL/Vulkan submission,
 * public listener or displayed frame. Neither endpoint maps the buffer. */
#define _GNU_SOURCE
#include <android/hardware_buffer.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    const AHardwareBuffer_Desc want = {
        .width = 64, .height = 64, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                 AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
    };
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) return 1;
    pid_t child = fork(); /* before either process initializes gralloc/Binder */
    if (child < 0) return 1;
    if (child == 0) {
        close(sv[0]);
        alarm(5);
        AHardwareBuffer *buffer = NULL;
        if (AHardwareBuffer_recvHandleFromUnixSocket(sv[1], &buffer) != 0 || !buffer) _exit(2);
        AHardwareBuffer_Desc d;
        AHardwareBuffer_describe(buffer, &d);
        AHardwareBuffer_release(buffer);
        close(sv[1]);
        _exit(d.width == want.width && d.height == want.height && d.layers == 1 &&
              d.format == want.format && d.stride >= d.width && (d.usage & want.usage) == want.usage ? 0 : 3);
    }
    close(sv[1]);
    AHardwareBuffer *buffer = NULL;
    int available = AHardwareBuffer_isSupported(&want);
    int alloc = available ? AHardwareBuffer_allocate(&want, &buffer) : -ENOTSUP;
    int transfer = alloc == 0 ? AHardwareBuffer_sendHandleToUnixSocket(buffer, sv[0]) : -ENOTSUP;
    if (buffer) AHardwareBuffer_release(buffer);
    close(sv[0]);
    int status = 0;
    if (TEMP_FAILURE_RETRY(waitpid(child, &status, 0)) != child) return 1;
    if (transfer || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "scanout handle declined: supported=%d alloc=%d send=%d child=%d\n",
                available, alloc, transfer, status);
        return 1;
    }
    puts("private AHB round trip: RGBA8 64x64, sampled/color-output/overlay; no display tested");
    return 0;
}
