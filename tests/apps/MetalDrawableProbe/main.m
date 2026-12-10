#if __has_include(<Metal/Metal.h>)
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#import "ProbeAPI.h"
#endif
#include "../MetalTriangle/TriangleShaders.h"
#import "paced/PacedRun.h"

#define LOG(fmt, ...) do { printf("MetalDrawableProbe: " fmt "\n", ##__VA_ARGS__); fflush(0); } while (0)
enum { Side = 64, RowBytes = Side * 4, ImageBytes = Side * RowBytes };
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static BOOL paced;

static void fail(int code, const char *stage, const char *detail) __attribute__((noreturn));
static void fail(int code, const char *stage, const char *detail) {
    LOG("STOP stage=%s reason=%s exit=%d", stage, detail, code);
    exit(code);
}

static void failError(int code, const char *stage, NSError *error) {
    __attribute__((objc_precise_lifetime)) NSString *description = error.localizedDescription;
    fail(code, stage, description.UTF8String ?: "no error description");
}

static id<MTLRenderPipelineState> makePipeline(void) {
    const char *stage = paced ? "paced" : "frame=2";
    LOG("%s shader-library begin", stage);
    NSError *error = nil;
    NSString *source = [NSString stringWithUTF8String:TRIANGLE_SOURCE("1.0")];
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library) failError(23, "shader-library", error);
    MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [library newFunctionWithName:@"position"];
    pipeline.fragmentFunction = [library newFunctionWithName:@"color"];
    if (!pipeline.vertexFunction || !pipeline.fragmentFunction) fail(23, "shader-function", "nil");
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    LOG("%s pipeline begin", stage);
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    if (!state) failError(23, "pipeline", error);
    return state;
}

/* The buffer is solely a witness. It is never copied back into a texture, layer or window. */
static void checkPixels(unsigned frame, const unsigned char *bytes) {
    for (unsigned y = 0; y < Side; y++) {
        for (unsigned x = 0; x < Side; x++) {
            BOOL yellow = frame == 2 && x >= 32 && x < 56 && y >= 16 && y < 48;
            unsigned blue = yellow ? 0 : 255;
            unsigned green = frame == 1 || yellow ? 255 : 0;
            unsigned red = frame == 1 ? 0 : 255;
            const unsigned char *pixel = bytes + y * RowBytes + x * 4;
            if (pixel[0] != blue || pixel[1] != green || pixel[2] != red || pixel[3] != 255) {
                LOG("frame=%u x=%u y=%u BGRA=%u,%u,%u,%u expected=%u,%u,%u,255",
                    frame, x, y, pixel[0], pixel[1], pixel[2], pixel[3], blue, green, red);
                fail(28, "drawable-pixels", "mismatch");
            }
        }
    }
    LOG("frame=%u drawable-pixels=4096/4096", frame);
}

static void drawFrame(CAMetalLayer *layer, unsigned frame) {
    id<MTLRenderPipelineState> state = frame == 2 ? makePipeline() : nil;
    layer.drawableSize = (CGSize){Side, Side};
    LOG("frame=%u nextDrawable begin", frame);
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) fail(21, "nextDrawable", "nil");
    id<MTLTexture> texture = drawable.texture;
    if (!texture || drawable.layer != layer || texture.device != device ||
        texture.pixelFormat != MTLPixelFormatBGRA8Unorm || texture.width != Side || texture.height != Side)
        fail(22, "drawable-texture", "missing or wrong layer/device/format/size");
    LOG("frame=%u drawable=ok format=BGRA8Unorm size=64x64", frame);

    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (!command) fail(24, "command-buffer", "nil");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassColorAttachmentDescriptor *color = pass.colorAttachments[0];
    if (!color) fail(24, "render-attachment", "nil");
    color.texture = texture;
    color.loadAction = MTLLoadActionClear;
    color.storeAction = MTLStoreActionStore;
    color.clearColor = frame == 1 ? (MTLClearColor){0, 1, 1, 1} : (MTLClearColor){1, 0, 1, 1};
    id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
    if (!render) fail(24, "render-encoder", "nil");
    if (frame == 2) {
        const float vertices[3][4] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
        const float yellow[4] = {1, 1, 0, 1};
        [render setRenderPipelineState:state];
        [render setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
        [render setFragmentBytes:yellow length:sizeof(yellow) atIndex:0];
        [render setScissorRect:(MTLScissorRect){32, 16, 24, 32}];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [render endEncoding];

    LOG("frame=%u readback-encode begin", frame);
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> witness =
        [device newBufferWithLength:ImageBytes options:MTLResourceStorageModeShared];
    void *bytes = witness.contents;
    id<MTLBlitCommandEncoder> blit = bytes ? [command blitCommandEncoder] : nil;
    if (blit) {
        memset(bytes, 0xcd, ImageBytes);
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:(MTLOrigin){0, 0, 0}
                   sourceSize:(MTLSize){Side, Side, 1} toBuffer:witness destinationOffset:0
        destinationBytesPerRow:RowBytes destinationBytesPerImage:0]; /* one 2D image */
        [blit endEncoding];
    }

    LOG("frame=%u presentDrawable begin", frame);
    [command presentDrawable:drawable];
    LOG("frame=%u commit begin", frame);
    [command commit];
    LOG("frame=%u waitUntilCompleted begin", frame);
    [command waitUntilCompleted];
    LOG("frame=%u command-status=%lu", frame, (unsigned long)command.status);
    if (command.status != MTLCommandBufferStatusCompleted || command.error)
        failError(26, "completion", command.error);
    if (!blit) fail(27, "drawable-readback", "no shared buffer, mapping or blit encoder");
    checkPixels(frame, bytes);
}

@interface DrawableView : UIView
@end
@implementation DrawableView
+ (Class)layerClass { return [CAMetalLayer class]; }
@end

@interface DrawableController : UIViewController {
    BOOL started;
    PacedRun *run;
}
@end
@implementation DrawableController
- (void)loadView {
    LOG("layer begin");
    self.view = [DrawableView new];
    CAMetalLayer *layer = (CAMetalLayer *)self.view.layer;
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = paced; /* only the original two-frame probe allows a diagnostic blit */
    if (layer.device != device) fail(20, "layer-device", "did not keep factory device");
    LOG("layer=ok class=%s", object_getClassName(layer));
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (started) return;
    started = 1;
    if (paced) {
        run = [PacedRun new];
        [run startOnLayer:(CAMetalLayer *)self.view.layer queue:queue pipeline:makePipeline()];
        return;
    }
    drawFrame((CAMetalLayer *)self.view.layer, 1);
    /* Let the first frame reach the display and be captured before changing it. */
    [self performSelector:@selector(secondFrame:) withObject:nil afterDelay:10.0];
}
- (void)secondFrame:(id)sender {
    (void)sender;
    drawFrame((CAMetalLayer *)self.view.layer, 2);
    LOG("guest-drawable-readback=ok display=unverified");
}
- (void)viewDidDisappear:(BOOL)animated {
    [super viewDidDisappear:animated];
    [run viewDisappeared];
}
@end

@interface DrawableAppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation DrawableAppDelegate
@end
@interface DrawableSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation DrawableSceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    (void)session;
    (void)options;
    LOG("scene connected");
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [DrawableController new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        paced = [PacedRun requested];
        const char *snapshot = getenv("IOSWINE_SNAPSHOT");
        const char *carender = getenv("IOSWINE_CARENDER");
        if ((snapshot && strcmp(snapshot, "0")) || (carender && strcmp(carender, "0")))
            fail(2, "configuration", "set IOSWINE_SNAPSHOT=0 and IOSWINE_CARENDER=0");
        LOG("snapshot=%s carender=%s", snapshot ?: "unset", carender ?: "unset");
        LOG("factory=MTLCreateSystemDefaultDevice begin");
        device = MTLCreateSystemDefaultDevice();
        if (!device) fail(10, "factory", "nil device; queue/drawable/completion/pixels not reached");
        LOG("factory=device class=%s", object_getClassName(device));
        __attribute__((objc_precise_lifetime)) NSString *deviceName = device.name;
        const char *name = deviceName.UTF8String;
        if (!name || !*name) fail(11, "device-name", "empty");
        LOG("device-name=%s registryID=0x%llx", name, (unsigned long long)device.registryID);
        LOG("queue begin");
        queue = [device newCommandQueue];
        if (!queue || queue.device != device) fail(12, "queue", "nil or different device");
        LOG("queue=ok class=%s", object_getClassName(queue));
        return UIApplicationMain(argc, argv, nil, @"DrawableAppDelegate");
    }
}
