#if __has_include(<UIKit/UIKit.h>)
#import <UIKit/UIKit.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#import "PasteboardAPI.h"
#endif

#define LOG(fmt, ...) do { printf("PasteboardProbe: " fmt "\n", ##__VA_ARGS__); fflush(0); } while (0)

static int sawChange;

/* Separate run: inspect the launchd registration, without sending to pasted. */
static int checkService(void) {
    mach_port_t port = 0;
    LOG("begin bootstrap lookup service=com.apple.pasteboard.pasted");
    int kr = bootstrap_look_up(bootstrap_port, "com.apple.pasteboard.pasted", &port);
    LOG("bootstrapStatus=%d hasPort=%d", kr, port != 0);
    if (kr || !port) return 2;
    return mach_port_deallocate(mach_task_self_, port) == 0 ? 0 : 3;
}

static int checkContents(UIPasteboard *board, NSString *expected) {
    LOG("begin changeCount before");
    long before = board.changeCount;
    LOG("before=%ld begin observe named board", before);

    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    id observer = [center addObserverForName:UIPasteboardChangedNotification object:board queue:nil
                                  usingBlock:^(NSNotification *note) {
        (void)note;
        __atomic_store_n(&sawChange, 1, __ATOMIC_RELAXED);
    }];
    @try {
        LOG("observer=%d begin setString", observer != nil);
        __atomic_store_n(&sawChange, 0, __ATOMIC_RELAXED);
        board.string = expected;
        LOG("setReturned=1 begin string");
        NSString *actual = board.string;
        BOOL matches = actual != nil && [expected isEqualToString:actual];
        LOG("getReturned=1 stringPresent=%d matchesFixture=%d", actual != nil, matches);

        /* Give UIKit a main run-loop turn for deferred notifications and count updates. */
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        [[NSRunLoop currentRunLoop] runUntilDate:deadline];
        LOG("callbackSeen=%d windowElapsed=%d begin changeCount after",
            __atomic_load_n(&sawChange, __ATOMIC_RELAXED), deadline && deadline.timeIntervalSinceNow <= 0);
        long after = board.changeCount;
        BOOL advanced = before >= 0 && after > before;
        LOG("after=%ld advanced=%d", after, advanced);
        return matches && advanced ? 0 : 1;
    } @finally {
        if (observer) [center removeObserver:observer];
    }
}

static int probe(void) {
    LOG("begin named API");
    if (![UIPasteboard respondsToSelector:@selector(pasteboardWithName:create:)] ||
        ![UIPasteboard respondsToSelector:@selector(removePasteboardWithName:)]) {
        LOG("named API unavailable");
        return 2;
    }

    NSString *nonce = [[NSUUID UUID] UUIDString];
    if (!nonce.length) return 3;
    NSString *name = [@"org.ioswine.fixture.pasteboardprobe." stringByAppendingString:nonce];
    NSString *expected = [@"Synthetic fixture: " stringByAppendingString:nonce];
    if (!name || !expected) return 3;

    LOG("begin named lookup create=0");
    if ([UIPasteboard pasteboardWithName:name create:NO]) {
        LOG("name already resolves; skipped");
        return 2;
    }
    LOG("existedBefore=0 begin named lookup create=1");
    UIPasteboard *board = [UIPasteboard pasteboardWithName:name create:YES];
    LOG("boardExists=%d", board != nil);
    if (!board) {
        LOG("named board unavailable");
        return 2;
    }
    if (![name isEqualToString:board.name]) {
        LOG("named board identity mismatch; skipped");
        return 2;
    }

    int status;
    @try {
        status = checkContents(board, expected);
    } @finally {
        LOG("begin remove named board");
        [UIPasteboard removePasteboardWithName:name];
        LOG("removeReturned=1 begin named lookup create=0");
        BOOL removed = [UIPasteboard pasteboardWithName:name create:NO] == nil;
        LOG("removed=%d", removed);
        if (!removed) status = 1;
    }
    return status;
}

int main(void) {
    @autoreleasepool {
        int status;
        @try {
            const char *serviceOnly = getenv("IOSWINE_PASTEBOARD_SERVICE_ONLY");
            status = serviceOnly && !strcmp(serviceOnly, "1") ? checkService() : probe();
        } @catch (id exception) {
            (void)exception;  /* Exception descriptions can contain pasteboard data. */
            LOG("exception");
            status = 3;
        }
        LOG("result=%d", status);
        return status;
    }
}
