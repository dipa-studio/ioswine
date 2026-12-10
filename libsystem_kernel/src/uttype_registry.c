/* uttype_registry.c - UTType tag lookup fallback for ioswine (085).
 *
 * 23G90 path (UniformTypeIdentifiers, pinned cache):
 *   Swift UTType.init(filenameExtension:conformingTo:) (0x1be000308)
 *     -> objc_msgSend +[UTType typeWithFilenameExtension:conformingToType:]
 *        (0x1ae206e44): Type::isTagValid, then
 *        +[UTTypeRecord typeRecordWithTag:ofClass:conformingToIdentifier:]
 *        (CoreServices, LaunchServices database), then
 *        +[UTType _typeWithTypeRecord:detachTypeRecord:findConstant:].
 * With no LaunchServices database the record is nil and so is the
 * result. On iOS the record is never nil for a valid tag: it is the
 * declared type or a dynamic one. Swift force-unwraps then trap.
 *
 * The hooks call the original first and only fill in a nil answer:
 *   1. core types (+[UTType typeWithIdentifier:] finds those through
 *      __UTFindCoreTypesConstantWithIdentifier, no database needed),
 *   2. the main bundle's UTExportedTypeDeclarations then
 *      UTImportedTypeDeclarations (+exportedTypeWithIdentifier: and
 *      +importedTypeWithIdentifier: read the bundle Info.plist; the
 *      Swift UTType(exportedAs:) path that already works on device),
 *   3. a dyn.a identifier encoded as CoreServices does
 *      ("?0=<super>:<class>=<tag>", custom base32), created with
 *      +_typeWithIdentifier:allowUndeclared:, else
 *      +exportedTypeWithIdentifier:conformingToType: so it still
 *      conforms to the requested supertype.
 * A candidate is only used when it conforms to the requested
 * supertype, like the real conformingToIdentifier: filter.
 *
 * Freestanding C11, no libc, no malloc. String tables are packed
 * char blobs, never pointer arrays in static data. No em dashes.
 */
#include "uttype_registry.h"

#if !defined(UTR_HOST_TEST) && defined(__aarch64__)
#include "linux.h"
extern const char *lsk_getenv(const char *name);
extern const bp_value *lsd_main_info_plist(void);
#endif

#define UTR_GAPIS_ADDR     0x1ec954040ULL
#define UTR_GAPIS_OBJ_DISC 0x63faULL
#define UTR_SLOT_DLSYM     16ULL
#define UTR_DIV_DLSYM      0x839dULL
#define UTR_MAX_DEPTH      16

/* ------------------------------------------------------------------ */
/* String helpers                                                      */
/* ------------------------------------------------------------------ */

static size_t utr_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static char utr_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int utr_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int utr_streq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && utr_lower(*a) == utr_lower(*b)) { a++; b++; }
    return utr_lower(*a) == utr_lower(*b);
}

static int utr_copy(char *dst, size_t cap, const char *src) {
    size_t n = utr_strlen(src);
    if (!dst || n + 1 > cap) return -1;
    for (size_t i = 0; i <= n; i++) dst[i] = src[i];
    return (int)n;
}

static const char *utr_bp_string(const bp_value *v) {
    if (!v || v->type != BP_STRING || !v->s || v->len < 2) return NULL;
    const char *s = (const char *)v->s;
    return utr_strlen(s) + 1 == v->len ? s : NULL;
}

/* ------------------------------------------------------------------ */
/* Built-in core types (packed blobs: no pointer relocations)          */
/* ------------------------------------------------------------------ */

/* tag "\0" identifier "\0" ... "\0" */
static const char utr_ext_blob[] =
    "json\0public.json\0"
    "zip\0public.zip-archive\0"
    "png\0public.png\0"
    "jpg\0public.jpeg\0"
    "jpeg\0public.jpeg\0"
    "gif\0com.compuserve.gif\0"
    "heic\0public.heic\0"
    "webp\0org.webmproject.webp\0"
    "tif\0public.tiff\0"
    "tiff\0public.tiff\0"
    "bmp\0com.microsoft.bmp\0"
    "pdf\0com.adobe.pdf\0"
    "txt\0public.plain-text\0"
    "text\0public.plain-text\0"
    "html\0public.html\0"
    "htm\0public.html\0"
    "xml\0public.xml\0"
    "csv\0public.comma-separated-values-text\0"
    "rtf\0public.rtf\0"
    "mp4\0public.mpeg-4\0"
    "mov\0com.apple.quicktime-movie\0"
    "mp3\0public.mp3\0"
    "m4a\0public.mpeg-4-audio\0"
    "wav\0com.microsoft.waveform-audio\0"
    "epub\0org.idpf.epub-container\0"
    "plist\0com.apple.property-list\0"
    "gz\0org.gnu.gnu-zip-archive\0"
    "tar\0public.tar-archive\0"
    "js\0com.netscape.javascript-source\0"
    "\0";

static const char utr_mime_blob[] =
    "application/json\0public.json\0"
    "application/zip\0public.zip-archive\0"
    "image/png\0public.png\0"
    "image/jpeg\0public.jpeg\0"
    "image/gif\0com.compuserve.gif\0"
    "image/webp\0org.webmproject.webp\0"
    "application/pdf\0com.adobe.pdf\0"
    "text/plain\0public.plain-text\0"
    "text/html\0public.html\0"
    "text/csv\0public.comma-separated-values-text\0"
    "application/xml\0public.xml\0"
    "video/mp4\0public.mpeg-4\0"
    "audio/mpeg\0public.mp3\0"
    "application/epub+zip\0org.idpf.epub-container\0"
    "\0";

/* child "\0" parent "\0" (one edge per pair) */
static const char utr_conform_blob[] =
    "public.data\0public.item\0"
    "public.content\0public.item\0"
    "public.directory\0public.item\0"
    "public.folder\0public.directory\0"
    "public.composite-content\0public.content\0"
    "public.text\0public.data\0"
    "public.text\0public.content\0"
    "public.plain-text\0public.text\0"
    "public.utf8-plain-text\0public.plain-text\0"
    "public.json\0public.text\0"
    "public.xml\0public.text\0"
    "public.html\0public.text\0"
    "public.rtf\0public.text\0"
    "public.source-code\0public.plain-text\0"
    "public.script\0public.source-code\0"
    "com.netscape.javascript-source\0public.script\0"
    "public.delimited-values-text\0public.text\0"
    "public.comma-separated-values-text\0public.delimited-values-text\0"
    "public.image\0public.data\0"
    "public.image\0public.content\0"
    "public.jpeg\0public.image\0"
    "public.png\0public.image\0"
    "public.tiff\0public.image\0"
    "public.heic\0public.image\0"
    "com.compuserve.gif\0public.image\0"
    "org.webmproject.webp\0public.image\0"
    "com.microsoft.bmp\0public.image\0"
    "com.adobe.pdf\0public.data\0"
    "com.adobe.pdf\0public.composite-content\0"
    "public.audiovisual-content\0public.data\0"
    "public.audiovisual-content\0public.content\0"
    "public.movie\0public.audiovisual-content\0"
    "public.video\0public.movie\0"
    "public.mpeg-4\0public.movie\0"
    "com.apple.quicktime-movie\0public.movie\0"
    "public.audio\0public.audiovisual-content\0"
    "public.mp3\0public.audio\0"
    "public.mpeg-4-audio\0public.audio\0"
    "com.microsoft.waveform-audio\0public.audio\0"
    "public.archive\0public.data\0"
    "public.zip-archive\0public.data\0"
    "public.zip-archive\0public.archive\0"
    "org.gnu.gnu-zip-archive\0public.data\0"
    "org.gnu.gnu-zip-archive\0public.archive\0"
    "public.tar-archive\0public.data\0"
    "public.tar-archive\0public.archive\0"
    "org.idpf.epub-container\0public.zip-archive\0"
    "org.idpf.epub-container\0public.composite-content\0"
    "com.apple.property-list\0public.data\0"
    "public.url\0public.data\0"
    "\0";

/* Abbreviations CoreServices uses inside dyn.a payloads: index is the
 * hex digit (0 is the ConformsTo key, 1..5 tag classes). */
static const char utr_dyn_abbrev_blob[] =
    "UTTypeConformsTo\0"
    "public.filename-extension\0"
    "com.apple.ostype\0"
    "public.mime-type\0"
    "com.apple.nspboard-type\0"
    "public.url-scheme\0"
    "public.data\0"
    "public.text\0"
    "public.plain-text\0"
    "public.utf16-plain-text\0"
    "com.apple.traditional-mac-plain-text\0"
    "public.image\0"
    "public.video\0"
    "public.audio\0"
    "public.directory\0"
    "public.folder\0"
    "\0";

static const char *utr_blob_next(const char *p) {
    return p + utr_strlen(p) + 1;
}

/* Looks key up in a key/value blob. ci: case-insensitive key match. */
static const char *utr_blob_lookup(const char *blob, const char *key, int ci) {
    for (const char *k = blob; *k; ) {
        const char *v = utr_blob_next(k);
        if (ci ? utr_streq_ci(k, key) : utr_streq(k, key)) return v;
        k = utr_blob_next(v);
    }
    return NULL;
}

static int utr_dyn_abbrev(const char *id) {
    int i = 0;
    for (const char *p = utr_dyn_abbrev_blob; *p; p = utr_blob_next(p), i++)
        if (i > 0 && utr_streq(p, id)) return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* App declarations                                                    */
/* ------------------------------------------------------------------ */

static int utr_value_has(const bp_value *v, const char *s, int ci) {
    if (!v) return 0;
    if (v->type == BP_STRING) {
        const char *x = utr_bp_string(v);
        return ci ? utr_streq_ci(x, s) : utr_streq(x, s);
    }
    if (v->type != BP_ARRAY) return 0;
    for (const bp_value *c = v->child; c; c = c->next) {
        const char *x = utr_bp_string(c);
        if (ci ? utr_streq_ci(x, s) : utr_streq(x, s)) return 1;
    }
    return 0;
}

static const bp_value *utr_find_decl(const bp_value *info, const char *id) {
    if (!info || info->type != BP_DICT || !id) return NULL;
    for (int pass = 0; pass < 2; pass++) {
        const bp_value *arr = bp_dict_get(info, pass ? "UTImportedTypeDeclarations"
                                                      : "UTExportedTypeDeclarations");
        if (!arr || arr->type != BP_ARRAY) continue;
        for (const bp_value *d = arr->child; d; d = d->next) {
            if (d->type != BP_DICT) continue;
            if (utr_streq(utr_bp_string(bp_dict_get(d, "UTTypeIdentifier")), id)) return d;
        }
    }
    return NULL;
}

static int utr_conforms_depth(const bp_value *info, const char *id, const char *super_id,
                              int depth) {
    if (!id || !super_id || !*id || !*super_id) return 0;
    if (utr_streq(id, super_id)) return 1;
    if (depth >= UTR_MAX_DEPTH) return 0;
    const bp_value *decl = utr_find_decl(info, id);
    if (decl) {
        const bp_value *c = bp_dict_get(decl, "UTTypeConformsTo");
        if (c && c->type == BP_STRING) {
            if (utr_conforms_depth(info, utr_bp_string(c), super_id, depth + 1)) return 1;
        } else if (c && c->type == BP_ARRAY) {
            for (const bp_value *e = c->child; e; e = e->next)
                if (utr_conforms_depth(info, utr_bp_string(e), super_id, depth + 1)) return 1;
        }
    }
    for (const char *k = utr_conform_blob; *k; ) {
        const char *v = utr_blob_next(k);
        if (utr_streq(k, id) && utr_conforms_depth(info, v, super_id, depth + 1)) return 1;
        k = utr_blob_next(v);
    }
    return 0;
}

int utr_conforms(const bp_value *info, const char *identifier, const char *super_id) {
    return utr_conforms_depth(info, identifier, super_id, 0);
}

int utr_tag_valid(const char *tag_class, const char *tag) {
    size_t n = utr_strlen(tag);
    if (!tag_class || !*tag_class || !tag || n == 0 || n > UTR_TAG_MAX) return 0;
    for (size_t i = 0; i < n; i++)
        if (tag[i] == '/' && !utr_streq(tag_class, UTR_TAG_CLASS_MIME)) return 0;
    if (utr_streq(tag_class, UTR_TAG_CLASS_EXTENSION) && tag[0] == '.') return 0;
    return 1;
}

/* Finds an app declaration with tag in its tag specification. */
static const char *utr_find_declared(const bp_value *info, const char *key, const char *tag_class,
                                     const char *tag, const char *super_id) {
    if (!info || info->type != BP_DICT) return NULL;
    const bp_value *arr = bp_dict_get(info, key);
    if (!arr || arr->type != BP_ARRAY) return NULL;
    for (const bp_value *d = arr->child; d; d = d->next) {
        if (d->type != BP_DICT) continue;
        const char *id = utr_bp_string(bp_dict_get(d, "UTTypeIdentifier"));
        const bp_value *spec = bp_dict_get(d, "UTTypeTagSpecification");
        if (!id || !spec || spec->type != BP_DICT) continue;
        if (!utr_value_has(bp_dict_get(spec, tag_class), tag, 1)) continue;
        if (utr_conforms(info, id, super_id)) return id;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Dynamic identifiers                                                 */
/* ------------------------------------------------------------------ */

static const char utr_b32[] = "abcdefghkmnpqrstuvwxyz0123456789";

typedef struct {
    char *out;
    size_t cap;
    size_t len;
    uint32_t acc;
    int bits;
    int err;
} utr_enc;

static void utr_enc_put(utr_enc *e, char c) {
    if (e->len + 1 >= e->cap) { e->err = 1; return; }
    e->out[e->len++] = c;
}

static void utr_enc_byte(utr_enc *e, uint8_t b) {
    e->acc = (e->acc << 8) | b;
    e->bits += 8;
    while (e->bits >= 5) {
        e->bits -= 5;
        utr_enc_put(e, utr_b32[(e->acc >> e->bits) & 31u]);
    }
    e->acc &= (1u << e->bits) - 1u;
}

static void utr_enc_raw(utr_enc *e, const char *s) {
    while (*s) utr_enc_byte(e, (uint8_t)*s++);
}

static void utr_enc_escaped(utr_enc *e, const char *s) {
    for (; *s; s++) {
        if (*s == ',' || *s == ':' || *s == '=' || *s == '\\') utr_enc_byte(e, '\\');
        utr_enc_byte(e, (uint8_t)*s);
    }
}

static void utr_enc_key(utr_enc *e, const char *id) {
    int a = utr_dyn_abbrev(id);
    if (a > 0 && a < 16) utr_enc_byte(e, (uint8_t)(a < 10 ? '0' + a : 'A' + a - 10));
    else utr_enc_escaped(e, id);
}

int utr_dyn_identifier(const char *super_id, const char *tag_class, const char *tag,
                       char *out, size_t cap) {
    if (!out || cap < 6 || !tag_class || !*tag_class || !tag || !*tag) return -1;
    utr_enc e = { out, cap, 0, 0, 0, 0 };
    utr_enc_put(&e, 'd'); utr_enc_put(&e, 'y'); utr_enc_put(&e, 'n');
    utr_enc_put(&e, '.'); utr_enc_put(&e, 'a');
    if (super_id && *super_id) {
        utr_enc_raw(&e, "?0=");
        utr_enc_key(&e, super_id);
        utr_enc_byte(&e, ':');
    }
    utr_enc_key(&e, tag_class);
    utr_enc_byte(&e, '=');
    utr_enc_escaped(&e, tag);
    if (e.bits > 0) utr_enc_put(&e, utr_b32[(e.acc << (5 - e.bits)) & 31u]);
    if (e.err) { out[0] = 0; return -1; }
    out[e.len] = 0;
    return (int)e.len;
}

int utr_dyn_decode(const char *identifier, char *out, size_t cap) {
    if (!identifier || !out || cap == 0) return -1;
    const char *p = identifier;
    if (p[0] != 'd' || p[1] != 'y' || p[2] != 'n' || p[3] != '.' || p[4] != 'a') return -1;
    p += 5;
    uint32_t acc = 0;
    int bits = 0;
    size_t len = 0;
    for (; *p; p++) {
        int v = -1;
        for (int i = 0; i < 32; i++) if (utr_b32[i] == *p) { v = i; break; }
        if (v < 0) return -1;
        acc = (acc << 5) | (uint32_t)v;
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            if (len + 1 >= cap) return -1;
            out[len++] = (char)((acc >> bits) & 0xffu);
            acc &= (1u << bits) - 1u;
        }
    }
    if (acc != 0) return -1;
    out[len] = 0;
    return (int)len;
}

static const char *utr_dyn_abbrev_name(char c) {
    int idx = c >= '0' && c <= '9' ? c - '0' : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1);
    int i = 0;
    if (idx <= 0) return NULL;
    for (const char *p = utr_dyn_abbrev_blob; *p; p = utr_blob_next(p), i++)
        if (i == idx) return p;
    return NULL;
}

static int utr_id_conforms(const bp_value *info, const char *identifier, const char *super_id) {
    char buf[UTR_ID_MAX], key[UTR_ID_MAX];
    size_t n = 0;
    if (utr_conforms(info, identifier, super_id)) return 1;
    if (utr_dyn_decode(identifier, buf, sizeof buf) < 3) return 0;
    if (buf[0] != '?' || buf[1] != '0' || buf[2] != '=') return 0;
    for (const char *p = buf + 3; *p && *p != ':'; p++) {
        if (*p == '\\' && p[1]) p++;
        if (n + 1 >= sizeof key) return 0;
        key[n++] = *p;
    }
    key[n] = 0;
    if (n == 1 && utr_dyn_abbrev_name(key[0]))
        return utr_conforms(info, utr_dyn_abbrev_name(key[0]), super_id);
    return n > 0 && utr_conforms(info, key, super_id);
}

enum utr_kind utr_resolve(const bp_value *info, const char *tag_class, const char *tag,
                          const char *super_id, utr_result *out) {
    utr_result scratch;
    if (!out) out = &scratch;
    out->kind = UTR_NONE;
    out->identifier[0] = 0;
    if (!super_id || !*super_id) super_id = "public.data";
    if (utr_strlen(super_id) >= UTR_ID_MAX || !utr_tag_valid(tag_class, tag)) return UTR_NONE;

    const char *id = NULL;
    if (utr_streq(tag_class, UTR_TAG_CLASS_EXTENSION))
        id = utr_blob_lookup(utr_ext_blob, tag, 1);
    else if (utr_streq(tag_class, UTR_TAG_CLASS_MIME))
        id = utr_blob_lookup(utr_mime_blob, tag, 1);
    if (id && utr_conforms(info, id, super_id) && utr_copy(out->identifier, UTR_ID_MAX, id) >= 0)
        return out->kind = UTR_SYSTEM;

    id = utr_find_declared(info, "UTExportedTypeDeclarations", tag_class, tag, super_id);
    if (id && utr_copy(out->identifier, UTR_ID_MAX, id) >= 0) return out->kind = UTR_EXPORTED;
    id = utr_find_declared(info, "UTImportedTypeDeclarations", tag_class, tag, super_id);
    if (id && utr_copy(out->identifier, UTR_ID_MAX, id) >= 0) return out->kind = UTR_IMPORTED;

    if (utr_dyn_identifier(super_id, tag_class, tag, out->identifier, UTR_ID_MAX) < 0) {
        out->identifier[0] = 0;
        return UTR_NONE;
    }
    return out->kind = UTR_DYNAMIC;
}

/* ------------------------------------------------------------------ */
/* Runtime glue                                                        */
/* ------------------------------------------------------------------ */

typedef void *(*utr_msg_fn)(void *self, void *sel, void *a, void *b);
typedef void *(*utr_imp1)(void *self, void *sel, void *tag);
typedef void *(*utr_imp2)(void *self, void *sel, void *tag, void *super_type);
typedef signed char (*utr_bool_imp)(void *self, void *sel, void *other);

static void *(*utr_p_objc_getClass)(const char *);
static void *(*utr_p_sel_registerName)(const char *);
static void *(*utr_p_class_getClassMethod)(void *, void *);
static void *(*utr_p_class_getInstanceMethod)(void *, void *);
static void *(*utr_p_method_getImplementation)(void *);
static void *(*utr_p_method_setImplementation)(void *, void *);
static utr_msg_fn utr_p_msg;

static utr_imp2 utr_orig_ext_conf;
static utr_imp1 utr_orig_ext;
static utr_imp2 utr_orig_mime_conf;
static utr_imp1 utr_orig_mime;
static utr_bool_imp utr_orig_conforms;
static utr_imp2 utr_orig_type_id;
static int g_utr_type_id_busy;
static const bp_value *g_utr_info;
#if !defined(UTR_HOST_TEST) && defined(__aarch64__)
static int g_utr_info_loaded;
#endif
static uttype_registry_stats_t g_utr_stats;

enum { UTR_IDLE, UTR_INSTALLING, UTR_INSTALLED };
static int g_utr_install_state;
static const char *g_utr_last_issue;

#ifdef UTR_HOST_TEST
static const utr_ops_t *g_utr_ops;
#endif

static void utr_log(const char *s) {
    size_t n = utr_strlen(s);
    if (!n) return;
#ifdef UTR_HOST_TEST
    if (g_utr_ops && g_utr_ops->log_fn) g_utr_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#endif
}

static void *utr_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(UTR_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
#else
    return p;
#endif
}

#if defined(__aarch64__) && !defined(UTR_HOST_TEST)
static __attribute__((noinline)) void *utr_gapis_call2(uint64_t slot, uint64_t div,
                                                       uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)UTR_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (UTR_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + slot * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (div << 48);
    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory");
    return (void *)x0;
}
#endif

static void *utr_dlsym(const char *name) {
#ifdef UTR_HOST_TEST
    return (g_utr_ops && g_utr_ops->dlsym_fn) ? g_utr_ops->dlsym_fn(name) : NULL;
#elif defined(__aarch64__)
    return utr_gapis_call2(UTR_SLOT_DLSYM, UTR_DIV_DLSYM,
                           (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    (void)name;
    return NULL;
#endif
}

static const char *utr_getenv(const char *name) {
#ifdef UTR_HOST_TEST
    return (g_utr_ops && g_utr_ops->getenv_fn) ? g_utr_ops->getenv_fn(name) : NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    (void)name;
    return NULL;
#endif
}

static const bp_value *utr_info(void) {
#if !defined(UTR_HOST_TEST) && defined(__aarch64__)
    if (!g_utr_info_loaded) {
        g_utr_info = lsd_main_info_plist();
        g_utr_info_loaded = 1;
    }
#endif
    return g_utr_info;
}

static void *utr_send(void *self, const char *sel, void *a, void *b) {
    if (!self || !utr_p_msg || !utr_p_sel_registerName) return NULL;
    void *s = utr_p_sel_registerName(sel);
    return s ? utr_p_msg(self, s, a, b) : NULL;
}

static int utr_responds(void *cls, const char *sel) {
    void *s = utr_p_sel_registerName ? utr_p_sel_registerName(sel) : NULL;
    return s && utr_p_class_getClassMethod && utr_p_class_getClassMethod(cls, s) != NULL;
}

static void *utr_nsstring(const char *s) {
    void *cls = utr_p_objc_getClass ? utr_p_objc_getClass("NSString") : NULL;
    return utr_send(cls, "stringWithUTF8String:", (void *)s, NULL);
}

static const char *utr_cstring(void *nsstring) {
    return (const char *)utr_send(nsstring, "UTF8String", NULL, NULL);
}

static int utr_type_conforms(void *t, void *super_type) {
    if (!t) return 0;
    if (!super_type) return 1;
    /* BOOL return: only the low byte of x0 is defined. */
    return ((uintptr_t)utr_send(t, "conformsToType:", super_type, NULL) & 0xffu) != 0;
}

/* A dynamic type only conforms on device when its declaration says
 * so: +_typeWithIdentifier:allowUndeclared: yields a bare dyn type
 * with no LaunchServices record, so -conformsToType: answers NO on
 * 23G90. +exportedTypeWithIdentifier:conformingToType: (the
 * UTType(exportedAs:conformingTo:) path) records the supertype. */
static void *utr_make_dynamic(void *cls, void *ident, void *super_type) {
    void *t = NULL;
    if (super_type) {
        t = utr_send(cls, "exportedTypeWithIdentifier:conformingToType:", ident, super_type);
        if (utr_type_conforms(t, super_type)) return t;
    }
    if (utr_responds(cls, "_typeWithIdentifier:allowUndeclared:")) {
        void *u = utr_send(cls, "_typeWithIdentifier:allowUndeclared:", ident, (void *)(uintptr_t)1);
        if (utr_type_conforms(u, super_type)) return u;
        if (!t) t = u;
    }
    return t;
}

static void *utr_make_type(void *cls, const utr_result *r, void *super_type) {
    void *ident = utr_nsstring(r->identifier);
    void *t = NULL;
    if (!ident) return NULL;
    switch (r->kind) {
    case UTR_SYSTEM:
        t = utr_send(cls, "typeWithIdentifier:", ident, NULL);
        break;
    case UTR_EXPORTED:
        t = utr_send(cls, "exportedTypeWithIdentifier:", ident, NULL);
        break;
    case UTR_IMPORTED:
        t = utr_send(cls, "importedTypeWithIdentifier:", ident, NULL);
        break;
    case UTR_DYNAMIC:
        return utr_make_dynamic(cls, ident, super_type);
    default:
        break;
    }
    /* The returned type must carry the identifier we resolved and
     * conform to what the caller asked for. Without the LaunchServices
     * database a declared type can come back with no conformance;
     * the declaration was already checked against the plist, so
     * declare the conformance explicitly. */
    if (t) {
        const char *got = utr_cstring(utr_send(t, "identifier", NULL, NULL));
        if (!utr_streq(got, r->identifier)) t = NULL;
    }
    if ((!t || !utr_type_conforms(t, super_type)) && super_type && r->kind != UTR_SYSTEM) {
        void *e = utr_send(cls, "exportedTypeWithIdentifier:conformingToType:", ident, super_type);
        const char *got = e ? utr_cstring(utr_send(e, "identifier", NULL, NULL)) : NULL;
        if (utr_streq(got, r->identifier) && utr_type_conforms(e, super_type)) t = e;
    }
    return t;
}

static void *utr_fallback(void *cls, const char *tag_class, void *tag, void *super_type) {
    const char *tag_c = utr_cstring(tag);
    const char *super_id = "public.data";
    utr_result r;
    if (super_type) {
        super_id = utr_cstring(utr_send(super_type, "identifier", NULL, NULL));
        if (!super_id) { g_utr_stats.rejected++; return NULL; }
    }
    if (utr_resolve(utr_info(), tag_class, tag_c, super_id, &r) == UTR_NONE) {
        g_utr_stats.rejected++;
        return NULL;
    }
    void *t = utr_make_type(cls, &r, super_type);
    if (!t && r.kind != UTR_DYNAMIC) {
        /* Declared or core type unavailable here: answer as iOS does
         * for an unknown tag. */
        if (utr_dyn_identifier(super_id, tag_class, tag_c, r.identifier, UTR_ID_MAX) < 0) {
            g_utr_stats.rejected++;
            return NULL;
        }
        r.kind = UTR_DYNAMIC;
        t = utr_make_type(cls, &r, super_type);
    }
    if (!t) {
        utr_log("[uttype] no type object for tag\n");
        g_utr_stats.rejected++;
        return NULL;
    }
    if (r.kind == UTR_DYNAMIC) g_utr_stats.dynamic++;
    else if (r.kind == UTR_SYSTEM) g_utr_stats.system++;
    else g_utr_stats.declared++;
    return t;
}

/* 23G90 answers an unknown or app-declared tag with a dyn type of its
 * own when LaunchServices has no record (PlatformCTS on zeus:
 * declared=0 dyn_conforms=0 with the hook installed). Keep the stock
 * answer only when it is the declared type and conforms. */
static int utr_original_ok(const char *tag_class, void *tag, void *super_type, void *t) {
    const char *super_id = "public.data";
    utr_result r;
    if (super_type) {
        super_id = utr_cstring(utr_send(super_type, "identifier", NULL, NULL));
        if (!super_id) return 1;
    }
    if (utr_resolve(utr_info(), tag_class, utr_cstring(tag), super_id, &r) == UTR_NONE)
        return 1;
    if (r.kind != UTR_DYNAMIC) {
        const char *got = utr_cstring(utr_send(t, "identifier", NULL, NULL));
        if (!got) return 0;
        if (r.kind != UTR_SYSTEM && !utr_streq(got, r.identifier)) return 0;
        if (got[0] == 'd' && got[1] == 'y' && got[2] == 'n' && got[3] == '.') return 0;
    }
    return utr_type_conforms(t, super_type);
}

static void *utr_checked(void *cls, const char *tag_class, void *tag, void *super_type, void *t) {
    if (t && utr_original_ok(tag_class, tag, super_type, t)) {
        g_utr_stats.original++;
        return t;
    }
    void *f = utr_fallback(cls, tag_class, tag, super_type);
    if (f) return f;
    if (t) g_utr_stats.original++;
    return t;
}

/* -[UTType conformsToType:] without a LaunchServices record answers NO
 * for app-declared and dyn.a types; answer from the Info.plist
 * declarations, the core table and the dyn.a payload instead. */
static signed char utr_hook_conforms(void *self, void *sel, void *other) {
    utr_bool_imp orig = __atomic_load_n(&utr_orig_conforms, __ATOMIC_ACQUIRE);
    if (orig && orig(self, sel, other)) return 1;
    if (!self || !other) return 0;
    const char *id = utr_cstring(utr_send(self, "identifier", NULL, NULL));
    const char *super_id = utr_cstring(utr_send(other, "identifier", NULL, NULL));
    if (!id || !super_id) return 0;
    return utr_id_conforms(utr_info(), id, super_id) ? 1 : 0;
}

static void *utr_hook_ext_conf(void *self, void *sel, void *tag, void *super_type) {
    utr_imp2 orig = __atomic_load_n(&utr_orig_ext_conf, __ATOMIC_ACQUIRE);
    void *t = orig ? orig(self, sel, tag, super_type) : NULL;
    g_utr_stats.calls++;
    if (!tag || !super_type) {
        if (t) { g_utr_stats.original++; return t; }
        g_utr_stats.rejected++;
        return NULL;
    }
    return utr_checked(self, UTR_TAG_CLASS_EXTENSION, tag, super_type, t);
}

static void *utr_hook_ext(void *self, void *sel, void *tag) {
    utr_imp1 orig = __atomic_load_n(&utr_orig_ext, __ATOMIC_ACQUIRE);
    void *t = orig ? orig(self, sel, tag) : NULL;
    g_utr_stats.calls++;
    if (!tag) {
        if (t) { g_utr_stats.original++; return t; }
        g_utr_stats.rejected++;
        return NULL;
    }
    return utr_checked(self, UTR_TAG_CLASS_EXTENSION, tag, NULL, t);
}

static void *utr_hook_mime_conf(void *self, void *sel, void *tag, void *super_type) {
    utr_imp2 orig = __atomic_load_n(&utr_orig_mime_conf, __ATOMIC_ACQUIRE);
    void *t = orig ? orig(self, sel, tag, super_type) : NULL;
    g_utr_stats.calls++;
    if (!tag || !super_type) {
        if (t) { g_utr_stats.original++; return t; }
        g_utr_stats.rejected++;
        return NULL;
    }
    return utr_checked(self, UTR_TAG_CLASS_MIME, tag, super_type, t);
}

static void *utr_hook_mime(void *self, void *sel, void *tag) {
    utr_imp1 orig = __atomic_load_n(&utr_orig_mime, __ATOMIC_ACQUIRE);
    void *t = orig ? orig(self, sel, tag) : NULL;
    g_utr_stats.calls++;
    if (!tag) {
        if (t) { g_utr_stats.original++; return t; }
        g_utr_stats.rejected++;
        return NULL;
    }
    return utr_checked(self, UTR_TAG_CLASS_MIME, tag, NULL, t);
}

/* +[UTType _typeWithIdentifier:allowUndeclared:YES] never answers nil on
 * iOS, but without a LaunchServices record it does here for some of the
 * identifiers CGImageSourceCopyTypeIdentifiers() lists. UIKit's
 * _UIImageFetchTypeInfo then inserts nil into an array when the keyboard
 * asks whether image paste is supported (DuckDuckGo address bar). */
static void *utr_hook_type_id(void *self, void *sel, void *ident, void *allow) {
    utr_imp2 orig = __atomic_load_n(&utr_orig_type_id, __ATOMIC_ACQUIRE);
    void *t = orig ? orig(self, sel, ident, allow) : NULL;
    if (t || !ident || !((uintptr_t)allow & 0xffu)) return t;
    int idle = 0;
    if (!__atomic_compare_exchange_n(&g_utr_type_id_busy, &idle, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return t;
    g_utr_stats.calls++;
    const char *id = utr_cstring(ident);
    if (id && id[0]) {
        static const char *const ctors[] = {"importedTypeWithIdentifier:", "exportedTypeWithIdentifier:"};
        for (unsigned i = 0; !t && i < sizeof ctors / sizeof ctors[0]; i++) {
            void *c = utr_send(self, ctors[i], ident, NULL);
            if (c && utr_streq(utr_cstring(utr_send(c, "identifier", NULL, NULL)), id)) t = c;
        }
    }
    if (t) g_utr_stats.declared++;
    else {
        g_utr_stats.rejected++;
        utr_log("[uttype] undeclared identifier has no type object\n");
    }
    __atomic_store_n(&g_utr_type_id_busy, 0, __ATOMIC_RELEASE);
    return t;
}

static int utr_defer(const char *issue) {
    if (g_utr_last_issue != issue) {
        g_utr_last_issue = issue;
        utr_log(issue);
    }
    return -1;
}

/* Swaps one class method. *slot receives the displaced IMP. */
static int utr_swap_in(void *cls, const char *name, void *hook, void **slot, int instance) {
    void *sel = utr_p_sel_registerName(name);
    void *(*get)(void *, void *) = instance ? utr_p_class_getInstanceMethod : utr_p_class_getClassMethod;
    void *m = sel && get ? get(cls, sel) : NULL;
    if (!m) return -1;
    void *orig = utr_sign_fn(utr_p_method_getImplementation(m));
    void *wrapper = utr_sign_fn(hook);
    if (!orig || orig == wrapper) return -1;
    __atomic_store_n(slot, orig, __ATOMIC_RELEASE);
    void *prev = utr_sign_fn(utr_p_method_setImplementation(m, wrapper));
    if (prev && prev != orig && prev != wrapper) __atomic_store_n(slot, prev, __ATOMIC_RELEASE);
    return 0;
}

static int utr_swap(void *cls, const char *name, void *hook, void **slot) {
    return utr_swap_in(cls, name, hook, slot, 0);
}

static void utr_on_image(const void *mh);

/* Install as soon as the ObjC runtime maps UniformTypeIdentifiers, so
 * a +[UTType typeWithFilenameExtension:...] call made before the
 * first late-init retry already goes through the hook. objc calls
 * the function for every image already loaded and every later one. */
static void utr_arm_watcher(void) {
    static int armed;
    if (armed) return;
    void (*add)(void (*)(const void *)) =
        (void (*)(void (*)(const void *)))utr_sign_fn(utr_dlsym("objc_addLoadImageFunc"));
    if (!add) return;
    armed = 1;
    add((void (*)(const void *))utr_sign_fn((void *)utr_on_image));
}

static int utr_try_install(void) {
    const char *off = utr_getenv("IOSWINE_NO_UTTYPE_FALLBACK");
    if (off && off[0] == '1' && off[1] == 0)
        return utr_defer("[uttype] fallback disabled by IOSWINE_NO_UTTYPE_FALLBACK=1\n");
    if (!utr_p_objc_getClass)
        utr_p_objc_getClass = (void *(*)(const char *))utr_sign_fn(utr_dlsym("objc_getClass"));
    if (!utr_p_objc_getClass) return utr_defer("[uttype] objc_getClass unavailable\n");
    void *cls = utr_p_objc_getClass("UTType");
    if (!cls) {
        utr_arm_watcher();
        return utr_defer("[uttype] waiting for UTType\n");
    }
    utr_p_sel_registerName = (void *(*)(const char *))utr_sign_fn(utr_dlsym("sel_registerName"));
    utr_p_class_getClassMethod = (void *(*)(void *, void *))utr_sign_fn(utr_dlsym("class_getClassMethod"));
    utr_p_class_getInstanceMethod = (void *(*)(void *, void *))utr_sign_fn(utr_dlsym("class_getInstanceMethod"));
    utr_p_method_getImplementation = (void *(*)(void *))utr_sign_fn(utr_dlsym("method_getImplementation"));
    utr_p_method_setImplementation = (void *(*)(void *, void *))utr_sign_fn(utr_dlsym("method_setImplementation"));
    utr_p_msg = (utr_msg_fn)utr_sign_fn(utr_dlsym("objc_msgSend"));
    if (!utr_p_sel_registerName || !utr_p_class_getClassMethod || !utr_p_method_getImplementation ||
        !utr_p_method_setImplementation || !utr_p_msg)
        return utr_defer("[uttype] hooks unavailable (missing runtime symbols)\n");
    void *sel = utr_p_sel_registerName("typeWithFilenameExtension:conformingToType:");
    if (!sel || !utr_p_class_getClassMethod(cls, sel))
        return utr_defer("[uttype] typeWithFilenameExtension:conformingToType: missing\n");
    if (utr_swap(cls, "typeWithFilenameExtension:conformingToType:", (void *)utr_hook_ext_conf,
                 (void **)&utr_orig_ext_conf) != 0)
        return utr_defer("[uttype] typeWithFilenameExtension:conformingToType: swap failed\n");
    /* The others are optional: a missing one keeps its stock behavior. */
    (void)utr_swap(cls, "typeWithFilenameExtension:", (void *)utr_hook_ext, (void **)&utr_orig_ext);
    (void)utr_swap(cls, "typeWithMIMEType:conformingToType:", (void *)utr_hook_mime_conf,
                   (void **)&utr_orig_mime_conf);
    (void)utr_swap(cls, "typeWithMIMEType:", (void *)utr_hook_mime, (void **)&utr_orig_mime);
    (void)utr_swap_in(cls, "conformsToType:", (void *)utr_hook_conforms,
                      (void **)&utr_orig_conforms, 1);
    (void)utr_swap(cls, "_typeWithIdentifier:allowUndeclared:", (void *)utr_hook_type_id,
                   (void **)&utr_orig_type_id);
    utr_log("[uttype] tag lookup fallback installed\n");
    return 0;
}

int uttype_registry_install_hooks(void) {
    int state = UTR_IDLE;
    if (!__atomic_compare_exchange_n(&g_utr_install_state, &state, UTR_INSTALLING,
                                     0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
        return state == UTR_INSTALLED ? 0 : -1;
    int result = utr_try_install();
    __atomic_store_n(&g_utr_install_state, result == 0 ? UTR_INSTALLED : UTR_IDLE,
                     __ATOMIC_RELEASE);
    return result;
}

static void utr_on_image(const void *mh) {
    (void)mh;
    if (__atomic_load_n(&g_utr_install_state, __ATOMIC_ACQUIRE) != UTR_IDLE) return;
    void *cls = utr_p_objc_getClass ? utr_p_objc_getClass("UTType") : NULL;
    if (cls) (void)uttype_registry_install_hooks();
}

void uttype_registry_stats(uttype_registry_stats_t *out) {
    if (out) *out = g_utr_stats;
}

#ifdef UTR_HOST_TEST
void utr_test_configure(const utr_ops_t *ops, const bp_value *info) {
    g_utr_ops = ops;
    g_utr_info = info;
    g_utr_install_state = UTR_IDLE;
    g_utr_last_issue = NULL;
    utr_orig_ext_conf = NULL;
    utr_orig_ext = NULL;
    utr_orig_mime_conf = NULL;
    utr_orig_mime = NULL;
    utr_orig_conforms = NULL;
    utr_orig_type_id = NULL;
    g_utr_type_id_busy = 0;
    utr_p_objc_getClass = NULL;
    utr_p_sel_registerName = NULL;
    utr_p_class_getClassMethod = NULL;
    utr_p_class_getInstanceMethod = NULL;
    utr_p_method_getImplementation = NULL;
    utr_p_method_setImplementation = NULL;
    utr_p_msg = NULL;
    uttype_registry_stats_t zero = { 0, 0, 0, 0, 0, 0 };
    g_utr_stats = zero;
}
#endif
