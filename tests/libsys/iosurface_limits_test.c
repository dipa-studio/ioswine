/* QuartzCore's first-frame queries against the unmodified 23G90 IOSurface. */
#include <stddef.h>
#include <stdint.h>

extern const void *const kIOSurfaceWidth, *const kIOSurfaceHeight;
extern const void *const kIOSurfaceBytesPerRow, *const kIOSurfaceOffset;
size_t IOSurfaceGetPropertyMaximum(const void *key);
size_t IOSurfaceGetPropertyAlignment(const void *key);
uint32_t _ioSurfaceConnectInternal(_Bool);
int printf(const char *, ...);

int main(void) {
    size_t width = IOSurfaceGetPropertyMaximum(kIOSurfaceWidth);
    size_t height = IOSurfaceGetPropertyMaximum(kIOSurfaceHeight);
    size_t stride = IOSurfaceGetPropertyMaximum(kIOSurfaceBytesPerRow);
    size_t row_align = IOSurfaceGetPropertyAlignment(kIOSurfaceBytesPerRow);
    size_t offset_align = IOSurfaceGetPropertyAlignment(kIOSurfaceOffset);
    /* The getters can read the reply even if IOSurface rejected its version
     * and closed the connection. This is the framework's borrowed port. */
    uint32_t conn = _ioSurfaceConnectInternal(0);
    printf("iosurface_limits: connection=0x%x width=%zu height=%zu "
           "bytesPerRow=%zu rowAlignment=%zu offsetAlignment=%zu\n",
           conn, width, height, stride, row_align, offset_align);
    return !(conn && width == 16384 && height == 16384 && stride == 65536 &&
             row_align == 64 && offset_align == 1);
}
