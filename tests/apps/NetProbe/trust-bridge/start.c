#include "bridge.h"
#include "linux.h"
extern long tb_clone(unsigned long flags, void *sp);
int tb_start_worker(void) {
    enum { STACK = 256 * 1024 };
    void *p=sys_mmap(0,STACK,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if ((uintptr_t)p>=(uintptr_t)-4095) return 0;
    if (tb_clone(0x50f00,(uint8_t *)p+STACK)>0) return 1;
    sys_munmap(p,STACK);
    return 0;
}
