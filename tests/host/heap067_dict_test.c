/* heap067_dict_test.c - host test for task 067 lane 05-dict.
 *
 * Checks lazy installation with reentrant IPC and dispatch during
 * method replacement. Then drives two threads decoding the same graph
 * through a model of TUIKBGraphSerialization's _deserializationCache,
 * to exercise the recursive guard. Each modeled cache operation is atomic;
 * only the wrapper can serialize the whole lookup/decode/store sequence.
 *
 * The test runs two phases:
 *   Phase A (unguarded, base behaviour): the lock is disabled, so
 *   the wrapper is a pass-through. Two threads decoding the same
 *   offset must both miss the cache and both decode (the race).
 *   Phase B (guarded, fixed behaviour): the lock is enabled. The
 *   same two threads must decode each offset exactly once (the
 *   second thread finds it cached) and the dictionary count must
 *   be exact. Any double decode or count mismatch fails.
 *
 * Usage:
 *   heap067_dict_test           full check: A expects race, B expects none
 *   heap067_dict_test base      base only: asserts no race (FAILS: race present)
 *   heap067_dict_test fixed     fixed only: asserts no race (PASSES)
 *
 * Build from the repository root:
 *   cc -DTUIKB_LOCK_HOST_TEST -Ilibsystem_kernel/src tests/host/heap067_dict_test.c \
 *      libsystem_kernel/src/tuikb_lock.c -o heap067_dict_test -pthread
 *
 * No em dashes are used in this file.
 */
#define TUIKB_LOCK_HOST_TEST 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <stdatomic.h>

#include "tuikb_lock.h"

/* ------------------------------------------------------------------ */
/* Check accounting                                                     */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_failures;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL: " __VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Mock ObjC runtime (ops dlsym_fn)                                     */
/*                                                                      */
/* One fake class (TUIKBGraphSerialization) and one fake instance      */
/* method (objectForOffset:). method_setImplementation swaps the      */
/* current IMP; method_getImplementation returns it. The test's      */
/* model objectForOffset: is the original IMP; the tuikb wrapper     */
/* is installed over it by tuikb_lock_install_hooks.                  */
/* ------------------------------------------------------------------ */

static void *g_mock_class = (void *)(uintptr_t)0x1001;
static void *g_mock_sel = (void *)(uintptr_t)0x2001;
static void *g_mock_method = (void *)(uintptr_t)0x3001;
static void *g_mock_imp; /* current IMP for objectForOffset: */
static const char *g_lock_opt_out;
static unsigned g_runtime_lookups;
static void (*g_after_swap)(void);
static void *g_intervening_imp;

static void *mock_objc_getClass(const char *name) {
    g_runtime_lookups++;
    if (name && strcmp(name, "TUIKBGraphSerialization") == 0) return g_mock_class;
    return NULL;
}
static void *mock_sel_registerName(const char *name) {
    if (name && strcmp(name, "objectForOffset:") == 0) return g_mock_sel;
    return NULL;
}
static void *mock_class_getInstanceMethod(void *cls, void *sel) {
    if (cls == g_mock_class && sel == g_mock_sel) return g_mock_method;
    return NULL;
}
static void *mock_method_setImplementation(void *m, void *imp) {
    void *old;
    if (m != g_mock_method) return NULL;
    if (g_intervening_imp) {
        g_mock_imp = g_intervening_imp;
        g_intervening_imp = NULL;
    }
    old = g_mock_imp;
    g_mock_imp = imp;
    if (g_after_swap) {
        void (*probe)(void) = g_after_swap;
        g_after_swap = NULL;
        probe();
    }
    return old;
}
static void *mock_method_getImplementation(void *m) {
    if (m != g_mock_method) return NULL;
    return g_mock_imp;
}

static void *mock_dlsym(const char *name) {
    g_runtime_lookups++;
    if (!name) return NULL;
    if (strcmp(name, "objc_getClass") == 0) return (void *)mock_objc_getClass;
    if (strcmp(name, "sel_registerName") == 0) return (void *)mock_sel_registerName;
    if (strcmp(name, "class_getInstanceMethod") == 0) return (void *)mock_class_getInstanceMethod;
    if (strcmp(name, "method_setImplementation") == 0) return (void *)mock_method_setImplementation;
    if (strcmp(name, "method_getImplementation") == 0) return (void *)mock_method_getImplementation;
    return NULL;
}

static const char *mock_getenv(const char *name) {
    if (strcmp(name, "IOSWINE_NO_TUIKB_LOCK") == 0) return g_lock_opt_out;
    return NULL;
}
static void mock_log(const char *msg, size_t len) {
    fwrite(msg, 1, len, stdout);
}
static long mock_tid(void) {
    return (long)syscall(SYS_gettid);
}

/* Only the two phase participants set this pointer. Their first outer miss
 * or contended lock acquisition meets the other thread's first such event.
 * With the guard off these are two genuine misses before either store;
 * with it on the owner meets the contender before doing its nested decode. */
static _Thread_local pthread_barrier_t *first_miss_or_wait;

static void meet_peer(void) {
    if (first_miss_or_wait) {
        pthread_barrier_t *barrier = first_miss_or_wait;
        first_miss_or_wait = NULL;
        pthread_barrier_wait(barrier);
    }
}

static long mock_futex_wait(volatile int *addr, int val) {
    meet_peer();
    return (long)syscall(SYS_futex, addr, 0 /* FUTEX_WAIT */, val, NULL, NULL, 0);
}
static long mock_futex_wake(volatile int *addr, int count) {
    return (long)syscall(SYS_futex, addr, 1 /* FUTEX_WAKE */, count, NULL, NULL, 0);
}

static const tuikb_ops_t g_ops = {
    mock_dlsym, mock_getenv, mock_log, mock_tid, mock_futex_wait, mock_futex_wake
};

/* ------------------------------------------------------------------ */
/* Model of the _deserializationCache + objectForOffset:                */
/* ------------------------------------------------------------------ */
#define MODEL_MAX_OFFSET 16

/* The only keys are small offsets. Zero means no decoded object. */
static _Atomic int g_values[MODEL_MAX_OFFSET + 1001];
static _Atomic int g_decode_count[MODEL_MAX_OFFSET + 1001];
static _Atomic int g_table_count;
static _Atomic int g_model_calls;

static void model_reset(void) {
    for (size_t i = 0; i < sizeof(g_values) / sizeof(g_values[0]); i++) {
        atomic_store(&g_values[i], 0);
        atomic_store(&g_decode_count[i], 0);
    }
    atomic_store(&g_table_count, 0);
    atomic_store(&g_model_calls, 0);
}

/* The model original IMP. Signature matches the real method:
 * (self, _cmd, cursor) -> id, where cursor points at the offset
 * int (the graph reader state). The nested call for offset+1000
 * goes through the current IMP (the wrapper once installed), so
 * it re-enters the lock on the same thread. */
static void *model_objectForOffset(void *self, void *sel, void *cursor) {
    int offset;
    int found;
    int value;
    void *(*imp)(void *, void *, void *);
    (void)self;
    (void)sel;
    offset = *(int *)cursor;
    atomic_fetch_add(&g_model_calls, 1);
    found = atomic_load(&g_values[offset]);
    if (found) return (void *)(uintptr_t)(found + 1);
    atomic_fetch_add(&g_decode_count[offset], 1);
    /* One nested decode (a child offset), through the current IMP.
     * This is the deep recursion in the real decode
     * (objectForOffset -> relativeRefArrayForOffset ->
     * objectForOffset ...). It must not deadlock the wrapper. */
    if (offset < MODEL_MAX_OFFSET) {
        int nested = offset + 1000;
        meet_peer();
        imp = (void *(*)(void *, void *, void *))g_mock_imp;
        if (imp) imp(self, sel, &nested);
    }
    value = offset * 10 + 1;
    if (atomic_exchange(&g_values[offset], value) == 0)
        atomic_fetch_add(&g_table_count, 1);
    return (void *)(uintptr_t)(value + 1);
}

/* Dispatch can see the replacement before method_setImplementation returns. */
static void *retry_and_decode(void *cursor) {
    if (tuikb_lock_install_hooks() != -1) return NULL;
    void *(*decode)(void *, void *, void *) = g_mock_imp;
    return decode(NULL, g_mock_sel, cursor);
}

static void check_during_swap(void) {
    unsigned lookups = g_runtime_lookups;
    int retry = tuikb_lock_install_hooks();
    CHECK(retry == -1, "reentrant install defers without waiting");
    if (retry != -1) return; /* A double swizzle can no longer dispatch safely. */

    pthread_t thread;
    int cursor = 7;
    void *result = NULL;
    int err = pthread_create(&thread, NULL, retry_and_decode, &cursor);
    CHECK(err == 0, "create concurrent IPC retry");
    if (err) return;
    pthread_join(thread, &result);
    CHECK(result == (void *)(uintptr_t)72 && g_decode_count[cursor + 1000] == 1,
          "original and nested decode callable during install");
    CHECK(g_runtime_lookups == lookups, "busy retries do not enter the runtime");
}

static unsigned g_intervening_calls;
static void *intervening_decode(void *self, void *sel, void *cursor) {
    g_intervening_calls++;
    return model_objectForOffset(self, sel, cursor);
}

static void test_lazy_install(void) {
    void *cls = g_mock_class;
    tuikb_lock_test_configure(&g_ops);
    g_mock_imp = (void *)model_objectForOffset;
    g_lock_opt_out = "1";
    CHECK(tuikb_lock_install_hooks() == -1 && g_runtime_lookups == 0, "opt-out precedes runtime lookup");
    g_lock_opt_out = "10"; /* Only the exact value 1 opts out. */
    g_mock_class = NULL;
    CHECK(tuikb_lock_install_hooks() == -1 && g_mock_imp == (void *)model_objectForOffset,
          "missing class leaves method untouched");
    g_mock_class = cls;
    g_intervening_imp = (void *)intervening_decode;
    g_after_swap = check_during_swap;
    CHECK(tuikb_lock_install_hooks() == 0 && !g_after_swap, "install once class is available");
    if (g_failures) return; /* Do not dispatch into a broken chain. */
    unsigned lookups = g_runtime_lookups;
    CHECK(tuikb_lock_install_hooks() == 0 && g_runtime_lookups == lookups, "completed retry skips lookup");
    void *(*decode)(void *, void *, void *) = g_mock_imp;
    int cursor = 7;
    unsigned calls = g_intervening_calls;
    CHECK(decode(NULL, g_mock_sel, &cursor) == (void *)(uintptr_t)72 && g_intervening_calls == calls + 1,
          "preserve hook installed between lookup and swap");

    /* Forget the install state but leave the wrapper in the mock runtime. */
    tuikb_lock_test_reset();
    CHECK(tuikb_lock_install_hooks() == -1, "never save the wrapper as its own original");
    g_lock_opt_out = NULL;
}

/* ------------------------------------------------------------------ */
/* Two-thread driver                                                    */
/* ------------------------------------------------------------------ */

#define NROUNDS 20

typedef struct {
    pthread_barrier_t *barrier;
    int offset;
} worker_arg_t;

static void *worker_fn(void *arg) {
    worker_arg_t *w = (worker_arg_t *)arg;
    void *(*imp)(void *, void *, void *);
    int r;
    imp = (void *(*)(void *, void *, void *))tuikb_lock_test_imp();
    first_miss_or_wait = w->barrier;
    for (r = 0; r < NROUNDS; r++) {
        int cursor = w->offset;
        if (imp) imp(NULL, NULL, &cursor);
    }
    first_miss_or_wait = NULL;
    return NULL;
}

typedef struct {
    pthread_barrier_t *start;
    int offset;
    int rounds;
} stress_arg_t;

static void *stress_worker_fn(void *arg) {
    stress_arg_t *w = (stress_arg_t *)arg;
    void *(*imp)(void *, void *, void *) = (void *(*)(void *, void *, void *))tuikb_lock_test_imp();
    first_miss_or_wait = NULL;
    pthread_barrier_wait(w->start);
    for (int r = 0; r < w->rounds; r++) {
        int cursor = w->offset;
        if (imp) imp(NULL, NULL, &cursor);
    }
    return NULL;
}

/* Run one phase: two threads decode the same offset NROUNDS times.
 * Returns the number of decodes of that offset and the table
 * count. A correct (serialized) run decodes the offset exactly
 * once (first round) and the nested offset exactly once. */
static void run_phase(int offset, int *out_decodes, int *out_table_count,
                      int *out_model_calls) {
    pthread_t thread;
    pthread_barrier_t barrier;
    worker_arg_t w = { &barrier, offset };
    int err = pthread_barrier_init(&barrier, NULL, 2);
    CHECK(err == 0, "initialize first-miss rendezvous: %s", strerror(err));
    if (err) return;
    err = pthread_create(&thread, NULL, worker_fn, &w);
    CHECK(err == 0, "create decode thread: %s", strerror(err));
    if (!err) {
        worker_fn(&w); /* The test thread is the second participant. */
        pthread_join(thread, NULL);
    }
    pthread_barrier_destroy(&barrier);
    *out_decodes = g_decode_count[offset];
    *out_table_count = g_table_count;
    *out_model_calls = atomic_load(&g_model_calls);
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv) {
    int mode_base_only = 0;
    int mode_fixed_only = 0;
    int decodes_a = 0, count_a = 0, calls_a = 0;
    int decodes_b = 0, count_b = 0, calls_b = 0;
    tuikb_lock_stats_t st;
    if (argc > 1 && strcmp(argv[1], "base") == 0) mode_base_only = 1;
    if (argc > 1 && strcmp(argv[1], "fixed") == 0) mode_fixed_only = 1;

    /* A broken recursive lock or install retry must fail the standalone
     * test too. The watchdog never decides which interleaving to exercise. */
    alarm(15);
    test_lazy_install();
    if (g_failures) return 1;
    tuikb_lock_test_configure(&g_ops);
    /* Install the model as the original IMP, then install the
     * wrapper over it (the fix). */
    g_mock_imp = (void *)model_objectForOffset;
    CHECK(tuikb_lock_install_hooks() == 0, "install hooks");
    CHECK(tuikb_lock_test_imp() != NULL, "wrapper IMP installed");
    CHECK(tuikb_lock_test_imp() != (void *)model_objectForOffset,
          "wrapper IMP differs from the original");

    if (!mode_fixed_only) {
        /* Phase A: unguarded (base behaviour). The lock is
         * disabled, so the wrapper passes through to the model
         * with no serialization. Two threads decoding the same
         * offset must both miss and both decode. */
        tuikb_lock_test_set_enabled(0);
        model_reset();
        run_phase(7, &decodes_a, &count_a, &calls_a);
        printf("phase A (unguarded/base): offset 7 decoded %d times, "
               "table count %d, model calls %d\n",
               decodes_a, count_a, calls_a);
        if (mode_base_only) {
            /* Base-only run: assert the correct (serialized)
             * outcome. It must fail here, because the race is
             * present on base. */
            CHECK(decodes_a == 1, "base: offset 7 decoded exactly once (got %d)", decodes_a);
            CHECK(count_a == 2, "base: table count is 2 (offset + nested, got %d)", count_a);
            printf("checks=%d failures=%d\n", g_checks, g_failures);
            return g_failures ? 1 : 0;
        }
        /* Full run: Phase A must show the race, or the test
         * cannot discriminate. */
        CHECK(decodes_a == 2, "phase A: both threads missed offset 7 (decoded %d times)", decodes_a);
    }

    if (!mode_base_only) {
        /* Phase B: guarded (fixed behaviour). The lock is enabled.
         * The same two threads must now decode offset 7 exactly
         * once (the second thread finds it cached) and the table
         * must hold exactly the offset and its nested child. */
        tuikb_lock_test_set_enabled(1);
        model_reset();
        run_phase(7, &decodes_b, &count_b, &calls_b);
        printf("phase B (guarded/fixed): offset 7 decoded %d times, "
               "table count %d, model calls %d\n",
               decodes_b, count_b, calls_b);
        CHECK(decodes_b == 1, "phase B: offset 7 decoded exactly once (got %d)", decodes_b);
        CHECK(g_decode_count[1007] == 1, "phase B: nested offset 1007 decoded exactly once");
        CHECK(count_b == 2, "phase B: table count is 2 (offset + nested, got %d)", count_b);
        /* Two workers make NROUNDS outer calls each, plus one nested decode. */
        CHECK(calls_b == 2 * NROUNDS + 1,
              "phase B: model calls %d (want %d)", calls_b, 2 * NROUNDS + 1);
        tuikb_lock_stats(&st);
        printf("stats: installs=%llu calls=%llu recursive=%llu contended=%llu max_depth=%llu\n",
               (unsigned long long)st.installs, (unsigned long long)st.calls,
               (unsigned long long)st.recursive, (unsigned long long)st.contended,
               (unsigned long long)st.max_depth);
        CHECK(st.calls > 0, "phase B: wrapper was entered");
        CHECK(st.contended > 0, "phase B: another thread contended for the wrapper lock");
        CHECK(st.recursive > 0, "phase B: nested (recursive) entries observed");
        CHECK(st.max_depth >= 2, "phase B: max depth >= 2 (got %llu)", (unsigned long long)st.max_depth);
    }

    /* Phase C: 4-thread heavy contention stress on the single-word atomic
     * TID futex, verifying mutual exclusion, recursive re-entry and zero
     * lost wakeups across multiple threads. */
    if (!mode_base_only) {
        enum { NTHREADS = 4, STRESS_ROUNDS = 200 };
        pthread_t th[NTHREADS];
        stress_arg_t wa[NTHREADS];
        pthread_barrier_t go;
        tuikb_lock_stats_t st;

        tuikb_lock_test_reset();
        g_mock_imp = (void *)model_objectForOffset;
        model_reset();
        CHECK(tuikb_lock_install_hooks() == 0, "phase C: install hooks");
        tuikb_lock_test_set_enabled(1);
        pthread_barrier_init(&go, NULL, NTHREADS);
        for (int i = 0; i < NTHREADS; i++) {
            wa[i].start = &go;
            wa[i].offset = 3;
            wa[i].rounds = STRESS_ROUNDS;
            pthread_create(&th[i], NULL, stress_worker_fn, &wa[i]);
        }
        for (int i = 0; i < NTHREADS; i++) pthread_join(th[i], NULL);
        pthread_barrier_destroy(&go);

        CHECK(atomic_load(&g_decode_count[3]) == 1,
              "phase C: 4-thread stress decoded offset 3 once (got %d)",
              atomic_load(&g_decode_count[3]));
        CHECK(atomic_load(&g_decode_count[1003]) == 1,
              "phase C: 4-thread stress decoded nested 1003 once");
        CHECK(atomic_load(&g_table_count) == 2,
              "phase C: 4-thread stress table count == 2 (got %d)",
              atomic_load(&g_table_count));
        CHECK(atomic_load(&g_model_calls) == NTHREADS * STRESS_ROUNDS + 1,
              "phase C: 4-thread stress model calls exact");
        tuikb_lock_stats(&st);
        CHECK(st.calls == (uint64_t)(NTHREADS * STRESS_ROUNDS + 1),
              "phase C: wrapper calls exact");
        CHECK(st.max_depth >= 2, "phase C: max depth >= 2");
    }

    printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
