/* containermanager_test.c: host test for com.apple.containermanagerd (.system). */
#define _GNU_SOURCE
#include <assert.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "containermanager.h"
#include "container.h"
#include "svchost.h"
#include "xpcwire.h"

int g_ipc_trace = 0;

static char g_env_home[512];
static char g_main_bundle_id[128] = "com.reddit.Reddit";
static const char *g_test_ent_xml = NULL;

const char *lsk_getenv(const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "CFFIXED_USER_HOME") || !strcmp(name, "HOME"))
        return g_env_home[0] ? g_env_home : NULL;
    return NULL;
}

const char *lsd_main_bundle_id(void) { return g_main_bundle_id; }
uint32_t _getuid(void) { return 501; }

int lsd_csops_self(int pid, uint32_t ops, void *useraddr, size_t usersize,
                   const void *token, int *err_out) {
    (void)pid; (void)token;
    if (!g_test_ent_xml || ops != 7u) return 0;
    size_t xml_len = strlen(g_test_ent_xml);
    uint32_t blen = (uint32_t)(8u + xml_len);
    uint8_t hdr[8] = {
        0xfa, 0xde, 0x71, 0x71,
        (uint8_t)(blen >> 24), (uint8_t)(blen >> 16), (uint8_t)(blen >> 8), (uint8_t)blen
    };
    if (!useraddr || usersize < 8u) { *err_out = 34; return 1; }
    if (usersize < blen) {
        memcpy(useraddr, hdr, 8u);
        *err_out = 34;
        return 1;
    }
    memcpy(useraddr, hdr, 8u);
    memcpy((uint8_t *)useraddr + 8u, g_test_ent_xml, xml_len);
    *err_out = 0;
    return 1;
}

static char g_registered_names[4][64];
static int g_registered_count = 0;

int svchost_register(const char *name, svchost_handler_t fn, void *ctx, uint32_t *port_out) {
    (void)fn; (void)ctx;
    assert(g_registered_count < 4);
    snprintf(g_registered_names[g_registered_count], sizeof(g_registered_names[0]), "%s", name);
    g_registered_count++;
    if (port_out) *port_out = (uint32_t)(0x900 + g_registered_count);
    return 0;
}

static void run_request(const uint8_t *req_buf, size_t req_len,
                        uint8_t *rep_buf, size_t rep_cap, size_t *rep_len_out) {
    xw_reader r;
    assert(xw_reader_init(&r, req_buf, (uint32_t)req_len, NULL, 0) == XW_OK);
    xw_builder b;
    assert(xw_builder_init(&b, rep_buf, rep_cap) == XW_OK);
    assert(containermanager_svchost_handler(&r, &b, NULL) == 0);
    *rep_len_out = b.len;
}

static void check_group_query(uint64_t cls, const char *bucket) {
    const char *ids[] = {"group.ph.telegra.Telegraph", "group.com.reddit.Reddit"};
    uint8_t req[512], rep[SVCHOST_MAX_REPLY_BODY];
    size_t len;
    xw_builder b;
    assert(!xw_builder_init(&b, req, sizeof(req)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "Command", CM_CMD_QUERY));
    assert(!xw_dict_add_uint64(&b, "ContainerClass", cls));
    assert(!xw_dict_add_uint64(&b, "Flags", CM_QUERY_FLAG_CREATE));
    assert(!xw_dict_add_array_begin(&b, "GroupIdentifiers"));
    for (size_t i = 0; i < 2; i++) assert(!xw_add_string(&b, ids[i]));
    assert(!xw_array_end(&b) && !xw_dict_end(&b));
    run_request(req, b.len, rep, sizeof(rep), &len);
    xw_reader rd;
    xw_value v;
    assert(!xw_reader_init(&rd, rep, len, NULL, 0));
    assert(!xw_dict_find(&rd, "ReplyContainerSet", &v));
    assert(v.type == XW_TYPE_DATA && v.len > 120 && v.ptr[8] == 2);
    assert(!memcmp(v.ptr + 72, "SROM", 4));
    assert(memcmp(v.ptr + 24, v.ptr + 48, 16)); /* different UUIDs */
    const uint8_t *offsets = v.ptr + 96, *strings = offsets + 24;
    for (unsigned i = 0; i < 2; ++i) {
        /* Path is slot 3 of 6, offsets packed MSB-first in LE u64s. */
        unsigned slot = i * 6 + 3;
        unsigned byte = (slot / 4) * 8 + (3 - slot % 4) * 2;
        unsigned off = offsets[byte] | (unsigned)offsets[byte + 1] << 8;
        char path[768];
        snprintf(path, sizeof(path), "%s/Library/SharedResources/%s/%s", g_env_home, bucket, ids[i]);
        assert(120 + off + strlen(path) + 1 <= v.len);
        assert(!strcmp((const char *)strings + off, path));
        assert(!access(path, F_OK));
    }
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

static void check_invalid_batch(size_t count, const char *last, uint64_t expected_error) {
    uint8_t req[512], rep[SVCHOST_MAX_REPLY_BODY];
    xw_builder b;
    assert(!xw_builder_init(&b, req, sizeof(req)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "Command", CM_CMD_QUERY));
    assert(!xw_dict_add_uint64(&b, "ContainerClass", CM_CLASS_APP_GROUP));
    assert(!xw_dict_add_uint64(&b, "Flags", CM_QUERY_FLAG_CREATE));
    assert(!xw_dict_add_array_begin(&b, "GroupIdentifiers"));
    for (size_t i = 1; i < count; ++i) assert(!xw_add_string(&b, "group.uncreated"));
    assert(!xw_add_string(&b, last) && !xw_array_end(&b) && !xw_dict_end(&b));
    size_t len;
    run_request(req, b.len, rep, sizeof(rep), &len);
    xw_reader rd;
    xw_value err, code;
    uint64_t value;
    assert(!xw_reader_init(&rd, rep, len, NULL, 0));
    assert(!xw_dict_find(&rd, "ReplyErrorExtended", &err));
    assert(!xw_dict_find_v(&err, "ErrorType", &code));
    assert(!xw_as_uint64(&code, &value) && value == expected_error);
    char path[640];
    snprintf(path, sizeof(path), "%s/Library/SharedResources/AppGroups/group.uncreated", g_env_home);
    assert(access(path, F_OK) == -1);
}

int main(void) {
    char tmp[] = "build/cm-test-XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    char *root = realpath(tmp, NULL);
    assert(root && strlen(root) < sizeof(g_env_home));
    strcpy(g_env_home, root);
    free(root);

    /* 1. Identifier validation positive & negative controls */
    assert(containermanager_valid_identifier("group.com.reddit.Reddit") == 1);
    assert(containermanager_valid_identifier("group.app_1-2.test") == 1);
    assert(containermanager_valid_identifier("") == 0);
    assert(containermanager_valid_identifier(NULL) == 0);
    assert(containermanager_valid_identifier("..") == 0);
    assert(containermanager_valid_identifier("../escape") == 0);
    assert(containermanager_valid_identifier("group.a..b") == 0);
    assert(containermanager_valid_identifier(".hidden") == 0);
    assert(containermanager_valid_identifier("-dash") == 0);
    assert(containermanager_valid_identifier("a/b") == 0);
    assert(containermanager_valid_identifier("trailing.") == 0);

    /* 2. Registration of both Mach services */
    containermanager_reset();
    assert(containermanager_init() == 0);
    assert(g_registered_count == 2);
    assert(!strcmp(g_registered_names[0], CM_SVC_USER));
    assert(!strcmp(g_registered_names[1], CM_SVC_SYSTEM));

    /* 3. Command 38: app group path creation + seed Library/Application Support */
    uint8_t req[1024], rep[2048];
    size_t rep_len = 0;
    xw_builder b;
    assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK);
    assert(xw_dict_begin(&b) == XW_OK);
    assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
    assert(xw_dict_add_string(&b, "Identifier", "group.com.reddit.Reddit") == XW_OK);
    assert(xw_dict_end(&b) == XW_OK);
    run_request(req, b.len, rep, sizeof(rep), &rep_len);

    xw_reader rr;
    assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
    xw_value v, mv, pv;
    const char *path = NULL;
    uint32_t plen = 0;
    assert(xw_dict_find(&rr, "ContainerMetadata", &mv) == XW_OK);
    assert(xw_dict_find_v(&mv, "ContainerMetadataPath", &pv) == XW_OK);
    assert(xw_as_string(&pv, &path, &plen) == XW_OK && path && strstr(path, "AppGroups/group.com.reddit.Reddit"));
    struct stat st;
    assert(stat(path, &st) == 0 && S_ISDIR(st.st_mode));
    char appsup[640];
    snprintf(appsup, sizeof(appsup), "%s/Library/Application Support", path);
    assert(stat(appsup, &st) == 0 && S_ISDIR(st.st_mode));

    /* 4. Command 38 traversal rejection */
    assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK);
    assert(xw_dict_begin(&b) == XW_OK);
    assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
    assert(xw_dict_add_string(&b, "Identifier", "../../etc") == XW_OK);
    assert(xw_dict_end(&b) == XW_OK);
    run_request(req, b.len, rep, sizeof(rep), &rep_len);
    assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
    assert(xw_dict_find(&rr, "ReplyErrorExtended", &v) == XW_OK);

    /* 5. Command 39: frozenset ("CSet" + "SROM") query for app group */
    assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK);
    assert(xw_dict_begin(&b) == XW_OK);
    assert(xw_dict_add_uint64(&b, "Command", CM_CMD_QUERY) == XW_OK);
    assert(xw_dict_add_uint64(&b, "ContainerClass", CM_CLASS_APP_GROUP) == XW_OK);
    assert(xw_dict_add_uint64(&b, "Flags", CM_QUERY_FLAG_CREATE) == XW_OK);
    assert(xw_dict_add_array_begin(&b, "GroupIdentifiers") == XW_OK);
    assert(xw_add_string(&b, "group.com.reddit.Reddit") == XW_OK);
    assert(xw_array_end(&b) == XW_OK);
    assert(xw_dict_end(&b) == XW_OK);
    run_request(req, b.len, rep, sizeof(rep), &rep_len);
    assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
    const uint8_t *fset = NULL;
    uint32_t flen = 0, ool_desc = 0;
    assert(xw_dict_find(&rr, "ReplyContainerSet", &v) == XW_OK);
    assert(xw_as_data(&v, &fset, &flen, &ool_desc) == XW_OK && flen > 48);
    assert(memcmp(fset, "CSet", 4) == 0);
    assert(memcmp(fset + 48, "SROM", 4) == 0);
    check_group_query(CM_CLASS_APP_GROUP, "AppGroups");
    check_group_query(CM_CLASS_SYSTEM_GROUP, "SystemGroups");
    check_invalid_batch(2, "../bad", CM_ERR_INVALID_IDENT);
    check_invalid_batch(CM_MAX_QUERY_RESULTS + 1, "group.last", CM_ERR_INVALID_PARAMS);

    /* 6. Command 45: NOT_CONTAINERIZED */
    assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK);
    assert(xw_dict_begin(&b) == XW_OK);
    assert(xw_dict_add_uint64(&b, "Command", CM_CMD_INIT) == XW_OK);
    assert(xw_dict_end(&b) == XW_OK);
    run_request(req, b.len, rep, sizeof(rep), &rep_len);
    assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
    assert(xw_dict_find(&rr, "ReplyErrorExtended", &v) == XW_OK);
    uint64_t etype = 0;
    assert(xw_dict_find_v(&v, "ErrorType", &pv) == XW_OK && xw_as_uint64(&pv, &etype) == XW_OK);
    assert(etype == CM_ERR_NOT_CONTAINERIZED);

    /* 7. Symlink refusal on AppGroups leaf */
    char sym[640];
    snprintf(sym, sizeof(sym), "%s/Library/SharedResources/AppGroups/group.symlink.evil", tmp);
    assert(symlink("/tmp", sym) == 0);
    assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK);
    assert(xw_dict_begin(&b) == XW_OK);
    assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
    assert(xw_dict_add_string(&b, "Identifier", "group.symlink.evil") == XW_OK);
    assert(xw_dict_end(&b) == XW_OK);
    run_request(req, b.len, rep, sizeof(rep), &rep_len);
    assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
    assert(xw_dict_find(&rr, "ReplyErrorExtended", &v) == XW_OK);

    /* A registered root may itself have multiple components. A symlink in
     * the middle is rejected before the missing leaf could be created. */
    char alias[640], registered[700], unexpected[640];
    snprintf(alias, sizeof(alias), "%s/alias", g_env_home);
    snprintf(registered, sizeof(registered), "%s/missing", alias);
    snprintf(unexpected, sizeof(unexpected), "%s/missing", g_env_home);
    assert(!symlink(g_env_home, alias));
    assert(!container_set_group("group.symlink.evil", registered));
    run_request(req, b.len, rep, sizeof(rep), &rep_len);
    assert(!xw_reader_init(&rr, rep, rep_len, NULL, 0));
    assert(!xw_dict_find(&rr, "ReplyErrorExtended", &v));
    assert(access(unexpected, F_OK) == -1);

    /* 8. Instagram/Meta App Group deterministic paths, UUIDs, subdirs, traversal,
     *    entitlement enumeration, lookup-only creation, and container isolation. */
    {
        /* Deterministic path + existed flag + UUID + all standard subdirs. */
        assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
        assert(xw_dict_add_string(&b, "Identifier", "group.com.burbn.instagram") == XW_OK);
        assert(xw_dict_end(&b) == XW_OK);
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        xw_value uv, ev;
        const uint8_t *uuid1 = NULL;
        int existed = -1;
        assert(xw_dict_find(&rr, "ContainerUUID", &uv) == XW_OK && uv.type == XW_TYPE_UUID);
        uuid1 = uv.ptr;
        uint8_t saved_uuid[16];
        memcpy(saved_uuid, uuid1, 16);
        assert(xw_dict_find(&rr, "ContainerMetadata", &mv) == XW_OK);
        assert(xw_dict_find_v(&mv, "ContainerMetadataPath", &pv) == XW_OK);
        assert(xw_as_string(&pv, &path, &plen) == XW_OK);
        char expect_path[768];
        snprintf(expect_path, sizeof(expect_path), "%s/Library/SharedResources/AppGroups/group.com.burbn.instagram", g_env_home);
        assert(!strcmp(path, expect_path));
        assert(xw_dict_find_v(&mv, "ContainerMetadataExisted", &ev) == XW_OK && xw_as_bool(&ev, &existed) == XW_OK && existed == 0);
        const char *subs[] = {"Library/Caches", "Library/Preferences", "Library/Application Support", "tmp"};
        for (size_t i = 0; i < sizeof(subs)/sizeof(subs[0]); ++i) {
            char sub[832];
            snprintf(sub, sizeof(sub), "%s/%s", expect_path, subs[i]);
            assert(stat(sub, &st) == 0 && S_ISDIR(st.st_mode));
        }

        /* Repeat lookup returns identical deterministic path/UUID and Existed=1. */
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        assert(xw_dict_find(&rr, "ContainerUUID", &uv) == XW_OK && !memcmp(uv.ptr, saved_uuid, 16));
        assert(xw_dict_find(&rr, "ContainerMetadata", &mv) == XW_OK);
        assert(xw_dict_find_v(&mv, "ContainerMetadataExisted", &ev) == XW_OK && xw_as_bool(&ev, &existed) == XW_OK && existed == 1);

        /* Exhaustive traversal & bad-character rejection on Command 38. */
        char overlong[CM_MAX_IDENT + 2];
        memset(overlong, 'a', sizeof(overlong) - 1);
        overlong[sizeof(overlong) - 1] = '\0';
        const char *bad_ids[] = {
            "", ".", "..", "../escape", "../../etc", "group.a/b", "group.a\\b",
            "group.a..b", ".hidden", "-dash", "trailing.", "group.a%2fb",
            "group space", overlong
        };
        for (size_t i = 0; i < sizeof(bad_ids)/sizeof(bad_ids[0]); ++i) {
            assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
            assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
            assert(xw_dict_add_string(&b, "Identifier", bad_ids[i]) == XW_OK);
            assert(xw_dict_end(&b) == XW_OK);
            run_request(req, b.len, rep, sizeof(rep), &rep_len);
            assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
            assert(xw_dict_find(&rr, "ReplyErrorExtended", &v) == XW_OK);
            uint64_t et = 0;
            assert(xw_dict_find_v(&v, "ErrorType", &pv) == XW_OK && xw_as_uint64(&pv, &et) == XW_OK);
            assert(et == CM_ERR_INVALID_IDENT);
        }

        /* Embedded NUL in XPC string ("group.ok\0/../etc") must be rejected. */
        {
            assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
            assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
            assert(xw_dict_add_string(&b, "Identifier", "group.ok@/../etc") == XW_OK);
            assert(xw_dict_end(&b) == XW_OK);
            uint8_t *nul_spot = memchr(req + 8, '@', b.len - 8);
            assert(nul_spot != NULL);
            *nul_spot = '\0';
            xw_reader er;
            if (xw_reader_init(&er, req, (uint32_t)b.len, NULL, 0) == XW_OK) {
                xw_builder eb;
                assert(xw_builder_init(&eb, rep, sizeof(rep)) == XW_OK);
                assert(containermanager_svchost_handler(&er, &eb, NULL) == 0);
                assert(xw_reader_init(&rr, rep, (uint32_t)eb.len, NULL, 0) == XW_OK);
                assert(xw_dict_find(&rr, "ReplyErrorExtended", &v) == XW_OK);
            }
            char nope[768];
            snprintf(nope, sizeof(nope), "%s/Library/SharedResources/AppGroups/group.ok", g_env_home);
            assert(access(nope, F_OK) == -1);
        }

        /* Regular file blocking AppGroups/<id> is refused cleanly. */
        char regfile[768];
        snprintf(regfile, sizeof(regfile), "%s/Library/SharedResources/AppGroups/group.notadir", g_env_home);
        FILE *fp = fopen(regfile, "w");
        assert(fp && fclose(fp) == 0);
        assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
        assert(xw_dict_add_string(&b, "Identifier", "group.notadir") == XW_OK);
        assert(xw_dict_end(&b) == XW_OK);
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        assert(xw_dict_find(&rr, "ReplyErrorExtended", &v) == XW_OK);

        /* Entitlement-driven App Group enumeration (unfiltered + self-bundle + lookup-only). */
        static const char ig_ent[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<plist version=\"1.0\"><dict>"
            "<key>com.apple.security.application-groups</key><array>"
            "<string>group.com.burbn.ig_ent1</string>"
            "<string>../evil.escape</string>"
            "<string>group.com.burbn.ig_ent1</string>"
            "<string>group.com.facebook.ig_ent2</string>"
            "</array></dict></plist>";
        snprintf(g_main_bundle_id, sizeof(g_main_bundle_id), "com.burbn.instagram");
        g_test_ent_xml = ig_ent;

        /* Unfiltered Command 39 (Class=AppGroup, no GroupIdentifiers) -> returns both valid entitled groups. */
        assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Command", CM_CMD_QUERY) == XW_OK);
        assert(xw_dict_add_uint64(&b, "ContainerClass", CM_CLASS_APP_GROUP) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Flags", CM_QUERY_FLAG_CREATE) == XW_OK);
        assert(xw_dict_end(&b) == XW_OK);
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        assert(xw_dict_find(&rr, "ReplyContainerSet", &v) == XW_OK);
        assert(v.type == XW_TYPE_DATA && v.len > 96 && v.ptr[8] == 2);
        snprintf(expect_path, sizeof(expect_path), "%s/Library/SharedResources/AppGroups/group.com.burbn.ig_ent1", g_env_home);
        assert(stat(expect_path, &st) == 0 && S_ISDIR(st.st_mode));
        snprintf(expect_path, sizeof(expect_path), "%s/Library/SharedResources/AppGroups/group.com.facebook.ig_ent2", g_env_home);
        assert(stat(expect_path, &st) == 0 && S_ISDIR(st.st_mode));

        /* Command 39 with IdentifiersArray=[main_bundle_id] expands to entitled App Groups. */
        assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Command", CM_CMD_QUERY) == XW_OK);
        assert(xw_dict_add_uint64(&b, "ContainerClass", CM_CLASS_APP_GROUP) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Flags", CM_QUERY_FLAG_CREATE) == XW_OK);
        assert(xw_dict_add_array_begin(&b, "IdentifiersArray") == XW_OK);
        assert(xw_add_string(&b, "com.burbn.instagram") == XW_OK);
        assert(xw_array_end(&b) == XW_OK && xw_dict_end(&b) == XW_OK);
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        assert(xw_dict_find(&rr, "ReplyContainerSet", &v) == XW_OK && v.ptr[8] == 2);

        /* Lookup-only (Flags=0): entitled group creates on demand; unentitled misses without mkdir. */
        static const char ig_ent_lookup[] =
            "<plist version=\"1.0\"><dict>"
            "<key>com.apple.security.application-groups</key><array>"
            "<string>group.com.burbn.lookup_only</string>"
            "</array></dict></plist>";
        g_test_ent_xml = ig_ent_lookup;
        assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Command", CM_CMD_QUERY) == XW_OK);
        assert(xw_dict_add_uint64(&b, "ContainerClass", CM_CLASS_APP_GROUP) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Flags", 0ULL) == XW_OK);
        assert(xw_dict_add_array_begin(&b, "GroupIdentifiers") == XW_OK);
        assert(xw_add_string(&b, "group.com.burbn.lookup_only") == XW_OK);
        assert(xw_add_string(&b, "group.com.other.unentitled") == XW_OK);
        assert(xw_array_end(&b) == XW_OK && xw_dict_end(&b) == XW_OK);
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        assert(xw_dict_find(&rr, "ReplyContainerSet", &v) == XW_OK && v.ptr[8] == 1);
        snprintf(expect_path, sizeof(expect_path), "%s/Library/SharedResources/AppGroups/group.com.burbn.lookup_only", g_env_home);
        assert(stat(expect_path, &st) == 0 && S_ISDIR(st.st_mode));
        snprintf(expect_path, sizeof(expect_path), "%s/Library/SharedResources/AppGroups/group.com.other.unentitled", g_env_home);
        assert(access(expect_path, F_OK) == -1);
        g_test_ent_xml = NULL;

        /* Container isolation between two different app $HOME directories. */
        char home_b[640];
        snprintf(home_b, sizeof(home_b), "%s/appB", g_env_home);
        assert(mkdir(home_b, 0700) == 0);
        assert(container_set_home(home_b) == XW_OK);
        assert(xw_builder_init(&b, req, sizeof(req)) == XW_OK && xw_dict_begin(&b) == XW_OK);
        assert(xw_dict_add_uint64(&b, "Command", CM_CMD_APP_GROUP_PATH) == XW_OK);
        assert(xw_dict_add_string(&b, "Identifier", "group.com.burbn.instagram") == XW_OK);
        assert(xw_dict_end(&b) == XW_OK);
        run_request(req, b.len, rep, sizeof(rep), &rep_len);
        assert(xw_reader_init(&rr, rep, (uint32_t)rep_len, NULL, 0) == XW_OK);
        assert(xw_dict_find(&rr, "ContainerMetadata", &mv) == XW_OK);
        assert(xw_dict_find_v(&mv, "ContainerMetadataPath", &pv) == XW_OK);
        assert(xw_as_string(&pv, &path, &plen) == XW_OK);
        snprintf(expect_path, sizeof(expect_path), "%s/Library/SharedResources/AppGroups/group.com.burbn.instagram", home_b);
        assert(!strcmp(path, expect_path));
        assert(xw_dict_find_v(&mv, "ContainerMetadataExisted", &ev) == XW_OK && xw_as_bool(&ev, &existed) == XW_OK && existed == 0);
        assert(container_set_home(g_env_home) == XW_OK);
    }

    assert(!nftw(tmp, remove_entry, 16, FTW_DEPTH | FTW_PHYS));
    puts("PASS containermanager_test");
    return 0;
}
