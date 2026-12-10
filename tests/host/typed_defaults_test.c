/*
 * tests/host/typed_defaults_test.c - libsystem_kernel typed defaults that
 * replace -1/ENOSYS stubs. Expected values follow the 23G90 code (see
 * typed_defaults.c); the clock/port helpers are linked to fakes here.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

uint64_t fake_abs(void) __asm__("_mach_absolute_time");
uint64_t fake_abs(void) { return 111; }
uint64_t fake_cont(void) __asm__("_mach_continuous_time");
uint64_t fake_cont(void) { return 222; }
uint32_t fake_host(void) __asm__("_host_self_trap");
uint32_t fake_host(void) { return 0x203; }
uint32_t fake_task(void) __asm__("_mach_task_self");
uint32_t fake_task(void) { return 0x103; }
static uint64_t g_caps;
uint64_t fake_caps(void) __asm__("__get_cpu_capabilities");
uint64_t fake_caps(void) { return g_caps; }

uint64_t abs_kernel(void) __asm__("_mach_absolute_time_kernel");
uint64_t cont_kernel(void) __asm__("_mach_continuous_time_kernel");
uint32_t host_self(void) __asm__("_host_self");
uint32_t task_self_(void) __asm__("_task_self_");
int x18_enabled(void) __asm__("_os_custom_x18_abi_enabled");
int cross_arch(uint32_t) __asm__("_os_cross_arch_is_supported");
int is_pthread(uint32_t) __asm__("_mach_msg_priority_is_pthread_priority");
uint32_t encode(uint8_t, uint8_t, int) __asm__("_mach_msg_priority_encode");
uint8_t override_qos(uint32_t) __asm__("_mach_msg_priority_overide_qos");
uint8_t qos(uint32_t) __asm__("_mach_msg_priority_qos");
int relpri(uint32_t) __asm__("_mach_msg_priority_relpri");
const char *host_desc(int) __asm__("_mach_host_special_port_description");
uint16_t lsk_umask(uint16_t) __asm__("_umask");
int lsk_umask_extended(int, const void *) __asm__("___umask_extended");

int main(void) {
    assert(abs_kernel() == 111 && cont_kernel() == 222);
    assert(host_self() == 0x203 && task_self_() == 0x103);
    assert(x18_enabled() == 0);
    g_caps = 0;
    assert(cross_arch(1) == 0);
    g_caps = 1ull << 63;
    assert(cross_arch(1) == 1 && cross_arch(0) == 0 && cross_arch(2) == 0);
    assert(is_pthread(0x123ff) && !is_pthread(0x12300) && !is_pthread(0x1fe));
    /* 23G90 mach_msg_priority_encode: qos 1..6 with relpri, override 1..6. */
    assert(encode(0, 4, 0) == 0x4ff00);
    assert(encode(0, 4, -3) == 0x4fc00);
    assert(encode(5, 2, 0) == (0x500000 | 0x2ff00));
    assert(encode(7, 7, 0) == 0 && encode(0, 0, 5) == 0);
    for (int q = 1; q <= 6; q++)
        for (int r = -15; r <= 0; r++) {
            uint32_t p = encode((uint8_t)(7 - q), (uint8_t)q, r);
            assert(qos(p) == q && relpri(p) == r && override_qos(p) == (q == 6 ? 1 : 7 - q));
        }
    assert(qos(0x70000) == 0 && relpri(0x7ff00) == 0 && override_qos(0xf00000) == 0);
    assert(host_desc(3) == NULL);
    /* umask is the real syscall: it returns the previous mask and the
     * new one sticks (NSPageData chmods files to 0666 & ~umask). */
    uint16_t orig = lsk_umask(027);
    assert(lsk_umask(077) == 027);
    assert(lsk_umask(0170777) == 077); /* only the permission bits are passed */
    assert(lsk_umask_extended(022, NULL) == 0777);
    assert(lsk_umask(orig) == 022);
    printf("typed_defaults: clocks, ports, cross-arch and mach_msg_priority helpers, umask\n");
    return 0;
}
