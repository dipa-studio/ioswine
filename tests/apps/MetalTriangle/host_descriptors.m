/* Optional native Linux run of main.m with the GNU Objective-C runtime.
 * Supply only the value objects normally supplied by Apple's frameworks.
 * Device, textures, pipelines, commands, shaders and I/O are unchanged. */
#include <dlfcn.h>
#include <stddef.h>
#include <string.h>
#include "metaldev.h"
extern id class_createInstance(Class, size_t);
extern int metal_triangle_fixture(void);

__attribute__((objc_root_class))
@interface NSObject { Class isa; }
+ (id)new;
@end
@implementation NSObject
+ (id)new { return class_createInstance(self, 0); }
@end
@interface NSString : NSObject { const char *text; }
@end
@implementation NSString
+ (id)stringWithUTF8String:(const char *)str { NSString *s = [self new]; s->text = str; return s; }
- (const char *)UTF8String { return text; }
@end

@interface MTLTextureDescriptor : NSObject { unsigned long fmt,w,h,levels; }
@end
@implementation MTLTextureDescriptor
+ (id)texture2DDescriptorWithPixelFormat:(unsigned long)f width:(unsigned long)x height:(unsigned long)y mipmapped:(signed char)m {
    MTLTextureDescriptor *d = [self new]; d->fmt = f; d->w = x; d->h = y; d->levels = m ? 7 : 1; return d;
}
- (unsigned long)pixelFormat { return fmt; }
- (unsigned long)width { return w; }
- (unsigned long)height { return h; }
- (unsigned long)mipmapLevelCount { return levels; }
- (unsigned long)sampleCount { return 1; }
- (unsigned long)textureType { return 2; }
- (unsigned long)depth { return 1; }
- (unsigned long)arrayLength { return 1; }
- (void)setUsage:(unsigned long)usage { (void)usage; }
@end

@interface ColorAttachment : NSObject {
    id texture; unsigned long fmt,load,store; struct mtl_clear clear;
}
@end
@implementation ColorAttachment
- (id)objectAtIndexedSubscript:(unsigned long)i { return i == 0 ? self : (id)0; }
- (void)setTexture:(id)t { texture = t; }
- (id)texture { return texture; }
- (void)setPixelFormat:(unsigned long)f { fmt = f; }
- (unsigned long)pixelFormat { return fmt; }
- (_Bool)isBlendingEnabled { return 0; }
- (void)setLoadAction:(unsigned long)n { load = n; }
- (unsigned long)loadAction { return load; }
- (void)setStoreAction:(unsigned long)n { store = n; }
- (unsigned long)storeAction { return store; }
- (void)setClearColor:(struct mtl_clear)c { clear = c; }
- (struct mtl_clear)clearColor { return clear; }
@end

@interface Descriptor : NSObject { ColorAttachment *att; }
@end
@implementation Descriptor
- (id)colorAttachments { if (!att) att = [ColorAttachment new]; return att; }
@end
@interface MTLRenderPassDescriptor : Descriptor
@end
@implementation MTLRenderPassDescriptor
+ (id)renderPassDescriptor { return [self new]; }
@end
@interface MTLRenderPipelineDescriptor : Descriptor { id v,f; }
@end
@implementation MTLRenderPipelineDescriptor
- (void)setVertexFunction:(id)x { v = x; }
- (void)setFragmentFunction:(id)x { f = x; }
- (id)vertexFunction { return v; }
- (id)fragmentFunction { return f; }
- (unsigned long)sampleCount { return 1; }
@end

/* These Apple runtime operations are trivial for GNU libobjc's raw isa. */
static void *class_of(const void *obj) { return *(void *const *)obj; }
static void *construct(void *cls, void *obj) { *(void **)obj = cls; return obj; }
static void *lookup(const char *name) {
    if (!strcmp(name, "object_getClass")) return (void *)class_of;
    if (!strcmp(name, "objc_constructInstance")) return (void *)construct;
    return dlsym(RTLD_DEFAULT, name);
}
int main(int argc, char **argv) {
    if (argc != 2 || metaldev_init_objc(lookup)) return 1;
    struct mtl_device *device = metaldev_default_device();
    device->draw_socket = argv[1];
    return metal_triangle_fixture();
}
