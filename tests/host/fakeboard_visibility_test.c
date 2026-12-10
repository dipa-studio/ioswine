/* Real presenter decoder -> fakeboard -> captured Mach sends. The only
 * presenter setup shortcut is arming the already-negotiated subscription;
 * present_test.c separately exercises the socket handshake. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "present.c"
#include "fakeboard.h"

enum { workspace_endpoint = 0x4103, workspace_cid = 27 };
static const char scene_id[] = "sceneID:com.ioswine.scene-test-default";
static unsigned sends;
static int fail_next_send;

const char *lsk_getenv(const char *name) { (void)name; return NULL; }

int svchost_register(const char *name, svchost_handler_t handler, void *ctx, mach_port_name_t *port) {
    static mach_port_name_t next = 0x100;
    (void)name; (void)handler; (void)ctx;
    *port = ++next;
    return KERN_SUCCESS;
}

static xw_value field(xw_value dict, const char *key, uint32_t type) {
    xw_value out;
    assert(xw_dict_find_v(&dict, key, &out) == XW_OK && out.type == type);
    return out;
}

static xw_value item(xw_value array, uint32_t index, uint32_t length, uint32_t type) {
    uint32_t n;
    xw_value out;
    assert(xw_array_len_v(&array, &n) == XW_OK && n == length);
    assert(xw_array_at_v(&array, index, &out) == XW_OK && out.type == type);
    return out;
}

static void string_field(xw_value dict, const char *key, const char *expected) {
    assert(strcmp((const char *)field(dict, key, XW_TYPE_STRING).ptr, expected) == 0);
}

int ipc_msg(void *msg, uint64_t options, uint32_t size, uint32_t rcv_size, mach_port_name_t rcv,
            uint32_t timeout, mach_port_name_t notify, void *scatter, uint32_t scatter_size) {
    (void)notify; (void)scatter; (void)scatter_size;
    assert(options == (MACH_SEND_MSG | MACH_SEND_TIMEOUT) && !timeout && !rcv && !rcv_size);
    xw_envelope env;
    xw_reader reader;
    xw_value root, unused;
    assert(xw_envelope_parse(msg, size, &env) == XW_OK);
    assert(env.remote == workspace_endpoint && !env.local && !env.ndescs && env.id == 0x10000000);
    assert(env.bits == MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0));
    assert(xw_reader_init(&reader, env.payload, env.payload_len, NULL, 0) == XW_OK);
    assert(xw_reader_root(&reader, &root) == XW_OK);
    string_field(root, "bsxpc_SEL", "sceneID:updateWithSettingsDiff:transitionContext:completion:");
    assert(field(root, "bsxpc_CID", XW_TYPE_UINT64).u64 == workspace_cid);
    assert(field(root, "bsxpc_CIDr", XW_TYPE_BOOL).boolean);
    assert(xw_dict_find_v(&root, "bsxpc", &unused) == XW_ERR_NOT_FOUND);
    assert(xw_dict_find_v(&root, "bsxpc_context", &unused) == XW_ERR_NOT_FOUND);
    assert(xw_dict_find_v(&root, "4", &unused) == XW_ERR_NOT_FOUND);
    xw_value identity = field(root, "1", XW_TYPE_DICTIONARY);
    string_field(identity, "bsx_class", "FBSSceneIdentity");
    string_field(identity, "i", scene_id);
    string_field(identity, "iw", scene_id);
    string_field(identity, "w", "default");
    xw_value diff = field(root, "2", XW_TYPE_DICTIONARY);
    string_field(diff, "bsx_class", "FBSSceneSettingsDiff");
    string_field(diff, "settingsClass", "UIApplicationSceneSettings");
    assert(xw_dict_find_v(&diff, "otherDiff", &unused) == XW_ERR_NOT_FOUND);
    xw_value main = field(diff, "mainDiff", XW_TYPE_DICTIONARY);
    string_field(main, "bsx_class", "BSKeyedSettingsDiff");
    if (sends % 2 == 0) {
        xw_value key = item(field(main, "_flagRemovals", XW_TYPE_ARRAY), 0, 1, XW_TYPE_STRING);
        assert(strcmp((const char *)key.ptr, "foreground") == 0);
        assert(xw_dict_find_v(&main, "_changes", &unused) == XW_ERR_NOT_FOUND);
    } else {
        assert(xw_dict_find_v(&main, "_flagRemovals", &unused) == XW_ERR_NOT_FOUND);
        xw_value changes = field(main, "_changes", XW_TYPE_DICTIONARY);
        string_field(changes, "bsx_class", "BSMutableKeyedSettings");
        xw_value key = item(field(changes, "BSKeys", XW_TYPE_ARRAY), 0, 1, XW_TYPE_STRING);
        assert(strcmp((const char *)key.ptr, "foreground") == 0);
        assert(xw_dict_find_v(&changes, "objects", &unused) == XW_ERR_NOT_FOUND);
        xw_value flag = item(field(changes, "flags", XW_TYPE_ARRAY), 0, 1, XW_TYPE_ARRAY);
        assert(item(flag, 0, 2, XW_TYPE_UINT64).u64 == 0x2a71e1c084937645ULL);
        assert(item(flag, 1, 2, XW_TYPE_BOOL).boolean);
    }
    string_field(field(root, "3", XW_TYPE_DICTIONARY), "bsx_class", "UIApplicationSceneTransitionContext");
    if (fail_next_send) {
        fail_next_send = 0;
        return MACH_SEND_TIMED_OUT;
    }
    ++sends;
    return MACH_MSG_SUCCESS;
}

static void workspace(xw_builder *request) {
    uint8_t reply[256];
    xw_builder b;
    xw_reader rd;
    assert(xw_dict_end(request) == XW_OK);
    assert(xw_reader_init(&rd, request->buf, xw_builder_len(request), request->descs, request->ndescs) == XW_OK);
    assert(xw_builder_init(&b, reply, sizeof(reply)) == XW_OK);
    assert(fakeboard_svchost_handler(&rd, &b, NULL) == XW_OK);
}

static void client_settings(uint64_t cid, const char *identifier) {
    uint8_t buf[512];
    xw_builder b;
    assert(xw_builder_init(&b, buf, sizeof(buf)) == XW_OK && xw_dict_begin(&b) == XW_OK);
    xw_dict_add_string(&b, "bsxpc_SEL", "sceneID:didUpdateClientSettingsWithDiff:transitionContext:completion:");
    xw_dict_add_uint64(&b, "bsxpc_CID", cid);
    xw_dict_add_dict_begin(&b, "1");
    xw_dict_add_string(&b, "bsx_class", "FBSSceneIdentity");
    xw_dict_add_string(&b, "i", identifier);
    xw_dict_end(&b);
    workspace(&b);
}

static void unrelated_endpoint(void) {
    uint8_t buf[128];
    xw_builder b;
    assert(xw_builder_init(&b, buf, sizeof(buf)) == XW_OK && xw_dict_begin(&b) == XW_OK);
    xw_dict_add_string(&b, "bundleID", "unrelated");
    xw_dict_add_mach_send(&b, "endpoint", workspace_endpoint + 1, MACH_MSG_TYPE_COPY_SEND);
    workspace(&b);
}

static void connect_workspace(void) {
    uint8_t buf[1024];
    xw_builder b;
    assert(xw_builder_init(&b, buf, sizeof(buf)) == XW_OK && xw_dict_begin(&b) == XW_OK);
    xw_dict_add_string(&b, "bsxpc", "connect");
    xw_dict_add_uint64(&b, "bsxpc_CID", workspace_cid);
    xw_dict_add_string(&b, "bundleID", "com.ioswine.scene-test");
    xw_dict_add_mach_send(&b, "endpoint", workspace_endpoint, MACH_MSG_TYPE_COPY_SEND);
    xw_dict_add_dict_begin(&b, "bsxpc_context");
    xw_dict_add_dict_begin(&b, "message");
    xw_dict_add_string(&b, "s", FB_SVC_WORKSPACE_SERVICE);
    xw_dict_end(&b);
    xw_dict_end(&b);
    workspace(&b);
    _Alignas(mach_msg_header_t) uint8_t callout[8192];
    uint32_t len, id;
    assert(fakeboard_next_callout(callout, sizeof(callout), &len, &id) == 1);
    assert(((mach_msg_header_t *)callout)->msgh_remote_port == workspace_endpoint);
    assert(fakeboard_scene_state() == FB_SCENE_CREATING);
}

static void visibility(uint64_t epoch, uint64_t revision, uint32_t state) {
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_VISIBILITY_PAYLOAD_SIZE];
    isws_visibility_t value = {.epoch = epoch, .revision = revision, .state = state};
    isws_encode_header(msg, ISWS_MSG_VISIBILITY, 0, ISWS_VISIBILITY_PAYLOAD_SIZE);
    assert(isws_encode_visibility(msg + ISWS_HEADER_SIZE, ISWS_VISIBILITY_PAYLOAD_SIZE, &value));
    assert(present_test_feed(msg, sizeof(msg)) == 0);
}

static void focus(uint32_t gained) {
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_FOCUS_PAYLOAD_SIZE];
    isws_focus_t value = {.focused = gained};
    isws_encode_header(msg, ISWS_MSG_FOCUS, 0, ISWS_FOCUS_PAYLOAD_SIZE);
    assert(isws_encode_focus(msg + ISWS_HEADER_SIZE, ISWS_FOCUS_PAYLOAD_SIZE, &value));
    assert(present_test_feed(msg, sizeof(msg)) == 0);
    present_event_t event;
    assert(present_poll_event(&event) && event.kind == PRESENT_EV_FOCUS && event.u.focus.focused == gained);
}

static void poll_idle(void) {
    present_event_t event;
    assert(!present_poll_event(&event));
}

int main(void) {
    g_s.visibility_subscribed = 1;
    assert(fakeboard_init() == KERN_SUCCESS);
    connect_workspace();
    client_settings(workspace_cid + 1, scene_id);
    client_settings(workspace_cid, "other-scene");
    assert(fakeboard_scene_state() == FB_SCENE_CREATING);
    client_settings(workspace_cid, scene_id);
    unrelated_endpoint(); /* late connection must not retarget the live scene */
    visibility(7, 1, ISWS_VISIBILITY_STARTED);
    poll_idle();
    assert(!sends && fakeboard_scene_state() == FB_SCENE_FOREGROUND);
    focus(0);
    focus(1);
    assert(!sends);

    visibility(7, 2, ISWS_VISIBILITY_STOPPED);
    isws_visibility_t snapshot;
    assert(present_get_visibility(&snapshot) && snapshot.state == ISWS_VISIBILITY_STOPPED);
    fail_next_send = 1;
    poll_idle();
    assert(!sends && fakeboard_scene_state() == FB_SCENE_FOREGROUND);
    poll_idle();
    assert(sends == 1 && fakeboard_scene_state() == FB_SCENE_BACKGROUND);
    visibility(7, 2, ISWS_VISIBILITY_STOPPED);
    visibility(7, 1, ISWS_VISIBILITY_STARTED); /* stale */
    visibility(8, 1, ISWS_VISIBILITY_STOPPED); /* reconnect replay */
    focus(1);
    poll_idle();
    assert(sends == 1 && fakeboard_scene_state() == FB_SCENE_BACKGROUND);
    visibility(8, 2, ISWS_VISIBILITY_STARTED);
    poll_idle();
    assert(sends == 2 && fakeboard_scene_state() == FB_SCENE_FOREGROUND);
    visibility(8, 3, ISWS_VISIBILITY_STOPPED);
    visibility(8, 4, ISWS_VISIBILITY_STARTED);
    poll_idle();
    assert(sends == 4 && fakeboard_scene_state() == FB_SCENE_FOREGROUND);

    assert(fakeboard_scene_invalidate() == KERN_SUCCESS);
    _Alignas(mach_msg_header_t) uint8_t queued[8192];
    uint32_t len, id;
    assert(fakeboard_next_callout(queued, sizeof(queued), &len, &id) == 1);
    visibility(8, 5, ISWS_VISIBILITY_STOPPED);
    poll_idle();
    connect_workspace(); /* first retained state for the new scene is STOP */
    poll_idle();
    assert(sends == 4 && fakeboard_scene_state() == FB_SCENE_CREATING);
    client_settings(workspace_cid, scene_id);
    poll_idle();
    assert(sends == 5 && fakeboard_scene_state() == FB_SCENE_BACKGROUND);
    puts("PASS fakeboard_visibility: five ordered diffs; launch, idle retry, focus, reconnect and early STOP");
}
