/* Link stubs for the fuzz harnesses (symbols production gets from other lsk files). */
#include <stddef.h>
const char *lsk_getenv(const char *name) { (void)name; return NULL; }
