/* Host-only, public NDK signatures. The test passes synthetic metadata, never pixels. */
#pragma once
#include <stdint.h>
typedef struct AHardwareBuffer AHardwareBuffer;
typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;
enum {
    AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM = 1,
    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 1 << 8,
    AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT = 1 << 9,
    AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY = 1 << 11,
    AHARDWAREBUFFER_USAGE_PROTECTED_CONTENT = 1 << 14
};
int AHardwareBuffer_isSupported(const AHardwareBuffer_Desc *desc);
int AHardwareBuffer_recvHandleFromUnixSocket(int fd, AHardwareBuffer **out);
void AHardwareBuffer_describe(const AHardwareBuffer *buffer, AHardwareBuffer_Desc *desc);
void AHardwareBuffer_release(AHardwareBuffer *buffer);
