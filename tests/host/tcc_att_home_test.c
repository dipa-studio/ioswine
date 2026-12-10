#define main att_tracking_suite_main
#include "att_tracking_test.c"
#undef main
#include <sys/stat.h>

static const char *home;
static const char *current_home(void) { return home; }

int main(void) {
    char tmp[] = "build/att-home-XXXXXX";
    char absolute[1024], path[1200];
    assert(mkdtemp(tmp));
    char *resolved = realpath(tmp, NULL);
    assert(resolved && snprintf(absolute, sizeof(absolute), "%s", resolved) < (int)sizeof(absolute));
    free(resolved);
    snprintf(path, sizeof(path), "%s/Library", absolute);
    assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/Library/Preferences", absolute);
    assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/Library/Preferences/ioswine-att-status.txt", absolute);
    FILE *f = fopen(path, "w");
    assert(f && fputs("status=2\n", f) >= 0 && !fclose(f));
    att_ops_t ops = {.dlsym_fn = m_dlsym, .getenv_fn = m_getenv, .home_dir_fn = current_home};
    att_tracking_test_configure(&ops);
    assert(!att_tracking_install_hooks());
    uint64_t (*status)(void *, void *) = att_tracking_test_hook_imp(ATT_HOOK_TM_STATUS);
    assert(status(NULL, NULL) == ATT_STATUS_NOT_DETERMINED);
    home = absolute;
    assert(status(NULL, NULL) == ATT_STATUS_DENIED);
    unlink(path);
    snprintf(path, sizeof(path), "%s/Library/Preferences", absolute);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/Library", absolute);
    rmdir(path);
    rmdir(absolute);
    return 0;
}
