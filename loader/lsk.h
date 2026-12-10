/* Swap the cache's libsystem_kernel for our dylib. Orchestrator-owned interface. */
#pragma once
#include <stdint.h>
/* our_mh: mach header of our loaded libsystem_kernel.dylib. Dies if a code export has no replacement. */
void lsk_swap(uint64_t our_mh, uint64_t *out_patched);
/* Bypass libsystem_platform's hardcoded 64-byte DC ZVA loop when DCZID_EL0 != 64B (DZP=0, BS=4).
   Returns 0 if no-op (64B CPU), 1 if patched/already patched, -1 if layout did not match. */
int lsk_patch_platform_zva_region(uint64_t bzero_addr, uint64_t memset_addr,
                                  uint64_t dczid, int seal_pages);
/* Patch VideoToolbox entry points in the DSC to detour through libsystem_kernel's vt_vdec_shim,
   preserving relocated-prologue original trampolines in _iosw_vt_orig_table. */
void lsk_patch_videotoolbox(uint64_t our_mh);
