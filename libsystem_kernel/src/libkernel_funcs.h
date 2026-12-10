#pragma once
#include <stddef.h>
#include <stdint.h>

/* Prefix of the callback table passed by libSystem to __libkernel_init.
 * The stack query was appended in v4; older tables may end before it. */
struct libkernel_funcs {
    unsigned long version;
    uintptr_t earlier_slots[11];
#if defined(__arm64e__)
    int (*__ptrauth(0, 1, __builtin_ptrauth_string_discriminator(
        "libkernel_functions_pthread_current_stack_contains_np")) stack_contains)(const void *, size_t);
#else
    int (*stack_contains)(const void *, size_t);
#endif
};
_Static_assert(offsetof(struct libkernel_funcs, stack_contains) == 0x60, "LP64 libkernel v4 ABI");
extern const struct libkernel_funcs *g_kernel_funcs;
