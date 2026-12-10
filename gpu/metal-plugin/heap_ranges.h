/* Live intervals are owned by their Metal resources and sorted by offset.
 * Callers hold the heap lock while inspecting or changing the list. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct IWHeapRange {
    size_t offset, length;
    struct IWHeapRange *next;
} IWHeapRange;

static inline size_t iw_heap_gap(size_t start, size_t end, size_t align) {
    if (!align || (align & (align - 1)) || start > end) return 0;
    size_t pad = -start & (align - 1);
    return pad < end - start ? end - start - pad : 0;
}

static inline size_t iw_heap_available(IWHeapRange *head, size_t size, size_t align) {
    size_t start = 0, best = 0;
    for (IWHeapRange *r = head;; r = r->next) {
        size_t gap = iw_heap_gap(start, r ? r->offset : size, align);
        if (gap > best) best = gap;
        if (!r) return best;
        start = r->offset + r->length;
    }
}

static inline bool iw_heap_reserve(IWHeapRange **head, size_t size, IWHeapRange *newRange,
                                   size_t n, size_t align, bool placed, size_t offset) {
    if (!n || !align || (align & (align - 1)) || (placed && offset % align)) return false;
    size_t start = 0;
    for (IWHeapRange **link = head;; link = &(*link)->next) {
        size_t end = *link ? (*link)->offset : size;
        size_t candidate = placed ? offset : end - iw_heap_gap(start, end, align);
        if (candidate >= start && candidate <= end && n <= end - candidate) {
            *newRange = (IWHeapRange){candidate, n, *link};
            *link = newRange;
            return true;
        }
        if (!*link) return false;
        start = (*link)->offset + (*link)->length;
    }
}

static inline void iw_heap_release(IWHeapRange **head, IWHeapRange *range) {
    while (*head && *head != range) head = &(*head)->next;
    if (*head) *head = range->next;
}
