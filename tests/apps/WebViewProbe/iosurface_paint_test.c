/* Two-process WebKit IOSurface paint pipeline test: verifies cross-process
 * shared status page (live seed invalidation for ca_layer_capture, cross-process
 * IOSurfaceIsInUse category_counts, 23G90 selector 20 SetPurgeable, 23G90
 * selector 27 SetBulkAttachments) and WebKit pixel format BPE defaults. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "iosurface.h"

enum {
    HELLO = 1000,
    PONG,
    CHECK_IN_USE,
    REPAINT,
    QUIT,
    COMMIT_LAYER_TREE = 1815,
    TILE = 512,
    ROWBYTES = TILE * 4,
    SEL_SET_PURGEABLE = 20,
    SEL_SET_BULK_ATTACHMENTS = 27
};

typedef union {
    mach_msg_header_t h;
    uint8_t bytes[4096];
    uint32_t words[1024];
} message;

static mach_port_t task, surface_conn;

static message header(unsigned id, mach_port_t dest, unsigned disp, mach_port_t reply, unsigned rdisp) {
    return (message){.h = {
        .msgh_bits = MACH_MSGH_BITS(disp, rdisp),
        .msgh_size = sizeof(mach_msg_header_t),
        .msgh_remote_port = dest,
        .msgh_local_port = reply,
        .msgh_id = id,
    }};
}

static void add_port(message *m, mach_port_t name, unsigned disp) {
    mach_msg_port_descriptor_t d = {
        .name = name,
        .disposition = disp,
        .type = MACH_MSG_PORT_DESCRIPTOR,
    };
    if (!(m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
        m->h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
        m->h.msgh_size += 4;
    }
    ++m->words[6];
    memcpy(m->bytes + m->h.msgh_size, &d, sizeof(d));
    m->h.msgh_size += sizeof(d);
}

static void send_message(message *m) {
    assert(!ipc_msg(m, MACH_SEND_MSG, m->h.msgh_size, 0, 0, 0, 0, NULL, 0));
}

static message receive(mach_port_t dest, unsigned expected, pid_t peer_pid) {
    message m = {0};
    assert(!ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(m), dest, 5000, 0, NULL, 0));
    assert(m.h.msgh_id == expected);
    unsigned t = ((m.h.msgh_size + 3) & ~3u) / 4;
    assert(m.words[t + 1] == 52 && m.words[t + 10] == (unsigned)peer_pid);
    return m;
}

static mach_port_t new_receive(void) {
    mach_port_t p;
    assert(!ipc_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &p));
    return p;
}

static mach_port_t body_port(const message *m, unsigned index) {
    mach_msg_port_descriptor_t d;
    assert((m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX) && m->words[6] > index);
    memcpy(&d, m->bytes + 28 + index * sizeof(d), sizeof(d));
    assert(d.type == MACH_MSG_PORT_DESCRIPTOR && d.disposition == MACH_MSG_TYPE_PORT_SEND && d.name);
    return d.name;
}

static uint64_t get64(const void *p) { uint64_t n; memcpy(&n, p, 8); return n; }
static uint32_t get32(const void *p) { uint32_t n; memcpy(&n, p, 4); return n; }
static void put64(void *p, uint64_t n) { memcpy(p, &n, 8); }
static void put32(void *p, uint32_t n) { memcpy(p, &n, 4); }

static void open_surface_root(void) {
    assert(!iosurface_init());
    message m = header(2862, iosurface_root_port(), MACH_MSG_TYPE_COPY_SEND, new_receive(), MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    m.words[6] = 2;
    m.words[7] = task;
    m.bytes[38] = MACH_MSG_TYPE_COPY_SEND;
    m.bytes[51] = MACH_MSG_OOL_DESCRIPTOR;
    m.bytes[60] = m.bytes[72] = 1;
    assert(!ipc_msg(&m, MACH_SEND_MSG | MACH_RCV_MSG, 80, sizeof(m), m.h.msgh_local_port, 0, 0, NULL, 0));
    assert(!m.words[12]);
    surface_conn = body_port(&m, 0);
}

static void surface_call(iokit_method_call *c) {
    ipc_lock();
    iosurface_connect_method(surface_conn, c);
    ipc_unlock();
    assert(!c->retcode);
}

static const uint8_t AMBER[4] = {0x0b, 0x9e, 0xf5, 0xff}; /* #F59E0B BGRA */
static const uint8_t GREEN[4] = {0x5e, 0xc5, 0x22, 0xff}; /* #22C55E BGRA */

static void fill(uint8_t *base, const uint8_t px[4]) {
    for (unsigned y = 0; y < TILE; ++y)
        for (unsigned x = 0; x < TILE; ++x)
            memcpy(base + y * ROWBYTES + x * 4, px, 4);
}

static void expect_pixels(const uint8_t *base, const uint8_t px[4]) {
    for (unsigned y = 0; y < TILE; ++y)
        for (unsigned x = 0; x < TILE; ++x)
            assert(!memcmp(base + y * ROWBYTES + x * 4, px, 4));
}

static unsigned create_tile(uint8_t **pixels, uint8_t **shared_status) {
    static const char xml[] =
        "<dict><key>Width</key><integer>512</integer><key>Height</key><integer>512</integer>"
        "<key>PixelFormat</key><integer>1111970369</integer><key>BytesPerElement</key><integer>4</integer>"
        "<key>BytesPerRow</key><integer>2048</integer></dict>";
    uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call c = {
        .selector = IOSURFACE_SEL_CREATE,
        .scalar_in_cnt = 1,
        .struct_in = (const void *)xml,
        .struct_in_len = sizeof(xml) - 1,
        .struct_out = result,
        .struct_out_cap = sizeof(result),
    };
    surface_call(&c);
    assert(get64(result + 0x20) == (uint64_t)TILE * ROWBYTES);
    assert(get64(result + 0x50) == (uint64_t)TILE * ROWBYTES);
    *pixels = (uint8_t *)(uintptr_t)get64(result + 0x00);
    *shared_status = (uint8_t *)(uintptr_t)get64(result + 0x08);
    return get32(result + 0x18);
}

static uint32_t lock_surface(unsigned id, int unlock, uint32_t options) {
    uint32_t seed = 0xdeadbeefu;
    ipc_lock();
    assert(!iosurface_trap_locked(unlock ? IOSURFACE_TRAP_UNLOCK : IOSURFACE_TRAP_LOCK, id, options, &seed));
    ipc_unlock();
    return seed;
}

static uint32_t set_purgeable(unsigned id, uint32_t new_state) {
    iokit_method_call c = {
        .selector = SEL_SET_PURGEABLE,
        .scalar_in = {id, new_state},
        .scalar_in_cnt = 2,
        .scalar_out_cap = 1,
    };
    surface_call(&c);
    assert(c.scalar_out_cnt == 1);
    return (uint32_t)c.scalar_out[0];
}

static void set_bulk_attachments(unsigned id) {
    uint8_t in[0xa0];
    memset(in, 0, sizeof(in));
    /* Bit 0: offset 0x00..0x1f (32 bytes, e.g. color space tag) */
    memcpy(in + 0x00, "sRGB-WebKit-Tile-ColorSpace-23G9", 32);
    /* Bit 3: offset 0x38 (1 byte) */
    in[0x38] = 0x5a;
    /* Bit 21: offset 0x82..0x83 (2 bytes) */
    in[0x82] = 0x34;
    in[0x83] = 0x12;
    /* Unmasked byte at offset 0x39 (bit 4 NOT set): must NOT overwrite */
    in[0x39] = 0xff;
    put64(in + 0x88, 0x84);
    put64(in + 0x90, (1ULL << 0) | (1ULL << 3) | (1ULL << 21));
    put32(in + 0x98, id);
    iokit_method_call c = {
        .selector = SEL_SET_BULK_ATTACHMENTS,
        .struct_in = in,
        .struct_in_len = sizeof(in),
    };
    surface_call(&c);
}

static mach_port_t surface_port(unsigned id) {
    iokit_method_call c = {
        .selector = IOSURFACE_SEL_CREATE_PORT,
        .scalar_in = {id},
        .scalar_in_cnt = 1,
        .scalar_out_cap = 1,
    };
    surface_call(&c);
    return (mach_port_t)c.scalar_out[0];
}

static void check_format_defaults(void) {
    static const struct { uint32_t fmt; uint16_t bpe; } cases[] = {
        {0x52474241u, 4}, /* 'RGBA' */
        {0x42475258u, 4}, /* 'BGRX' */
        {0x77333072u, 4}, /* 'w30r' */
        {0x52476841u, 8}, /* 'RGhA' */
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        char xml[256];
        int n = snprintf(xml, sizeof(xml),
            "<dict><key>Width</key><integer>32</integer><key>Height</key><integer>16</integer>"
            "<key>PixelFormat</key><integer>%u</integer></dict>", cases[i].fmt);
        assert(n > 0 && (size_t)n < sizeof(xml));
        uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
        iokit_method_call c = {
            .selector = IOSURFACE_SEL_CREATE,
            .scalar_in_cnt = 1,
            .struct_in = (const uint8_t *)xml,
            .struct_in_len = (uint32_t)n,
            .struct_out = result,
            .struct_out_cap = sizeof(result),
        };
        surface_call(&c);
        uint16_t got_bpe = (uint16_t)(result[0x60] | ((uint16_t)result[0x61] << 8));
        assert(got_bpe == cases[i].bpe);
        uint32_t sid = get32(result + 0x18);
        ipc_lock();
        assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, sid, 0, NULL));
        ipc_unlock();
    }
}

static void child(int fd) {
    task = ipc_task_self();
    mach_port_t bootstrap, service = new_receive();
    assert(!ipc_relay_child(fd, &bootstrap));
    pid_t parent = getppid();

    message m = receive(bootstrap, HELLO, parent);
    mach_port_t ui = body_port(&m, 0);
    m = header(PONG, m.h.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&m, service, MACH_MSG_TYPE_MAKE_SEND);
    send_message(&m);

    open_surface_root();
    check_format_defaults();

    uint8_t *pixels = NULL, *shared = NULL;
    unsigned tile_id = create_tile(&pixels, &shared);

    /* Initial state: NonVolatile (0). Toggle Volatile -> KeepCurrent -> NonVolatile. */
    assert(set_purgeable(tile_id, 1) == 0);
    assert(set_purgeable(tile_id, 3) == 1);
    assert(set_purgeable(tile_id, 0) == 1);

    /* Attach color space / EDR bulk metadata into shared status + 0x34. */
    set_bulk_attachments(tile_id);

    /* Paint amber under writable lock/unlock: seed 0 -> 1. */
    assert(lock_surface(tile_id, 0, 0) == 0);
    fill(pixels, AMBER);
    assert(lock_surface(tile_id, 1, 0) == 1);
    assert(__atomic_load_n((uint32_t *)(shared + 0x0c), __ATOMIC_ACQUIRE) == 1);

    m = header(COMMIT_LAYER_TREE, ui, MACH_MSG_TYPE_COPY_SEND, 0, 0);
    add_port(&m, surface_port(tile_id), MACH_MSG_TYPE_MOVE_SEND);
    send_message(&m);

    /* Verify child observes UIProcess's cross-process IOSurfaceIsInUse increment. */
    m = receive(service, CHECK_IN_USE, parent);
    assert(__atomic_load_n((uint64_t *)(shared + 0x18), __ATOMIC_ACQUIRE) == 1ULL);
    mach_port_t ack = m.h.msgh_remote_port;
    m = header(CHECK_IN_USE, ack, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    send_message(&m);

    /* Repaint the SAME tile in place to green: seed 1 -> 2. */
    m = receive(service, REPAINT, parent);
    assert(lock_surface(tile_id, 0, 0) == 1);
    fill(pixels, GREEN);
    assert(lock_surface(tile_id, 1, 0) == 2);
    ack = m.h.msgh_remote_port;
    m = header(REPAINT, ack, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    send_message(&m);

    (void)receive(service, QUIT, parent);
    /* Parent decremented use count back to 0 before QUIT. */
    assert(__atomic_load_n((uint64_t *)(shared + 0x18), __ATOMIC_ACQUIRE) == 0ULL);

    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, tile_id, 0, NULL));
    assert(!iosurface_surface_count());
    ipc_unlock();
}

int main(void) {
    alarm(20);
    int fd[2];
    assert(!ipc_relay_pair(fd));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(fd[0]);
        child(fd[1]);
        _exit(0);
    }
    close(fd[1]);

    task = ipc_task_self();
    mach_port_t bootstrap, ui = new_receive(), reply = new_receive();
    assert(!ipc_relay_parent(fd[0], &bootstrap));

    message m = header(HELLO, bootstrap, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    add_port(&m, ui, MACH_MSG_TYPE_MAKE_SEND);
    send_message(&m);
    m = receive(reply, PONG, pid);
    mach_port_t service = body_port(&m, 0);

    open_surface_root();
    m = receive(ui, COMMIT_LAYER_TREE, pid);
    assert(m.words[6] == 1);

    uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call lookup = {
        .selector = IOSURFACE_SEL_LOOKUP_FROM_PORT,
        .scalar_in = {body_port(&m, 0)},
        .scalar_in_cnt = 1,
        .struct_out = result,
        .struct_out_cap = sizeof(result),
    };
    surface_call(&lookup);
    uint8_t *pixels = (uint8_t *)(uintptr_t)get64(result + 0x00);
    uint8_t *shared = (uint8_t *)(uintptr_t)get64(result + 0x08);
    unsigned tile_id = get32(result + 0x18);
    assert(get64(result + 0x20) == (uint64_t)TILE * ROWBYTES);
    assert(get64(result + 0x50) == (uint64_t)TILE * ROWBYTES);
    assert(get32(result + 0x68) == 1); /* initial lookup seed matches child's paint */
    ipc_msg_destroy(&m); /* looked-up client ref keeps the surface alive */

    /* Verify ca_layer_capture's read-only IOSurfaceLock sees seed == 1. */
    uint32_t seed1 = lock_surface(tile_id, 0, IOSURFACE_LOCK_READONLY);
    assert(seed1 == 1);
    expect_pixels(pixels, AMBER);
    assert(lock_surface(tile_id, 1, IOSURFACE_LOCK_READONLY) == 1);

    /* Verify bulk attachments propagated across processes at shared + 0x34. */
    const uint8_t *bulk = shared + 0x34;
    assert(!memcmp(bulk + 0x00, "sRGB-WebKit-Tile-ColorSpace-23G9", 32));
    assert(bulk[0x38] == 0x5a);
    assert(bulk[0x39] == 0x00); /* unmasked bit 4 untouched */
    assert(bulk[0x82] == 0x34 && bulk[0x83] == 0x12);

    /* Verify purgeable state query (KeepCurrent = 3) works cross-process. */
    assert(set_purgeable(tile_id, 3) == 0);

    /* Increment category 0 use count and verify child sees IOSurfaceIsInUse == true. */
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_INCREMENT_USE_COUNT_FOR_CATEGORY, tile_id, 0, NULL));
    ipc_unlock();
    m = header(CHECK_IN_USE, service, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    (void)receive(reply, CHECK_IN_USE, pid);

    /* Ask child to repaint in place: UIProcess must observe seed == 2 (cache invalidation!). */
    m = header(REPAINT, service, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    (void)receive(reply, REPAINT, pid);

    uint32_t seed2 = lock_surface(tile_id, 0, IOSURFACE_LOCK_READONLY);
    assert(seed2 == 2 && seed2 != seed1);
    expect_pixels(pixels, GREEN);
    assert(lock_surface(tile_id, 1, IOSURFACE_LOCK_READONLY) == 2);

    /* Decrement use count and clean up. */
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_DECREMENT_USE_COUNT_FOR_CATEGORY, tile_id, 0, NULL));
    ipc_unlock();

    m = header(QUIT, service, MACH_MSG_TYPE_COPY_SEND, 0, 0);
    send_message(&m);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && !WEXITSTATUS(st));

    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, tile_id, 0, NULL));
    assert(!iosurface_surface_count());
    ipc_unlock();

    puts("iosurface_paint_test: PASS (cross-process seed 1->2, isInUse, SetPurgeable, SetBulkAttachments, format BPE)");
    return 0;
}
