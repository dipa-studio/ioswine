/* Guest-side discovery test, linked to the IOKit and CF in the shared cache. */
#include <stdint.h>
#include <stddef.h>

typedef uint32_t io_object_t;
extern uint32_t bootstrap_port, mach_task_self_;
int IOMainPort(uint32_t bootstrap, uint32_t *port);
void *IOServiceMatching(const char *name);
int IOServiceGetMatchingServices(uint32_t port, void *matching, io_object_t *iter);
io_object_t IOIteratorNext(io_object_t iter);
int IOObjectRelease(io_object_t obj);
int IORegistryEntryGetRegistryEntryID(io_object_t entry, uint64_t *id);
const void *IORegistryEntryCreateCFProperty(io_object_t entry, const void *key,
                                            const void *allocator, uint32_t options);
const void *CFStringCreateWithCString(const void *allocator, const char *text, uint32_t encoding);
unsigned long CFGetTypeID(const void *obj), CFStringGetTypeID(void);
unsigned char CFStringGetCString(const void *str, char *buf, long size, uint32_t encoding);
void CFRelease(const void *obj);
int mach_port_deallocate(uint32_t task, uint32_t name);
int strcmp(const char *, const char *), printf(const char *, ...);

#define CHECK(expr) do { if (!(expr)) { \
    printf("iokit_metal_test:%d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

static int discover(uint32_t main_port, const char *expected, uint64_t *registry_id) {
    io_object_t iter = 0;
    void *dict = IOServiceMatching("IOAcceleratorES");
    CHECK(dict);
    /* IOKit consumes the matching dictionary even on error. */
    int rc = IOServiceGetMatchingServices(main_port, dict, &iter);
    printf("iokit_metal_test: match=0x%x iterator=0x%x\n", rc, iter);
    CHECK(rc == 0 && iter);
    io_object_t service = IOIteratorNext(iter);
    if (expected) {
        CHECK(service);
        const uint32_t utf8 = 0x08000100;
        const void *key = CFStringCreateWithCString(NULL, "MetalPluginName", utf8);
        CHECK(key);
        const void *value = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
        CFRelease(key);
        CHECK(value && CFGetTypeID(value) == CFStringGetTypeID());
        char stem[256];
        CHECK(CFStringGetCString(value, stem, sizeof(stem), utf8));
        CFRelease(value);
        CHECK(strcmp(stem, expected) == 0);
        CHECK(IORegistryEntryGetRegistryEntryID(service, registry_id) == 0 && *registry_id);
        printf("iokit_metal_test: stem=%s id=0x%llx\n", stem, (unsigned long long)*registry_id);
        CHECK(IOObjectRelease(service) == 0);
        CHECK(IOIteratorNext(iter) == 0);
    } else {
        CHECK(service == 0);
    }
    CHECK(IOObjectRelease(iter) == 0);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) { printf("usage: iokit_metal_test <expected-bundle-stem|--absent>\n"); return 2; }
    const char *expected = strcmp(argv[1], "--absent") ? argv[1] : NULL;
    uint32_t main_port = 0;
    CHECK(IOMainPort(bootstrap_port, &main_port) == 0 && main_port);
    uint64_t first = 0, second = 0;
    CHECK(discover(main_port, expected, &first) == 0);
    CHECK(discover(main_port, expected, &second) == 0 && second == first);
    CHECK(mach_port_deallocate(mach_task_self_, main_port) == 0);
    printf("iokit_metal_test: PASS (%s)\n", expected ? expected : "absent");
    return 0;
}
