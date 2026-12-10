/* SDK-free arm64 declarations for the public methods used by this fixture. */
#import "../TapLamp/UIKitAPI.h"

typedef struct { double width, height; } CGSize;
typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { NSUInteger x, y, width, height; } MTLScissorRect;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
enum { MTLPixelFormatBGRA8Unorm = 80, MTLLoadActionClear = 2, MTLStoreActionStore = 1,
       MTLPrimitiveTypeTriangle = 3, MTLCommandBufferStatusCompleted = 4,
       MTLResourceStorageModeShared = 0 };

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)text;
- (const char *)UTF8String __attribute__((objc_returns_inner_pointer));
@end
@interface NSError : NSObject
- (NSString *)localizedDescription;
@end
@interface NSObject (ProbeRuntime)
+ (Class)class;
- (void)performSelector:(SEL)selector withObject:(id)object afterDelay:(double)delay;
@end
@interface CALayer : NSObject
@end
@interface UIView (ProbeLayer)
@property(nonatomic, readonly) CALayer *layer;
@end
@interface UIViewController (ProbeAppearance)
- (void)viewDidAppear:(BOOL)animated;
- (void)viewDidDisappear:(BOOL)animated;
@end

@protocol MTLDevice, MTLTexture, MTLCommandQueue, MTLCommandBuffer, MTLRenderPipelineState, CAMetalDrawable;
@interface CAMetalLayer : CALayer
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic) NSUInteger pixelFormat;
@property(nonatomic) BOOL framebufferOnly;
@property(nonatomic) CGSize drawableSize;
- (id<CAMetalDrawable>)nextDrawable;
@end
@protocol CAMetalDrawable
@property(nonatomic, readonly) CAMetalLayer *layer;
@property(nonatomic, readonly) id<MTLTexture> texture;
@end

@protocol MTLTexture
@property(nonatomic, readonly) NSUInteger width, height, pixelFormat;
@property(nonatomic, readonly, getter=isFramebufferOnly) BOOL framebufferOnly;
@property(nonatomic, readonly) id<MTLDevice> device;
@end
@protocol MTLBuffer
@property(nonatomic, readonly) void *contents;
@end
@protocol MTLLibrary
- (id)newFunctionWithName:(NSString *)name;
@end

@interface MTLRenderPassColorAttachmentDescriptor : NSObject
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic) NSUInteger loadAction, storeAction;
@property(nonatomic) MTLClearColor clearColor;
@end
@interface MTLRenderPassColorAttachmentDescriptorArray : NSObject
- (MTLRenderPassColorAttachmentDescriptor *)objectAtIndexedSubscript:(NSUInteger)index;
@end
@interface MTLRenderPassDescriptor : NSObject
+ (instancetype)renderPassDescriptor;
@property(nonatomic, readonly) MTLRenderPassColorAttachmentDescriptorArray *colorAttachments;
@end
@interface MTLRenderPipelineColorAttachmentDescriptor : NSObject
@property(nonatomic) NSUInteger pixelFormat;
@end
@interface MTLRenderPipelineColorAttachmentDescriptorArray : NSObject
- (MTLRenderPipelineColorAttachmentDescriptor *)objectAtIndexedSubscript:(NSUInteger)index;
@end
@interface MTLRenderPipelineDescriptor : NSObject
@property(nonatomic, strong) id vertexFunction, fragmentFunction;
@property(nonatomic, readonly) MTLRenderPipelineColorAttachmentDescriptorArray *colorAttachments;
@end

@protocol MTLDevice
@property(nonatomic, readonly) NSString *name;
@property(nonatomic, readonly) unsigned long long registryID;
- (id<MTLCommandQueue>)newCommandQueue;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error;
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                             error:(NSError **)error;
@end
@protocol MTLRenderCommandEncoder
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setScissorRect:(MTLScissorRect)rect;
- (void)drawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)first vertexCount:(NSUInteger)count;
- (void)endEncoding;
@end
@protocol MTLBlitCommandEncoder
- (void)copyFromTexture:(id<MTLTexture>)texture sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buffer
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)row
 destinationBytesPerImage:(NSUInteger)image;
- (void)endEncoding;
@end
@protocol MTLCommandBuffer
@property(nonatomic, readonly) NSUInteger status;
@property(nonatomic, readonly) NSError *error;
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
- (id<MTLBlitCommandEncoder>)blitCommandEncoder;
- (void)presentDrawable:(id<CAMetalDrawable>)drawable;
- (void)commit;
- (void)waitUntilCompleted;
@end
@protocol MTLCommandQueue
@property(nonatomic, readonly) id<MTLDevice> device;
- (id<MTLCommandBuffer>)commandBuffer;
@end

extern id<MTLDevice> MTLCreateSystemDefaultDevice(void) __attribute__((ns_returns_retained));
extern const char *object_getClassName(id obj);
extern int printf(const char *, ...);
extern int fflush(void *);
extern void exit(int) __attribute__((noreturn));
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
extern void *memset(void *, int, __SIZE_TYPE__);
