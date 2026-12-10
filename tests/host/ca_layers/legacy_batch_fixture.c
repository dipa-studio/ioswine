/* Preserve the per-image assertions in the existing capture fixtures, like
 * the transport's legacy-peer path. The GPU-blockers fixture checks op23. */
#include "ca_layer_transport.h"

int ca_layer_upload_batch(const ca_layer_upload_entry *entries, size_t count, uint32_t *handles) {
    for (size_t i = 0; i < count; ++i)
        if (!ca_layer_upload(entries[i].width, entries[i].height, entries[i].pixels, &handles[i]))
            return 0;
    return 1;
}
