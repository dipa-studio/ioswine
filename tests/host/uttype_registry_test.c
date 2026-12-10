/* uttype_registry_test.c - host test for the UTType tag lookup fallback (085).
 *
 * A fake Objective-C runtime stands in for UniformTypeIdentifiers with
 * no LaunchServices database: the stock +typeWithFilenameExtension:...
 * returns nil (the Aidoku crash), +typeWithIdentifier: only knows core
 * constants, +exportedTypeWithIdentifier: / +importedTypeWithIdentifier:
 * only know the app's Info.plist declarations.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../../libsystem_kernel/src/uttype_registry.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---------------- fake runtime ---------------- */

enum { K_CLS_UTTYPE = 1, K_CLS_NSSTRING, K_NSSTRING, K_UTTYPE };
typedef struct { int kind; char s[512]; int bare; } fobj;
static fobj g_pool[1024];
static int g_pool_n;
static int g_mk_bare;
static fobj g_cls_uttype = { K_CLS_UTTYPE, "UTType" };
static fobj g_cls_nsstring = { K_CLS_NSSTRING, "NSString" };

static fobj *mk(int kind, const char *s) {
    if (g_pool_n >= (int)(sizeof g_pool / sizeof g_pool[0])) return NULL;
    fobj *o = &g_pool[g_pool_n++];
    o->kind = kind;
    o->bare = g_mk_bare;
    snprintf(o->s, sizeof o->s, "%s", s);
    return o;
}

typedef struct { const char *name; void *imp; } fmethod;
static void *stock_ext_conf(void *self, void *sel, void *tag, void *sup);
static void *stock_ext(void *self, void *sel, void *tag);
static void *stock_mime_conf(void *self, void *sel, void *tag, void *sup);
static void *stock_mime(void *self, void *sel, void *tag);
static fmethod g_methods[5];
static int g_has_undeclared = 1;   /* +_typeWithIdentifier:allowUndeclared: works */
static int g_undeclared_nil;       /* ... but returns nil (no database) */
static int g_stock_knows_json;     /* stock lookup works for json (database present) */
static int g_missing_msgsend;
static const char *g_env_off;
static int g_core_unavailable;     /* typeWithIdentifier: returns nil */
static int g_exported_bare;        /* exportedTypeWithIdentifier: has no conformance (23G90, no LS db) */
static int g_stock_dyn_bare;       /* stock lookup answers its own bare dyn type (23G90 on zeus) */
static int g_exported_conf_bare;   /* ...conformingToType: does not record conformance either */
static signed char stock_conforms(void *self, void *sel, void *other);
static fmethod g_conf_method;

static const char *g_core_ids[] = {
    "public.data", "public.item", "public.content", "public.json", "public.zip-archive",
    "public.png", "public.jpeg", "com.adobe.pdf", "public.plain-text", "public.text",
    "public.archive", "public.image", "public.mpeg-4", "com.apple.property-list",
    "public.html", "public.mp3", NULL
};
static const char *g_exported[8];
static const char *g_imported[8];

static void reset_methods(void) {
    g_methods[0] = (fmethod){ "typeWithFilenameExtension:conformingToType:", (void *)stock_ext_conf };
    g_methods[1] = (fmethod){ "typeWithFilenameExtension:", (void *)stock_ext };
    g_methods[2] = (fmethod){ "typeWithMIMEType:conformingToType:", (void *)stock_mime_conf };
    g_methods[3] = (fmethod){ "typeWithMIMEType:", (void *)stock_mime };
    g_methods[4] = (fmethod){ "_typeWithIdentifier:allowUndeclared:", NULL };
    g_conf_method = (fmethod){ "conformsToType:", (void *)stock_conforms };
}

static void *f_getClass(const char *n) {
    if (!strcmp(n, "UTType")) return &g_cls_uttype;
    if (!strcmp(n, "NSString")) return &g_cls_nsstring;
    return NULL;
}
static void *f_sel(const char *n) { return (void *)n; }
static void *f_getClassMethod(void *cls, void *sel) {
    if (cls != &g_cls_uttype) return NULL;
    for (int i = 0; i < 5; i++) {
        if (strcmp(g_methods[i].name, (const char *)sel)) continue;
        if (i == 4 && !g_has_undeclared) return NULL;
        return &g_methods[i];
    }
    return NULL;
}
static void *f_getInstanceMethod(void *cls, void *sel) {
    return cls == &g_cls_uttype && !strcmp((const char *)sel, g_conf_method.name) ? &g_conf_method : NULL;
}
static void *f_getImp(void *m) { return ((fmethod *)m)->imp; }
static void *f_setImp(void *m, void *imp) { void *o = ((fmethod *)m)->imp; ((fmethod *)m)->imp = imp; return o; }

static int in_list(const char **l, const char *s) {
    for (int i = 0; l[i]; i++) if (!strcmp(l[i], s)) return 1;
    return 0;
}

static void *f_msg(void *self, void *selp, void *a, void *b) {
    const char *sel = selp;
    fobj *o = self;
    if (o == &g_cls_nsstring && !strcmp(sel, "stringWithUTF8String:"))
        return a ? mk(K_NSSTRING, a) : NULL;
    if (o->kind == K_NSSTRING && !strcmp(sel, "UTF8String")) return o->s;
    if (o->kind == K_UTTYPE && !strcmp(sel, "identifier")) return mk(K_NSSTRING, o->s);
    /* 23G90: a type without a LaunchServices record conforms to nothing. */
    if (o->kind == K_UTTYPE && !strcmp(sel, "conformsToType:")) {
        typedef signed char (*bimp)(void *, void *, void *);
        /* Garbage above the BOOL byte, as objc_msgSend may leave it. */
        return (void *)(uintptr_t)(0xabcd00u | (unsigned char)((bimp)g_conf_method.imp)(o, selp, a));
    }
    if (o == &g_cls_uttype) {
        const char *id = a ? ((fobj *)a)->s : NULL;
        if (!id) return NULL;
        if (!strcmp(sel, "typeWithIdentifier:"))
            return !g_core_unavailable && in_list(g_core_ids, id) ? mk(K_UTTYPE, id) : NULL;
        if (!strcmp(sel, "exportedTypeWithIdentifier:")) {
            g_mk_bare = g_exported_bare;
            fobj *t = in_list(g_exported, id) ? mk(K_UTTYPE, id) : NULL;
            g_mk_bare = 0;
            return t;
        }
        if (!strcmp(sel, "importedTypeWithIdentifier:"))
            return in_list(g_imported, id) ? mk(K_UTTYPE, id) : NULL;
        if (!strcmp(sel, "_typeWithIdentifier:allowUndeclared:")) {
            if (!g_has_undeclared || g_undeclared_nil || (uintptr_t)b != 1) return NULL;
            g_mk_bare = 1;
            fobj *t = !strncmp(id, "dyn.", 4) ? mk(K_UTTYPE, id) : NULL;
            g_mk_bare = 0;
            return t;
        }
        if (!strcmp(sel, "exportedTypeWithIdentifier:conformingToType:")) {
            if (!b) return NULL;
            g_mk_bare = g_exported_conf_bare;
            fobj *t = mk(K_UTTYPE, id);
            g_mk_bare = 0;
            return t;
        }
    }
    fprintf(stderr, "unexpected msgSend %s\n", sel);
    g_fail++;
    return NULL;
}

static signed char stock_conforms(void *self, void *sel, void *other) {
    (void)sel;
    return (!((fobj *)self)->bare && other) ? 1 : 0;
}
static void *stock_ext_conf(void *self, void *sel, void *tag, void *sup) {
    (void)self; (void)sel;
    if (g_stock_dyn_bare && tag) {
        char id[512];
        if (utr_dyn_identifier(sup ? ((fobj *)sup)->s : NULL, UTR_TAG_CLASS_EXTENSION,
                               ((fobj *)tag)->s, id, sizeof id) < 0) return NULL;
        g_mk_bare = 1;
        fobj *t = mk(K_UTTYPE, id);
        g_mk_bare = 0;
        return t;
    }
    if (g_stock_knows_json && tag && !strcmp(((fobj *)tag)->s, "json")) return mk(K_UTTYPE, "public.json");
    return NULL;
}
static void *stock_ext(void *self, void *sel, void *tag) { return stock_ext_conf(self, sel, tag, NULL); }
static void *stock_mime_conf(void *self, void *sel, void *tag, void *sup) {
    (void)self; (void)sel; (void)tag; (void)sup; return NULL;
}
static void *stock_mime(void *self, void *sel, void *tag) { (void)self; (void)sel; (void)tag; return NULL; }

static void *f_dlsym(const char *n) {
    if (!strcmp(n, "objc_getClass")) return (void *)f_getClass;
    if (!strcmp(n, "sel_registerName")) return (void *)f_sel;
    if (!strcmp(n, "class_getClassMethod")) return (void *)f_getClassMethod;
    if (!strcmp(n, "class_getInstanceMethod")) return (void *)f_getInstanceMethod;
    if (!strcmp(n, "method_getImplementation")) return (void *)f_getImp;
    if (!strcmp(n, "method_setImplementation")) return (void *)f_setImp;
    if (!strcmp(n, "objc_msgSend")) return g_missing_msgsend ? NULL : (void *)f_msg;
    return NULL;
}
static const char *f_getenv(const char *n) {
    return !strcmp(n, "IOSWINE_NO_UTTYPE_FALLBACK") ? g_env_off : NULL;
}
static void f_log(const char *m, size_t n) { (void)m; (void)n; }
static const utr_ops_t g_ops = { f_dlsym, f_getenv, f_log };

/* Calls through the currently installed IMP, as objc_msgSend would. */
static fobj *call2(int idx, const char *tag, fobj *sup) {
    typedef void *(*imp2)(void *, void *, void *, void *);
    fobj *t = tag ? mk(K_NSSTRING, tag) : NULL;
    return ((imp2)g_methods[idx].imp)(&g_cls_uttype, (void *)g_methods[idx].name, t, sup);
}
static fobj *call1(int idx, const char *tag) {
    typedef void *(*imp1)(void *, void *, void *);
    fobj *t = tag ? mk(K_NSSTRING, tag) : NULL;
    return ((imp1)g_methods[idx].imp)(&g_cls_uttype, (void *)g_methods[idx].name, t);
}
static fobj *ext(const char *tag, const char *sup) {
    return call2(0, tag, sup ? mk(K_UTTYPE, sup) : NULL);
}

/* ---------------- Info.plist fixture (Aidoku 0.9-4 shape) ---------------- */

static uint8_t g_arena_buf[64 * 1024];
static bp_arena g_arena;

static bp_value *arr_of(const char *const *v) {
    bp_value *a = bp_new(&g_arena, BP_ARRAY);
    for (int i = 0; v[i]; i++) bp_array_append(&g_arena, a, bp_new_string(&g_arena, v[i]));
    return a;
}
static bp_value *decl(const char *id, const char *const *conforms, const char *const *exts,
                      const char *const *mimes) {
    bp_value *d = bp_new(&g_arena, BP_DICT);
    bp_dict_set(&g_arena, d, "UTTypeIdentifier", bp_new_string(&g_arena, id));
    if (conforms) bp_dict_set(&g_arena, d, "UTTypeConformsTo", arr_of(conforms));
    bp_value *spec = bp_new(&g_arena, BP_DICT);
    if (exts) bp_dict_set(&g_arena, spec, "public.filename-extension", arr_of(exts));
    if (mimes) bp_dict_set(&g_arena, spec, "public.mime-type", arr_of(mimes));
    bp_dict_set(&g_arena, d, "UTTypeTagSpecification", spec);
    return d;
}

static bp_value *build_info(void) {
    static const char *const zip[] = { "public.zip-archive", NULL };
    static const char *const plist[] = { "com.apple.property-list", NULL };
    static const char *const arch[] = { "public.archive", NULL };
    static const char *const aix[] = { "aix", "zip", NULL };
    static const char *const aib[] = { "aib", NULL };
    static const char *const cbz[] = { "cbz", NULL };
    static const char *const cbr[] = { "cbr", NULL };
    static const char *const none[] = { NULL };
    static const char *const img[] = { "public.image", NULL };
    static const char *const foo[] = { "foo", NULL };
    static const char *const foomime[] = { "image/x-foo", NULL };
    static const char *const data[] = { "public.data", NULL };
    static const char *const cts[] = { "ctsfoo", NULL };
    bp_arena_init(&g_arena, g_arena_buf, sizeof g_arena_buf);
    bp_value *root = bp_new(&g_arena, BP_DICT);
    bp_dict_set(&g_arena, root, "CFBundleIdentifier", bp_new_string(&g_arena, "app.aidoku.Aidoku"));
    bp_value *ex = bp_new(&g_arena, BP_ARRAY);
    bp_array_append(&g_arena, ex, decl("app.aidoku.Aidoku.aix", zip, aix, NULL));
    bp_array_append(&g_arena, ex, decl("app.aidoku.Aidoku.aib", plist, aib, NULL));
    bp_array_append(&g_arena, ex, decl("vnd.comicbook-zip", zip, cbz, none));
    bp_array_append(&g_arena, ex, decl("vnd.comicbook-rar", arch, cbr, none));
    bp_array_append(&g_arena, ex, decl("org.ioswine.fixture.ctsfoo", data, cts, NULL));
    bp_dict_set(&g_arena, root, "UTExportedTypeDeclarations", ex);
    bp_value *im = bp_new(&g_arena, BP_ARRAY);
    bp_array_append(&g_arena, im, decl("public.url", NULL, NULL, NULL));
    bp_array_append(&g_arena, im, decl("com.example.foo", img, foo, foomime));
    bp_array_append(&g_arena, im, bp_new_string(&g_arena, "not a dict"));
    bp_dict_set(&g_arena, root, "UTImportedTypeDeclarations", im);
    return root;
}

static void setup(const bp_value *info) {
    static const char *const ex[] = { "app.aidoku.Aidoku.aix", "app.aidoku.Aidoku.aib",
                                      "vnd.comicbook-zip", "vnd.comicbook-rar", NULL };
    static const char *const im[] = { "public.url", "com.example.foo", NULL };
    memcpy(g_exported, ex, sizeof ex);
    memcpy(g_imported, im, sizeof im);
    g_pool_n = 0;
    g_has_undeclared = 1;
    g_undeclared_nil = 0;
    g_stock_knows_json = 0;
    g_missing_msgsend = 0;
    g_core_unavailable = 0;
    g_exported_bare = 0;
    g_stock_dyn_bare = 0;
    g_exported_conf_bare = 0;
    g_env_off = NULL;
    reset_methods();
    utr_test_configure(&g_ops, info);
}

static int is(fobj *o, const char *id) { return o && o->kind == K_UTTYPE && !strcmp(o->s, id) && !o->bare; }
static int dyn_payload(fobj *o, const char *payload) {
    char buf[600];
    return o && o->kind == K_UTTYPE && !o->bare && utr_dyn_decode(o->s, buf, sizeof buf) >= 0 && !strcmp(buf, payload);
}

/* ---------------- tests ---------------- */

static void test_dyn_codec(void) {
    char b[600];
    CHECK(utr_dyn_identifier("public.data", UTR_TAG_CLASS_EXTENSION, "sql", b, sizeof b) > 0);
    CHECK(!strcmp(b, "dyn.ah62d4rv4ge81g6pq"));
    CHECK(utr_dyn_identifier("public.text", UTR_TAG_CLASS_EXTENSION, "frob", b, sizeof b) > 0);
    CHECK(!strcmp(b, "dyn.ah62d4r34ge80q6xtqk"));
    CHECK(utr_dyn_identifier(NULL, UTR_TAG_CLASS_EXTENSION, "frob", b, sizeof b) > 0);
    CHECK(!strcmp(b, "dyn.age80q6xtqk"));
    CHECK(utr_dyn_identifier("public.image", UTR_TAG_CLASS_EXTENSION, "mov", b, sizeof b) > 0);
    CHECK(!strcmp(b, "dyn.ah62d4uv4ge804550"));
    CHECK(utr_dyn_identifier("com.example.Borked", "com.example.SpecialType", "foobar", b, sizeof b) > 0);
    CHECK(!strcmp(b, "dyn.ah62d425try1gn8dbrz2g23mskm11e45fqu7gg55rf3w1u2prsb0gnpwxsbw0g4pbrvnhw6dfhzxg855cqf3a"));
    CHECK(utr_dyn_decode("dyn.ah62d4r3qkk7dgtpyqz6hkp42fzxhe55cfvy042phqy1zuppgsm10esvvhzxhe55c", b, sizeof b) > 0);
    CHECK(!strcmp(b, "?0=7,B:3=text/X-frob,image/X-frob:1=frob"));
    /* Escaping round-trips. */
    CHECK(utr_dyn_identifier("public.data", UTR_TAG_CLASS_EXTENSION, "a:b=c,d\\e", b, sizeof b) > 0);
    char d[600];
    CHECK(utr_dyn_decode(b, d, sizeof d) > 0 && !strcmp(d, "?0=6:1=a\\:b\\=c\\,d\\\\e"));
    /* Bounds and garbage. */
    CHECK(utr_dyn_identifier("public.data", UTR_TAG_CLASS_EXTENSION, "sql", b, 10) == -1);
    CHECK(utr_dyn_identifier("public.data", UTR_TAG_CLASS_EXTENSION, "", b, sizeof b) == -1);
    CHECK(utr_dyn_identifier("public.data", NULL, "x", b, sizeof b) == -1);
    CHECK(utr_dyn_identifier("public.data", UTR_TAG_CLASS_EXTENSION, "x", NULL, 0) == -1);
    CHECK(utr_dyn_decode("public.data", d, sizeof d) == -1);
    CHECK(utr_dyn_decode("dyn.aIIII", d, sizeof d) == -1);
    CHECK(utr_dyn_decode("dyn.ah62d4rv4ge81g6pq", d, 3) == -1);
    CHECK(utr_dyn_decode(NULL, d, sizeof d) == -1);
}

static void test_resolve(const bp_value *info) {
    utr_result r;
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "aix", "public.data", &r) == UTR_EXPORTED);
    CHECK(!strcmp(r.identifier, "app.aidoku.Aidoku.aix"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "AIX", NULL, &r) == UTR_EXPORTED);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "cbz", "public.data", &r) == UTR_EXPORTED);
    CHECK(!strcmp(r.identifier, "vnd.comicbook-zip"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "cbz", "public.zip-archive", &r) == UTR_EXPORTED);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "aib", "public.data", &r) == UTR_EXPORTED);
    CHECK(!strcmp(r.identifier, "app.aidoku.Aidoku.aib"));
    /* Core type wins for the shared zip tag. */
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "zip", "public.data", &r) == UTR_SYSTEM);
    CHECK(!strcmp(r.identifier, "public.zip-archive"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "json", "public.data", &r) == UTR_SYSTEM);
    CHECK(!strcmp(r.identifier, "public.json"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "json", "public.text", &r) == UTR_SYSTEM);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "png", "public.image", &r) == UTR_SYSTEM);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "pdf", "public.data", &r) == UTR_SYSTEM);
    CHECK(!strcmp(r.identifier, "com.adobe.pdf"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "txt", "public.data", &r) == UTR_SYSTEM);
    CHECK(!strcmp(r.identifier, "public.plain-text"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_MIME, "application/json", "public.data", &r) == UTR_SYSTEM);
    /* Non-conforming candidates become dynamic, like the record filter. */
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "png", "public.text", &r) == UTR_DYNAMIC);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "cbz", "public.image", &r) == UTR_DYNAMIC);
    /* Imported declarations, extension and MIME. */
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "foo", "public.data", &r) == UTR_IMPORTED);
    CHECK(!strcmp(r.identifier, "com.example.foo"));
    CHECK(utr_resolve(info, UTR_TAG_CLASS_MIME, "image/x-foo", "public.image", &r) == UTR_IMPORTED);
    /* Unknown tags. */
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "qqq", "public.data", &r) == UTR_DYNAMIC);
    char pl[300];
    CHECK(utr_dyn_decode(r.identifier, pl, sizeof pl) > 0 && !strcmp(pl, "?0=6:1=qqq"));
    CHECK(utr_resolve(NULL, UTR_TAG_CLASS_EXTENSION, "aix", "public.data", &r) == UTR_DYNAMIC);
    /* Invalid input. */
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "", "public.data", &r) == UTR_NONE);
    CHECK(r.identifier[0] == 0);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, NULL, "public.data", &r) == UTR_NONE);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, ".zip", "public.data", &r) == UTR_NONE);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "a/b", "public.data", &r) == UTR_NONE);
    CHECK(utr_resolve(info, NULL, "zip", "public.data", &r) == UTR_NONE);
    char long_tag[400];
    memset(long_tag, 'x', sizeof long_tag - 1);
    long_tag[sizeof long_tag - 1] = 0;
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, long_tag, "public.data", &r) == UTR_NONE);
    long_tag[200] = 0;   /* valid tag, but the dyn identifier would not fit */
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, long_tag, "public.data", &r) == UTR_NONE);
    CHECK(utr_resolve(info, UTR_TAG_CLASS_EXTENSION, "x", "public.data", NULL) == UTR_DYNAMIC);
    /* Conformance graph. */
    CHECK(utr_conforms(info, "app.aidoku.Aidoku.aix", "public.data"));
    CHECK(utr_conforms(info, "app.aidoku.Aidoku.aix", "public.item"));
    CHECK(utr_conforms(info, "app.aidoku.Aidoku.aix", "public.archive"));
    CHECK(!utr_conforms(info, "app.aidoku.Aidoku.aix", "public.text"));
    CHECK(utr_conforms(info, "public.json", "public.json"));
    CHECK(!utr_conforms(info, NULL, "public.data"));
    CHECK(!utr_conforms(info, "public.data", ""));
}

static void test_cycle(void) {
    /* A declaration cycle must terminate. */
    static const char *const b[] = { "x.b", NULL };
    static const char *const a[] = { "x.a", NULL };
    static const char *const e[] = { "cyc", NULL };
    bp_arena_init(&g_arena, g_arena_buf, sizeof g_arena_buf);
    bp_value *root = bp_new(&g_arena, BP_DICT);
    bp_value *ex = bp_new(&g_arena, BP_ARRAY);
    bp_array_append(&g_arena, ex, decl("x.a", b, e, NULL));
    bp_array_append(&g_arena, ex, decl("x.b", a, NULL, NULL));
    bp_dict_set(&g_arena, root, "UTExportedTypeDeclarations", ex);
    /* Wrong-typed keys are ignored. */
    bp_dict_set(&g_arena, root, "UTImportedTypeDeclarations", bp_new_string(&g_arena, "bogus"));
    utr_result r;
    CHECK(!utr_conforms(root, "x.a", "public.data"));
    CHECK(utr_resolve(root, UTR_TAG_CLASS_EXTENSION, "cyc", "public.data", &r) == UTR_DYNAMIC);
    CHECK(utr_resolve(root, UTR_TAG_CLASS_EXTENSION, "cyc", "x.b", &r) == UTR_EXPORTED);
}

static void test_hooks(const bp_value *info) {
    setup(info);
    /* Stock behavior without database: the crash. */
    CHECK(ext("aix", "public.data") == NULL);
    CHECK(uttype_registry_install_hooks() == 0);
    CHECK(uttype_registry_install_hooks() == 0);  /* idempotent */
    CHECK(g_methods[0].imp != (void *)stock_ext_conf);

    /* Aidoku AddSourceView / NewSource import / backup import. */
    CHECK(is(ext("aix", "public.data"), "app.aidoku.Aidoku.aix"));
    CHECK(is(ext("cbz", "public.data"), "vnd.comicbook-zip"));
    CHECK(is(ext("aib", "public.data"), "app.aidoku.Aidoku.aib"));
    CHECK(is(ext("foo", "public.data"), "com.example.foo"));
    /* Standard extensions. */
    CHECK(is(ext("json", "public.data"), "public.json"));
    CHECK(is(ext("zip", "public.data"), "public.zip-archive"));
    CHECK(is(ext("png", "public.data"), "public.png"));
    CHECK(is(ext("PDF", "public.data"), "com.adobe.pdf"));
    CHECK(is(ext("txt", "public.data"), "public.plain-text"));
    /* Unknown: dynamic, conforming to the requested supertype. */
    CHECK(dyn_payload(ext("qqq", "public.data"), "?0=6:1=qqq"));
    CHECK(dyn_payload(ext("png", "public.text"), "?0=7:1=png"));
    CHECK(dyn_payload(ext("weird", "com.example.x"), "?0=com.example.x:1=weird"));
    /* Single-argument and MIME variants. */
    CHECK(is(call1(1, "cbz"), "vnd.comicbook-zip"));
    CHECK(is(call2(2, "application/json", mk(K_UTTYPE, "public.data")), "public.json"));
    /* No supertype to declare: the bare allowUndeclared: type is the answer. */
    { fobj *m = call1(3, "application/x-zzz"); char b[600];
      CHECK(m && utr_dyn_decode(m->s, b, sizeof b) >= 0 && !strcmp(b, "?0=6:3=application/x-zzz")); }
    /* Malformed input stays nil, no crash. */
    CHECK(ext(NULL, "public.data") == NULL);
    CHECK(ext("", "public.data") == NULL);
    CHECK(ext(".aix", "public.data") == NULL);
    CHECK(ext("a/b", "public.data") == NULL);
    CHECK(ext("aix", NULL) == NULL);
    CHECK(call1(1, NULL) == NULL);
    CHECK(call1(1, "") == NULL);
    uttype_registry_stats_t st;
    uttype_registry_stats(&st);
    CHECK(st.declared == 5 && st.system == 6 && st.dynamic == 4);
    CHECK(st.rejected == 7 && st.original == 0);

    /* Stock answer is passed through untouched. */
    g_stock_knows_json = 1;
    fobj *j = ext("json", "public.data");
    CHECK(is(j, "public.json"));
    uttype_registry_stats(&st);
    CHECK(st.original == 1);
    g_stock_knows_json = 0;

    /* _typeWithIdentifier:allowUndeclared: nil or missing: exported dyn. */
    g_undeclared_nil = 1;
    CHECK(dyn_payload(ext("qqq", "public.data"), "?0=6:1=qqq"));
    g_has_undeclared = 0;
    CHECK(dyn_payload(ext("qqq", "public.data"), "?0=6:1=qqq"));
    /* Core constant unavailable: dynamic instead of nil. */
    g_core_unavailable = 1;
    CHECK(dyn_payload(ext("json", "public.data"), "?0=6:1=json"));
    /* Declared type not loadable from the bundle: re-declared from the
     * plist with its conformance (086). */
    g_exported[0] = NULL;
    CHECK(is(ext("aix", "public.data"), "app.aidoku.Aidoku.aix"));
    /* Without the plist the answer is still never nil. */
    setup(NULL);
    CHECK(uttype_registry_install_hooks() == 0);
    CHECK(dyn_payload(ext("aix", "public.data"), "?0=6:1=aix"));
    CHECK(dyn_payload(ext("cbz", "public.data"), "?0=6:1=cbz"));
}

static int conforms(fobj *t, const char *sup) {
    return t && ((uintptr_t)f_msg(t, (void *)"conformsToType:", mk(K_UTTYPE, sup), NULL) & 0xffu) != 0;
}

/* 086 PlatformCTS on zeus: declared=0 dyn_conforms=0. Every answer
 * must conform to the requested supertype, not just be non-nil. */
static void test_device_conformance(const bp_value *info) {
    setup(info);
    CHECK(uttype_registry_install_hooks() == 0);
    /* Bare dyn from allowUndeclared: is rejected for the conforming one. */
    CHECK(dyn_payload(ext("zzunknown99", "public.data"), "?0=6:1=zzunknown99"));
    /* Declared type loaded without conformance: re-declared conforming. */
    g_exported_bare = 1;
    { fobj *a = ext("aix", "public.data"), *c = ext("cbz", "public.data");
      CHECK(a && !strcmp(a->s, "app.aidoku.Aidoku.aix") && conforms(a, "public.data"));
      CHECK(c && !strcmp(c->s, "vnd.comicbook-zip") && conforms(c, "public.archive")); }
    /* Only the bare variant exists: still returned (best effort), never nil. */
    setup(info);
    CHECK(uttype_registry_install_hooks() == 0);
    fobj *t = call1(3, "application/x-zzz");
    CHECK(t && t->bare);
}

/* 086 PlatformCTS run 74f22bd774ce: the hook was installed, yet the
 * stock lookup answered a bare dyn type of its own for "ctsfoo" and
 * "zzunknown99", so the fallback never ran. */
static void test_stock_dyn(const bp_value *info) {
    setup(info);
    g_stock_dyn_bare = 1;
    g_exported_conf_bare = 1;
    g_exported_bare = 1;
    g_exported[4] = "org.ioswine.fixture.ctsfoo";
    g_exported[5] = NULL;
    CHECK(uttype_registry_install_hooks() == 0);
    CHECK(g_conf_method.imp != (void *)stock_conforms);
    fobj *custom = ext("ctsfoo", "public.data");
    CHECK(custom && !strcmp(custom->s, "org.ioswine.fixture.ctsfoo"));
    CHECK(conforms(custom, "public.data"));
    CHECK(!conforms(custom, "public.image"));
    fobj *unknown = ext("zzunknown99", "public.data");
    CHECK(unknown && !strncmp(unknown->s, "dyn.", 4));
    CHECK(conforms(unknown, "public.data"));
    CHECK(conforms(unknown, "public.item") == utr_conforms(NULL, "public.data", "public.item"));
    CHECK(!conforms(unknown, "public.image"));
    fobj *weird = ext("weird", "com.example.x");
    CHECK(conforms(weird, "com.example.x"));
    fobj *json = ext("json", "public.data");
    CHECK(json && !strcmp(json->s, "public.json"));
    CHECK(conforms(json, "public.data"));
}

static void test_install_edges(const bp_value *info) {
    setup(info);
    g_env_off = "1";
    CHECK(uttype_registry_install_hooks() == -1);
    CHECK(g_methods[0].imp == (void *)stock_ext_conf);
    g_env_off = "0";
    CHECK(uttype_registry_install_hooks() == 0);

    setup(info);
    g_missing_msgsend = 1;
    CHECK(uttype_registry_install_hooks() == -1);
    CHECK(g_methods[0].imp == (void *)stock_ext_conf);

    setup(info);
    utr_test_configure(NULL, info);
    CHECK(uttype_registry_install_hooks() == -1);
}

static void test_real_plist(void) {
    const char *path = "vendor-local/apps/aidoku-0.9-4/x/Payload/Aidoku.app/Info.plist";
    FILE *f = fopen(path, "rb");
    if (!f) { printf("SKIP real Aidoku Info.plist (%s missing)\n", path); return; }
    static uint8_t buf[256 * 1024];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    static uint8_t abuf[512 * 1024];
    bp_arena a;
    bp_value *root = NULL;
    bp_arena_init(&a, abuf, sizeof abuf);
    CHECK(bp_parse(buf, (uint32_t)n, &a, &root) == 0 && root);
    utr_result r;
    CHECK(utr_resolve(root, UTR_TAG_CLASS_EXTENSION, "aix", "public.data", &r) == UTR_EXPORTED);
    CHECK(!strcmp(r.identifier, "app.aidoku.Aidoku.aix"));
    CHECK(utr_resolve(root, UTR_TAG_CLASS_EXTENSION, "cbz", "public.data", &r) == UTR_EXPORTED);
    CHECK(!strcmp(r.identifier, "vnd.comicbook-zip"));
    CHECK(utr_resolve(root, UTR_TAG_CLASS_EXTENSION, "aib", "public.data", &r) == UTR_EXPORTED);
}

int main(void) {
    test_dyn_codec();
    bp_value *info = build_info();
    test_resolve(info);
    test_hooks(info);
    test_device_conformance(info);
    test_stock_dyn(info);
    test_install_edges(info);
    test_cycle();
    test_real_plist();
    if (g_fail) {
        printf("uttype_registry_test: %d/%d checks FAILED\n", g_fail, g_checks);
        return 1;
    }
    printf("uttype_registry_test: all %d checks passed\n", g_checks);
    return 0;
}
