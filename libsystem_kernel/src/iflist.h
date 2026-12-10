#pragma once
#include <stddef.h>
#include <stdint.h>

/* Numeric CTL_NET handler. Returns zero or a negative Linux errno. */
__attribute__((visibility("hidden")))
int lsk_net_sysctl(const int *name, uint32_t namelen, void *oldp, size_t *oldlenp,
                   const void *newp, size_t newlen);
