/*
 * sysinfo.c - Device status, storage, build info, and su-based launcher actions.
 */
#define _GNU_SOURCE /* tdestroy for the storage helper's hard-link table */
#include "sysinfo.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK_CMD_PREFIX \
    "if [ ! -x " ISWS_LAUNCH_SCRIPT " ]; then " \
    "echo 'missing " ISWS_LAUNCH_SCRIPT " (run release.sh)'; exit 126; " \
    "fi; "
#define LAUNCH_CMD_PREFIX CHECK_CMD_PREFIX "exec " ISWS_LAUNCH_SCRIPT " "

#define APP(name, key) { name, key, name ".app", LAUNCH_CMD_PREFIX key }
static const struct {
    const char *name, *key, *bundle, *launch_cmd;
} apps[ISWS_APP_COUNT] = {
    [ISWS_APP_AIDOKU]  = APP("Aidoku", "aidoku"),
    [ISWS_APP_YATTEE]  = APP("Yattee", "yattee"),
    [ISWS_APP_FEATHER] = APP("Feather", "feather"),
};

bool isws_app_bundle_name_valid(const char *name) {
    if (!name) return false;
    size_t n = strnlen(name, ISWS_BUNDLE_NAME_MAX + 1);
    return n > 4 && n <= ISWS_BUNDLE_NAME_MAX && !strcmp(name + n - 4, ".app") &&
           name[0] != '.' && name[0] != '-' && !strstr(name, "..") &&
           strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == n;
}

#ifdef ISWS_STORAGE_HELPER
/* Separate executable in the APK's installed native library directory.
 * Measures storage and purges Library/Caches + tmp for built-in keys and
 * validated .app bundle names (home/bundle-<slug>). */
#include <dirent.h>
#include <inttypes.h>
#include <search.h>
#include <sys/stat.h>
#include "session_process.c"

/* The APK builds the standalone helper from this translation unit. Use the
 * same bounded XML/bplist reader as the guest's Launch Services shim. */
#include "../../../../libsystem_kernel/src/bplist.c"
#include "../../../../libsystem_kernel/src/csops.c"

enum bucket { SHARED, BUNDLE, PRIVATE, PURGEABLE, BUCKET_COUNT };
enum location { OTHER, HOME, LIBRARY };

struct linked_file {
    ino_t ino;
    enum bucket bucket;
    int64_t blocks;
};

struct usage {
    dev_t dev;
    int64_t blocks[BUCKET_COUNT]; /* allocated 512-byte blocks */
    void *links; /* only multiply-linked files need inode tracking */
};

static int compare_inode(const void *a, const void *b) {
    ino_t x = ((const struct linked_file *)a)->ino;
    ino_t y = ((const struct linked_file *)b)->ino;
    return x < y ? -1 : x > y;
}

static bool count_blocks(struct usage *usage, const struct stat *st, enum bucket bucket) {
    int64_t blocks = st->st_blocks;
    if (blocks < 0 || blocks > INT64_MAX - usage->blocks[bucket]) return false;
    if (!S_ISDIR(st->st_mode) && st->st_nlink > 1) {
        struct linked_file *link = malloc(sizeof(*link));
        if (!link) return false;
        *link = (struct linked_file){st->st_ino, bucket, blocks};
        struct linked_file **entry = tsearch(link, &usage->links, compare_inode);
        if (!entry || *entry != link) {
            free(link);
            if (!entry) return false;
            /* A cache link cannot free a file still referenced by Documents.
             * Use the most persistent owner, regardless of readdir order. */
            if ((*entry)->bucket <= bucket) return true;
            usage->blocks[(*entry)->bucket] -= (*entry)->blocks;
            (*entry)->bucket = bucket;
            (*entry)->blocks = blocks;
        }
    }
    usage->blocks[bucket] += blocks;
    return true;
}

static bool walk_dir(struct usage *usage, int fd, enum bucket bucket,
                     enum location location, unsigned depth) {
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return false; }
    struct stat st;
    bool ok = depth < 128 && !fstat(fd, &st) && st.st_dev == usage->dev &&
              (location == HOME || count_blocks(usage, &st, bucket));
    while (ok) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) { ok = errno == 0; break; }
        const char *name = ent->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        /* Only Documents, Library and tmp contribute to the two data rows. */
        if (location == HOME && strcmp(name, "Documents") && strcmp(name, "Library") &&
            strcmp(name, "tmp")) continue;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { ok = false; break; }
        if (st.st_dev != usage->dev) continue;
        enum bucket child = bucket;
        if ((location == HOME && !strcmp(name, "tmp")) ||
            (location == LIBRARY && !strcmp(name, "Caches"))) child = PURGEABLE;
        if (S_ISDIR(st.st_mode)) {
            int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            enum location loc = location == HOME && !strcmp(name, "Library") ? LIBRARY : OTHER;
            ok = next >= 0 && walk_dir(usage, next, child, loc, depth + 1);
        } else {
            ok = count_blocks(usage, &st, child); /* lstat only, including links and FIFOs */
        }
    }
    closedir(dir);
    return ok;
}

static int open_dir(int parent, const char *name) {
    return openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static const char *plist_text(const bp_value *v) {
    if (!v || v->type != BP_STRING || v->len < 2 || v->len > 513 ||
        strlen((const char *)v->s) + 1 != v->len) return NULL;
    for (uint32_t i = 0; i + 1 < v->len; ++i)
        if (v->s[i] < 32 || v->s[i] == 127) return NULL;
    return (const char *)v->s;
}

/* Output is line-framed UTF-8. Missing or malformed metadata leaves the
 * presenter's stem label intact, without preventing a storage measurement. */
static void bundle_metadata(int bundle) {
    int fd = openat(bundle, "Info.plist", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    uint8_t *bytes = NULL, *memory = NULL;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 1024 * 1024) goto done;
    size_t size = (size_t)st.st_size;
    bytes = malloc(size);
    memory = malloc(4 * 1024 * 1024);
    if (!bytes || !memory) goto done;
    size_t offset = 0;
    while (offset < size) {
        ssize_t n = read(fd, bytes + offset, size - offset);
        if (n <= 0) goto done;
        offset += (size_t)n;
    }
    bp_arena arena;
    bp_arena_init(&arena, memory, 4 * 1024 * 1024);
    csops_info payload = {.has_entitlements = 1, .entitlements = bytes, .entitlements_len = (uint32_t)size};
    bp_value *dict = csops_entitlements_plist(&payload, &arena);
    if (!dict) goto done;
    const char *name = plist_text(bp_dict_get(dict, "CFBundleDisplayName"));
    if (!name) name = plist_text(bp_dict_get(dict, "CFBundleName"));
    const char *id = plist_text(bp_dict_get(dict, "CFBundleIdentifier"));
    if (name) printf("NAME=%s\n", name);
    if (id) printf("ID=%s\n", id);
    fflush(stdout); /* a large bundle walk can hit its deadline */
done:
    free(memory);
    free(bytes);
    close(fd);
}

static bool scan_runtime(struct usage *usage, int base) {
    const char *dirs[] = {"dsc", "root"};
    const char *files[] = {"ioswine-loader", "libsystem_kernel.dylib", "tls_sites.bin"};
    bool found = false;
    for (size_t i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        int fd = open_dir(base, dirs[i]);
        if (fd < 0 && errno == ENOENT) continue;
        if (fd < 0 || !walk_dir(usage, fd, SHARED, OTHER, 0)) return false;
        found = true;
    }
    for (size_t i = 0; i < sizeof(files)/sizeof(*files); ++i) {
        struct stat st;
        if (fstatat(base, files[i], &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) continue;
            return false;
        }
        if (st.st_dev != usage->dev || !S_ISREG(st.st_mode) || !count_blocks(usage, &st, SHARED))
            return false;
        found = true;
    }
    return found;
}

/* Empty one directory without following links or leaving its filesystem.
 * The directory itself stays; *blocks counts allocated 512-byte blocks of
 * removed singly-linked files and directories. */
static bool purge_dir(int fd, dev_t dev, unsigned depth, int64_t *blocks) {
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return false; }
    bool ok = depth < 128;
    while (ok) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) { ok = errno == 0; break; }
        const char *name = ent->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { ok = false; break; }
        if (st.st_dev != dev) { ok = false; continue; } /* leave a mount point alone */
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub < 0 || !purge_dir(sub, dev, depth + 1, blocks)) { ok = false; continue; }
            if (unlinkat(fd, name, AT_REMOVEDIR)) { ok = false; continue; }
        } else if (unlinkat(fd, name, 0)) { /* a link is removed, never its target */
            ok = false;
            continue;
        } else if (st.st_nlink > 1) {
            continue; /* another name still holds these blocks */
        }
        *blocks += st.st_blocks;
    }
    closedir(dir);
    return ok;
}

static int purge(int base, const char *key) {
    int homes = open_dir(base, "home");
    int home = homes >= 0 ? open_dir(homes, key) : -1;
    if (homes >= 0) close(homes);
    struct stat st;
    if (home < 0 || fstat(home, &st)) {
        if (home >= 0) close(home);
        printf("PURGED_KB=0\n");
        return 0; /* nothing staged for this app yet */
    }
    int64_t blocks = 0;
    bool ok = true;
    int tmp = open_dir(home, "tmp");
    if (tmp >= 0) ok = purge_dir(tmp, st.st_dev, 0, &blocks) && ok;
    else if (errno != ENOENT) ok = false;
    int library = open_dir(home, "Library");
    int caches = library >= 0 ? open_dir(library, "Caches") : -1;
    if (caches >= 0) ok = purge_dir(caches, st.st_dev, 0, &blocks) && ok;
    else if (errno != ENOENT) ok = false;
    if (library >= 0) close(library);
    close(home);
    printf("PURGED_KB=%" PRId64 "\n", blocks / 2 + blocks % 2);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--session-status")) return scan_processes(NULL) != 0;
    if (argc == 2 && !strcmp(argv[1], "--session-stop")) return session_stop();
    int app = 0;
    bool purging = argc == 3 && !strcmp(argv[1], "purge");
    if (argc != 2 && !purging) return 2;
    const char *key = argv[argc - 1];
    while (app < ISWS_APP_COUNT && strcmp(key, apps[app].key)) ++app;
    bool dynamic = app == ISWS_APP_COUNT;
    if (dynamic && !isws_app_bundle_name_valid(key)) return 2;
    const char *bundle_name = dynamic ? key : apps[app].bundle;
    char home_key[ISWS_BUNDLE_NAME_MAX + 8] = "bundle-";
    if (dynamic) {
        for (size_t i = 0; i < strlen(key) - 4; ++i) home_key[7 + i] = (char)tolower((unsigned char)key[i]);
        key = home_key;
    }
    alarm(purging ? 20 : 3); /* also bound the walk if the presenter or its su process exits */
#ifdef __ANDROID__
    int parent = open("/data/local/tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
#else
    int parent = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); /* host fixture */
#endif
    if (parent < 0) return 1;
    int base = open_dir(parent, "ioswine");
    close(parent);
    struct stat st;
    if (base < 0 || fstat(base, &st)) return 1;
    if (purging) {
        int rc = purge(base, key);
        close(base);
        return rc;
    }
    struct usage usage = {.dev = st.st_dev};
    bool known[BUCKET_COUNT];
    known[SHARED] = !dynamic && scan_runtime(&usage, base);
    int bundle = open_dir(base, bundle_name);
    if (dynamic && bundle >= 0) bundle_metadata(bundle);
    known[BUNDLE] = bundle >= 0 && walk_dir(&usage, bundle, BUNDLE, OTHER, 0);
    int homes = open_dir(base, "home");
    int home = homes >= 0 ? open_dir(homes, key) : -1;
    if (homes >= 0) close(homes);
    known[PRIVATE] = known[PURGEABLE] = home >= 0 && walk_dir(&usage, home, PRIVATE, HOME, 0);
    close(base);
    static const char *const keys[] = {"SHARED", "BUNDLE", "PRIVATE", "PURGEABLE"};
    for (int i = 0; i < BUCKET_COUNT; ++i) {
        if (known[i]) printf("%s_KB=%" PRId64 "\n", keys[i], usage.blocks[i]/2 + usage.blocks[i]%2);
    }
    tdestroy(usage.links, free);
    return 0;
}

#else /* presenter */

void isws_sysinfo_init(isws_sysinfo_t *info) {
    if (!info) return;
    memset(info, 0, sizeof(*info));
    snprintf(info->selinux, sizeof(info->selinux), "unknown");
    info->storage_app = ISWS_APP_COUNT;
    info->bundle_kb = -1;
    info->persistent_kb = -1;
    info->purgeable_kb = -1;
    info->shared_runtime_kb = -1;
    info->data_total_kb = -1;
    info->data_avail_kb = -1;
    info->last_exit_code = -1;
    info->last_duration_s = -1;
    info->last_frames = -1;
}

static void str_copy_trim(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    size_t n = strlen(src);
    while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == '\t' ||
                     src[n - 1] == '\r' || src[n - 1] == '\n')) {
        n--;
    }
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int64_t parse_i64_or_neg(const char *s) {
    if (!s) return -1;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '\0' || (*s != '-' && !isdigit((unsigned char)*s))) return -1;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || end == s) return -1;
    return (int64_t)v;
}

static void parse_file_line(isws_file_info_t *f, const char *val) {
    if (!f || !val) return;
    while (*val == ' ' || *val == '\t') val++;
    if (*val == '\0') return;
    char sha[65] = {0};
    long long sz = -1, mt = -1;
    int n = sscanf(val, "%lld %lld %64s", &sz, &mt, sha);
    if (n >= 2 && sz >= 0) {
        f->exists = true;
        f->size_bytes = (int64_t)sz;
        f->mtime_sec = (int64_t)mt;
        if (n == 3) {
            memcpy(f->sha256, sha, sizeof(f->sha256));
        }
    }
}

static void parse_df_line(isws_sysinfo_t *out, const char *line) {
    if (!out || !line) return;
    /* df -Pk /data last line: <fs> <1k-blocks> <used> <avail> <pct%> <mount> */
    char fs[128], pct[32], mnt[128];
    long long tot = -1, used = -1, avail = -1;
    if (sscanf(line, "%127s %lld %lld %lld %31s %127s",
               fs, &tot, &used, &avail, pct, mnt) >= 4) {
        if (tot >= 0) out->data_total_kb = (int64_t)tot;
        if (avail >= 0) out->data_avail_kb = (int64_t)avail;
    }
}

static void append_text_bounded(char *dst, size_t cap, const char *line) {
    if (!dst || cap == 0 || !line) return;
    size_t cur = strlen(dst);
    if (cur + 1 >= cap) return;
    size_t llen = strlen(line);
    if (cur > 0 && cur + 1 < cap) {
        dst[cur++] = '\n';
        dst[cur] = '\0';
    }
    size_t avail = cap - 1 - cur;
    if (llen > avail) llen = avail;
    memcpy(dst + cur, line, llen);
    dst[cur + llen] = '\0';
}

/* Like append_text_bounded, but a full buffer drops its oldest lines: a
 * log tail must end with the most recent line. */
static void append_tail_bounded(char *dst, size_t cap, const char *line) {
    if (!dst || cap < 2 || !line) return;
    size_t llen = strlen(line);
    if (llen > cap - 2) llen = cap - 2;
    size_t cur = strlen(dst);
    size_t need = (cur ? cur + 1 : 0) + llen;
    if (need > cap - 1) {
        size_t drop = need - (cap - 1);
        const char *keep = dst + drop;
        const char *nl = drop <= cur ? memchr(keep, '\n', cur - drop) : NULL;
        size_t from = nl ? (size_t)(nl + 1 - dst) : cur;
        memmove(dst, dst + from, cur - from + 1);
        cur -= from;
    }
    if (cur) dst[cur++] = '\n';
    memcpy(dst + cur, line, llen);
    dst[cur + llen] = '\0';
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool is_crash_line(const char *line) {
    static const char *const k_pats[] = {
        "SIGSEGV", "SIGABRT", "SIGBUS", "SIGILL", "SIGSYS",
        "Segmentation fault", "FATAL", "panic", "Assertion",
        "unimplemented", "abort", "Killed", "Terminated"
    };
    if (!line || !*line) return false;
    /* Ignore our own launcher header/footer markers. */
    if (strncmp(line, "=== ioswine launch ", 19) == 0) return false;
    for (size_t i = 0; i < sizeof(k_pats) / sizeof(k_pats[0]); i++) {
        if (contains_ci(line, k_pats[i])) return true;
    }
    return false;
}

static void parse_meta_line(isws_sysinfo_t *out, const char *line) {
    if (!out || !line || !*line) return;
    const char *p;
    if (strncmp(line, "settings: ", 10) == 0) {
        /* Keep only the fixed key=value vocabulary launch.sh prints. */
        size_t n = 0;
        for (p = line + 10; *p && n + 1 < sizeof(out->last_settings); ++p) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '=' || c == ' ' || c == '@' || c == '-' || c == '.')
                out->last_settings[n++] = (char)c;
        }
        out->last_settings[n] = '\0';
        return;
    }
    if (strstr(line, "classic GPU scanout requested")) out->last_gpu_session = true;
    if (strstr(line, "trustd broker active")) out->last_trustd_active = true;
    if (strstr(line, "Yattee playback helpers ready")) out->last_playback_ready = true;
    if (!strcmp(line, "[clipboard] listener ready=1")) out->last_clipboard_ready = true;
    static const char clip_pid[] = "Clipboard Sync guest pid=";
    if (!strncmp(line, clip_pid, sizeof(clip_pid) - 1)) {
        const char *digits = line + sizeof(clip_pid) - 1;
        int64_t pid = parse_i64_or_neg(digits);
        if (pid > 0 && pid <= INT32_MAX && !digits[strspn(digits, "0123456789")]) out->clipboard_guest_pid = (int32_t)pid;
    }
    if (strstr(line, "GLES helper") || strstr(line, "AAudio helper")) out->last_playback_failed = true;
    if (strncmp(line, "=== ioswine launch ", 19) == 0) {
        if (!strncmp(line + 19, "start=", 6)) out->log_start_epoch = parse_i64_or_neg(line + 25);
        p = strstr(line, " app=");
        if (p) {
            size_t n = 0;
            for (p += 5; *p && strchr("abcdefghijklmnopqrstuvwxyz0123456789._-", *p) &&
                         n + 1 < sizeof(out->last_app); ++p) out->last_app[n++] = *p;
            out->last_app[n] = '\0';
        }
        p = strstr(line, "exit=");
        if (p) {
            int ec = 0;
            if (sscanf(p, "exit=%d", &ec) == 1) {
                out->has_last_run = true;
                out->last_exit_code = ec;
            }
        }
        p = strstr(line, "duration=");
        if (p) {
            long long dur = 0;
            if (sscanf(p, "duration=%lld", &dur) == 1 && dur >= 0) {
                out->has_last_run = true;
                out->last_duration_s = (int64_t)dur;
            }
        }
        return;
    }
    if ((p = strstr(line, "presented=")) != NULL) {
        long long fr = -1;
        if (sscanf(p, "presented=%lld", &fr) == 1 && fr >= 0) {
            out->last_frames = (int64_t)fr;
        }
    } else if ((p = strstr(line, "frames=")) != NULL) {
        long long fr = -1;
        if (sscanf(p, "frames=%lld", &fr) == 1 && fr >= 0) {
            out->last_frames = (int64_t)fr;
        }
    }
    if (is_crash_line(line)) {
        str_copy_trim(out->last_crash, sizeof(out->last_crash), line);
        out->has_last_run = true;
    }
}

/* Accept one name per probe record, and older slash-separated lists. */
static void parse_staged(isws_sysinfo_t *out, const char *list) {
    while (*list && out->staged_count < ISWS_MAX_STAGED_BUNDLES) {
        const char *end = strchr(list, '/');
        size_t n = end ? (size_t)(end - list) : strlen(list);
        if (n <= ISWS_BUNDLE_NAME_MAX) {
            char name[ISWS_BUNDLE_NAME_MAX + 1];
            memcpy(name, list, n);
            name[n] = '\0';
            if (isws_app_bundle_name_valid(name)) memcpy(out->staged[out->staged_count++], name, n + 1);
        }
        if (!end) break;
        list = end + 1;
    }
}

void isws_sysinfo_parse_probe(isws_sysinfo_t *out, const char *probe_output) {
    if (!out) return;
    isws_sysinfo_init(out);
    out->probed = true;
    if (!probe_output || !*probe_output) return;

    enum { SEC_KV = 0, SEC_REL, SEC_META, SEC_TAIL } sec = SEC_KV;
    const char *cur = probe_output;
    char line[1024];

    while (*cur) {
        const char *nl = strchr(cur, '\n');
        size_t len = nl ? (size_t)(nl - cur) : strlen(cur);
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, cur, len);
        line[len] = '\0';
        if (len > 0 && line[len - 1] == '\r') line[len - 1] = '\0';
        cur = nl ? (nl + 1) : (cur + strlen(cur));

        if (strcmp(line, "===RELEASE_BEGIN===") == 0) { sec = SEC_REL; continue; }
        if (strcmp(line, "===RELEASE_END===") == 0)   { sec = SEC_KV;  continue; }
        if (strcmp(line, "===LOG_META_BEGIN===") == 0){ sec = SEC_META;continue; }
        if (strcmp(line, "===LOG_META_END===") == 0)  { sec = SEC_KV;  continue; }
        if (strcmp(line, "===LOG_TAIL_BEGIN===") == 0){ sec = SEC_TAIL;continue; }
        if (strcmp(line, "===LOG_TAIL_END===") == 0)  { sec = SEC_KV;  continue; }

        if (sec == SEC_REL) {
            append_text_bounded(out->release_txt, sizeof(out->release_txt), line);
            continue;
        }
        if (sec == SEC_META) {
            parse_meta_line(out, line);
            continue;
        }
        if (sec == SEC_TAIL) {
            out->has_last_run = true;
            append_tail_bounded(out->log_tail, sizeof(out->log_tail), line);
            if (is_crash_line(line) && out->last_crash[0] == '\0') {
                str_copy_trim(out->last_crash, sizeof(out->last_crash), line);
            }
            continue;
        }

        if (strncmp(line, "ROOT=1", 6) == 0) {
            out->root_available = true;
        } else if (strncmp(line, "GPU_SELECTED=", 13) == 0) {
            const char *digest = line + 13;
            if (strlen(digest) == 64 && strspn(digest, "0123456789abcdef") == 64)
                memcpy(out->gpu_selected, digest, sizeof(out->gpu_selected));
        } else if (strncmp(line, "APPS=", 5) == 0) {
            parse_staged(out, line + 5);
        } else if (strncmp(line, "SELINUX=", 8) == 0) {
            str_copy_trim(out->selinux, sizeof(out->selinux), line + 8);
            if (out->selinux[0] == '\0') snprintf(out->selinux, sizeof(out->selinux), "unknown");
        } else if (strncmp(line, "DF_DATA=", 8) == 0) {
            parse_df_line(out, line + 8);
        } else if (strncmp(line, "FILE_ioswine-loader=", 20) == 0) {
            parse_file_line(&out->loader_info, line + 20);
        } else if (strncmp(line, "FILE_libsystem_kernel.dylib=", 28) == 0) {
            parse_file_line(&out->dylib_info, line + 28);
        } else if (!strncmp(line, "SESSION_AGE=", 12)) {
            out->session_age_s = parse_i64_or_neg(line + 12);
        } else if (!strncmp(line, "SCRIPT_PID=", 11)) {
            out->launch_sh_pid = atoi(line + 11);
            out->launch_sh_running = out->launch_sh_pid > 0;
        } else if (!strncmp(line, "TRUST_PID=", 10)) {
            out->trustd_pid = atoi(line + 10);
            out->trustd_running = out->trustd_pid > 0;
        } else if (!strncmp(line, "METAL_PID=", 10)) {
            out->metal_helper_running = atoi(line + 10) > 0;
        } else if (!strncmp(line, "AV_PID=", 7)) {
            out->av_helper_running = atoi(line + 7) > 0;
        } else if (strncmp(line, "PID=", 4) == 0) {
            int64_t pid = parse_i64_or_neg(line + 4);
            if (pid > 0) {
                out->loader_running = true;
                out->loader_pid = (int32_t)pid;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Process execution helpers                                           */
/* ------------------------------------------------------------------ */

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void exec_su(const char *cmd) {
    static const char *const k_su_paths[] = {
        "/system/bin/su",
        "/system/xbin/su",
        "/sbin/su",
        "/debug_ramdisk/su",
        "/su/bin/su",
        "/vendor/bin/su",
    };
    const char *argv[] = { "su", "-c", (char *)cmd, NULL };
    execvp("su", (char *const *)argv);
    for (size_t i = 0; i < sizeof(k_su_paths) / sizeof(k_su_paths[0]); i++) {
        execv(k_su_paths[i], (char *const *)argv);
    }
    _exit(127);
}

/* Run argv (or su -c cmd if use_su) capturing stdout+stderr into out_buf,
 * killing the child if timeout_ms > 0 expires. Returns child exit status
 * (>= 0) or -1 on spawn/timeout error. */
static int run_cmd_cancelable(int cancel_fd, bool use_su, const char *const argv[],
                           const char *su_cmd, int timeout_ms,
                           char *out_buf, size_t out_cap) {
    int pfd[2];
    if (out_buf && out_cap > 0) out_buf[0] = '\0';
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        if (use_su) {
            exec_su(su_cmd);
        } else {
            execvp(argv[0], (char *const *)argv);
        }
        _exit(127);
    }

    close(pfd[1]);
    size_t used = 0;
    int64_t deadline = timeout_ms > 0 ? mono_ms() + timeout_ms : 0;
    bool eof = false;
    for (;;) {
        /* Closing stdout need not mean the helper (or su) has exited. Keep
         * the same deadline while reaping it, even after an early EOF. */
        if (eof) {
            int st;
            pid_t result = waitpid(pid, &st, (deadline || cancel_fd >= 0) ? WNOHANG : 0);
            if (result == pid) {
                close(pfd[0]);
                if (WIFEXITED(st)) return WEXITSTATUS(st);
                return WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
            }
            if (result < 0 && errno != EINTR) {
                close(pfd[0]);
                return -1;
            }
        }

        int wait_ms = eof ? 10 : -1;
        if (deadline) {
            int64_t remaining = deadline - mono_ms();
            if (remaining <= 0) break;
            if (wait_ms < 0 || remaining < wait_ms) wait_ms = (int)remaining;
        }
        struct pollfd p[] = {{.fd = eof ? -1 : pfd[0], .events = POLLIN}, {.fd = cancel_fd, .events = POLLIN}};
        int pr = poll(p, 2, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (p[1].revents) break;
        char tmp[512];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n == 0) eof = true;
        if (n < 0 && errno != EINTR) break;
        if (n > 0 && cancel_fd >= 0 && out_buf && out_cap > (size_t)n && used + (size_t)n >= out_cap) {
            size_t drop = used + (size_t)n + 1 - out_cap;
            memmove(out_buf, out_buf + drop, used - drop);
            used -= drop; /* retain the final launch diagnostic, even after a verbose su startup */
        }
        if (n > 0 && out_buf && used + 1 < out_cap) {
            size_t copy = (size_t)n;
            if (copy > out_cap - 1 - used) copy = out_cap - 1 - used;
            memcpy(out_buf + used, tmp, copy);
            used += copy;
            out_buf[used] = '\0';
        }
    }
    close(pfd[0]);
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) { }
    return -1;
}

static int run_cmd_capture(bool use_su, const char *const argv[], const char *cmd, int timeout,
                           char *buf, size_t cap) {
    return run_cmd_cancelable(-1, use_su, argv, cmd, timeout, buf, cap);
}

#define SESSION_HELPER "apk=$(pm path org.ioswine.surface | head -n 1); case $apk in package:/*/base.apk) " \
    "apk=${apk#package:}; helper=${apk%/base.apk}/lib/arm64/libioswine-storage.so;; *) exit 1;; esac; "
#define PROCESS_STATUS SESSION_HELPER "\"$helper\" --session-status || exit 1; "
#define LOG_TAIL "echo ===LOG_TAIL_BEGIN===; tail -n 120 \"$D/last-run.log\" 2>/dev/null | cut -c1-200; echo ===LOG_TAIL_END==="
static const char *k_probe_cmd =
    "D=" ISWS_IOSWINE_DIR "; "
    "echo ROOT=1; "
    "echo SELINUX=$(getenforce 2>/dev/null || echo unknown); "
    "echo DF_DATA=$(df -Pk /data 2>/dev/null | tail -n 1); "
    "for f in ioswine-loader libsystem_kernel.dylib; do "
    "  if [ -e \"$D/$f\" ]; then "
    "    echo FILE_${f}=$(stat -c '%s %Y' \"$D/$f\" 2>/dev/null) "
    "$(sha256sum \"$D/$f\" 2>/dev/null | cut -d' ' -f1); "
    "  fi; "
    "done; "
    /* A failed or slow session scan (pm path while the phone is busy) must not
     * drop the bundle list below: the Apps grid would shrink to the 3 built-ins. */
    "(" PROCESS_STATUS ") || echo SESSION_STATUS_FAILED=1; "
    "echo GPU_SELECTED=$(head -c 64 \"$D/classic-gpu/selected\" 2>/dev/null); "
    "(cd \"$D\" || exit; count=0; for b in *.app; do "
    "case $b in .*|-*|*..*|*[!A-Za-z0-9._-]*) continue;; esac; "
    "[ ${#b} -le 128 ] && [ -d \"$b\" ] && [ ! -L \"$b\" ] && "
    "[ -f \"$b/Info.plist\" ] && [ ! -L \"$b/Info.plist\" ] || continue; "
    "printf 'APPS=%s/\\n' \"$b\"; count=$((count+1)); [ $count -lt 32 ] || break; done); "
    "echo ===RELEASE_BEGIN===; "
    "cat \"$D/release.txt\" 2>/dev/null || true; "
    "echo ===RELEASE_END===; "
    "echo ===LOG_META_BEGIN===; "
    /* Profiled runs write multi-MB logs and toybox grep -i scans them at
     * ~1 s/MB, which pushed this probe past its 5 s limit: the launcher then
     * showed "no root", three built-in apps and no GPU candidate. Scan the
     * first 64 KiB (launch header, settings, helpers) and the last 256 KiB
     * (crash, frame counters, exit) of large logs. */
    "lg() { f=\"$D/last-run.log\"; s=$(stat -c %s \"$f\" 2>/dev/null || echo 0); "
    "if [ \"$s\" -gt 327680 ]; then head -c 65536 \"$f\"; echo; tail -c 262144 \"$f\"; "
    "else cat \"$f\"; fi; } 2>/dev/null; "
    "lg | grep -E '^=== ioswine launch ' | tail -n 4 || true; "
    "lg | grep -iE 'SIGSEGV|SIGABRT|SIGBUS|SIGILL|SIGSYS|FATAL|panic|abort|Segmentation fault|unimplemented|Killed|Assertion' | tail -n 3 || true; "
    "lg | grep -E 'presented=|frames=' | tail -n 3 || true; "
    "lg | grep -E '^settings: |classic GPU scanout requested|trustd broker active|Yattee playback helpers ready|(GLES|AAudio) helper' | tail -n 8 || true; "
    "lg | grep -E '^Clipboard Sync guest pid=[0-9]+$|^\\[clipboard\\] listener ready=1$' | tail -n 2 || true; "
    "echo ===LOG_META_END===; "
    LOG_TAIL;

bool isws_sysinfo_collect_live(isws_sysinfo_t *info) {
    char buf[32768];
    const char *cmd = "D=" ISWS_IOSWINE_DIR "; " PROCESS_STATUS
        "echo ===LOG_META_BEGIN===; head -n 1 \"$D/last-run.log\" 2>/dev/null; echo ===LOG_META_END===; " LOG_TAIL;
    if (run_cmd_capture(true, NULL, cmd, 5000, buf, sizeof(buf))) return false;
    isws_sysinfo_t live;
    isws_sysinfo_parse_probe(&live, buf);
    info->loader_running = live.loader_running;
    info->loader_pid = live.loader_pid;
    info->launch_sh_running = live.launch_sh_running;
    info->launch_sh_pid = live.launch_sh_pid;
    info->trustd_running = live.trustd_running;
    info->trustd_pid = live.trustd_pid;
    info->metal_helper_running = live.metal_helper_running;
    info->av_helper_running = live.av_helper_running;
    info->session_age_s = live.session_age_s;
    bool same_log = live.log_start_epoch > 0 && live.log_start_epoch == info->log_start_epoch;
    info->last_gpu_session = strstr(live.log_tail, "classic GPU scanout requested") || (same_log && info->last_gpu_session);
    info->last_trustd_active = strstr(live.log_tail, "trustd broker active") || (same_log && info->last_trustd_active);
    info->log_start_epoch = live.log_start_epoch;
    memcpy(info->log_tail, live.log_tail, sizeof(info->log_tail));
    return true;
}

/* Resolve the helper from the installed, arm64-only APK, never from the
 * staged runtime or a path supplied by a renderer, app or document provider.
 * Keep its stdout separate from last-run.log and release.txt. */
static void collect_storage(isws_sysinfo_t *out, isws_app_t app) {
    if ((unsigned)app >= ISWS_APP_COUNT) return;
    char cmd[384], buf[256];
    snprintf(cmd, sizeof(cmd),
             "apk=$(pm path org.ioswine.surface 2>/dev/null | head -n 1); "
             "case \"$apk\" in package:/*/base.apk) apk=${apk#package:}; "
             "exec \"${apk%%/base.apk}/lib/arm64/libioswine-storage.so\" %s;; "
             "*) exit 1;; esac", apps[app].key);
    if (run_cmd_capture(true, NULL, cmd, 5000, buf, sizeof(buf)) != 0) return;
    out->storage_app = app;
    char *save;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *value = strchr(line, '=');
        if (!value) continue;
        *value++ = '\0';
        if (!*value || value[strspn(value, "0123456789")]) continue;
        int64_t kb = parse_i64_or_neg(value);
        if (!strcmp(line, "BUNDLE_KB")) out->bundle_kb = kb;
        else if (!strcmp(line, "PRIVATE_KB")) out->persistent_kb = kb;
        else if (!strcmp(line, "PURGEABLE_KB")) out->purgeable_kb = kb;
        else if (!strcmp(line, "SHARED_KB")) out->shared_runtime_kb = kb;
    }
}

void isws_sysinfo_collect(isws_sysinfo_t *out, isws_app_t app) {
    if (!out) return;
    char buf[32768];
    int rc = run_cmd_capture(true, NULL, k_probe_cmd, 12000, buf, sizeof(buf));
    if (rc == 0 && strstr(buf, "ROOT=1") != NULL) {
        isws_sysinfo_parse_probe(out, buf);
        collect_storage(out, app);
        return;
    }

    /* Fallback without root: best-effort SELinux + /data statvfs. */
    isws_sysinfo_init(out);
    out->probed = true;
    out->root_available = false;

    const char *getenf_argv[] = { "getenforce", NULL };
    char se[64] = {0};
    if (run_cmd_capture(false, getenf_argv, NULL, 1000, se, sizeof(se)) == 0) {
        str_copy_trim(out->selinux, sizeof(out->selinux), se);
        if (out->selinux[0] == '\0') snprintf(out->selinux, sizeof(out->selinux), "unknown");
    } else {
        int fd = open("/sys/fs/selinux/enforce", O_RDONLY);
        if (fd >= 0) {
            char c = '\0';
            ssize_t r = read(fd, &c, 1);
            close(fd);
            if (r == 1) {
                snprintf(out->selinux, sizeof(out->selinux), "%s",
                         c == '1' ? "Enforcing" : "Permissive");
            }
        }
    }

    struct statvfs sv;
    if (statvfs("/data", &sv) == 0 ||
        statvfs("/data/data/org.ioswine.surface", &sv) == 0) {
        uint64_t fr = (uint64_t)(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
        out->data_total_kb = (int64_t)(((uint64_t)sv.f_blocks * fr) / 1024u);
        out->data_avail_kb = (int64_t)(((uint64_t)sv.f_bavail * fr) / 1024u);
    }
}

const char *isws_app_name(isws_app_t app) {
    return (unsigned)app < ISWS_APP_COUNT ? apps[app].name : NULL;
}

const char *isws_app_key(isws_app_t app) {
    return (unsigned)app < ISWS_APP_COUNT ? apps[app].key : NULL;
}

const char *isws_launch_cmd(isws_app_t app) {
    return (unsigned)app < ISWS_APP_COUNT ? apps[app].launch_cmd : NULL;
}

void isws_launch_opts_default(isws_launch_opts_t *opts) {
    if (!opts) return;
    *opts = (isws_launch_opts_t){.renderer = ISWS_RENDERER_GPU, .screen = ISWS_SCREEN_1440X3200, .credits = 1};
}

bool isws_launch_opts_valid(const isws_launch_opts_t *opts) {
    return opts && (unsigned)opts->renderer < ISWS_RENDERER_COUNT &&
           (unsigned)opts->screen < ISWS_SCREEN_COUNT && (opts->credits == 1 || opts->credits == 2) &&
           (!opts->clipboard || opts->renderer == ISWS_RENDERER_GPU);
}

const char *isws_renderer_name(isws_renderer_t renderer) {
    static const char *const names[ISWS_RENDERER_COUNT] = {"gpu", "cpu"};
    return (unsigned)renderer < ISWS_RENDERER_COUNT ? names[renderer] : NULL;
}

const char *isws_screen_name(isws_screen_t screen) {
    static const char *const names[ISWS_SCREEN_COUNT] = {"1440x3200@4", "1080x2400@3"};
    return (unsigned)screen < ISWS_SCREEN_COUNT ? names[screen] : NULL;
}

bool isws_format_launch_cmd(isws_app_t app, const isws_launch_opts_t *opts, char *buf, size_t cap) {
    if (!buf || !cap) return false;
    buf[0] = '\0';
    if (!isws_app_key(app) || !isws_launch_opts_valid(opts)) return false;
    int n = snprintf(buf, cap,
                     CHECK_CMD_PREFIX "export IOSWINE_RENDERER=%s IOSWINE_SCREEN=%s IOSWINE_SCANOUT_CREDITS=%u "
                     "IOSWINE_LIQUID_GLASS=%d IOSWINE_TRUSTD=%d IOSWINE_YATTEE_PLAYBACK=%d IOSWINE_CLIPBOARD_BRIDGE=%d; "
                     "exec " ISWS_LAUNCH_SCRIPT " %s",
                     isws_renderer_name(opts->renderer), isws_screen_name(opts->screen), (unsigned)opts->credits,
                     opts->liquid_glass, opts->trustd, opts->playback, opts->clipboard, isws_app_key(app));
    if (n < 0 || (size_t)n >= cap) {
        buf[0] = '\0';
        return false;
    }
    return true;
}

int isws_launch_app_blocking(isws_app_t app, const isws_launch_opts_t *opts, int cancel_fd, const char *gate,
                             char *err_buf, size_t err_cap) {
    char buf[1024], cmd[640];
    if (!isws_format_launch_cmd(app, opts, cmd, sizeof(cmd))) {
        str_copy_trim(err_buf, err_cap, "Unknown app or invalid Settings");
        return -1;
    }
    char gated_cmd[1024];
    snprintf(gated_cmd, sizeof(gated_cmd), "%s%s", gate, cmd);
    int rc = run_cmd_cancelable(cancel_fd, true, NULL, gated_cmd, 0, buf, sizeof(buf));
    if (err_buf && err_cap > 0) {
        size_t len = strlen(buf);
        while (len && isspace((unsigned char)buf[len - 1])) buf[--len] = '\0';
        const char *last = strrchr(buf, '\n');
        str_copy_trim(err_buf, err_cap, last ? last + 1 : buf);
    }
    return rc;
}

int isws_purge_app_cache(isws_app_t app, int64_t *freed_kb) {
    if (freed_kb) *freed_kb = -1;
    if ((unsigned)app >= ISWS_APP_COUNT) return -1;
    char cmd[384], buf[128];
    snprintf(cmd, sizeof(cmd),
             "apk=$(pm path org.ioswine.surface 2>/dev/null | head -n 1); "
             "case \"$apk\" in package:/*/base.apk) apk=${apk#package:}; "
             "exec \"${apk%%/base.apk}/lib/arm64/libioswine-storage.so\" purge %s;; "
             "*) exit 1;; esac", apps[app].key);
    int rc = run_cmd_capture(true, NULL, cmd, 25000, buf, sizeof(buf));
    const char *kb = strstr(buf, "PURGED_KB=");
    if (kb && freed_kb) {
        kb += 10;
        size_t digits = strspn(kb, "0123456789");
        if (digits && (kb[digits] == '\n' || kb[digits] == '\0')) *freed_kb = parse_i64_or_neg(kb);
    }
    return rc == 0 ? 0 : -1;
}

/* Preferred names first, then the largest *Icon*.png that fits. */
#define ICON_OK(f) "[ -f " f " ] && [ ! -L " f " ] && [ -s " f " ] && [ \"$(stat -c %%s " f ")\" -le 262144 ]"
bool isws_format_icon_cmd(const char *dir, const char *bundle_name, char *buf, size_t cap) {
    if (!buf || !cap) return false;
    buf[0] = '\0';
    if (!dir || dir[0] != '/' || strchr(dir, '\'') || !isws_app_bundle_name_valid(bundle_name)) return false;
    int n = snprintf(buf, cap,
                     "cd '%s' 2>/dev/null && [ -d '%s' ] && [ ! -L '%s' ] && cd '%s' || exit 3; f=; "
                     "for c in AppIcon60x60@3x.png 'AppIcon76x76@2x~ipad.png' AppIcon60x60@2x.png "
                     "*60x60@3x.png *60x60@2x.png *76x76@2x~ipad.png; do "
                     "if " ICON_OK("\"./$c\"") "; then f=./$c; break; fi; done; "
                     "if [ -z \"$f\" ]; then largest=0; for n in ./*Icon*.png; do "
                     "[ -f \"$n\" ] && [ ! -L \"$n\" ] || continue; size=$(stat -c %%s \"$n\") || continue; "
                     "if [ \"$size\" -le 262144 ] && [ \"$size\" -gt \"$largest\" ]; then f=$n; largest=$size; fi; done; fi; "
                     "[ -n \"$f\" ] || exit 4; echo ICON_BEGIN; base64 < \"$f\" || exit 5; echo; echo ICON_END",
                     dir, bundle_name, bundle_name, bundle_name);
    if (n < 0 || (size_t)n >= cap) {
        buf[0] = '\0';
        return false;
    }
    return true;
}
#undef ICON_OK

static int b64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool isws_parse_icon_output(const char *output, uint8_t *out, size_t cap, size_t *out_len) {
    static const uint8_t png[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (out_len) *out_len = 0;
    const char *p = output ? strstr(output, "ICON_BEGIN\n") : NULL;
    const char *end = p ? strstr(p, "\nICON_END") : NULL;
    if (!p || !end || !out) return false;
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0, pad = 0;
    for (p += 11; p < end; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        if (c == '=') { pad++; continue; }
        int v = b64_value(c);
        if (v < 0 || pad) return false; /* nothing may follow the padding */
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return false;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    if (pad > 2 || n < sizeof(png) || memcmp(out, png, sizeof(png))) return false;
    if (out_len) *out_len = n;
    return true;
}

bool isws_sysinfo_read_app_icon(const char *bundle_name, uint8_t *out, size_t cap, size_t *out_len) {
    char cmd[2048]; /* validated 128-byte bundle name appears three times */
    if (out_len) *out_len = 0;
    if (!out || !cap || !isws_format_icon_cmd(ISWS_IOSWINE_DIR, bundle_name, cmd, sizeof(cmd))) return false;
    if (cap > ISWS_APP_ICON_MAX) cap = ISWS_APP_ICON_MAX;
    size_t text_cap = ISWS_APP_ICON_MAX / 3 * 4 + ISWS_APP_ICON_MAX / 32 + 256; /* base64, wrapped */
    char *text = malloc(text_cap);
    if (!text) return false;
    bool ok = run_cmd_capture(true, NULL, cmd, 5000, text, text_cap) == 0 &&
              isws_parse_icon_output(text, out, cap, out_len);
    free(text);
    return ok;
}

int isws_stop_loader(char *err_buf, size_t err_cap) {
    char buf[512];
    const char *cmd =
        "( " SESSION_HELPER "exec \"$helper\" --session-stop ); rc=$?; "
        "setenforce 1 || rc=1; mode=$(getenforce); echo \"$mode\"; [ \"$mode\" = Enforcing ] || rc=1; exit $rc";
    int rc = run_cmd_capture(true, NULL, cmd, 5000, buf, sizeof(buf));
    if (err_buf && err_cap > 0) {
        str_copy_trim(err_buf, err_cap, buf);
    }
    return (rc == 0) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Formatting helpers                                                  */
/* ------------------------------------------------------------------ */

void isws_fmt_kb(int64_t kb, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (kb < 0) {
        snprintf(buf, cap, "-");
        return;
    }
    double v = (double)kb;
    if (kb >= 1024LL * 1024LL) {
        snprintf(buf, cap, "%.2f GB", v / (1024.0 * 1024.0));
    } else if (kb >= 1024LL) {
        snprintf(buf, cap, "%.1f MB", v / 1024.0);
    } else {
        snprintf(buf, cap, "%lld KB", (long long)kb);
    }
}

void isws_fmt_bytes(int64_t bytes, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (bytes < 0) {
        snprintf(buf, cap, "-");
        return;
    }
    if (bytes >= 1024LL * 1024LL) {
        snprintf(buf, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024LL) {
        snprintf(buf, cap, "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, cap, "%lld B", (long long)bytes);
    }
}

void isws_fmt_epoch(int64_t epoch_sec, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (epoch_sec <= 0) {
        snprintf(buf, cap, "-");
        return;
    }
    time_t t = (time_t)epoch_sec;
    struct tm tm_v;
    if (!localtime_r(&t, &tm_v)) {
        snprintf(buf, cap, "%lld", (long long)epoch_sec);
        return;
    }
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d",
             tm_v.tm_year + 1900, tm_v.tm_mon + 1, tm_v.tm_mday,
             tm_v.tm_hour, tm_v.tm_min);
}

void isws_fmt_duration(int64_t sec, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (sec < 0) {
        snprintf(buf, cap, "-");
        return;
    }
    if (sec < 60) {
        snprintf(buf, cap, "%llds", (long long)sec);
    } else if (sec < 3600) {
        snprintf(buf, cap, "%lldm %02llds", (long long)(sec / 60), (long long)(sec % 60));
    } else {
        snprintf(buf, cap, "%lldh %02lldm", (long long)(sec / 3600),
                 (long long)((sec % 3600) / 60));
    }
}
#endif /* ISWS_STORAGE_HELPER */
