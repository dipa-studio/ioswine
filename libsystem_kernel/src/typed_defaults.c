/*
 * typed_defaults.c - libsystem_kernel exports whose generated stub would
 * return a wrong value for the declared type. gen/stubgen.py stubs every
 * export without an implementation as "return -1, errno = ENOSYS"; that is
 * a sane error for int syscalls, but -1 is "true" for a bool, MACH_PORT_DEAD
 * for a port, a huge time for a counter and a wild pointer for a string.
 * Semantics follow the 23G90 libsystem_kernel code of the same names.
 */
#include <stddef.h>
#include <stdint.h>
#include "linux.h"

extern uint64_t lsk_td_absolute_time(void) __asm__("_mach_absolute_time");
extern uint64_t lsk_td_continuous_time(void) __asm__("_mach_continuous_time");
extern uint32_t lsk_td_host_self_trap(void) __asm__("_host_self_trap");
extern uint32_t lsk_td_task_self(void) __asm__("_mach_task_self");
extern uint64_t lsk_td_cpu_capabilities(void) __asm__("__get_cpu_capabilities");

/* Kernel-trap variants of the commpage clocks: same timebase here. */
uint64_t lsk_mach_absolute_time_kernel(void) __asm__("_mach_absolute_time_kernel");
uint64_t lsk_mach_absolute_time_kernel(void) { return lsk_td_absolute_time(); }

uint64_t lsk_mach_continuous_time_kernel(void) __asm__("_mach_continuous_time_kernel");
uint64_t lsk_mach_continuous_time_kernel(void) { return lsk_td_continuous_time(); }

/* Legacy port accessors (b _host_self_trap / ldr _mach_task_self_). */
uint32_t lsk_host_self(void) __asm__("_host_self");
uint32_t lsk_host_self(void) { return lsk_td_host_self_trap(); }

uint32_t lsk_task_self_(void) __asm__("_task_self_");
uint32_t lsk_task_self_(void) { return lsk_td_task_self(); }

/* umask returns the previous mask (mode_t), never an error. */
uint16_t lsk_umask(uint16_t mask) __asm__("_umask");
uint16_t lsk_umask(uint16_t mask) {
    long old = sys1(166 /* SYS_umask */, (long)(mask & 07777));
    return old < 0 ? 022 : (uint16_t)old;
}

/* umaskx_np: the ACL part has no Linux equivalent; the mode mask applies. */
int lsk_umask_extended(int mask, const void *xsecurity) __asm__("___umask_extended");
int lsk_umask_extended(int mask, const void *xsecurity) {
    (void)xsecurity;
    return lsk_umask((uint16_t)mask);
}

/* x18 is not reserved for a custom ABI; bit 48 of the TSD base is never set. */
int lsk_os_custom_x18_abi_enabled(void) __asm__("_os_custom_x18_abi_enabled");
int lsk_os_custom_x18_abi_enabled(void) { return 0; }

/* Type 1 (arm64 on arm64e hardware) is gated on the top capability bit. */
int lsk_os_cross_arch_is_supported(uint32_t type) __asm__("_os_cross_arch_is_supported");
int lsk_os_cross_arch_is_supported(uint32_t type) {
    return type == 1 ? (int)(lsk_td_cpu_capabilities() >> 63) : 0;
}

/* mach_msg_priority_t: relpri:8 at bit 8, qos:4 at bit 16, override:4 at bit 20;
 * 0xff in the low byte marks a pthread priority. THREAD_QOS_LAST = 7. */
int lsk_mach_msg_priority_is_pthread_priority(uint32_t pri) __asm__("_mach_msg_priority_is_pthread_priority");
int lsk_mach_msg_priority_is_pthread_priority(uint32_t pri) { return (pri & 0xff) == 0xff; }

uint32_t lsk_mach_msg_priority_encode(uint8_t override_qos, uint8_t qos, int relpri)
    __asm__("_mach_msg_priority_encode");
uint32_t lsk_mach_msg_priority_encode(uint8_t override_qos, uint8_t qos, int relpri) {
    uint32_t pri = 0;
    if ((uint32_t)qos - 1 <= 5) pri = ((uint32_t)(uint8_t)(relpri - 1) << 8) | (uint32_t)qos << 16;
    if ((uint32_t)override_qos - 1 < 6) pri |= (uint32_t)override_qos << 20;
    return pri;
}

uint8_t lsk_mach_msg_priority_overide_qos(uint32_t pri) __asm__("_mach_msg_priority_overide_qos");
uint8_t lsk_mach_msg_priority_overide_qos(uint32_t pri) {
    uint32_t q = (pri >> 20) & 0xf;
    return q < 7 ? (uint8_t)q : 0;
}

uint8_t lsk_mach_msg_priority_qos(uint32_t pri) __asm__("_mach_msg_priority_qos");
uint8_t lsk_mach_msg_priority_qos(uint32_t pri) {
    uint32_t q = (pri >> 16) & 0xf;
    return q < 7 ? (uint8_t)q : 0;
}

int lsk_mach_msg_priority_relpri(uint32_t pri) __asm__("_mach_msg_priority_relpri");
int lsk_mach_msg_priority_relpri(uint32_t pri) {
    uint32_t q = (pri >> 16) & 0xf;
    return q - 1 < 6 ? (int)(int8_t)(pri >> 8) + 1 : 0;
}

/* Special-port descriptions are diagnostics only: NULL means "unknown id". */
const char *lsk_mach_host_special_port_description(int id) __asm__("_mach_host_special_port_description");
const char *lsk_mach_host_special_port_description(int id) { (void)id; return NULL; }

const char *lsk_mach_task_special_port_description(int id) __asm__("_mach_task_special_port_description");
const char *lsk_mach_task_special_port_description(int id) { (void)id; return NULL; }

const char *lsk_mach_thread_special_port_description(int id) __asm__("_mach_thread_special_port_description");
const char *lsk_mach_thread_special_port_description(int id) { (void)id; return NULL; }
