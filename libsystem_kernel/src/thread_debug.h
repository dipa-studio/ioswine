#pragma once
#include <stdint.h>

struct ulock_dbg { long tid; uint64_t addr, val; uint32_t op; };
/* Copy a coherent entry from the diagnostic hash table; 0 if idle or busy. */
int lsk_ulock_dbg_read(unsigned slot, struct ulock_dbg *out);
