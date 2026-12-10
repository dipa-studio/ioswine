/* review_memory_tlv_test.c - RED test for libsystem_kernel/src/tlv.c. aarch64 only: build
 * with aarch64-linux-gnu-gcc -static and run under qemu-aarch64.
 *
 * tlv.c keys per-thread TLV blocks by (tpidr_el0, image record) in a fixed
 * 8192-slot open-addressed table, and never frees or re-initialises a slot.
 *  T1: once the table is full, the insertion loop ends without a free slot
 *      and returns g_tlv[start].block - ANOTHER thread's live block.
 *      Two threads then share one "thread_local".
 *  T2: a new thread whose TSD base equals that of an exited thread (pthread_t
 *      memory reuse) inherits the old thread's block, with the old values,
 *      instead of a fresh copy of the template (dyld allocates a new block
 *      per thread and frees it in the pthread key destructor).
 *
 * The test changes tpidr_el0 around each lookup only (glibc uses tpidr_el0
 * for its own TLS), and lsk_tlv_lookup makes no libc calls.
 */
#include <stdint.h>
#include <stdio.h>

struct tlv_info { uint64_t start, init_size, total_size; };
struct tlv_desc { uint64_t thunk; struct tlv_info *key; uint64_t offset; };
uint64_t lsk_tlv_lookup(const struct tlv_desc *d);

static uint32_t g_template = 7;
static struct tlv_info g_info = { (uint64_t)(uintptr_t)&g_template, 4, 16 };
static struct tlv_desc g_desc = { 0, &g_info, 0 };

static uint64_t lookup_as(uint64_t fake_tsd) {
    uint64_t saved, r;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(saved));
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(fake_tsd));
    r = lsk_tlv_lookup(&g_desc);
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(saved));
    return r;
}

int main(void) {
    int failures = 0;
    /* T2: thread A (tsd X) changes its variable and exits; thread B gets the
     * same pthread_t/TSD address. */
    uint64_t X = 0x6000000e0ull;
    uint32_t *a = (uint32_t *)(uintptr_t)lookup_as(X);
    *a = 42;
    uint32_t *b = (uint32_t *)(uintptr_t)lookup_as(X);
    if (*b != 7) {
        printf("FAIL T2: new thread at a recycled TSD base sees thread_local=%u (stale), "
               "expected the template value 7\n", *b);
        failures++;
    }
    /* T1: fill the table with distinct live threads. */
    enum { N = 8192 };
    static uint64_t blocks[N + 1];
    for (int i = 0; i <= N; i++) blocks[i] = lookup_as(0x700000000ull + (uint64_t)i * 0x10000);
    /* X already owns one slot, so the table is full before thread N. */
    int alias = -1;
    for (int i = 0; i < N && alias < 0; i++)
        if (blocks[i] == blocks[N]) alias = i;
    if (alias < 0 && blocks[N] == (uint64_t)(uintptr_t)a) alias = -2;
    if (alias != -1) {
        printf("FAIL T1: thread #%d was handed the live TLV block of %s once the 8192-slot "
               "table filled (two threads share one thread_local)\n", N,
               alias == -2 ? "thread X" : "another thread");
        failures++;
    }
    printf("review_memory_tlv: %d failures\n", failures);
    return failures;
}
