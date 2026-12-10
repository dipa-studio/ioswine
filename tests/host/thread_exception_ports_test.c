/*
 * thread_exception_ports_test.c - Host tests for thread_{set,get,swap}_exception_ports
 * (libsystem_kernel/src/thread.c), including the WebKit
 * registerThreadForMachExceptionHandling call shape and send-right accounting.
 */
#define _GNU_SOURCE
#define THREAD_EXC_PORTS_TEST_IPC 1
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "thread.c"

long thread_test_gettid(void) { return syscall(__NR_gettid); }

static int g_refs[256];
int ipc_port_mod_refs(mach_port_t task, mach_port_name_t name, int right, int delta) {
    (void)task;
    if (right != MACH_PORT_RIGHT_SEND || name >= 256 || name == 99) return 15; /* KERN_INVALID_NAME */
    g_refs[name] += delta;
    return KERN_SUCCESS;
}
int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) {
    (void)task;
    if (name < 256) g_refs[name]--;
    return KERN_SUCCESS;
}
uint32_t lsk_thread_exc_task_self(void) { return 0x103; }

static int g_checks, g_failures;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failures++; fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); } } while (0)

int main(void) {
    const uint32_t T1 = 0x1503, T2 = 0x1607;
    const uint32_t WK_MASK = (1u << 1) | (1u << 2) | (1u << 6); /* BAD_ACCESS|BAD_INSTRUCTION|BREAKPOINT */
    uint32_t masks[16], ports[16], count;
    int beh[16], fl[16];

    /* WebKit shape: EXCEPTION_STATE (2), ARM_THREAD_STATE64 (6) */
    CHECK(lsk_thread_set_exception_ports(T1, WK_MASK, 40, 2, 6) == KERN_SUCCESS);
    CHECK(g_refs[40] == 3);

    count = 16;
    CHECK(lsk_thread_get_exception_ports(T1, 0x7ffe, masks, &count, ports, beh, fl) == KERN_SUCCESS);
    CHECK(count == 1 && masks[0] == WK_MASK && ports[0] == 40 && beh[0] == 2 && fl[0] == 6);
    CHECK(g_refs[40] == 4);
    lsk_thread_set_exception_ports(T2, 0, 0, 0, 0);
    count = 16;
    CHECK(lsk_thread_get_exception_ports(T2, 0x7ffe, masks, &count, ports, beh, fl) == KERN_SUCCESS && count == 0);

    /* Swap one slot to a different port. */
    count = 16;
    CHECK(lsk_thread_swap_exception_ports(T1, 1u << 6, 41, 1, 1, masks, &count, ports, beh, fl) == KERN_SUCCESS);
    CHECK(count == 1 && masks[0] == (1u << 6) && ports[0] == 40);
    CHECK(g_refs[40] == 4 && g_refs[41] == 1);
    count = 16;
    CHECK(lsk_thread_get_exception_ports(T1, 0x7ffe, masks, &count, ports, beh, fl) == KERN_SUCCESS && count == 2);

    /* Validation. */
    CHECK(lsk_thread_set_exception_ports(0, WK_MASK, 40, 2, 6) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_set_exception_ports(MACH_PORT_DEAD, WK_MASK, 40, 2, 6) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_set_exception_ports(T1, 1u << 0, 40, 2, 6) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_set_exception_ports(T1, WK_MASK, MACH_PORT_DEAD, 2, 6) == 17);
    CHECK(lsk_thread_set_exception_ports(T1, WK_MASK, 99, 2, 6) == 15);
    CHECK(lsk_thread_get_exception_ports(T1, WK_MASK, masks, NULL, ports, beh, fl) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_swap_exception_ports(T1, WK_MASK, 40, 2, 6, masks, NULL, ports, beh, fl) == KERN_INVALID_ARGUMENT);

    /* Clearing releases every retained right and frees the thread slot. */
    CHECK(lsk_thread_set_exception_ports(T1, 0x7ffe, 0, 0, 0) == KERN_SUCCESS);
    CHECK(g_refs[40] == 3 && g_refs[41] == 1); /* only rights handed out by get/swap remain */
    count = 16;
    CHECK(lsk_thread_get_exception_ports(T1, 0x7ffe, masks, &count, ports, beh, fl) == KERN_SUCCESS && count == 0);

    /* Table capacity. */
    int ok = 1;
    for (uint32_t t = 0; t < LSK_THREAD_EXC_THREADS; t++)
        ok &= lsk_thread_set_exception_ports(0x10000 + t, 1u << 1, 50, 2, 6) == KERN_SUCCESS;
    CHECK(ok);
    CHECK(lsk_thread_set_exception_ports(0x20000, 1u << 1, 50, 2, 6) == KERN_RESOURCE_SHORTAGE);
    CHECK(g_refs[50] == LSK_THREAD_EXC_THREADS);

    printf("thread_exception_ports_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
