/* Test the actual freestanding sort, including which alias is patched. */
#include <assert.h>
#include "../../../loader/lsk.c"

int main(void) {
    static struct exp entries[MAX_EXPORTS];
    g_exp = entries;
    const uint32_t sizes[] = {0, 1, 2, 2473, MAX_EXPORTS};
    for (unsigned s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        g_nexp = sizes[s];
        for (uint32_t i = 0; i < g_nexp; i++) {
            uint32_t addr = (g_nexp - i) / 3;
            entries[i] = (struct exp){ addr, i, 11 * i };
        }
        sort_exp();
        for (uint32_t i = 0; i < g_nexp; i++) {
            struct exp e = entries[i];
            assert(e.flags < g_nexp && e.addr == (g_nexp - e.flags) / 3 && e.name == 11 * e.flags);
            if (i) assert(entries[i - 1].addr < e.addr ||
                          (entries[i - 1].addr == e.addr && entries[i - 1].name < e.name));
        }
    }
    return 0;
}
