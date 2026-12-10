/* SPDX-License-Identifier: MIT */
#pragma once
#include "../../gpu/metal-plugin/layer_scene.h"
#include "ca_layer_capture.h" /* ca_presenter_timing */
#include <stddef.h>
#include <stdint.h>

/* One dedicated, main-queue-owned IWM connection. The caller discards all
 * session handles on error. Connect returns zero on failure, otherwise the
 * negotiated flags. No Metal runtime or Darwin C library in LSK. */
enum { CA_LAYER_CONNECTED = 1, CA_LAYER_TURNED_UV = 2, CA_LAYER_AFFINE = 4, CA_LAYER_VIBRANT_OVER = 8 };
int ca_layer_connect(const char *path);
void ca_layer_disconnect(void);
int ca_layer_configure_scanout(uint32_t width, uint32_t height);
int ca_layer_upload(uint32_t width, uint32_t height, const void *tight_bgra, uint32_t *handle);
enum { CA_LAYER_UPLOAD_BATCH_MAX = 64 };
typedef struct {
    uint32_t width, height;
    const void *pixels; /* tightly packed BGRA8Unorm */
} ca_layer_upload_entry;
/* 1..64 entries, <=64 MiB total wire payload. Publishes all handles or none.
 * With a legacy peer uploads are synchronous; a failed transfer loses the session. */
int ca_layer_upload_batch(const ca_layer_upload_entry *entries, size_t count, uint32_t *handles);
int ca_layer_register_matrix(const float coeff[20], uint32_t *handle);
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle);
int ca_layer_release(uint32_t handle);
int ca_layer_release_many(const uint32_t *handles, size_t count);
int ca_layer_submit(const void *scene, size_t bytes, void *result, size_t result_bytes);

