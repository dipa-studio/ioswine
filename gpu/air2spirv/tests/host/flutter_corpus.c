/* flutter_corpus.c - bounded per-entry walk over real Impeller metallibs.
 *
 *   flutter_corpus SPV_DIR lib.metallib...
 *
 * For every function: open its bitcode, inspect it, translate it and
 * write SPV_DIR/<lib>-<index>.spv for spirv-val. Prints one line per
 * function and a summary per library:
 *   enumerated / inspected / translated / fetch (consumed color input)
 *   / fetch-permission-only, plus named rejects.
 * Apple bytes are never committed: callers pass locally extracted files
 * and run_tests.sh skips this step when they are absent. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_translate.h"
#include "metallib.h"

static bc_reader_t reader;
static ml_library_t lib;
static uint32_t words[1u << 16];

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s SPV_DIR lib.metallib...\n", argv[0]);
        return 2;
    }
    unsigned total_fn = 0, total_ok = 0;
    for (int a = 2; a < argc; ++a) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { perror(argv[a]); return 1; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *data = malloc((size_t)n);
        if (!data || fread(data, 1, (size_t)n, f) != (size_t)n) { fclose(f); return 1; }
        fclose(f);
        int rc = ml_open(data, (uint32_t)n, &lib);
        if (rc != ML_OK) {
            printf("%s: ml_open failed: %s\n", argv[a], ml_error_string(rc));
            free(data);
            return 1;
        }
        unsigned inspected = 0, translated = 0, fetch = 0, permission = 0, unsupported = 0, other = 0;
        for (uint32_t i = 0; i < lib.count; ++i) {
            const uint8_t *bc;
            uint32_t bc_size, count = 0;
            a2s_air_info_t info;
            const char *name = lib.funcs[i].name;
            if (ml_function_bitcode(&lib, i, &bc, &bc_size) != ML_OK) {
                printf("  [%u] %s: REJECT bitcode-slice\n", i, name);
                ++other;
                continue;
            }
            if (a2s_inspect_air(bc, bc_size, &reader, &info) == A2S_TR_OK) ++inspected;
            rc = a2s_translate_air(bc, bc_size, name, &reader, words, sizeof(words) / 4, &count, &info);
            if (info.features & A2S_FEAT_FB_FETCH) ++fetch;
            else if (info.features & A2S_FEAT_FB_FETCH_ENABLE) ++permission;
            const char *stage = !info.has_stage ? "none" : info.stage == A2S_STAGE_VERTEX ? "vertex"
                              : info.stage == A2S_STAGE_FRAGMENT ? "fragment" : "kernel";
            if (rc == A2S_TR_OK) {
                char path[1024];
                const char *base = strrchr(argv[a], '/');
                snprintf(path, sizeof(path), "%s/%s-%03u.spv", argv[1], base ? base + 1 : argv[a], i);
                FILE *o = fopen(path, "wb");
                if (!o || fwrite(words, 4, count, o) != count) { if (o) fclose(o); return 1; }
                fclose(o);
                ++translated;
                printf("  [%u] %s %s: OK %u words%s\n", i, stage, name, count,
                       info.features & A2S_FEAT_FB_FETCH_ENABLE ? " (fetch permission only)" : "");
            } else if (rc == A2S_TR_ERR_UNSUPPORTED) {
                ++unsupported;
                printf("  [%u] %s %s: REJECT %s (color(%u) %s x%u)\n", i, stage, name,
                       a2s_translate_error_string(rc), info.fb_fetch_index,
                       info.fb_fetch_half ? "half" : "float", info.fb_fetch_components);
            } else {
                ++other;
                printf("  [%u] %s %s: REJECT %s\n", i, stage, name, a2s_translate_error_string(rc));
            }
        }
        printf("SUMMARY %s: enumerated=%u inspected=%u translated=%u fetch_consumed=%u "
               "fetch_permission_only=%u rejected_fetch=%u rejected_other=%u\n",
               argv[a], lib.count, inspected, translated, fetch, permission, unsupported, other);
        total_fn += lib.count;
        total_ok += translated;
        free(data);
    }
    printf("TOTAL functions=%u translated=%u\n", total_fn, total_ok);
    return 0;
}
