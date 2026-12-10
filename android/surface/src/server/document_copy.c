/* One private transfer between the presenter and a guest container over
 * stdin/stdout. No provider or socket access. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef __ANDROID__
#include <linux/capability.h>
#include <sys/syscall.h>
#endif
#include "photos_bridge.h"
#include "sysinfo.h"

#define BYTE_LIMIT (1024ULL * 1024ULL * 1024ULL) /* 1 GiB for streamed transfers */
#define IO_TIMEOUT_MS 30000
#define DIR_FLAGS (O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

static uint64_t byte_limit(void) {
#ifndef __ANDROID__
    const char *env = getenv("IOSWINE_TEST_BYTE_LIMIT");
    if (env && *env) {
        char *end = NULL;
        errno = 0;
        unsigned long long v = strtoull(env, &end, 10);
        if (!errno && end && *end == '\0' && v > 0 && v <= BYTE_LIMIT) return (uint64_t)v;
    }
#endif
    return BYTE_LIMIT;
}

static int io_timeout_ms(void) {
#ifndef __ANDROID__
    const char *env = getenv("IOSWINE_TEST_IO_TIMEOUT_MS");
    if (env && *env) {
        char *end = NULL;
        errno = 0;
        long v = strtol(env, &end, 10);
        if (!errno && end && *end == '\0' && v > 0 && v <= IO_TIMEOUT_MS) return (int)v;
    }
#endif
    return IO_TIMEOUT_MS;
}

/* Private pipe protocol: helper greets with 'IWC2'; big-endian
 * app:u8, name length:u16 + UTF-8, series length:u16 + UTF-8 (0 = ordinary file);
 * helper replies 'R' for ready; (chunk size:u32, bytes)*; 0 commits.
 * EOF alone can never commit, including on provider failure or APK death.
 * Poll both stdin and stdout so a closed reply pipe or stalled peer fails fast. */
static int read_exact(void *buf, size_t len) {
    unsigned char *p = buf;
    int timeout = io_timeout_ms();
    while (len) {
        struct pollfd fds[2] = {
            { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 },
            { .fd = STDOUT_FILENO, .events = 0, .revents = 0 },
        };
        int prc = poll(fds, 2, timeout);
        if (prc < 0 && errno == EINTR) continue;
        if (prc <= 0) return -1;
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        if (!(fds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        ssize_t n = read(STDIN_FILENO, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_all(const void *buf, size_t len) {
    const unsigned char *p = buf;
    int timeout = io_timeout_ms();
    while (len) {
        struct pollfd pfd = { .fd = STDOUT_FILENO, .events = POLLOUT, .revents = 0 };
        int prc = poll(&pfd, 1, timeout);
        if (prc < 0 && errno == EINTR) continue;
        if (prc <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
        ssize_t n = write(STDOUT_FILENO, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static const char *const app_keys[ISWS_APP_COUNT] = {
    [ISWS_APP_AIDOKU] = "aidoku", [ISWS_APP_YATTEE] = "yattee", [ISWS_APP_FEATHER] = "feather"
};

static int open_app_dir(int base, unsigned app, const char *subdir) {
    const char *parts[] = {"ioswine", "home", app_keys[app], subdir};
    int dir = base;
    for (size_t i = 0; i < sizeof(parts) / sizeof(*parts) - !subdir; ++i) {
        int next = openat(dir, parts[i], DIR_FLAGS);
        close(dir);
        if (next < 0) return -1;
        dir = next;
    }
    return dir;
}

static bool read_inbox_subdir(char subdir[18]) {
    uint16_t length;
    if (read_exact(&length, sizeof(length))) return false;
    length = ntohs(length);
    if (length != 17 || read_exact(subdir, length)) return false;
    subdir[length] = 0;
    if (subdir[0] != 'r') return false;
    bool nonzero = false;
    for (size_t i = 1; i < 17; ++i) {
        unsigned char c = (unsigned char)subdir[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        if (c != '0') nonzero = true;
    }
    return nonzero;
}

static bool read_leaf(char leaf[256], bool optional) {
    uint16_t length;
    if (read_exact(&length, sizeof(length))) return false;
    length = ntohs(length);
    if (length > 255 || read_exact(leaf, length)) return false;
    leaf[length] = 0;
    if (!length) return optional;
    mbstate_t state = {0};
    for (size_t i = 0; i < length;) {
        wchar_t c;
        size_t n = mbrtowc(&c, leaf + i, length - i, &state);
        if (!n || n > length - i || c < 32 || (c >= 127 && c <= 159) ||
            c == '/' || c == '\\' || (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return false;
        i += n;
    }
    return strcmp(leaf, ".") && strcmp(leaf, "..");
}

static bool owner_only(int dir) {
    struct stat st;
    return !fstat(dir, &st) && st.st_uid == 0 && !(st.st_mode & (S_IWGRP | S_IWOTH));
}

/* First try opening an existing directory without write permission on its
 * parent. On ENOENT, mkdir relative to that fd and reopen with O_NOFOLLOW,
 * including when a concurrent import won the mkdir race. */
static int open_or_create_mode(int parent, const char *name, mode_t mode) {
    int dir = openat(parent, name, DIR_FLAGS);
    if (dir >= 0 || errno != ENOENT) return dir;
    if (mkdirat(parent, name, mode) && errno != EEXIST) return -1;
    return openat(parent, name, DIR_FLAGS);
}

static char stream_and_publish(int dir, const char *name, bool root_owned_only,
                               bool trusted_chain, mode_t file_mode) {
    int tmp = openat(dir, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
    if (tmp < 0) {
        if (!root_owned_only && trusted_chain && errno == EACCES) return 'P';
        return 'T';
    }
    if (write_all("R", 1)) { close(tmp); return 'I'; }
    unsigned char buf[32768];
    uint64_t total = 0;
    uint64_t limit = byte_limit();
    for (;;) {
        uint32_t n;
        if (read_exact(&n, sizeof(n))) { close(tmp); return 'I'; }
        n = ntohl(n);
        if (!n) break;
        if (n > sizeof(buf) || (uint64_t)n > limit - total) { close(tmp); return 'L'; }
        if (read_exact(buf, n)) { close(tmp); return 'I'; }
        size_t offset = 0;
        while (offset < n) {
            ssize_t written = write(tmp, buf + offset, n - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { close(tmp); return 'T'; }
            offset += (size_t)written;
        }
        total += (uint64_t)n;
    }
    if (fchmod(tmp, file_mode) || fsync(tmp)) { close(tmp); return 'T'; }
    /* AT_EMPTY_PATH needs CAP_DAC_READ_SEARCH on older kernels. Follow only
     * our own kernel fd link, never a guest path; linkat never replaces name. */
    char fd_path[64];
    snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", tmp);
    int rc = linkat(AT_FDCWD, fd_path, dir, name, AT_SYMLINK_FOLLOW);
    int err = errno;
    close(tmp);
    if (rc) return err == EEXIST ? 'E' : 'T';
    return 'D';
}

static char copy_document(int base, bool root_owned_only) {
    unsigned char app;
    char name[256], series[256];
    if (read_exact(&app, 1) || app >= ISWS_APP_COUNT || !read_leaf(name, false) ||
        !read_leaf(series, true)) return 'N';
    const char *ext = strrchr(name, '.');
    if (*series && (app != ISWS_APP_AIDOKU || series[0] == '.' || name[0] == '.' || !ext ||
                    (strcasecmp(ext, ".zip") && strcasecmp(ext, ".cbz")))) return 'N';

    int dir = open_app_dir(base, app, "Documents");
    if (dir < 0) return 'H';
    bool trusted_chain = owner_only(dir);
    const char *parts[] = {"Local", series};
    for (size_t i = 0; *series && i < 2; ++i) {
        if (root_owned_only && !trusted_chain) { close(dir); return 'H'; }
        int next = open_or_create_mode(dir, parts[i], 0755);
        if (next < 0) {
            int err = errno;
            close(dir);
            return err == EACCES && trusted_chain && !root_owned_only ? 'P' : 'S';
        }
        close(dir);
        dir = next;
        trusted_chain = trusted_chain && owner_only(dir);
    }
    if (root_owned_only && !trusted_chain) { close(dir); return 'H'; }
    char result = stream_and_publish(dir, name, root_owned_only, trusted_chain, 0644);
    close(dir);
    return result;
}

/* IWC3: stage one read-only import inside home/<app>/tmp/Inbox/r<16-hex>/<leaf>
 * for an active guest UIDocumentPickerViewController (asCopy:YES). */
static char copy_inbox(int base, bool root_owned_only) {
    unsigned char app;
    char subdir[18], name[256];
    if (read_exact(&app, 1) || app >= ISWS_APP_COUNT || !read_inbox_subdir(subdir) ||
        !read_leaf(name, false)) return 'N';

    int dir = open_app_dir(base, app, "tmp");
    if (dir < 0) return 'H';
    struct stat tmp_st;
    if (fstat(dir, &tmp_st) != 0) { close(dir); return 'H'; }
    if (tmp_st.st_mode & (S_IWGRP | S_IWOTH)) { close(dir); return 'S'; }
    bool private_tmp = (tmp_st.st_mode & (S_IRWXG | S_IRWXO)) == 0;
    mode_t dir_mode = private_tmp ? 0700 : 0755;
    mode_t file_mode = private_tmp ? 0400 : 0444; /* strictly read-only */

    bool trusted_chain = owner_only(dir);
    const char *parts[] = {"Inbox", subdir};
    for (size_t i = 0; i < 2; ++i) {
        if (root_owned_only && !trusted_chain) { close(dir); return 'H'; }
        int next = open_or_create_mode(dir, parts[i], dir_mode);
        if (next < 0) {
            int err = errno;
            close(dir);
            return err == EACCES && trusted_chain && !root_owned_only ? 'P' : 'S';
        }
        close(dir);
        dir = next;
        struct stat st;
        if (fstat(dir, &st) != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))) {
            close(dir);
            return 'S';
        }
        trusted_chain = trusted_chain && owner_only(dir);
    }
    if (root_owned_only && !trusted_chain) { close(dir); return 'H'; }
    char result = stream_and_publish(dir, name, root_owned_only, trusted_chain, file_mode);
    close(dir);
    return result;
}

/* ------------------------------------------------------------------ */
/* 082 export / share / gallery transfers                              */
/* ------------------------------------------------------------------ */

#define BUCKET_OUTBOX 0u /* tmp/Outbox/r<16 hex>/<leaf>: file export and share */
#define BUCKET_MEDIA  1u /* tmp/ioswine-media/photos-<16 hex>/<leaf>: gallery save */

static bool read_ticket(unsigned bucket, char name[24]) {
    const char *prefix = bucket == BUCKET_OUTBOX ? "r" : "photos-";
    size_t plen = strlen(prefix);
    uint16_t length;
    if (read_exact(&length, sizeof(length))) return false;
    length = ntohs(length);
    if (length != plen + 16 || read_exact(name, length)) return false;
    name[length] = 0;
    if (memcmp(name, prefix, plen)) return false;
    bool nonzero = false;
    for (size_t i = plen; i < length; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        if (c != '0') nonzero = true;
    }
    return nonzero;
}

static bool private_dir(int dir, dev_t dev) {
    struct stat st;
    return !fstat(dir, &st) && S_ISDIR(st.st_mode) && !(st.st_mode & (S_IWGRP | S_IWOTH)) && st.st_dev == dev;
}

/* IWC4: stream one guest-staged snapshot to stdout. Request: app:u8,
 * bucket:u8, ticket length:u16 + name, leaf length:u16 + UTF-8, size:u64
 * (all big-endian). Reply 'R', (chunk size:u32, bytes)*, 0, then the result
 * byte ('D' only when exactly size bytes were read and EOF followed).
 * Every directory is opened without following links on the container's
 * device and must not be group/world writable; the file must be a single
 * link regular file of the size the guest declared. */
static char read_staged(int base, bool root_owned_only) {
    unsigned char app, bucket, raw_size[8];
    char ticket[24], name[256];
    if (read_exact(&app, 1) || app >= ISWS_APP_COUNT || read_exact(&bucket, 1) || bucket > BUCKET_MEDIA ||
        !read_ticket(bucket, ticket) || !read_leaf(name, false) || read_exact(raw_size, sizeof(raw_size))) return 'N';
    uint64_t size = 0;
    for (size_t i = 0; i < sizeof(raw_size); ++i) size = (size << 8) | raw_size[i];
    uint64_t limit = bucket == BUCKET_MEDIA ? (uint64_t)PHOTO_MAX_BYTES : byte_limit();
    if (size > limit) return 'L';
    if (bucket == BUCKET_MEDIA && strlen(name) > PHOTO_MAX_LEAF) return 'N';

    int dir = open_app_dir(base, app, "tmp");
    if (dir < 0) return 'H';
    struct stat tmp_st;
    if (fstat(dir, &tmp_st) || (tmp_st.st_mode & (S_IWGRP | S_IWOTH))) { close(dir); return 'S'; }
    bool trusted_chain = owner_only(dir);
    const char *parts[] = {bucket == BUCKET_OUTBOX ? "Outbox" : "ioswine-media", ticket};
    for (size_t i = 0; i < 2; ++i) {
        int next = openat(dir, parts[i], DIR_FLAGS);
        int err = errno;
        close(dir);
        if (next < 0) return err == EACCES && trusted_chain && !root_owned_only ? 'P' : 'H';
        dir = next;
        if (!private_dir(dir, tmp_st.st_dev)) { close(dir); return 'S'; }
        trusted_chain = trusted_chain && owner_only(dir);
    }
    if (root_owned_only && !trusted_chain) { close(dir); return 'H'; }
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int err = errno;
    close(dir);
    if (fd < 0) {
        if (err == EACCES && trusted_chain && !root_owned_only) return 'P';
        return err == ELOOP ? 'S' : 'H';
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & (S_IWGRP | S_IWOTH)) ||
        st.st_dev != tmp_st.st_dev) { close(fd); return 'S'; }
    if (st.st_size < 0 || (uint64_t)st.st_size != size) { close(fd); return 'L'; }
    if (write_all("R", 1)) { close(fd); return 'I'; }
    unsigned char buf[32768];
    uint64_t total = 0;
    char result = 'D';
    while (total < size) {
        uint64_t rem = size - total;
        size_t want = rem < sizeof(buf) ? (size_t)rem : sizeof(buf);
        ssize_t n = read(fd, buf, want);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { result = 'T'; break; }
        uint32_t frame = htonl((uint32_t)n);
        if (write_all(&frame, sizeof(frame)) || write_all(buf, (size_t)n)) { close(fd); return 'I'; }
        total += (uint64_t)n;
    }
    if (result == 'D') {
        ssize_t extra;
        do extra = read(fd, buf, 1); while (extra < 0 && errno == EINTR);
        if (extra != 0) result = 'L'; /* grew after the guest committed it */
    }
    close(fd);
    uint32_t end = 0;
    return write_all(&end, sizeof(end)) ? 'I' : result;
}

/* IWC5: stage a complete gallery selection into a fresh
 * home/<app>/tmp/Inbox/photos-<16 hex>/ with the guest's own
 * photos_stage_picked. Request: app:u8, id:u64, count:u8, then per item
 * format:u8, leaf length:u8 + ASCII, size:u32 (big-endian). Reply 'R'; per
 * item (chunk size:u32, bytes)* and 0; then one 'C' commits. Items are
 * spooled to unnamed files first, so a short or long stream, a bad
 * signature or a lost presenter never leaves a partial ticket. */
static char stage_photos(int base, bool root_owned_only) {
    unsigned char app, count, raw_id[8];
    photo_message m;
    memset(&m, 0, sizeof(m));
    if (read_exact(&app, 1) || app >= ISWS_APP_COUNT || read_exact(raw_id, sizeof(raw_id)) ||
        read_exact(&count, 1) || !count || count > PHOTO_MAX_ITEMS) return 'N';
    for (size_t i = 0; i < sizeof(raw_id); ++i) m.id = (m.id << 8) | raw_id[i];
    m.type = ISWS_MSG_PHOTO_PICK_RESULT;
    m.status = PHOTO_OK;
    m.count = count;
    for (unsigned i = 0; i < count; ++i) {
        unsigned char format, length;
        uint32_t size;
        if (read_exact(&format, 1) || read_exact(&length, 1) || !length || length > PHOTO_MAX_LEAF ||
            read_exact(m.items[i].leaf, length) || read_exact(&size, sizeof(size))) return 'N';
        m.items[i].leaf[length] = 0;
        m.items[i].format = format;
        m.items[i].size = ntohl(size);
    }
    uint8_t scratch[16u + PHOTO_MAX_ITEMS * (6u + PHOTO_MAX_LEAF)];
    if (!photos_encode(&m, scratch, sizeof(scratch))) return 'N'; /* names, formats, 64 MiB total */

    int home = open_app_dir(base, app, NULL);
    if (home < 0) return 'H';
    int tmp = openat(home, "tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int err = errno;
    struct stat home_st;
    bool home_ok = !fstat(home, &home_st);
    close(home);
    if (tmp < 0 || !home_ok) {
        if (tmp >= 0) close(tmp);
        return err == EACCES && !root_owned_only ? 'P' : 'H';
    }
    bool trusted_chain = owner_only(tmp);
    if ((root_owned_only && !trusted_chain) || !private_dir(tmp, home_st.st_dev)) { close(tmp); return 'H'; }
    int fds[PHOTO_MAX_ITEMS];
    unsigned opened = 0;
    char result = 'D';
    for (; opened < count; ++opened) {
        fds[opened] = openat(tmp, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        if (fds[opened] < 0) {
            result = errno == EACCES && trusted_chain && !root_owned_only ? 'P' : 'T';
            break;
        }
    }
    close(tmp);
    if (result == 'D' && write_all("R", 1)) result = 'I';
    unsigned char buf[32768];
    for (unsigned i = 0; result == 'D' && i < count; ++i) {
        uint64_t total = 0;
        for (;;) {
            uint32_t n;
            if (read_exact(&n, sizeof(n))) { result = 'I'; break; }
            n = ntohl(n);
            if (!n) break;
            if (n > sizeof(buf) || (uint64_t)n > (uint64_t)m.items[i].size - total) { result = 'L'; break; }
            if (read_exact(buf, n)) { result = 'I'; break; }
            for (size_t off = 0; off < n;) {
                ssize_t w = write(fds[i], buf + off, n - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) { result = 'T'; break; }
                off += (size_t)w;
            }
            if (result != 'D') break;
            total += (uint64_t)n;
        }
        if (result == 'D' && total != (uint64_t)m.items[i].size) result = 'L';
        if (result == 'D' && lseek(fds[i], 0, SEEK_SET) != 0) result = 'T';
    }
    unsigned char commit = 0;
    if (result == 'D' && (read_exact(&commit, 1) || commit != 'C')) result = 'I';
    if (result == 'D') {
        /* photos_stage_picked walks a path; prove it names the inode walked above. */
        char path[4096], cwd[4096];
#ifdef __ANDROID__
        (void)cwd;
        int len = snprintf(path, sizeof(path), "%s/home/%s", ISWS_IOSWINE_DIR, app_keys[app]);
#else
        int len = getcwd(cwd, sizeof(cwd)) ? snprintf(path, sizeof(path), "%s/ioswine/home/%s", cwd, app_keys[app]) : -1;
#endif
        struct stat check;
        if (len <= 0 || (size_t)len >= sizeof(path) || stat(path, &check) ||
            check.st_dev != home_st.st_dev || check.st_ino != home_st.st_ino) result = 'H';
        else if (!photos_stage_picked(path, &m, fds)) result = 'T';
    }
    for (unsigned i = 0; i < opened; ++i) close(fds[i]);
    return result;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
#ifdef __linux__
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
    if (!setlocale(LC_CTYPE, "C.UTF-8")) return 2;
    if (argc != 2) return 2;
    static const struct { const char *name; bool root; char kind; } modes[] = {
        {"shell", false, '2'}, {"root-owned", true, '2'},
        {"shell-inbox", false, '3'}, {"root-owned-inbox", true, '3'},
        {"shell-staged", false, '4'}, {"root-owned-staged", true, '4'},
        {"shell-photos", false, '5'}, {"root-owned-photos", true, '5'},
    };
    bool root_mode = false;
    char kind = 0;
    for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
        if (!strcmp(argv[1], modes[i].name)) {
            root_mode = modes[i].root;
            kind = modes[i].kind;
        }
    }
    if (!kind) return 2;
#ifdef __ANDROID__
    if (geteuid() != (root_mode ? 0u : 2000u)) return 2;
    /* Even the uid-0 fallback needs only the directory owner's normal rights. */
    struct __user_cap_header_struct hdr = { .version = _LINUX_CAPABILITY_VERSION_3 };
    struct __user_cap_data_struct caps[2] = {0};
    if (syscall(SYS_capset, &hdr, caps) || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return 2;
    int base = open("/data/local/tmp", DIR_FLAGS);
#else
    /* Mirror tests use an unprivileged cwd in place of /data/local/tmp. */
    if (root_mode != (geteuid() == 0)) return 2;
    int base = open(".", DIR_FLAGS);
#endif
    char greeting[4] = {'I', 'W', 'C', kind};
    if (write_all(greeting, 4)) return 1;
    char result = 'H';
    if (base >= 0) {
        switch (kind) {
            case '2': result = copy_document(base, root_mode); break;
            case '3': result = copy_inbox(base, root_mode); break;
            case '4': result = read_staged(base, root_mode); break;
            default: result = stage_photos(base, root_mode); break;
        }
    }
    if (write_all(&result, 1)) return 1;
    return result == 'D' ? 0 : 1; /* exit closes the unnamed inode on every failure */
}
