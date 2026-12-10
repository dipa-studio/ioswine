/* Freestanding parser for Linux sysfs CPU lists ("0-3,5,7-7\n").
 * Shared by loader/commpage.c and tests/host/commpage_cpulist_test.c. */
#ifndef IOSWINE_CPULIST_H
#define IOSWINE_CPULIST_H

#include <stddef.h>

#define CPULIST_MAX_CPUS 1024

/* Sets one bit per listed CPU in mask (nwords unsigned longs, zeroed by
 * the caller). Returns the number of distinct CPUs set, or -1 on a
 * malformed list. CPUs beyond the mask are ignored. */
static inline int cpulist_parse(const char *s, size_t len, unsigned long *mask, size_t nwords) {
    const size_t bits = sizeof(unsigned long) * 8;
    size_t i = 0;
    int count = 0;
    while (i < len && s[i] != '\n' && s[i] != '\0') {
        unsigned lo = 0, hi;
        if (s[i] < '0' || s[i] > '9') return -1;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            lo = lo * 10u + (unsigned)(s[i++] - '0');
            if (lo > CPULIST_MAX_CPUS) return -1;
        }
        hi = lo;
        if (i < len && s[i] == '-') {
            i++;
            if (i >= len || s[i] < '0' || s[i] > '9') return -1;
            hi = 0;
            while (i < len && s[i] >= '0' && s[i] <= '9') {
                hi = hi * 10u + (unsigned)(s[i++] - '0');
                if (hi > CPULIST_MAX_CPUS) return -1;
            }
            if (hi < lo) return -1;
        }
        for (unsigned c = lo; c <= hi; c++) {
            if (c / bits >= nwords) break;
            unsigned long bit = 1UL << (c % bits);
            if (!(mask[c / bits] & bit)) {
                mask[c / bits] |= bit;
                count++;
            }
        }
        if (i < len && s[i] == ',') {
            i++;
            if (i >= len || s[i] < '0' || s[i] > '9') return -1;
        } else if (i < len && s[i] != '\n' && s[i] != '\0') {
            return -1;
        }
    }
    return count;
}

#endif
