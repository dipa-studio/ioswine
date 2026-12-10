/* Run with the regular 23G90 loader; argv[1] is the guest executable path
 * inside the staged plugin bundle. No framework swaps or runtime mocks. */
extern int dlopen_preflight(const char *), dlclose(void *);
extern void *dlopen(const char *, int), *dlsym(void *, const char *);
extern id objc_getClass(const char *);
extern Protocol *objc_getProtocol(const char *);
extern SEL sel_registerName(const char *);
extern void *class_getInstanceMethod(Class, SEL);
extern unsigned char class_conformsToProtocol(Class, Protocol *);
@interface NSString
+ (id)stringWithUTF8String:(const char *)name;
- (id)stringByDeletingLastPathComponent;
@end
@interface NSBundle
+ (id)bundleWithPath:(NSString *)name;
- (Class)principalClass;
@end
int main(int argc, char **argv) {
    if (argc != 2 || !dlopen_preflight(argv[1]) || dlopen(argv[1], 0x115) || objc_getClass("IOSWineProbeDevice")) return 1;
    NSString *path = [NSString stringWithUTF8String:argv[1]];
    Class principal = [[NSBundle bundleWithPath:[path stringByDeletingLastPathComponent]] principalClass];
    if (!principal) return 6;
    void *handle = dlopen(argv[1], 0x115);
    if (!handle || dlopen(argv[1], 0x106) != handle) return 2;
    Class cls = objc_getClass("IOSWineProbeDevice");
    Protocol *proto = objc_getProtocol("IOSWineProbeProtocol");
    if (cls != principal || !proto || cls != dlsym(handle, "OBJC_CLASS_$_IOSWineProbeDevice") || !class_conformsToProtocol(cls, proto)) return 3;
    SEL (*selector)(void) = dlsym(handle, "probeSelector");
    if (!selector || selector() != sel_registerName("loaderProbeValue") || !class_getInstanceMethod(cls, selector())) return 4;
    int *loaded = dlsym(handle, "probeLoaded"), **rebase = dlsym(handle, "probeRebase");
    return !loaded || *loaded != 1 || !rebase || !*rebase || **rebase != 73 || dlclose(handle) ? 5 : 0;
}
