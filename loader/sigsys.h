/* Seccomp Darwin-syscall trap. Orchestrator-owned interface (ARCHITECTURE.md §5). */
#pragma once
#include <stdint.h>
#define SIGSYS_MAX_RANGES 8
/* Syscalls with pc in [lo, hi) run natively. Range must not cross a 4 GiB boundary. */
void sigsys_allow_range(uint64_t lo, uint64_t hi);
typedef uint32_t (*iokit_trap_fn)(uint32_t conn, uint32_t index, uintptr_t a, uintptr_t b,
                                 uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f);
void sigsys_set_iokit_trap(iokit_trap_fn trap);
/* Install SIGSYS handler + seccomp filter. Call once, right before handing off to Mach-O code. */
void sigsys_install(void);
