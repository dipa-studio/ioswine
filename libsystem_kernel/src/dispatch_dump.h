#ifndef LSK_DISPATCH_DUMP_H
#define LSK_DISPATCH_DUMP_H
#include <stddef.h>
#include <stdint.h>
/* dispatch_sync context holding the thread-event word at addr, or 0. */
uint64_t lsk_dispatch_sync_context(uint64_t addr);
/* Describe a dispatch_sync waiter and its queue/target chain; returns lines emitted. */
int lsk_dispatch_describe(long tid, uint64_t addr, void (*emit)(const char *, size_t));
/* SIGQUIT: one [lsk DSYNC] block per sleeping dispatch_sync waiter. */
void lsk_dispatch_dump_waiters(void);
#endif
