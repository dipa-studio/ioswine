/* Real IPC tables: failed starts recycle the name and kobject. */
#include <assert.h>
#include <stdio.h>
#include "ipc.c"

static unsigned hooks;
static void count_hook(mach_port_name_t name, uint32_t size) {
    (void)name; (void)size;
    hooks++;
}

int main(void) {
    ipc_init();
    ipc_set_enqueue_hook(count_hook);
    ipc_lock();
    ipc_enqueue_hook_deferred(0x103, 24);
    ipc_unlock_raw();
    struct ipc_port *slot = NULL;
    for (int i = 0; i < MAX_PORTS + 1; i++) {
        uint32_t port = ipc_port_allocate_thread();
        assert(port && port != LSK_MAIN_THREAD_PORT);
        struct ipc_port *p = ipc_port_from_name(port);
        assert(p && p->kobject_kind == PORT_KOBJECT_THREAD);
        if (slot) assert(p == slot);
        slot = p;
        ipc_thread_port_rollback(port);
        assert(!p->in_use && !ipc_port_from_name(port));
    }
    ipc_thread_port_rollback(LSK_MAIN_THREAD_PORT);
    assert(g_ports[3].in_use && ipc_port_from_name(LSK_MAIN_THREAD_PORT) == &g_ports[3]);
    assert(hooks == 0 && g_pending_hook_count == 1);
    for (int i = 0; i < MAX_PORTS; i++) {
        uint32_t port = ipc_port_allocate_thread();
        if (port == LSK_MAIN_THREAD_PORT) break;
        assert(i + 1 < MAX_PORTS);
    }
    uint32_t fallback = ipc_port_allocate_thread();
    assert(fallback == LSK_MAIN_THREAD_PORT);
    ipc_thread_port_rollback(fallback);
    assert(g_entries[3].urefs == 0xffff && g_entries[3].port == &g_ports[3]);
    for (int i = 4; i < MAX_ENTRIES; i++) {
        if (g_entries[i].in_use)
            ipc_thread_port_rollback(((uint32_t)i << 8) | g_entries[i].generation);
    }
    assert(hooks == 0 && g_pending_hook_count == 1);
    ipc_lock();
    ipc_unlock();
    assert(hooks == 1);

    uint32_t port = ipc_port_allocate_thread(), alias = 0x70003;
    assert(ipc_port_insert_right(0x103, LSK_MAIN_THREAD_PORT, port, MACH_MSG_TYPE_COPY_SEND) == KERN_NAME_EXISTS);
    assert(ipc_port_insert_right(0x103, alias, port, MACH_MSG_TYPE_COPY_SEND) == KERN_SUCCESS);
    ipc_thread_port_rollback(port); /* a copied right is no longer unpublished */
    assert(ipc_port_from_name(port) && ipc_port_from_name(alias) == ipc_port_from_name(port));
    puts("thread port rollback: recycled both slots; main, aliases and deferred hooks preserved");
    return 0;
}
