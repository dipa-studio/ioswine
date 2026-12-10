/* Stand-in for the three imported libobjc data exports, read but never run
 * by the native host test. The guest acceptance executable uses real libobjc. */
void *root_class asm("_OBJC_CLASS_$_NSObject");
void *root_meta asm("_OBJC_METACLASS_$_NSObject");
void *_objc_empty_cache;
int probeCacheFunction(void) { return 1; }
