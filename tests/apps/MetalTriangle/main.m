/* Standalone, MRC, no UIKit/presenter. Minimal declarations for building
 * on Linux without an Apple SDK. Descriptor classes come from guest Metal. */
#include <stdint.h>
#include <stddef.h>
#include "TriangleShaders.h"
extern int printf(const char *, ...);
extern void *memset(void *, int, size_t);
typedef unsigned long U;
typedef struct { U x,y,z; } Origin;
typedef struct { U width,height,depth; } Size;
typedef struct { Origin origin; Size size; } Region;
typedef struct { double r,g,b,a; } ClearColor;
@interface NSObject
+ (id)new;
@end
@interface NSString : NSObject
+ (id)stringWithUTF8String:(const char *)text;
@end
@interface MTLTextureDescriptor : NSObject
+ (id)texture2DDescriptorWithPixelFormat:(U)format width:(U)w height:(U)h mipmapped:(signed char)mips;
- (void)setUsage:(U)usage;
@end
@interface MTLRenderPassDescriptor : NSObject
+ (id)renderPassDescriptor;
@end
@interface MTLRenderPipelineDescriptor : NSObject
@end
@protocol TriangleMetal
- (id)newCommandQueue;
- (id)newTextureWithDescriptor:(id)d;
- (id)newLibraryWithSource:(id)source options:(id)options error:(id *)error;
- (id)newFunctionWithName:(id)name;
- (id)newRenderPipelineStateWithDescriptor:(id)d error:(id *)error;
- (id)colorAttachments;
- (id)objectAtIndexedSubscript:(U)index;
- (void)setVertexFunction:(id)v;
- (void)setFragmentFunction:(id)f;
- (void)setPixelFormat:(U)format;
- (void)setTexture:(id)t;
- (void)setClearColor:(ClearColor)c;
- (void)setLoadAction:(U)x;
- (void)setStoreAction:(U)x;
- (id)commandBuffer;
- (id)renderCommandEncoderWithDescriptor:(id)d;
- (void)setRenderPipelineState:(id)p;
- (void)setVertexBytes:(const void *)p length:(U)n atIndex:(U)i;
- (void)setFragmentBytes:(const void *)p length:(U)n atIndex:(U)i;
- (void)drawPrimitives:(U)type vertexStart:(U)s vertexCount:(U)n;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
- (U)status;
- (U)ioswineFrameID;
- (void)getBytes:(void *)p bytesPerRow:(U)stride fromRegion:(Region)r mipmapLevel:(U)level;
@end
extern id MTLCreateSystemDefaultDevice(void);

static id pipeline(id device, const char *source) {
    id lib = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:0 error:0];
    id desc = [MTLRenderPipelineDescriptor new];
    id vert = [lib newFunctionWithName:[NSString stringWithUTF8String:"position"]];
    id frag = [lib newFunctionWithName:[NSString stringWithUTF8String:"color"]];
    if (!vert || !frag) return 0;
    [desc setVertexFunction:vert];
    [desc setFragmentFunction:frag];
    [[[desc colorAttachments] objectAtIndexedSubscript:0] setPixelFormat:70];
    return [device newRenderPipelineStateWithDescriptor:desc error:0];
}

int main(void) {
    id device = MTLCreateSystemDefaultDevice();
    id queue = [device newCommandQueue];
    id td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:70 width:64 height:64 mipmapped:0];
    [td setUsage:4]; /* MTLTextureUsageRenderTarget */
    id tex = [device newTextureWithDescriptor:td];
    id full = pipeline(device, TRIANGLE_SOURCE("1.0"));
    id half = pipeline(device, TRIANGLE_SOURCE("0.5"));
    if (!queue || !tex || !full || !half) { printf("MetalTriangle: setup failed\n"); return 1; }
    id pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id att = [[pass colorAttachments] objectAtIndexedSubscript:0];
    [att setTexture:tex]; [att setLoadAction:2]; [att setStoreAction:1];
    [att setClearColor:(ClearColor){0,0,0,1}];
    U previous = 0;
    for (int i = 0; i < 4; i++) {
        float x = i ? 0.5f : -0.5f;
        float pos[3][4] = {{x-.375f,-.75f,0,1},{x+.375f,-.75f,0,1},{x,.75f,0,1}};
        float tint[4] = {i < 2, i >= 2, 0, 1};
        id cb = [queue commandBuffer];
        id enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) return 2;
        [enc setRenderPipelineState:i == 3 ? half : full];
        [enc setVertexBytes:pos length:sizeof(pos) atIndex:0];
        [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
        [enc drawPrimitives:3 vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        U frame = [cb ioswineFrameID];
        uint8_t pixels[64][64][4];
        memset(pixels, 0xcd, sizeof(pixels));
        [tex getBytes:pixels bytesPerRow:256 fromRegion:(Region){{0,0,0},{64,64,1}} mipmapLevel:0];
        uint8_t *lit = pixels[32][i ? 48 : 16], *bg = pixels[32][i ? 16 : 48];
        printf("MetalTriangle: frame=%lu status=%lu left=%u,%u right=%u,%u\n", frame, [cb status],
               pixels[32][16][0], pixels[32][16][1], pixels[32][48][0], pixels[32][48][1]);
        if ([cb status] != 4 || frame != previous + 1 || lit[0] != (i < 2 ? 255 : 0) ||
            lit[1] != (i < 2 ? 0 : i == 2 ? 255 : 128) || lit[2] || lit[3] != (i == 3 ? 128 : 255) ||
            bg[0] || bg[1] || bg[2] || bg[3] != 255) return 3;
        previous = frame;
    }
    printf("MetalTriangle: PASS\n"); return 0;
}
