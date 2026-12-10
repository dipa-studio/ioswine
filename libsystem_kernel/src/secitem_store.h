#pragma once
#include <stddef.h>
#include <stdint.h>

enum {
    KC_IO = -36, KC_PARAM = -50, KC_ALLOCATE = -108,
    KC_DUPLICATE = -25299, KC_NOT_FOUND = -25300, KC_TOO_SMALL = -25301,
    KC_UNAVAILABLE = -25291, KC_DECODE = -26275
};

/* A transaction owns a separately opened, locked directory fd. All names
 * below the launcher-selected home are fixed and opened without following
 * links. On success the caller closes dir, including for a read-only query.
 * A missing file has length zero; an existing zero-length file is corrupt.
 * A nonempty snapshot is owned by the caller and freed with secitem_free. */
int secitem_store_open(int *dir, uint8_t **bytes, size_t cap, size_t *len);
void *secitem_alloc(size_t len);
void secitem_free(void *p, size_t len);
int secitem_store_save(int dir, const uint8_t *bytes, size_t len);
void secitem_store_close(int dir);
