/* A test-only replacement for ca_layer_transport.o. Wrap the finished upload
 * and submit, never the CA walker or its texture conversion/cache logic. */
#define ca_layer_connect original_connect
#define ca_layer_upload original_upload
#define ca_layer_release original_release
#define ca_layer_release_many original_release_many
#define ca_layer_submit original_submit
#define ca_layer_disconnect original_disconnect
#include "ca_layer_transport.c"
#undef ca_layer_connect
#undef ca_layer_upload
#undef ca_layer_release
#undef ca_layer_release_many
#undef ca_layer_submit
#undef ca_layer_disconnect
#include "csops.h"
#include "revision.h"

const char *scroll_revision_session(const char *path);
const char *scroll_revision_grant(void);
void scroll_revision_receipt(uint32_t, uint64_t);

static scroll_binding images[512]; /* same limit as ca_texture_cache; session-local */
static size_t used;
static int exhausted;
static uint32_t last_serial;
static char scoped_tag[16];

int ca_layer_connect(const char *path) {
    if (!original_connect(path))
        return 0;
    scoped_tag[0] = 0;
    const char *run = scroll_revision_session(path);
    if (run) {
        __builtin_memcpy(scoped_tag, run, sizeof(scoped_tag));
        size_t received;
        /* Authenticate the test session's *app* before the peer ever hashes
         * an upload. The later, one-shot gesture grant is separate. */
        if (!request(IW_SCROLL_SESSION, scoped_tag, sizeof(scoped_tag), NULL, 0, NULL, 0, &received) || received)
            return 0;
    }
    return 1;
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *p, uint32_t *handle) {
    if (!original_upload(w, h, p, handle))
        return 0;
    if (scoped_tag[0] && !exhausted) {
        if (used == 512)
            exhausted = 1;
        else {
            images[used].id = *handle;
            scroll_image_id(p, (size_t)w * h * 4, w, h, cs_sha256, &images[used++].image);
        }
    }
    return 1;
}

static void forget_texture(uint32_t handle) {
    for (size_t i = 0; i < used; ++i)
        if (images[i].id == handle) {
            images[i] = images[--used];
            break;
        }
}

int ca_layer_release(uint32_t handle) {
    if (!original_release(handle))
        return 0;
    forget_texture(handle);
    return 1;
}

int ca_layer_release_many(const uint32_t *handles, size_t n) {
    if (!original_release_many(handles, n))
        return 0;
    for (size_t i = 0; i < n; ++i)
        forget_texture(handles[i]);
    return 1;
}

void ca_layer_disconnect(void) {
    original_disconnect();
    used = 0;
    exhausted = 0;
    last_serial = 0;
    scoped_tag[0] = 0;
}

int ca_layer_submit(const void *scene, size_t bytes, void *out, size_t out_bytes) {
    const IWLayerScene *s = scene;
    const char *run = !out_bytes && used && !exhausted ? scroll_revision_grant() : NULL;
    if (!run || bytes < sizeof(*s) || s->frame <= last_serial)
        return original_submit(scene, bytes, out, out_bytes);
    uint64_t content = scroll_rows_id(scene, bytes, images, used, (const uint8_t *)run, cs_sha256);
    if (!content)
        return original_submit(scene, bytes, out, out_bytes);
    /* Test-only IW_SCROLL_TAGGED_SCENE is op20 with the scoping run tag prefixed.
     * Never send a content hash here: the peer must compute its own from its uploads. */
    size_t received;
    last_serial = s->frame;
    if (!request(IW_SCROLL_TAGGED_SCENE, run, 16, scene, bytes, NULL, 0, &received) || received)
        return 0;
    if (scroll_revision_grant())
        scroll_revision_receipt(s->frame, content);
    return 1;
}
