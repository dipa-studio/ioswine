/* uttype_registry.h - UTType tag lookup fallback for ioswine (085).
 *
 * On 23G90 +[UTType typeWithFilenameExtension:conformingToType:] asks
 * +[UTTypeRecord typeRecordWithTag:ofClass:conformingToIdentifier:]
 * (CoreServices), which needs the LaunchServices database. ioswine has
 * no such database, so the lookup returns nil, where iOS returns either
 * the declared type or a dynamic "dyn.a..." type. Swift code that
 * force-unwraps the result (Aidoku) then traps.
 *
 * This module keeps the real lookup and only answers when it returned
 * nil: the running app's UTExportedTypeDeclarations and
 * UTImportedTypeDeclarations, a table of system core types, then a
 * dynamic identifier encoded the way CoreServices encodes it.
 */
#ifndef UTTYPE_REGISTRY_H
#define UTTYPE_REGISTRY_H

#include <stdint.h>
#include <stddef.h>
#include "bplist.h"

#define UTR_TAG_CLASS_EXTENSION "public.filename-extension"
#define UTR_TAG_CLASS_MIME      "public.mime-type"
#define UTR_ID_MAX              256u
#define UTR_TAG_MAX             255u

enum utr_kind {
    UTR_NONE = 0,       /* invalid input: iOS returns nil too */
    UTR_SYSTEM,         /* core type known to UniformTypeIdentifiers */
    UTR_EXPORTED,       /* app UTExportedTypeDeclarations entry */
    UTR_IMPORTED,       /* app UTImportedTypeDeclarations entry */
    UTR_DYNAMIC         /* synthesized dyn.a... identifier */
};

typedef struct {
    enum utr_kind kind;
    char identifier[UTR_ID_MAX];
} utr_result;

/* 1 when tag is acceptable as a tag of tag_class (non-empty, bounded,
 * no NUL/slash, extensions without a leading dot). */
int utr_tag_valid(const char *tag_class, const char *tag);

/* 1 when identifier conforms to super_id (reflexive), using the app
 * declarations in info (may be NULL) and the built-in core type graph. */
int utr_conforms(const bp_value *info, const char *identifier, const char *super_id);

/* Resolve tag of tag_class conforming to super_id (NULL means
 * public.data). Returns the kind, also stored in out. */
enum utr_kind utr_resolve(const bp_value *info, const char *tag_class, const char *tag,
                          const char *super_id, utr_result *out);

/* Encode a dynamic identifier "dyn.a<base32>" of the payload
 * "?0=<super>:<class>=<tag>". Returns the length or -1 if cap is too small. */
int utr_dyn_identifier(const char *super_id, const char *tag_class, const char *tag,
                       char *out, size_t cap);

/* Decode a "dyn.a..." identifier's payload (host tests, logs).
 * Returns the length or -1. */
int utr_dyn_decode(const char *identifier, char *out, size_t cap);

/* Install the UTType class-method fallbacks. 0 once installed, -1 when
 * deferred (class not loaded) or disabled by IOSWINE_NO_UTTYPE_FALLBACK=1. */
int uttype_registry_install_hooks(void);

typedef struct {
    uint64_t calls;      /* hooked entries */
    uint64_t original;   /* answered by the real lookup */
    uint64_t declared;   /* answered from app declarations */
    uint64_t system;     /* answered from the core type table */
    uint64_t dynamic;    /* answered with a dyn.a type */
    uint64_t rejected;   /* invalid input, returned nil */
} uttype_registry_stats_t;
void uttype_registry_stats(uttype_registry_stats_t *out);

#ifdef UTR_HOST_TEST
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    void (*log_fn)(const char *msg, size_t len);
} utr_ops_t;
void utr_test_configure(const utr_ops_t *ops, const bp_value *info);
#endif

#endif
