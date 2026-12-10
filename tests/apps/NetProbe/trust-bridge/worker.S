// Private equivalent of kevent.c's Linux poller clone trampoline. No guest
// pthread callbacks; the relay only enters freestanding LSK and Linux syscalls.
.text
.p2align 2
.globl _tb_clone
_tb_clone:
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x8, #220
    svc #0
    cbz x0, 1f
    ret
1:  mov x29, #0
    bl _tb_worker
    mov x0, #0
    mov x8, #93
    svc #0
