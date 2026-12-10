/* Typed Foundation/UIKit doubles and real, private Linux staging directories.
 * Run from the worktree root. */
#define _GNU_SOURCE
#include "photos_bridge.h"
#include "tcc_hooks.h"
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned checks;
/* Shared prompt stand-ins (override photos_bridge.c's weak references). */
static int prompt_on, prompt_stored = TCC_CHOICE_UNKNOWN, prompt_calls, prompt_kind;
static tcc_prompt_done_fn prompt_done;
static void *prompt_ctx;
int tcc_prompt_dialogs_enabled(void) { return prompt_on; }
int tcc_prompt_stored_choice(int kind) { (void)kind; return prompt_stored; }
int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx) {
    prompt_calls++;
    prompt_kind = kind;
    prompt_done = done;
    prompt_ctx = ctx;
    return 0;
}
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        ++checks;                                                                                            \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)
static const uint8_t png[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 1, 2, 3};
static const uint8_t jpg[] = {255, 216, 255, 224, 1, 2, 3};
static const uint8_t mp4[] = {0,   0,   0, 20, 'f', 't', 'y', 'p', 'i', 's',
                              'o', 'm', 0, 0,  0,   0,   'm', 'p', '4', '2'};
static const photo_item image = {.size = sizeof(png), .format = PHOTO_PNG, .leaf = "Blue.png"};
static const photo_item jpeg = {.size = sizeof(jpg), .format = PHOTO_JPEG, .leaf = "Photo.jpg"};
static const photo_item movie = {.size = sizeof(mp4), .format = PHOTO_MP4, .leaf = "Road.MP4"};
static uint8_t wire[PHOTO_MAX_WIRE];

static void codec(void) {
    photo_message out,
        m = {.id = 0x100000002, .type = ISWS_MSG_PHOTO_PICK_OPEN, .filter = PHOTO_BOTH, .limit = 3};
    size_t n = photos_encode(&m, wire, sizeof(wire));
    const uint8_t golden[] = {2, 0, 0, 0, 1, 0, 0, 0, 1, 0, 3, 3, 0, 0, 0, 0};
    CHECK(n == sizeof(golden) && !memcmp(wire, golden, n));
    CHECK(photos_decode(m.type, wire, n, &out) && out.id == m.id && out.limit == 3);
    CHECK(!photos_encode(&m, wire, n - 1));
    m.filter = 4;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m = (photo_message){.type = ISWS_MSG_PHOTO_PICK_RESULT, .id = 1, .count = 2, .items = {image, movie}};
    n = photos_encode(&m, wire, sizeof(wire));
    CHECK(n == 44);
    for (size_t i = 0; i < n; ++i) {
        out.id = 313;
        CHECK(!photos_decode(m.type, wire, i, &out) && out.id == 313);
    }
    CHECK(!photos_decode(m.type, wire, n + 1, &out));
    CHECK(photos_decode(m.type, wire, n, &out));
    CHECK(out.count == 2 && !strcmp(out.items[1].leaf, "Road.MP4") && out.items[1].size == sizeof(mp4));
    wire[22] = 0;
    CHECK(!photos_decode(m.type, wire, n, &out));
    m.status = PHOTO_CANCEL;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.count = 0;
    CHECK(photos_encode(&m, wire, sizeof(wire)) == 16);
    m.status = PHOTO_OK;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.count = 2;
    m.items[1] = image;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.items[1] = movie;
    m.items[1].size = PHOTO_MAX_BYTES;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.count = 1;
    const char *bad[] = {"",         "../Blue.png",    ".a.png", "foo\\a.png", "foo:a.png",
                         "x\ny.png", "folder/pic.png", "a.jpg",  "a.png.exe"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        strcpy(m.items[0].leaf, bad[i]);
        CHECK(!photos_encode(&m, wire, sizeof(wire)));
    }
    memset(m.items[0].leaf, 'a', sizeof(m.items[0].leaf));
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.items[0] = image;
    m.items[0].format = 71;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    CHECK(photos_format_for_mime("image/jpeg") == PHOTO_JPEG &&
          photos_format_for_mime("video/mp4") == PHOTO_MP4);
    CHECK(!photos_format_for_mime("image/*") && !photos_format_for_mime("image/jpg") &&
          !photos_format_for_mime(NULL));
    m = (photo_message){.type = ISWS_MSG_MEDIA_SAVE, .id = 2, .count = 1, .items = {image}, .bytes = png};
    m.bytes_len = 2;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.bytes_len = sizeof(png);
    n = photos_encode(&m, wire, sizeof(wire));
    CHECK(n && photos_decode(m.type, wire, n, &out));
    CHECK(out.bytes == wire + n - sizeof(png) && !memcmp(out.bytes, png, sizeof(png)));
    wire[n - sizeof(png)] = 'X';
    CHECK(!photos_decode(m.type, wire, n, &out));
    m.items[0].size = PHOTO_INLINE_MAX + 1;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.items[0] = movie;
    uint8_t heif[sizeof(mp4)];
    memcpy(heif, mp4, sizeof(mp4));
    memcpy(heif + 8, "heic", 4);
    m.bytes = heif;
    m.bytes_len = sizeof(heif);
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
    m.bytes = mp4;
    CHECK(photos_encode(&m, wire, sizeof(wire)));
    m.items[0] = (photo_item){.size = sizeof(jpg), .format = PHOTO_JPEG, .leaf = "Pic.JPEG"};
    m.bytes = jpg;
    m.bytes_len = sizeof(jpg);
    CHECK(photos_encode(&m, wire, sizeof(wire)));
    m.bytes = NULL;
    m.bytes_len = 0;
    n = photos_encode(&m, wire, sizeof(wire));
    CHECK(n && photos_decode(m.type, wire, n, &out) && !out.bytes);
    m = (photo_message){.type = ISWS_MSG_MEDIA_SAVE_RESULT, .id = 2, .status = PHOTO_DENIED};
    n = photos_encode(&m, wire, sizeof(wire));
    CHECK(n == 16 && photos_decode(m.type, wire, n, &out) && out.status == PHOTO_DENIED);
    for (unsigned i = 0; i < 16; ++i) {
        uint8_t saved = wire[i];
        if (i >= 8) {
            wire[i] = 255;
            CHECK(!photos_decode(m.type, wire, n, &out));
        }
        wire[i] = saved;
    }
    CHECK(!photos_decode(11, wire, n, &out));
    m.id = 0;
    CHECK(!photos_encode(&m, wire, sizeof(wire)));
}

static char home[1024];
static void write_file(const char *path, const void *bytes, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, bytes, n) == (ssize_t)n);
    CHECK(close(fd) == 0);
}
static void ticket_dir(char *buf, size_t cap, uint64_t id, int save) {
    int n = snprintf(buf, cap, "%s/tmp/%s/photos-%016llx", home, save ? "ioswine-media" : "Inbox",
                     (unsigned long long)id);
    CHECK(n > 0 && (size_t)n < cap);
}
static void staged_path(char *buf, size_t cap, uint64_t id, const char *leaf, int save) {
    char dir[1200];
    ticket_dir(dir, sizeof(dir), id, save);
    int n = snprintf(buf, cap, "%s/%s", dir, leaf);
    CHECK(n > 0 && (size_t)n < cap);
}
static void stage_pick(uint64_t id, const photo_item *it, const void *bytes, int first) {
    char path[1400];
    ticket_dir(path, sizeof(path), id, 0);
    if (first)
        CHECK(mkdir(path, 0700) == 0);
    staged_path(path, sizeof(path), id, it->leaf, 0);
    write_file(path, bytes, it->size);
}
static void filesystem(void) {
    char path[1400], returned[1400], other[1400];
    const uint64_t id = 75;
    stage_pick(id, &image, png, 1);
    staged_path(path, sizeof(path), id, image.leaf, 0);
    int fd = photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, returned, sizeof(returned));
    uint8_t bytes[sizeof(png)];
    CHECK(fd >= 0 && !strcmp(path, returned));
    CHECK(read(fd, bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(!memcmp(bytes, png, sizeof(bytes)));
    close(fd);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, returned, 4) < 0);
    photo_item wrong = image;
    ++wrong.size;
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &wrong, NULL, 0) < 0);
    snprintf(other, sizeof(other), "%s/other", home);
    CHECK(link(path, other) == 0);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, NULL, 0) < 0);
    CHECK(unlink(other) == 0);
    CHECK(chmod(path, 0666) == 0);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, NULL, 0) < 0);
    CHECK(rename(path, other) == 0 && symlink(other, path) == 0);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, NULL, 0) < 0);
    CHECK(unlink(path) == 0);
    CHECK(mkfifo(path, 0600) == 0);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, NULL, 0) < 0);
    CHECK(unlink(path) == 0);
    write_file(path, png, sizeof(png));
    CHECK(truncate(path, PHOTO_MAX_BYTES + 1) == 0);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, id, &image, NULL, 0) < 0);
    ticket_dir(path, sizeof(path), 76, 0);
    CHECK(symlink(home, path) == 0);
    CHECK(photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, 76, &image, NULL, 0) < 0);

    photo_message picked = {
        .type = ISWS_MSG_PHOTO_PICK_RESULT, .id = 77, .count = 2, .items = {image, movie}};
    snprintf(path, sizeof(path), "%s/image-spool", home);
    write_file(path, png, sizeof(png));
    snprintf(other, sizeof(other), "%s/video-spool", home);
    write_file(other, mp4, sizeof(mp4));
    int inputs[] = {open(path, O_RDONLY), open(other, O_RDONLY)};
    CHECK(inputs[0] >= 0 && inputs[1] >= 0);
    CHECK(photos_stage_picked(home, &picked, inputs));
    CHECK(!photos_stage_picked(home, &picked, inputs));
    fd = photos_open_staged(home, ISWS_MSG_PHOTO_PICK_OPEN, picked.id, &movie, NULL, 0);
    CHECK(fd >= 0);
    uint8_t video[sizeof(mp4)];
    CHECK(read(fd, video, sizeof(video)) == sizeof(video) && !memcmp(video, mp4, sizeof(mp4)));
    close(fd);
    CHECK(lseek(inputs[0], 0, SEEK_SET) == 0);
    ++picked.id; /* Second spool at EOF: roll back the completed first copy. */
    CHECK(!photos_stage_picked(home, &picked, inputs));
    ticket_dir(path, sizeof(path), picked.id, 0);
    CHECK(access(path, F_OK) < 0);
    CHECK(lseek(inputs[0], 0, SEEK_SET) == 0 && lseek(inputs[1], 0, SEEK_SET) == 0);
    --picked.items[1].size;
    CHECK(!photos_stage_picked(home, &picked, inputs) && access(path, F_OK) < 0);
    strcpy(picked.items[0].leaf, "../escape.png");
    CHECK(!photos_stage_picked(home, &picked, inputs));
    close(inputs[0]);
    close(inputs[1]);
}

/* No host libobjc/Blocks runtime. The host provider copies the value-only
 * data-loader block just as it would when escaping the registration call. */
void *_NSConcreteGlobalBlock[32];
static void *stack_block_class[32];
typedef void (^data_completion)(void *, void *);
typedef void *(^data_loader)(data_completion);
typedef struct obj {
    const char *type;
    char text[1024];
    unsigned long value, count;
    struct obj *items[PHOTO_MAX_ITEMS], *keys[PHOTO_MAX_ITEMS], *arg, *content_type;
    void *loader_copy;
} obj;
static obj arena[1024], classes[32];
static unsigned used, class_count, refs;
static obj *make(const char *name) {
    CHECK(used < 1024);
    obj *o = &arena[used++];
    o->type = name;
    return o;
}
static void *cls(const char *name) {
    for (unsigned i = 0; i < class_count; ++i)
        if (!strcmp(classes[i].type, name))
            return &classes[i];
    CHECK(class_count < 32);
    classes[class_count].type = name;
    return &classes[class_count++];
}
static obj *picker, *cfg, *delegate, *media_types, *filter, *received, *callback_arg, *callback_error;
static void *callback_context;
static unsigned modern_count, legacy_count, cancelled, saved, ph_count, action;
static int fail_provider, fail_send, deny_private;
static unsigned long auth_status;
static unsigned char ph_ok;
static const uint8_t *image_bytes = png;
static size_t image_bytes_len = sizeof(png);
static photo_message sent;
static uint8_t sent_wire[PHOTO_MAX_WIRE];
static unsigned sends;
static void *sel(const char *name) {
    static const char *names[128];
    static unsigned count;
    for (unsigned i = 0; i < count; ++i)
        if (!strcmp(names[i], name))
            return (void *)names[i];
    CHECK(count < 128);
    names[count++] = name;
    return (void *)name;
}
static void *class_of(void *obj_) {
    return obj_;
}
static void *find_method(void *obj_, void *sel_) {
    return obj_ ? sel_ : NULL;
}
static void *make_string(void *o, void *s, const char *text) {
    (void)o;
    (void)s;
    obj *v = make("NSString");
    CHECK(strlen(text) < sizeof(v->text));
    strcpy(v->text, text);
    return v;
}
static void *get0(void *self, void *selector) {
    const char *s = selector;
    if (!strcmp(s, "copy") || !strcmp(s, "retain")) {
        ++refs;
        return self;
    }
    if (!strcmp(s, "autorelease")) {
        CHECK(refs > 0);
        --refs;
        return self;
    }
    obj *o = self;
    if (!strcmp(s, "new") || !strcmp(s, "alloc")) {
        ++refs;
        return make(o->type);
    }
    if (!strcmp(s, "array") || !strcmp(s, "dictionary"))
        return make(o->type);
    if (!strcmp(s, "configuration"))
        return cfg;
    if (!strcmp(s, "delegate"))
        return delegate;
    if (!strcmp(s, "filter"))
        return filter;
    if (!strcmp(s, "imagesFilter") || !strcmp(s, "videosFilter"))
        return cls(s);
    if (!strcmp(s, "mediaTypes"))
        return media_types;
    if (!strcmp(s, "UTF8String") || !strcmp(s, "fileSystemRepresentation"))
        return o->text;
    if (!strcmp(s, "path"))
        return o->arg;
    if (!strcmp(s, "bytes"))
        return !strcmp(o->type, "RawData") ? (void *)o->arg : (void *)image_bytes;
    if (!strcmp(s, "mutableBytes"))
        return o->text;
    return NULL;
}
static void drop(void *o, void *s) {
    (void)o;
    (void)s;
    CHECK(refs > 0);
    --refs;
}
static unsigned long scalar(void *self, void *cmd) {
    obj *o = self;
    if (!strcmp(cmd, "count"))
        return o->count;
    if (!strcmp(cmd, "length"))
        return !strcmp(o->type, "RawData") ? o->count : image_bytes_len;
    return o->value;
}
static unsigned char bool0(void *self, void *cmd) {
    (void)cmd;
    return !strcmp(((obj *)self)->type, "NSURL");
}
static unsigned char bool1(void *self, void *cmd, void *arg) {
    obj *o = self, *v = arg;
    if (!strcmp(cmd, "isKindOfClass:"))
        return v && !strcmp(o->type, v->type);
    if (!strcmp(cmd, "isEqual:"))
        return o == v;
    for (unsigned i = 0; i < o->count; ++i)
        if (v && !strcmp(o->items[i]->text, v->text))
            return 1;
    return 0;
}
static void *one_arg(void *self, void *cmd, void *arg) {
    (void)cmd;
    obj *o = make(((obj *)self)->type);
    o->arg = arg;
    return o;
}
static unsigned data_allocations, load_completions;
static obj *loaded_data, *load_error;
static data_completion const loaded = ^(void *data, void *error) {
    ++load_completions;
    loaded_data = data;
    load_error = error;
};
static void *make_data(void *cls_, void *cmd, unsigned long len) {
    (void)cmd;
    obj *data = make(((obj *)cls_)->type);
    CHECK(!strcmp(data->type, "NSMutableData") && len <= sizeof(data->text));
    data->value = len;
    ++data_allocations;
    return data;
}
static void register_data(void *self, void *cmd, void *type, long visibility, data_loader loader) {
    (void)cmd;
    struct block_header {
        void *isa; int32_t flags, reserved;
        void *invoke;
        const struct { uintptr_t reserved, size; const char *signature, *layout; } *desc;
    } header;
    memcpy(&header, (const void *)loader, sizeof(header));
    CHECK(header.isa == stack_block_class && header.flags == (1 << 30) && header.invoke &&
          header.desc && header.desc->size >= sizeof(header) && !strcmp(header.desc->signature, "@16@?0@?8"));
    obj *provider = self;
    CHECK(!strcmp(((obj *)type)->type, "NSString") && visibility == 3 && !provider->loader_copy);
    provider->content_type = type;
    provider->loader_copy = malloc(header.desc->size);
    CHECK(provider->loader_copy);
    memcpy(provider->loader_copy, (const void *)loader, header.desc->size);
}
static void *init_result(void *self, void *cmd, void *provider, void *identifier, unsigned char asset,
                         void *metadata) {
    (void)cmd;
    CHECK(!identifier && !asset && !metadata && provider);
    ((obj *)self)->arg = provider;
    return self;
}
static void add(void *self, void *cmd, void *item) {
    (void)cmd;
    obj *o = self;
    CHECK(o->count < PHOTO_MAX_ITEMS);
    o->items[o->count++] = item;
}
static void dict_put(void *self, void *cmd, void *item, void *key) {
    obj *o = self;
    o->keys[o->count] = key;
    add(self, cmd, item);
}
static void *two_array(void *self, void *cmd, void **objs, unsigned long n) {
    obj *o = make("NSArray");
    (void)self;
    for (unsigned i = 0; i < n; ++i)
        add(o, cmd, objs[i]);
    return o;
}
static void *error(void *self, void *cmd, void *domain, long code, void *info) {
    (void)self;
    (void)cmd;
    CHECK(!strcmp(((obj *)domain)->text, "org.ioswine.PhotosBridge") && !info);
    obj *o = make("NSError");
    o->value = (unsigned long)code;
    return o;
}
static unsigned long bytes_length(void *self, void *cmd, unsigned long encoding) {
    (void)cmd;
    CHECK(encoding == 4);
    return strlen(((obj *)self)->text);
}
static void modern_finish(void *self, void *cmd, void *payload, long act, void *err) {
    (void)cmd;
    CHECK(self == picker && err == NULL && payload);
    received = payload;
    action = (unsigned)act;
    ++modern_count;
}
static void public_finish(void *self, void *cmd, void *p, void *payload) {
    CHECK(self == delegate && p == picker && payload);
    received = payload;
    if (!strcmp(cmd, "picker:didFinishPicking:"))
        ++modern_count;
    else
        ++legacy_count;
}
static void legacy_cancel(void *self, void *cmd, void *p) {
    (void)cmd;
    CHECK(self == delegate && p == picker);
    ++cancelled;
}
static void save_callback(void *self, void *cmd, void *arg, void *err, void *context) {
    CHECK(self == delegate && !strcmp(cmd, "saved:error:context:"));
    ++saved;
    callback_arg = arg;
    callback_error = err;
    callback_context = context;
}
typedef void (*imp_t)(void);
static imp_t added_imp(const char *s);
static imp_t implementation(void *s) {
    static const char *const bridge_sels[] = {"addResourceWithType:data:options:",
                                              "addResourceWithType:fileURL:options:", "setCreationDate:",
                                              "setLocation:", "setFavorite:", "setHidden:"};
    for (unsigned i = 0; i < sizeof(bridge_sels) / sizeof(*bridge_sels); ++i)
        if (!strcmp(s, bridge_sels[i]) && added_imp(s))
            return added_imp(s);
#define IMP(selname, fn)                                                                                     \
    if (!strcmp(s, selname))                                                                                 \
    return (imp_t)fn
    IMP("stringWithUTF8String:", make_string);
    IMP("release", drop);
    IMP("sourceType", scalar);
    IMP("selectionLimit", scalar);
    IMP("count", scalar);
    IMP("length", scalar);
    IMP("lengthOfBytesUsingEncoding:", bytes_length);
    IMP("errorWithDomain:code:userInfo:", error);
    IMP("allowsEditing", bool0);
    IMP("isBeingDismissed", bool0);
    IMP("isFileURL", bool0);
    IMP("isKindOfClass:", bool1);
    IMP("containsObject:", bool1);
    IMP("isEqual:", bool1);
    IMP("fileURLWithPath:", one_arg);
    IMP("imageWithContentsOfFile:", one_arg);
    IMP("imageWithData:", one_arg);
    IMP("dataWithLength:", make_data);
    if (!strcmp(s, "registerDataRepresentationForTypeIdentifier:visibility:loadHandler:"))
        return fail_provider ? NULL : (imp_t)register_data;
    IMP("anyFilterMatchingSubfilters:", one_arg);
    IMP("arrayWithObjects:count:", two_array);
    IMP("addObject:", add);
    IMP("setObject:forKey:", dict_put);
    IMP("_initWithItemProvider:itemIdentifier:isAssetResult:metadata:", init_result);
    if (!strcmp(s, "_finishPickingWithResults:action:error:"))
        return deny_private ? NULL : (imp_t)modern_finish;
    IMP("imagePickerControllerDidCancel:", legacy_cancel);
    IMP("imagePickerController:didFinishPickingMediaWithInfo:", public_finish);
    IMP("picker:didFinishPicking:", public_finish);
    IMP("saved:error:context:", save_callback);
    return (imp_t)get0;
}
static void *new_class(void *parent, const char *name, size_t n) {
    CHECK(parent && !n);
    return cls(name);
}
static const char *added_sel[32];
static imp_t added_fn[32];
static unsigned added;
static unsigned char add_method(void *o, void *s, imp_t fn, const char *types) {
    CHECK(o && s && fn && types);
    for (unsigned i = 0; i < added; ++i)
        if (!strcmp(added_sel[i], s))
            return 1; /* same selector on a second bridge class: same IMP role */
    CHECK(added < 32);
    added_sel[added] = s;
    added_fn[added++] = fn;
    return 1;
}
static imp_t added_imp(const char *s) {
    for (unsigned i = 0; i < added; ++i)
        if (!strcmp(added_sel[i], s))
            return added_fn[i];
    return NULL;
}
static void class_action(void *o) {
    CHECK(o);
}
static void *png_representation(void *o) {
    CHECK(o);
    return make("NSData");
}
/* Deferred main queue: the authorization handler must not run in the
 * caller's frame (W13 L3). */
static void *main_q[4];
static void (*queued_fn[8])(void *);
static void *queued_ctx[8];
static unsigned queued, block_copies;
/* PhotoKit change completions run on a global (non-main) queue. */
static void *global_q[4];
static unsigned global_dispatches;
static void *global_queue(long identifier, unsigned long flags) {
    CHECK(identifier == 0 && flags == 0);
    return global_q;
}
static void async_f(void *q, void *ctx, void (*fn)(void *)) {
    CHECK((q == main_q || q == global_q) && queued < 8);
    if (q == global_q)
        ++global_dispatches;
    queued_fn[queued] = fn;
    queued_ctx[queued++] = ctx;
}
static void *block_copy(const void *b) {
    ++block_copies;
    return (void *)b;
}
static void block_release(const void *b) {
    CHECK(b && block_copies > 0);
    --block_copies;
}
static void drain(void) {
    for (unsigned i = 0; i < queued; ++i)
        queued_fn[i](queued_ctx[i]);
    queued = 0;
}
static void *lookup(const char *name) {
#define SYM(key, fn)                                                                                         \
    if (!strcmp(name, key))                                                                                  \
    return (void *)(fn)
    SYM("objc_getClass", cls);
    SYM("sel_registerName", sel);
    SYM("object_getClass", class_of);
    SYM("class_getInstanceMethod", find_method);
    SYM("method_getImplementation", implementation);
    SYM("objc_allocateClassPair", new_class);
    SYM("class_addMethod", add_method);
    SYM("objc_registerClassPair", class_action);
    SYM("objc_disposeClassPair", class_action);
    SYM("UIImagePNGRepresentation", png_representation);
    SYM("dispatch_async_f", async_f);
    SYM("_Block_copy", block_copy);
    SYM("_Block_release", block_release);
    SYM("dispatch_get_global_queue", global_queue);
    SYM("malloc", malloc);
    SYM("free", free);
    return NULL;
}
static void *lookup_data(const char *name) {
    if (!strcmp(name, "_dispatch_main_q"))
        return main_q;
    return !strcmp(name, "_NSConcreteStackBlock") ? stack_block_class : NULL;
}
static int send_body(uint16_t type, const uint8_t *p, size_t n) {
    ++sends;
    CHECK(n <= sizeof(sent_wire));
    memcpy(sent_wire, p, n);
    CHECK(photos_decode(type, sent_wire, n, &sent));
    return fail_send ? -1 : 0;
}
static void reply(const photo_message *m, uint64_t epoch) {
    size_t n = photos_encode(m, wire, sizeof(wire));
    CHECK(n);
    photos_receive(epoch, m->type, wire, n);
}
static const unsigned caps = ISWS_READY_FLAG_PHOTO_PICK | ISWS_READY_FLAG_MEDIA_SAVE;
static unsigned setup_count;
static void (^const ready)(void) = ^{
  ++setup_count;
};
static void picks(void) {
    picker = make("PHPickerViewController");
    cfg = make("PHPickerConfiguration");
    delegate = make("Delegate");
    CHECK(photos_suppress_remote_setup(picker, ready) && setup_count == 1 && sends == 0 && !modern_count);
    CHECK(photos_pick(picker) && modern_count == 1 && received->count == 0 && action == 2 && sends == 0);
    photos_tick(1, caps, 100);
    CHECK(photos_pick(picker) && sent.filter == PHOTO_BOTH && sent.limit == PHOTO_MAX_ITEMS && sends == 1);
    CHECK(photos_pick(picker) && sends == 1);
    photo_message result = {
        .id = sent.id, .type = ISWS_MSG_PHOTO_PICK_RESULT, .count = 3, .items = {image, movie, jpeg}};
    stage_pick(result.id, &image, png, 1);
    stage_pick(result.id, &movie, mp4, 0);
    stage_pick(result.id, &jpeg, jpg, 0);
    reply(&result, 2);
    CHECK(modern_count == 1);
    reply(&result, 1);
    CHECK(modern_count == 2 && received->count == 3 && action == 1);
    photos_picker_dismissed(picker);
    reply(&result, 1);
    CHECK(modern_count == 2 && !data_allocations);
    const char *identifiers[] = {"public.png", "public.mpeg-4", "public.jpeg"};
    const uint8_t *contents[] = {png, mp4, jpg};
    for (unsigned i = 0; i < result.count; ++i) {
        obj *item = received->items[i], *provider = item->arg;
        CHECK(!strcmp(item->type, "PHPickerResult") && !strcmp(provider->type, "NSItemProvider") && !provider->arg);
        CHECK(!strcmp(provider->content_type->text, identifiers[i]) && provider->loader_copy);
        data_loader load = (data_loader)provider->loader_copy;
        CHECK(load(loaded) == NULL && load_completions == i+1 && loaded_data && !load_error);
        CHECK(loaded_data->value == result.items[i].size && !memcmp(loaded_data->text, contents[i], loaded_data->value));
    }
    /* A delayed retry after replacement must not open even a valid image via a symlink. */
    char late[1400], moved[1400];
    staged_path(late, sizeof(late), result.id, image.leaf, 0);
    snprintf(moved, sizeof(moved), "%s/replaced.png", home);
    CHECK(!rename(late, moved) && !symlink(moved, late));
    CHECK(!((data_loader)received->items[0]->arg->loader_copy)(loaded));
    CHECK(!loaded_data && load_error && load_error->value == PHOTO_IO && load_completions == 4 &&
          data_allocations == 3 && modern_count == 2);
    cfg->value = 1;
    filter = cls("imagesFilter");
    deny_private = 1;
    CHECK(photos_pick(picker) && sent.limit == 1 && sent.filter == PHOTO_IMAGES);
    result.id = sent.id;
    result.count = 1;
    stage_pick(result.id, &image, png, 1);
    reply(&result, 1);
    CHECK(received->count == 1 && modern_count == 3);
    CHECK(photos_pick(picker));
    result.id = sent.id;
    result.items[0] = movie;
    stage_pick(result.id, &movie, mp4, 1);
    reply(&result, 1);
    CHECK(received->count == 0 && modern_count == 4);
    char path[1400];
    staged_path(path, sizeof(path), result.id, movie.leaf, 0);
    CHECK(access(path, F_OK) < 0);
    CHECK(photos_pick(picker));
    result.id = sent.id;
    result.items[0] = image;
    stage_pick(result.id, &image, png, 1);
    fail_provider = 1;
    reply(&result, 1);
    fail_provider = 0;
    CHECK(received->count == 0 && modern_count == 5);
    filter = cls("unknownFilter");
    unsigned before = sends;
    CHECK(photos_pick(picker) && sends == before && modern_count == 6);
    filter = NULL;
    deny_private = 0;
    picker = make("UIImagePickerController");
    media_types = make("NSArray");
    add(media_types, NULL, make_string(NULL, NULL, "public.image"));
    add(media_types, NULL, make_string(NULL, NULL, "public.movie"));
    picker->value = 1;
    CHECK(!photos_pick(picker) && sends == before);
    CHECK(!photos_suppress_remote_setup(picker, ready) && setup_count == 1);
    picker->value = 2;
    CHECK(photos_suppress_remote_setup(picker, ready) && setup_count == 2);
    picker->value = 2;
    CHECK(photos_pick(picker) && sent.limit == 1 && sent.filter == PHOTO_BOTH);
    result.id = sent.id;
    result.items[0] = movie;
    stage_pick(result.id, &movie, mp4, 1);
    reply(&result, 1);
    CHECK(legacy_count == 1 && received->count == 2 && !strcmp(received->items[0]->text, "public.movie") &&
          !strcmp(received->keys[1]->text, "UIImagePickerControllerMediaURL"));
    picker->value = 0;
    CHECK(photos_pick(picker));
    result.id = sent.id;
    result.items[0] = image;
    stage_pick(result.id, &image, png, 1);
    reply(&result, 1);
    CHECK(legacy_count == 2 && received->count == 3 &&
          !strcmp(received->keys[2]->text, "UIImagePickerControllerOriginalImage"));
    CHECK(photos_pick(picker));
    result.id = sent.id;
    result.count = 2;
    reply(&result, 1);
    CHECK(cancelled == 1 && legacy_count == 2);
    CHECK(photos_pick(picker));
    result.id = sent.id;
    result.count = 0;
    result.status = PHOTO_CANCEL;
    reply(&result, 1);
    CHECK(cancelled == 2);
    CHECK(photos_pick(picker));
    photos_picker_dismissed(picker);
    photos_picker_dismissed(picker);
    CHECK(cancelled == 3);
    CHECK(photos_pick(picker));
    photos_tick(2, caps, 110);
    CHECK(cancelled == 4);
    CHECK(photos_pick(picker));
    photos_tick(2, caps, 110 + PHOTO_TIMEOUT_MS);
    CHECK(cancelled == 5);
    fail_send = 1;
    CHECK(photos_pick(picker) && cancelled == 6);
    fail_send = 0;
    CHECK(photos_pick(picker));
    result.id = sent.id;
    size_t len = photos_encode(&result, wire, sizeof(wire));
    wire[14] = 1;
    photos_receive(2, result.type, wire, len);
    CHECK(cancelled == 7);
    photos_receive(2, result.type, wire, len);
    CHECK(cancelled == 7);
    obj *previous = delegate;
    delegate = NULL;
    CHECK(photos_pick(picker));
    photos_picker_dismissed(picker);
    CHECK(cancelled == 7);
    delegate = previous;
    CHECK(refs == 0);
}

static obj *change_object;
static unsigned change_source, change_number = 1;
static void (^const creation)(void) = ^{
  const char *names[] = {"creationRequestForAssetFromImage:", "creationRequestForAssetFromImageAtFileURL:",
                         "creationRequestForAssetFromVideoAtFileURL:"};
  const char *name = names[change_source];
  void *(*create)(void *, void *, void *) =
      (void *(*)(void *, void *, void *))photos_save_hook("PHAssetChangeRequest", 1, name);
  CHECK(create);
  for (unsigned i = 0; i < change_number; ++i) {
      void *handle = create(cls("PHAssetChangeRequest"), sel(name), change_object);
      CHECK(i ? handle == NULL : handle != NULL);
  }
};
static void (^const completion)(unsigned char, void *) = ^(unsigned char ok, void *err) {
  ++ph_count;
  ph_ok = ok;
  callback_error = err;
};
static void (^const authorization)(long) = ^(long status) {
  auth_status = (unsigned long)status;
};
static void save_reply(unsigned status) {
    photo_message result = {.type = ISWS_MSG_MEDIA_SAVE_RESULT, .id = sent.id, .status = (uint8_t)status};
    reply(&result, 2);
}
static void saves(void) {
    obj *picture = make("UIImage");
    void *context = &home;
    void (*authorize)(void *, void *, long, void *) =
        (void (*)(void *, void *, long, void *))photos_save_hook(
            "PHPhotoLibrary", 1, "requestAuthorizationForAccessLevel:handler:");
    CHECK(authorize);
    auth_status = 99;
    authorize(cls("PHPhotoLibrary"), sel("requestAuthorizationForAccessLevel:handler:"), 1, authorization);
    CHECK(auth_status == 99 && queued == 1 && block_copies == 1);
    drain();
    CHECK(auth_status == 3 && block_copies == 0);
    long (*level_status)(void *, void *, long) = (long (*)(void *, void *, long))photos_save_hook(
        "PHPhotoLibrary", 1, "authorizationStatusForAccessLevel:");
    long (*status)(void *, void *) =
        (long (*)(void *, void *))photos_save_hook("PHPhotoLibrary", 1, "authorizationStatus");
    void (*legacy)(void *, void *, void *) =
        (void (*)(void *, void *, void *))photos_save_hook("PHPhotoLibrary", 1, "requestAuthorization:");
    CHECK(level_status && status && legacy);
    CHECK(level_status(NULL, NULL, 1) == 3 && level_status(NULL, NULL, 2) == 2 && status(NULL, NULL) == 2);
    auth_status = 99;
    legacy(NULL, NULL, authorization);
    CHECK(auth_status == 99);
    drain();
    CHECK(auth_status == 2 && block_copies == 0);
    /* W15: interactive prompt. NotDetermined until answered; Allow keeps
     * the honest bridge answer, Don't Allow reports Denied. */
    prompt_on = 1;
    CHECK(level_status(NULL, NULL, 1) == 0 && status(NULL, NULL) == 0);
    auth_status = 99;
    photos_request_authorization(1, authorization);
    CHECK(prompt_calls == 1 && prompt_kind == TCC_PROMPT_PHOTOS && auth_status == 99 && block_copies == 1);
    prompt_done(prompt_ctx, TCC_CHOICE_ALLOW);
    CHECK(auth_status == 3 && block_copies == 0);
    auth_status = 99;
    photos_request_authorization(2, authorization);
    CHECK(prompt_calls == 2);
    prompt_done(prompt_ctx, TCC_CHOICE_ALLOW);
    CHECK(auth_status == 2 && block_copies == 0);
    auth_status = 99;
    photos_request_authorization(1, authorization);
    prompt_done(prompt_ctx, TCC_CHOICE_DENY);
    CHECK(auth_status == 2 && block_copies == 0);
    prompt_stored = TCC_CHOICE_DENY;
    CHECK(level_status(NULL, NULL, 1) == 2);
    auth_status = 99;
    photos_request_authorization(1, authorization);
    drain();
    CHECK(auth_status == 2 && prompt_calls == 3 && block_copies == 0);
    prompt_stored = TCC_CHOICE_ALLOW;
    CHECK(level_status(NULL, NULL, 1) == 3 && level_status(NULL, NULL, 2) == 2);
    prompt_on = 0;
    prompt_stored = TCC_CHOICE_UNKNOWN;
    photos_request_authorization(1, NULL);
    CHECK(queued == 0);
    CHECK(!photos_save_hook("PHPhotoLibrary", 1, "performChanges:completionHandler:"));
    CHECK(photos_save_hook(NULL, 0, "UISaveVideoAtPathToSavedPhotosAlbum") ==
          (photos_hook_fn)photos_save_video);
    CHECK(photos_save_hook(NULL, 0, "UIImageWriteToSavedPhotosAlbum") == (photos_hook_fn)photos_write_image);
    auth_status = 99;
    photos_request_authorization(2, authorization);
    CHECK(auth_status == 99);
    drain();
    CHECK(auth_status == 2);
    photos_write_image(picture, delegate, "saved:error:context:", context);
    CHECK(sent.type == ISWS_MSG_MEDIA_SAVE && sent.bytes && sent.items[0].format == PHOTO_PNG &&
          !memcmp(sent.bytes, png, sizeof(png)));
    CHECK(!saved);
    save_reply(PHOTO_OK);
    save_reply(PHOTO_OK);
    CHECK(saved == 1 && callback_arg == picture && !callback_error && callback_context == context);
    photos_write_image(picture, delegate, "saved:error:context:", NULL);
    save_reply(PHOTO_DENIED);
    CHECK(saved == 2 && callback_error && callback_error->value == PHOTO_DENIED);
    char path[1400], staged[1400];
    snprintf(path, sizeof(path), "%s/tmp/clip.mp4", home);
    write_file(path, mp4, sizeof(mp4));
    obj *video = make_string(NULL, NULL, path);
    photos_save_video(video, delegate, "saved:error:context:", context);
    CHECK(!sent.bytes && sent.items[0].format == PHOTO_MP4);
    int fd = photos_open_staged(home, ISWS_MSG_MEDIA_SAVE, sent.id, &sent.items[0], staged, sizeof(staged));
    uint8_t data[sizeof(mp4)];
    CHECK(fd >= 0 && read(fd, data, sizeof(data)) == sizeof(data) && !memcmp(data, mp4, sizeof(data)));
    close(fd);
    save_reply(PHOTO_OK);
    CHECK(saved == 3 && callback_arg == video && !callback_error && access(staged, F_OK) != 0 &&
          access(path, R_OK) == 0);
    change_source = PHOTO_FROM_VIDEO_URL;
    change_object = one_arg(cls("NSURL"), "fileURLWithPath:", video);
    void (*perform)(void *, void *, void *, void *) =
        (void (*)(void *, void *, void *, void *))photos_save_hook("PHPhotoLibrary", 0,
                                                                   "performChanges:completionHandler:");
    CHECK(perform);
    perform(make("PHPhotoLibrary"), sel("performChanges:completionHandler:"), creation, completion);
    save_reply(PHOTO_OK);
    CHECK(ph_count == 0 && queued == 1 && global_dispatches == 1); /* never in the reply's frame */
    drain();
    CHECK(ph_count == 1 && ph_ok && !callback_error && block_copies == 0);
    change_source = PHOTO_FROM_IMAGE;
    change_object = picture;
    photos_perform_changes(creation, completion);
    save_reply(PHOTO_DENIED);
    drain();
    CHECK(ph_count == 2 && !ph_ok && callback_error->value == PHOTO_DENIED);
    snprintf(path, sizeof(path), "%s/tmp/trip.jpg", home);
    write_file(path, jpg, sizeof(jpg));
    change_source = PHOTO_FROM_IMAGE_URL;
    change_object = one_arg(cls("NSURL"), "fileURLWithPath:", make_string(NULL, NULL, path));
    photos_perform_changes(creation, completion);
    CHECK(sent.items[0].format == PHOTO_JPEG && !sent.bytes);
    save_reply(PHOTO_OK);
    drain();
    CHECK(ph_count == 3 && ph_ok && !callback_error);
    change_number = 2;
    unsigned before = sends;
    photos_perform_changes(creation, completion);
    CHECK(ph_count == 3); /* a refused batch also completes asynchronously */
    drain();
    CHECK(ph_count == 4 && !ph_ok && before == sends);
    change_number = 1;
    CHECK(!photos_creation_request(PHOTO_FROM_IMAGE, picture));
    snprintf(path, sizeof(path), "%s/tmp/../tmp/clip.mp4", home);
    photos_save_video(make_string(NULL, NULL, path), delegate, "saved:error:context:", NULL);
    CHECK(saved == 4 && sends == before && callback_error);
    snprintf(path, sizeof(path), "%s/tmp/link.mp4", home);
    CHECK(symlink("clip.mp4", path) == 0);
    photos_save_video(make_string(NULL, NULL, path), delegate, "saved:error:context:", NULL);
    CHECK(saved == 5 && sends == before && callback_error);
    static uint8_t large[PHOTO_INLINE_MAX + 1];
    memcpy(large, png, sizeof(png));
    image_bytes = large;
    image_bytes_len = sizeof(large);
    photos_write_image(picture, delegate, "saved:error:context:", NULL);
    CHECK(!sent.bytes && sent.items[0].size == sizeof(large));
    save_reply(PHOTO_IO);
    CHECK(saved == 6 && callback_error->value == PHOTO_IO);
    image_bytes_len = PHOTO_MAX_BYTES + 1;
    before = sends;
    photos_write_image(picture, delegate, "saved:error:context:", NULL);
    CHECK(saved == 7 && sends == before && callback_error->value == PHOTO_INVALID);
    image_bytes = png;
    image_bytes_len = sizeof(png);
    photos_perform_changes(creation, completion);
    photos_tick(0, 0, 500000);
    drain();
    CHECK(ph_count == 5 && !ph_ok && callback_error->value == PHOTO_UNAVAILABLE);
    before = sends;
    photos_perform_changes(creation, completion);
    drain();
    CHECK(ph_count == 6 && !ph_ok && sends == before);
    photos_write_image(picture, delegate, "saved:error:context:", context);
    CHECK(saved == 8 && callback_error && callback_context == context);
    auth_status = 99;
    photos_request_authorization(1, authorization);
    drain();
    CHECK(auth_status == 2);
    photos_write_image(picture, NULL, NULL, NULL);
    CHECK(refs == 0);
}
/* Reddit "download image" (092 run-1796844705): inside performChanges it
 * called +[PHAssetCreationRequest creationRequestForAssetFromImage:], which
 * the stock Photos raises for (no photo library client). Also the modern
 * resource API, album requests and -performChangesAndWait:error:. */
static obj *raw_data(const void *bytes, size_t n) {
    obj *d = make("RawData");
    d->arg = (obj *)bytes;
    d->count = n;
    return d;
}
static unsigned scenario;
static obj *scenario_object;
static void *(*hook1(const char *cls_name, const char *name))(void *, void *, void *) {
    return (void *(*)(void *, void *, void *))photos_save_hook(cls_name, 1, name);
}
static void (^const reddit_changes)(void) = ^{
  void *handle = NULL;
  if (scenario == 0) { /* Reddit: the subclass factory */
      handle = hook1("PHAssetCreationRequest", "creationRequestForAssetFromImage:")(
          cls("PHAssetCreationRequest"), sel("creationRequestForAssetFromImage:"), scenario_object);
      CHECK(handle);
      return;
  }
  if (scenario >= 1 && scenario <= 4) { /* creationRequestForAsset + addResource */
      void *(*empty)(void *, void *) =
          (void *(*)(void *, void *))photos_save_hook("PHAssetCreationRequest", 1, "creationRequestForAsset");
      CHECK(empty);
      handle = empty(cls("PHAssetCreationRequest"), sel("creationRequestForAsset"));
      CHECK(handle);
      void (*set_date)(void *, void *, void *) = (void (*)(void *, void *, void *))added_imp("setCreationDate:");
      CHECK(set_date);
      set_date(handle, sel("setCreationDate:"), make("NSDate"));
      if (scenario == 4)
          return; /* no resource at all */
      void (*by_data)(void *, void *, long, void *, void *) =
          (void (*)(void *, void *, long, void *, void *))added_imp("addResourceWithType:data:options:");
      void (*by_url)(void *, void *, long, void *, void *) =
          (void (*)(void *, void *, long, void *, void *))added_imp("addResourceWithType:fileURL:options:");
      CHECK(by_data && by_url);
      if (scenario == 3)
          by_url(handle, sel("addResourceWithType:fileURL:options:"), 2, scenario_object, NULL);
      else
          by_data(handle, sel("addResourceWithType:data:options:"), 1, scenario_object, NULL);
      /* A Live Photo's paired video is not carried; the still stays. */
      by_data(handle, sel("addResourceWithType:data:options:"), 9, raw_data(mp4, sizeof(mp4)), NULL);
  }
  if (scenario == 5 || scenario == 6) { /* album request, with or without media */
      if (scenario == 6) {
          handle = hook1("PHAssetChangeRequest", "creationRequestForAssetFromImage:")(
              cls("PHAssetChangeRequest"), sel("creationRequestForAssetFromImage:"), scenario_object);
          CHECK(handle);
      }
      void *album = hook1("PHAssetCollectionChangeRequest", "creationRequestForAssetCollectionWithTitle:")(
          cls("PHAssetCollectionChangeRequest"), sel("creationRequestForAssetCollectionWithTitle:"),
          make_string(NULL, NULL, "Reddit"));
      CHECK(album);
      void (*del)(void *, void *, void *) =
          (void (*)(void *, void *, void *))photos_save_hook("PHAssetChangeRequest", 1, "deleteAssets:");
      CHECK(del);
      del(cls("PHAssetChangeRequest"), sel("deleteAssets:"), make("NSArray"));
  }
};
static void photokit_requests(void) {
    static const uint8_t gif[] = {'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0};
    obj *picture = make("UIImage");
    unsigned before;
    photos_tick(2, caps, 700000);
    CHECK(photos_save_hook("PHAssetCreationRequest", 1, "creationRequestForAssetFromImageAtFileURL:") &&
          photos_save_hook("PHAssetCreationRequest", 1, "creationRequestForAssetFromVideoAtFileURL:") &&
          photos_save_hook("PHAssetCollectionChangeRequest", 1, "changeRequestForAssetCollection:assets:") &&
          photos_save_hook("PHPhotoLibrary", 0, "performChangesAndWait:error:") &&
          photos_save_hook("PHCollectionListChangeRequest", 1, "creationRequestForCollectionListWithTitle:") &&
          photos_save_hook("PHCollectionListChangeRequest", 1, "changeRequestForCollectionList:childCollections:") &&
          photos_save_hook("PHCollectionListChangeRequest", 1, "deleteCollectionLists:") &&
          !photos_save_hook("PHAssetCreationRequest", 0, "creationRequestForAsset"));
    /* Outside a change block nothing is created and nothing raises. */
    CHECK(!hook1("PHAssetCreationRequest", "creationRequestForAssetFromImage:")(NULL, NULL, picture));
    CHECK(!photos_auxiliary_request());

    /* 0: Reddit's exact call: PNG of the UIImage, completion YES on a global queue. */
    scenario = 0;
    scenario_object = picture;
    before = sends;
    photos_perform_changes(reddit_changes, completion);
    CHECK(sends == before + 1 && sent.items[0].format == PHOTO_PNG && sent.bytes);
    save_reply(PHOTO_OK);
    CHECK(ph_count == 6 && global_dispatches);
    drain();
    CHECK(ph_count == 7 && ph_ok && !callback_error);

    /* 1: JPEG bytes go out unchanged. */
    scenario = 1;
    scenario_object = raw_data(jpg, sizeof(jpg));
    photos_perform_changes(reddit_changes, completion);
    CHECK(sent.items[0].format == PHOTO_JPEG && sent.bytes_len == sizeof(jpg) && !memcmp(sent.bytes, jpg, sizeof(jpg)));
    save_reply(PHOTO_OK);
    drain();
    CHECK(ph_count == 8 && ph_ok);

    /* 2: GIF/HEIC bytes are decoded by UIKit and saved as PNG. */
    scenario = 2;
    scenario_object = raw_data(gif, sizeof(gif));
    photos_perform_changes(reddit_changes, completion);
    CHECK(sent.items[0].format == PHOTO_PNG && !memcmp(sent.bytes, png, sizeof(png)));
    save_reply(PHOTO_OK);
    drain();
    CHECK(ph_count == 9 && ph_ok);

    /* 3: a video file resource beneath the app home is staged as MP4. */
    char path[1400], staged[1400];
    snprintf(path, sizeof(path), "%s/tmp/reddit.mp4", home);
    write_file(path, mp4, sizeof(mp4));
    scenario = 3;
    scenario_object = one_arg(cls("NSURL"), "fileURLWithPath:", make_string(NULL, NULL, path));
    photos_perform_changes(reddit_changes, completion);
    CHECK(sent.items[0].format == PHOTO_MP4 && !sent.bytes);
    int fd = photos_open_staged(home, ISWS_MSG_MEDIA_SAVE, sent.id, &sent.items[0], staged, sizeof(staged));
    CHECK(fd >= 0);
    close(fd);
    save_reply(PHOTO_OK);
    drain();
    CHECK(ph_count == 10 && ph_ok && access(staged, F_OK) != 0);

    /* 4: a creation request that never received a resource fails, nothing sent. */
    scenario = 4;
    before = sends;
    photos_perform_changes(reddit_changes, completion);
    drain();
    CHECK(ph_count == 11 && !ph_ok && callback_error->value == PHOTO_INVALID && sends == before);

    /* 5: album-only batch: accepted, nothing to save, completion YES. */
    scenario = 5;
    photos_perform_changes(reddit_changes, completion);
    drain();
    CHECK(ph_count == 12 && ph_ok && !callback_error && sends == before);

    /* 6: media plus album: the media is still saved. */
    scenario = 6;
    scenario_object = picture;
    photos_perform_changes(reddit_changes, completion);
    CHECK(sends == before + 1);
    save_reply(PHOTO_OK);
    drain();
    CHECK(ph_count == 13 && ph_ok);

    /* -performChangesAndWait:error: hands off synchronously; no completion block. */
    unsigned char (*wait)(void *, void *, void *, void **) = (unsigned char (*)(void *, void *, void *, void **))
        photos_save_hook("PHPhotoLibrary", 0, "performChangesAndWait:error:");
    void *err = (void *)1;
    scenario = 0;
    CHECK(wait(make("PHPhotoLibrary"), sel("performChangesAndWait:error:"), reddit_changes, &err) && !err);
    CHECK(sends == before + 2);
    save_reply(PHOTO_OK);
    drain();
    CHECK(ph_count == 13);
    scenario = 4;
    CHECK(!wait(NULL, NULL, reddit_changes, &err) && err && ((obj *)err)->value == PHOTO_INVALID);
    CHECK(sends == before + 2 && block_copies == 0);
    CHECK(refs == 0);
}
static int remove_file(const char *name, const struct stat *st, int type, struct FTW *info) {
    (void)st;
    (void)type;
    (void)info;
    return remove(name);
}
int main(void) {
    codec();
    char tmp[] = "build/photos-host-XXXXXX", path[1400];
    CHECK(mkdtemp(tmp));
    char *full = realpath(tmp, NULL);
    CHECK(full && strlen(full) < sizeof(home));
    strcpy(home, full);
    free(full);
    snprintf(path, sizeof(path), "%s/tmp", home);
    CHECK(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/tmp/Inbox", home);
    CHECK(mkdir(path, 0700) == 0);
    filesystem();
    CHECK(photos_bind(lookup, lookup_data, send_body, home));
    picks();
    saves();
    photokit_requests();
    for (unsigned i = 0; i < used; ++i) free(arena[i].loader_copy);
    CHECK(nftw(home, remove_file, 16, FTW_DEPTH | FTW_PHYS) == 0);
    printf("photos_bridge_test: %u checks passed\n", checks);
    return 0;
}
