/* Prepare an ioswine-only, slide-zero DSC from a trusted local extraction.
 * Link unchanged files and COPY data subcaches before editing. Plain pointers
 * have the same value in every process. Keep only the authenticated slots in
 * the original v5 chains; the loader must still PAC-sign them at their live VA.
 * Usage: prepare-dsc SOURCE_DIRECTORY NEW_DIRECTORY (on the same filesystem).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAIN "dyld_shared_cache_arm64e"
#define NEXT (UINT64_C(0x7ff) << 52)
static uint64_t plain_count, auth_count, plain_pages4k, auth_pages4k;
static int src, stage = -1;
static char *tmp;

static void fail(const char *msg) { fprintf(stderr, "prepare-dsc: %s\n", msg); exit(1); }
static void syserr(const char *msg) { perror(msg); exit(1); }
static uint16_t u16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t u32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put16(void *p, uint16_t v) { memcpy(p, &v, 2); }
static void put64(void *p, uint64_t v) { memcpy(p, &v, 8); }
static int fits(uint64_t at, uint64_t bytes, uint64_t size) { return at <= size && bytes <= size-at; }

static void prepare_mapping(uint8_t *data, size_t size, const uint8_t *map) {
    uint64_t len = u64(map+8), off = u64(map+16), so = u64(map+24), ss = u64(map+32);
    if (!fits(off, len, size) || !fits(so, ss, size) || ss < 24 ||
        (off < so + ss && so < off + len) || (u32(map+52) & 4)) fail("invalid data mapping");
    uint8_t *si = data + so;
    uint32_t ps = u32(si+4), count = u32(si+8);
    if (u32(si) != 5 || (ps != 4096 && ps != 16384) ||
        count > (ss-24)/2 || count > len/ps) fail("unsupported slide info");
    uint64_t base = u64(si+16);
    for (uint32_t p = 0; p < count; ++p) {
        uint8_t *start = si + 24 + 2u*(size_t)p;
        unsigned pos = u16(start);
        if (pos == UINT16_MAX) continue;
        uint8_t *page = data + off + (size_t)p * ps;
        unsigned previous = UINT16_MAX, touched = 0, authenticated = 0;
        put16(start, UINT16_MAX);
        for (;;) {
            if ((pos & 7) || pos > ps - 8) fail("slide chain leaves page");
            uint64_t raw = u64(page+pos);
            unsigned next = (raw & NEXT) >> 52;
            touched |= 1u << (pos / 4096);
            if (raw >> 63) {
                authenticated |= 1u << (pos / 4096);
                if (previous == UINT16_MAX) put16(start, pos);
                else put64(page+previous, u64(page+previous) | ((uint64_t)((pos-previous)/8) << 52));
                put64(page+pos, raw & ~NEXT);
                previous = pos;
                ++auth_count;
            } else {
                uint64_t target = base + (raw & UINT64_C(0x3ffffffff));
                put64(page+pos, target | (((raw >> 34) & 255) << 56));
                ++plain_count;
            }
            if (!next) break;
            pos += 8*next;
        }
        plain_pages4k += __builtin_popcount(touched & ~authenticated);
        auth_pages4k += __builtin_popcount(authenticated);
    }
}

static uint8_t *map_source(const char *name, size_t *size) {
    int fd = openat(src, name, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) syserr(name);
    if (!S_ISREG(st.st_mode) || st.st_size < 0x200) fail("invalid cache file");
    *size = st.st_size;
    uint8_t *data = mmap(NULL, *size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED || close(fd)) syserr(name);
    if (memcmp(data, "dyld_v1  arm64e", 15)) fail("expected arm64e dyld cache");
    return data;
}

static void prepare_file(const char *name, uint8_t *source, size_t size) {
    uint32_t at = u32(source+0x138), count = u32(source+0x13c);
    if (!count || !fits(at, (uint64_t)count*56, size)) fail("invalid mapping table");
    unsigned needs_copy = 0;
    for (unsigned i = 0; i < count; ++i)
        needs_copy |= !!u64(source+at+(size_t)i*56+32);
    if (!needs_copy) {
        if (linkat(src, name, stage, name, 0)) syserr("link unchanged subcache");
        return;
    }
    int fd = openat(stage, name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) syserr(name);
    int err = posix_fallocate(fd, 0, size);
    if (err) { errno = err; syserr(name); }
    uint8_t *copy = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (copy == MAP_FAILED) syserr(name);
    memcpy(copy, source, size);
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *mapping = source + at + (size_t)i*56;
        if (u64(mapping+32)) prepare_mapping(copy, size, mapping);
    }
    struct stat original;
    if (fstatat(src, name, &original, AT_SYMLINK_NOFOLLOW) || munmap(copy, size) ||
        fchmod(fd, original.st_mode & 0444) || fsync(fd) || close(fd)) syserr(name);
}

static void cleanup(void) {
    if (!tmp) return;
    /* Only names created by this invocation, in its private staging directory.
       Collect them first, then unlink: removing entries while readdir walks the
       directory can skip the next one (tmpfs), leaving it non-empty. */
    DIR *dir = stage >= 0 ? fdopendir(stage) : NULL;
    for (int pass = 0; dir && pass < 4; ++pass) {
        char names[128][64];
        unsigned n = 0;
        rewinddir(dir);
        struct dirent *entry;
        while ((entry = readdir(dir)) && n < 128) {
            if (!strncmp(entry->d_name, MAIN, strlen(MAIN)) && strlen(entry->d_name) < sizeof names[0])
                strcpy(names[n++], entry->d_name);
        }
        if (!n) break;
        for (unsigned i = 0; i < n; ++i) unlinkat(stage, names[i], 0);
    }
    if (dir) closedir(dir);
    if (rmdir(tmp)) perror(tmp);
}

int main(int argc, char **argv) {
    if (argc != 3) fail("usage: prepare-dsc SOURCE_DIRECTORY NEW_DIRECTORY");
    struct stat dest;
    if (!lstat(argv[2], &dest)) fail("destination already exists");
    if (errno != ENOENT) syserr(argv[2]);
    src = open(argv[1], O_RDONLY | O_DIRECTORY);
    if (src < 0) syserr(argv[1]);
    char *staging;
    if (asprintf(&staging, "%s.tmp.XXXXXX", argv[2]) < 0 || !mkdtemp(staging)) syserr("mkdtemp");
    tmp = staging;
    atexit(cleanup);
    stage = open(tmp, O_RDONLY | O_DIRECTORY);
    if (stage < 0) syserr(tmp);
    size_t size;
    uint8_t *header = map_source(MAIN, &size);
    uint32_t at = u32(header+0x188), count = u32(header+0x18c);
    if (!fits(at, (uint64_t)count*56, size)) fail("invalid subcache table");
    prepare_file(MAIN, header, size);
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = header + at + (size_t)i*56;
        const char *suffix = (const char *)entry+24;
        if (suffix[0] != '.' || strnlen(suffix, 32) == 32) fail("invalid subcache suffix");
        for (const char *s = suffix+1; *s; ++s)
            if (*s != '.' && !isalnum((unsigned char)*s)) fail("invalid subcache suffix");
        char name[sizeof(MAIN)+32];
        snprintf(name, sizeof name, "%s%s", MAIN, suffix);
        size_t subsize;
        uint8_t *sub = map_source(name, &subsize);
        if (memcmp(sub+0x58, entry, 16)) fail("subcache UUID mismatch");
        prepare_file(name, sub, subsize);
        munmap(sub, subsize);
    }
    munmap(header, size);
    if (fchmod(stage, 0755) || fsync(stage)) syserr(tmp);
    if (syscall(SYS_renameat2, AT_FDCWD, tmp, AT_FDCWD, argv[2], RENAME_NOREPLACE)) syserr("publish new directory");
    tmp = NULL;
    free(staging);
    close(src);
    close(stage);
    printf("prepared %" PRIu64 " plain slots; retained %" PRIu64 " auth slots; on a 4KiB kernel: %" PRIu64
           " fewer COW pages, %" PRIu64 " remaining at rebase\n", plain_count, auth_count, plain_pages4k, auth_pages4k);
    return 0;
}
