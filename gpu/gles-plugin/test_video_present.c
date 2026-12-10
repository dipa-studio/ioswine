/* Host half of the live YUV dispatch test. The caller has uploaded and
 * independently checked two different BT.709 frames on this drawable. */
#include "gles_client.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void (*queued_change)(void *);
static void *queued_arg;

static void enqueue_change(void *arg, void (*run)(void *)) {
    assert(!queued_change); /* only one outstanding callback per drawable */
    queued_change = run;
    queued_arg = arg;
}

static void drain_change(void) {
    assert(queued_change);
    queued_change(queued_arg);
    queued_change = NULL;
    queued_arg = NULL;
}

void test_video_present(GLIContext ctx, const GLIFunctionDispatch *d, GLuint fbo, GLuint rbo,
                        IOSwineHostSurface *surface) {
    typedef void (*Gen)(GLIContext, GLsizei, GLuint *);
    typedef void (*Delete)(GLIContext, GLsizei, const GLuint *);
    typedef void (*Bind)(GLIContext, GLenum, GLuint);
    typedef void (*Storage)(GLIContext, GLenum, GLenum, GLsizei, GLsizei);
    typedef void (*Attach)(GLIContext, GLenum, GLenum, GLenum, GLuint);
    typedef void (*Draw)(GLIContext, GLenum, GLint, GLsizei);
    typedef void (*Clear)(GLIContext, GLbitfield);
    typedef GLenum (*GetError)(GLIContext);
    Gen gen_rb = (Gen)d->slots[GLI_SLOT_GEN_RENDERBUFFERS];
    Delete del_rb = (Delete)d->slots[GLI_SLOT_DELETE_RENDERBUFFERS];
    Bind bind_rb = (Bind)d->slots[GLI_SLOT_BIND_RENDERBUFFER];
    Bind bind_fb = (Bind)d->slots[GLI_SLOT_BIND_FRAMEBUFFER];
    Storage storage = (Storage)d->slots[GLI_SLOT_RENDERBUFFER_STORAGE];
    Attach attach = (Attach)d->slots[GLI_SLOT_FRAMEBUFFER_RENDERBUFFER];
    Draw draw = (Draw)d->slots[GLI_SLOT_DRAW_ARRAYS];
    Clear clear = (Clear)d->slots[GLI_SLOT_CLEAR];
    GetError error = (GetError)d->slots[GLI_SLOT_GET_ERROR];

    assert(surface->seed == 2 && surface->contents_changes == 2);
    size_t bytes = (size_t)surface->bytes_per_row * surface->height;
    uint8_t *expected = malloc(bytes);
    assert(expected);
    memcpy(expected, surface->pixels, bytes);

    /* Reuse the draw FBO for black pixels. Neither this attachment nor the
     * default FB (bound at the time of present, as in mpv) owns the video. */
    GLuint black;
    gen_rb(ctx, 1, &black);
    bind_rb(ctx, GL_RENDERBUFFER, black);
    storage(ctx, GL_RENDERBUFFER, GL_RGBA8_OES, surface->width, surface->height);
    bind_fb(ctx, GL_FRAMEBUFFER, fbo);
    attach(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, black);
    clear(ctx, GL_COLOR_BUFFER_BIT);
    bind_fb(ctx, GL_FRAMEBUFFER, 0);
    bind_rb(ctx, GL_RENDERBUFFER, rbo);
    surface->queue_update = enqueue_change;
    memset(surface->pixels, 0, bytes);
    ioswine_gles_set_trace(1);
    assert(gliPresentViewES(ctx, 0, 0) && surface->seed == 3);
    ioswine_gles_set_trace(0);
    assert(memcmp(surface->pixels, expected, bytes) == 0);
    assert(gliPresentViewES(ctx, 0, 0) && surface->seed == 4);
    assert(surface->contents_changes == 2);
    drain_change();
    assert(surface->contents_changes == 3);
    assert(gliPresentViewES(ctx, 0, 0) && surface->seed == 5 && queued_change);

    /* An undersized RBO cannot supply this drawable. No write unlock or
     * notification is allowed for the failed readback. */
    storage(ctx, GL_RENDERBUFFER, GL_RGBA8_OES, 1, 1);
    assert(!gliPresentViewES(ctx, 0, 0) && surface->seed == 5);
    assert(error(ctx) == GL_INVALID_VALUE);
    del_rb(ctx, 1, &rbo);
    assert(!gliPresentViewES(ctx, 0, 0) && surface->seed == 5);
    assert(error(ctx) == GL_INVALID_OPERATION);
    assert(memcmp(surface->pixels, expected, bytes) == 0);

    IOSwineHostSurface replacement = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = surface->width, .height = surface->height,
        .bytes_per_row = surface->bytes_per_row, .pixels = calloc(1, bytes),
    };
    assert(replacement.pixels);
    bind_rb(ctx, GL_RENDERBUFFER, 0);
    assert(gliBindViewES(ctx, &replacement, 0, GL_RGBA8_OES));
    drain_change(); /* queued for the detached surface */
    assert(!surface->published && surface->contents_changes == 3 && !replacement.contents_changes);

    /* Default drawable this time: render the same video, bind the black FBO,
     * and make sure presenting still reads the default drawable. */
    bind_fb(ctx, GL_FRAMEBUFFER, 0);
    draw(ctx, GL_TRIANGLE_STRIP, 0, 4);
    bind_fb(ctx, GL_FRAMEBUFFER, fbo);
    assert(gliPresentViewES(ctx, 0, 0));
    assert(replacement.seed == 1 && replacement.contents_changes == 1);
    assert(memcmp(replacement.pixels, expected, bytes) == 0);

    /* A peer without RBO readback can use the known attachment, even after
     * mpv restores the default framebuffer before presenting. */
    uint32_t caps = ctx->helper_caps;
    ctx->helper_caps &= ~IWG_CAP_RBO_READBACK;
    bind_rb(ctx, GL_RENDERBUFFER, black);
    assert(gliBindViewES(ctx, &replacement, 0, GL_RGBA8_OES));
    draw(ctx, GL_TRIANGLE_STRIP, 0, 4);
    bind_fb(ctx, GL_FRAMEBUFFER, 0);
    memset(replacement.pixels, 0, bytes);
    assert(gliPresentViewES(ctx, 0, 0) && replacement.seed == 2);
    assert(memcmp(replacement.pixels, expected, bytes) == 0);
    ctx->helper_caps = caps;
    assert(error(ctx) == GL_NO_ERROR);
    assert(gliBindViewES(ctx, NULL, 0, 0));
    free(replacement.pixels);
    free(expected);
}
