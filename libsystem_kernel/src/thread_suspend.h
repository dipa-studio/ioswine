#pragma once
#include <stdint.h>

/* Linux RT signal outside the Darwin signal namespace. */
#define LSK_THREAD_PARK_SIGNAL 42
#define LSK_THREAD_PARK_MASK (UINT64_C(1) << (LSK_THREAD_PARK_SIGNAL - 1))
#define LSK_MAIN_THREAD_PORT 0x303u
#define LSK_MAX_THREAD_RECS 128

struct lsk_thread_name { uint32_t port, slot, generation; };
int lsk_thread_names(struct lsk_thread_name names[LSK_MAX_THREAD_RECS], uint32_t *count);
int lsk_thread_names_valid(const struct lsk_thread_name *names, uint32_t count);
int lsk_task_threads(uint32_t task, uint32_t **list, uint32_t *count) __asm__("_task_threads");

void lsk_thread_init_main_tsd(uint64_t *tsd, int *errno_ptr);
void lsk_thread_park_handler(int sig, void *info, void *uc);
void lsk_thread_park_init(void);
void ipc_thread_port_rollback(uint32_t port);
typedef long lsk_clone_fn(unsigned long, void *, int *, unsigned long, int *);
long lsk_thread_clone(lsk_clone_fn *clone, void *sp, int *tid_loc, unsigned long tls,
                      uint32_t port, void *pthread, void *func, void *arg, uint32_t wq_flags);
void lsk_thread_child_unblock(void);
/* First call of every lsk-internal thread cloned without CLONE_SETTLS. */
void lsk_thread_private_tsd(void);
/* 64 KiB sigaltstack per secondary guest thread; returns pool index or -1. */
#define LSK_ALTSTACK_SIZE 0x10000
#define LSK_ALTSTACK_POOL LSK_MAX_THREAD_RECS
int lsk_thread_setup_altstack(void);
void lsk_thread_release_altstack(void);
void lsk_thread_exiting(void);
void lsk_thread_port_invalidated(uint32_t port);
/* Only the live canonical Mach thread name issued at creation is bound here.
 * Copied rights coalesced to that name work; distinct inserted aliases don't. */
int lsk_thread_suspend(uint32_t port) __asm__("_thread_suspend");
int lsk_thread_resume(uint32_t port) __asm__("_thread_resume");
int lsk_thread_get_state(uint32_t port, int flavor, void *old_state, uint32_t *old_state_cnt) __asm__("_thread_get_state");
