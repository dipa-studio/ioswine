/*
 * tests/host/tlv_table_test.c - libsystem_kernel/src/tlv.c lookups on the host.
 * Built with -DTLV_HOST_TEST -DTLV_BITS=4 (16 slots): the per-thread blocks
 * are distinct and initialized from the template, and a full table aborts
 * with a message instead of returning another thread's block.
 */
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct tlv_info { uint64_t start, init_size, total_size; };
struct tlv_desc { uint64_t thunk; struct tlv_info *key; uint64_t offset; };
extern uint64_t tlv_test_tsd;
uint64_t lsk_tlv_lookup(const struct tlv_desc *d);

int main(void) {
    static const char tmpl[16] = "template-bytes!";
    struct tlv_info a = { (uint64_t)(uintptr_t)tmpl, sizeof tmpl, 64 }, b = { 0, 0, 32 };
    struct tlv_desc da = { 0, &a, 8 }, db = { 0, &b, 0 };
    uint64_t first[8];
    for (uint64_t t = 1; t <= 8; t++) {
        tlv_test_tsd = t << 12;
        first[t - 1] = lsk_tlv_lookup(&da);
        assert(!memcmp((const void *)(uintptr_t)(first[t - 1] - 8), tmpl, sizeof tmpl));
        assert(lsk_tlv_lookup(&da) == first[t - 1]);   /* stable per thread */
        for (uint64_t u = 1; u < t; u++) assert(first[u - 1] != first[t - 1]);
        uint64_t other = lsk_tlv_lookup(&db);
        assert(other && other != first[t - 1] - 8 && !*(const uint64_t *)(uintptr_t)other);
    }
    /* 16 slots used: one more (thread, image) pair must not alias. */
    fflush(stdout);
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(pipefd[1], 2);
        tlv_test_tsd = 99ull << 12;
        uint64_t r = lsk_tlv_lookup(&da);
        for (int i = 0; i < 8; i++) if (r == first[i]) _exit(3);   /* aliased */
        _exit(4);
    }
    close(pipefd[1]);
    char msg[256] = {0};
    ssize_t n = read(pipefd[0], msg, sizeof msg - 1);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(n > 0 && strstr(msg, "[tlv] fatal: thread-local table full"));
    assert(WIFSIGNALED(status));
    /* Existing threads keep their blocks. */
    tlv_test_tsd = 3ull << 12;
    assert(lsk_tlv_lookup(&da) == first[2]);
    printf("tlv_table: distinct initialized blocks, full table aborts (signal %d)\n", WTERMSIG(status));
    return 0;
}
