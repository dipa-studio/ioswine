/* Shared surface bounds, pitched blits and the local clear-only fallback. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { double red, green, blue, alpha; } IWColor;
typedef struct { size_t x, y, z; } IWOrigin;
typedef struct { size_t width, height, depth; } IWSize;
typedef struct { IWOrigin origin; IWSize size; } IWRegion;
typedef struct {
    uint8_t *bytes;
    size_t length, stride, width, height;
} IWImage;

size_t iw_pixel_format_bpp(uint64_t format);
bool iw_rows_fit_bpp(size_t length, size_t width, size_t height, size_t stride, size_t bpp);
bool iw_image_valid(IWImage image);
bool iw_submit_clear(IWImage target, IWColor color);
bool iw_replace_region(IWImage image, IWRegion region, const void *bytes, size_t row);
bool iw_replace_region_bpp(IWImage image, size_t bpp, IWRegion region, const void *bytes, size_t row);
bool iw_get_bytes_bpp(IWImage image, size_t bpp, IWRegion region, void *bytes, size_t row);
bool iw_copy_to_buffer(IWImage source, IWOrigin origin, IWSize size, uint8_t *buffer,
                       size_t length, size_t offset, size_t row, size_t imageStride);

/* Values in MTLCommandBufferStatus. State changes are made with the ObjC
 * condition held; this function just validates the state machine. */
enum IWStatus { IWNew, IWEnqueued, IWCommitted, IWScheduled, IWCompleted, IWError };
bool iw_transition(enum IWStatus *status, enum IWStatus next);

typedef bool (*IWNameVisitor)(const char *name, size_t length, void *context);
bool iw_metallib_names(const uint8_t *data, size_t size, IWNameVisitor visit, void *context);

/* Wave 13 (087) CPU-side blit helpers. */
void iw_swap_red_blue(IWImage image);
bool iw_copy_buffer_to_image(IWImage image, size_t bpp, IWOrigin origin, IWSize size, const uint8_t *buffer,
                             size_t length, size_t offset, size_t row, size_t imageStride);
bool iw_copy_image(IWImage src, IWOrigin srcOrigin, IWSize size, IWImage dst, IWOrigin dstOrigin, size_t bpp);
bool iw_fill_range(uint8_t *buffer, size_t length, size_t location, size_t count, uint8_t value);
