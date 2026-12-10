#if __has_include(<Metal/Metal.h>)
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#import "../ProbeAPI.h"
typedef struct { unsigned numer, denom; } mach_timebase_info_data_t;
extern unsigned long long mach_absolute_time(void);
extern int mach_timebase_info(mach_timebase_info_data_t *);
extern int memcmp(const void *, const void *, __SIZE_TYPE__);
extern void *calloc(__SIZE_TYPE__, __SIZE_TYPE__);
extern void free(void *);
#endif
#import "PacedRun.h"

#define LOG(fmt, ...) do { printf("MetalPaced: " fmt "\n", ##__VA_ARGS__); fflush(0); } while (0)
typedef unsigned long long Nanoseconds;
enum { Hz = 60, Second = 1000000000, MaxSeconds = 600 };
static unsigned width, height, seconds, tag;
static const char *mode;

static void stop(unsigned seq, const char *stage) __attribute__((noreturn));
static void stop(unsigned seq, const char *stage) {
    LOG("STOP seq=%u stage=%s", seq, stage);
    exit(30);
}

static BOOL envIs(const char *name, const char *value) {
    const char *setting = getenv(name);
    return setting && !strcmp(setting, value);
}

static BOOL hasSolarium(const char *flags) {
    const char name[] = "SwiftUI/Solarium";
    for (const char *p = flags; p && *p;) {
        const char *start = p;
        while (*p && *p != ':') ++p;
        if (p - start == (long)(sizeof(name) - 1) && !memcmp(start, name, sizeof(name) - 1)) return 1;
        if (*p) ++p;
    }
    return 0;
}

/* One color binding for the whole run; the moving scissor survives the 360x800
 * private consumer's downscale with exact, integer edges for either drawable size. */
static MTLScissorRect marker(unsigned seq) {
    unsigned row = (seq >> 6) & 3;
    unsigned col = seq & 63;
    if (row & 1) col = 63 - col;
    return (MTLScissorRect){(5 + col) * (width / 90), (12 + row * 18) * (height / 100),
                            17 * (width / 90), 16 * (height / 100)};
}

static MTLClearColor background(unsigned seq) {
    return (MTLClearColor){(16 + 6 * ((seq >> 12) & 15)) / 255.,
                           (20 + 8 * ((seq >> 8) & 15)) / 255.,
                           (32 + 8 * ((seq >> 4) & 15)) / 255., 1};
}

struct Sample {
    Nanoseconds begin, complete;
    unsigned slot, status;
};

@implementation PacedRun {
    CAMetalLayer *layer;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
    MTLRenderPassDescriptor *pass;
    struct Sample *samples;
    float tint[4];
    Nanoseconds origin;
    Nanoseconds acquireNs, encodeNs, commitNs;
    mach_timebase_info_data_t timebase;
    unsigned count, nextSlot;
    BOOL done;
}
+ (BOOL)requested {
    mode = getenv("IOSWINE_METAL_PACED");
    if (!mode || !strcmp(mode, "0")) return NO;
    if (strcmp(mode, "visual") && strcmp(mode, "timing")) stop(0, "mode (visual or timing)");
    if (!envIs("IOSWINE_SNAPSHOT", "0") || !envIs("IOSWINE_CARENDER", "0") ||
        !envIs("IOSWINE_METAL_SCANOUT", "1") || !envIs("IOSWINE_LIQUID_GLASS", "0") ||
        !hasSolarium(getenv("FEATUREFLAGS_DISABLED")) || hasSolarium(getenv("FEATUREFLAGS_ENABLED")))
        stop(0, "require scanout, classic Solarium off, snapshot=0 carender=0");
    if (envIs("IOSWINE_METAL_SIZE", "1080x2400")) {
        width = 1080;
        height = 2400;
    } else if (envIs("IOSWINE_METAL_SIZE", "1440x3200")) {
        width = 1440;
        height = 3200;
    } else stop(0, "drawable size (1080x2400 or 1440x3200)");
    if (envIs("IOSWINE_METAL_SECONDS", "8")) seconds = 8;
    else if (envIs("IOSWINE_METAL_SECONDS", "60")) seconds = 60;
    else if (envIs("IOSWINE_METAL_SECONDS", "600")) seconds = MaxSeconds;
    else stop(0, "duration (8, 60 or 600 seconds)");
    const char *p = getenv("IOSWINE_METAL_TAG");
    if (!p) stop(0, "require fresh four-hex-digit run tag");
    tag = 0;
    for (unsigned i = 0; i < 4; ++i, ++p) {
        if (*p >= '0' && *p <= '9') tag = tag * 16 + (*p - '0');
        else if (*p >= 'a' && *p <= 'f') tag = tag * 16 + (*p - 'a' + 10);
        else stop(0, "invalid run tag");
    }
    if (*p) stop(0, "invalid run tag");
    return 1;
}

- (Nanoseconds)elapsed {
    return (mach_absolute_time() - origin) * timebase.numer / timebase.denom;
}

- (unsigned)draw:(unsigned)seq begin:(Nanoseconds)begin {
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    Nanoseconds acquired = [self elapsed];
    if (!drawable) stop(seq, "nextDrawable returned nil");
    id<MTLTexture> target = drawable.texture;
    if (drawable.layer != layer || target.device != queue.device || target.width != width ||
        target.height != height || target.pixelFormat != MTLPixelFormatBGRA8Unorm || !target.framebufferOnly)
        stop(seq, "wrong drawable layer/device/size/format/framebufferOnly");

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].clearColor = background(seq);
    id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:pass];
    if (!render) stop(seq, "command buffer or render encoder");
    static const float vertices[3][4] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
    [render setRenderPipelineState:pipeline];
    [render setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
    [render setFragmentBytes:tint length:sizeof(tint) atIndex:0];
    [render setScissorRect:marker(seq)];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
    [cmd presentDrawable:drawable];
    Nanoseconds committing = [self elapsed];
    [cmd commit];
    Nanoseconds returned = [self elapsed];
    [cmd waitUntilCompleted]; /* One in flight. A slow submission costs actual future slots. */
    NSUInteger status = cmd.status;
    NSError *error = cmd.error;
    if (status != MTLCommandBufferStatusCompleted || error) {
        __attribute__((objc_precise_lifetime)) NSString *description = error.localizedDescription;
        LOG("seq=%u command-status=%lu error=%s", seq, (unsigned long)status,
            description.UTF8String ?: "none");
        stop(seq, "Metal command completion");
    }
    pass.colorAttachments[0].texture = nil; /* don't pin the previous drawable between callbacks */
    acquireNs += acquired - begin;
    encodeNs += committing - acquired;
    commitNs += returned - committing;
    return (unsigned)status;
}

- (void)tick:(id)sender {
    (void)sender;
    Nanoseconds now = [self elapsed];
    unsigned slot = (unsigned)(now * Hz / Second);
    if (slot >= seconds * Hz) {
        done = 1;
        /* No per-frame console or file I/O inside the measurement window. */
        Nanoseconds activeNs = 0;
        for (unsigned i = 0; i < count; ++i) {
            struct Sample s = samples[i];
            activeNs += s.complete - s.begin;
            printf("MetalPaced: seq=%u slot=%u begin_ns=%llu complete_ns=%llu status=%u\n",
                   i+1, s.slot, s.begin, s.complete, s.status);
        }
        free(samples);
        printf("MetalPacedPhases: tag=%04x commands=%u acquire_ns=%llu encode_present_ns=%llu commit_ns=%llu after_commit_ns=%llu\n",
               tag, count, acquireNs, encodeNs, commitNs, activeNs - acquireNs - encodeNs - commitNs);
        LOG("end tag=%04x elapsed_ns=%llu completed=%u skipped_slots=%u", tag, now, count, seconds * Hz - count);
        return;
    }
    if (slot >= nextSlot) {
        @autoreleasepool {
            struct Sample *s = &samples[count];
            s->begin = now;
            s->slot = slot;
            ++count;
            s->status = [self draw:count begin:now];
            s->complete = [self elapsed];
            now = s->complete;
        }
        /* First *future* deadline; no backlog or burst after a stalled drawable. */
        nextSlot = (unsigned)(now * Hz / Second) + 1;
        if (nextSlot > seconds * Hz) nextSlot = seconds * Hz;
    }
    Nanoseconds deadline = ((Nanoseconds)nextSlot * Second + Hz - 1) / Hz;
    now = [self elapsed];
    [self performSelector:@selector(tick:) withObject:nil afterDelay:deadline > now ? (deadline - now) / 1.e9 : 0];
}

- (void)startOnLayer:(CAMetalLayer *)target queue:(id<MTLCommandQueue>)q pipeline:(id<MTLRenderPipelineState>)p {
    layer = target;
    queue = q;
    pipeline = p;
    layer.drawableSize = (CGSize){width, height};
    if (!layer.framebufferOnly || layer.drawableSize.width != width || layer.drawableSize.height != height)
        stop(0, "layer configuration");
    pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!pass.colorAttachments[0]) stop(0, "render pass");
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    samples = calloc(seconds * Hz, sizeof(*samples));
    if (!samples) stop(0, "sample storage");
    tint[0] = (180 + 4 * (tag >> 12)) / 255.f;
    tint[1] = 4 * ((tag >> 6) & 63) / 255.f;
    tint[2] = 4 * (tag & 63) / 255.f;
    tint[3] = 1;
    if (mach_timebase_info(&timebase) || !timebase.numer || !timebase.denom) stop(0, "mach timebase");
    LOG("start mode=%s tag=%04x size=%ux%u seconds=%u clock=mach_absolute_time hz=60 inflight=1 framebufferOnly=1 solarium=off",
        mode, tag, width, height, seconds);
    origin = mach_absolute_time();
    [self tick:nil];
}
- (void)viewDisappeared {
    if (!done) stop(count, "view disappeared during run");
}
@end
