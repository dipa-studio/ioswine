/* Darwin posix_spawn / posix_spawnattr / posix_spawn_file_actions implementation.
 * Every function in this family returns a positive Darwin errno directly (0 on
 * success, never -1) and does not modify thread-local errno. */

#include "bsd_io.h"
#include "errno.h"
#include "linux.h"
#include <stddef.h>
#include <stdint.h>

extern long lsk_copy_path(char *, const char *, size_t);

typedef void *lsk_posix_spawnattr_t;
typedef void *lsk_posix_spawn_file_actions_t;

#define LSK_SPAWNATTR_MAGIC 0x53504154u /* 'SPAT' */
#define LSK_SPAWN_FA_MAGIC  0x53504641u /* 'SPFA' */

#define LSK_SPAWNATTR_ALLOC_SIZE 4096u
#define LSK_SPAWN_FA_ALLOC_SIZE  16384u
#define LSK_SPAWN_FA_MAX_ENTRIES 12u
#define LSK_SPAWN_FA_PATH_MAX    1024u

enum {
    LSK_FA_DUP2    = 1,
    LSK_FA_CLOSE   = 2,
    LSK_FA_OPEN    = 3,
    LSK_FA_CHDIR   = 4,
    LSK_FA_FCHDIR  = 5,
    LSK_FA_INHERIT = 6,
};

struct lsk_spawnattr {
    uint32_t magic;
    uint16_t flags;
    uint16_t pad;
    int32_t  pgroup;
    uint32_t sigdefault;
    uint32_t sigmask;
    uint32_t binpref_count;
    int32_t  binpref[4];
    uint32_t mac_policy_len;
};

struct lsk_spawn_fa_entry {
    uint32_t op;
    int32_t  fd;
    int32_t  newfd;
    int32_t  oflag;
    uint32_t mode;
    uint32_t pad;
    char     path[LSK_SPAWN_FA_PATH_MAX];
};

struct lsk_spawn_fa {
    uint32_t magic;
    uint32_t count;
    struct lsk_spawn_fa_entry entries[LSK_SPAWN_FA_MAX_ENTRIES];
};

_Static_assert(sizeof(struct lsk_spawnattr) <= LSK_SPAWNATTR_ALLOC_SIZE, "spawnattr fits 1 page");
_Static_assert(sizeof(struct lsk_spawn_fa) <= LSK_SPAWN_FA_ALLOC_SIZE, "spawn_fa fits 4 pages");

static void spawn_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static struct lsk_spawnattr *get_attr(const lsk_posix_spawnattr_t *attr) {
    if (!attr || !*attr) return NULL;
    struct lsk_spawnattr *a = (struct lsk_spawnattr *)*attr;
    if (a->magic != LSK_SPAWNATTR_MAGIC) return NULL;
    return a;
}

static struct lsk_spawn_fa *get_fa(const lsk_posix_spawn_file_actions_t *fa) {
    if (!fa || !*fa) return NULL;
    struct lsk_spawn_fa *f = (struct lsk_spawn_fa *)*fa;
    if (f->magic != LSK_SPAWN_FA_MAGIC) return NULL;
    return f;
}

/* ---------- posix_spawnattr ---------- */

int lsk_posix_spawnattr_init(lsk_posix_spawnattr_t *attr) __asm__("_posix_spawnattr_init");
int lsk_posix_spawnattr_init(lsk_posix_spawnattr_t *attr) {
    if (!attr) return 22; /* EINVAL */
    void *p = sys_mmap(0, LSK_SPAWNATTR_ALLOC_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)p < 0) return 12; /* ENOMEM */
    struct lsk_spawnattr *a = (struct lsk_spawnattr *)p;
    spawn_zero(a, sizeof(*a));
    a->magic = LSK_SPAWNATTR_MAGIC;
    *attr = a;
    return 0;
}

int lsk_posix_spawnattr_destroy(lsk_posix_spawnattr_t *attr) __asm__("_posix_spawnattr_destroy");
int lsk_posix_spawnattr_destroy(lsk_posix_spawnattr_t *attr) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a) return 22; /* EINVAL */
    a->magic = 0;
    sys_munmap(a, LSK_SPAWNATTR_ALLOC_SIZE);
    *attr = NULL;
    return 0;
}

int lsk_posix_spawnattr_setflags(lsk_posix_spawnattr_t *attr, short flags) __asm__("_posix_spawnattr_setflags");
int lsk_posix_spawnattr_setflags(lsk_posix_spawnattr_t *attr, short flags) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a) return 22; /* EINVAL */
    a->flags = (uint16_t)flags;
    return 0;
}

int lsk_posix_spawnattr_getflags(const lsk_posix_spawnattr_t *attr, short *flags) __asm__("_posix_spawnattr_getflags");
int lsk_posix_spawnattr_getflags(const lsk_posix_spawnattr_t *attr, short *flags) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !flags) return 22; /* EINVAL */
    short v = (short)a->flags;
    long r = lsk_copy_bytes(flags, &v, sizeof(v));
    if (r < 0) return linux_to_darwin_errno(r);
    return 0;
}

int lsk_posix_spawnattr_setsigdefault(lsk_posix_spawnattr_t *attr, const uint32_t *sigdefault) __asm__("_posix_spawnattr_setsigdefault");
int lsk_posix_spawnattr_setsigdefault(lsk_posix_spawnattr_t *attr, const uint32_t *sigdefault) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !sigdefault) return 22; /* EINVAL */
    uint32_t v = 0;
    long r = lsk_copy_bytes(&v, sigdefault, sizeof(v));
    if (r < 0) return linux_to_darwin_errno(r);
    a->sigdefault = v;
    return 0;
}

int lsk_posix_spawnattr_getsigdefault(const lsk_posix_spawnattr_t *attr, uint32_t *sigdefault) __asm__("_posix_spawnattr_getsigdefault");
int lsk_posix_spawnattr_getsigdefault(const lsk_posix_spawnattr_t *attr, uint32_t *sigdefault) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !sigdefault) return 22; /* EINVAL */
    long r = lsk_copy_bytes(sigdefault, &a->sigdefault, sizeof(a->sigdefault));
    if (r < 0) return linux_to_darwin_errno(r);
    return 0;
}

int lsk_posix_spawnattr_setsigmask(lsk_posix_spawnattr_t *attr, const uint32_t *sigmask) __asm__("_posix_spawnattr_setsigmask");
int lsk_posix_spawnattr_setsigmask(lsk_posix_spawnattr_t *attr, const uint32_t *sigmask) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !sigmask) return 22; /* EINVAL */
    uint32_t v = 0;
    long r = lsk_copy_bytes(&v, sigmask, sizeof(v));
    if (r < 0) return linux_to_darwin_errno(r);
    a->sigmask = v;
    return 0;
}

int lsk_posix_spawnattr_getsigmask(const lsk_posix_spawnattr_t *attr, uint32_t *sigmask) __asm__("_posix_spawnattr_getsigmask");
int lsk_posix_spawnattr_getsigmask(const lsk_posix_spawnattr_t *attr, uint32_t *sigmask) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !sigmask) return 22; /* EINVAL */
    long r = lsk_copy_bytes(sigmask, &a->sigmask, sizeof(a->sigmask));
    if (r < 0) return linux_to_darwin_errno(r);
    return 0;
}

int lsk_posix_spawnattr_setpgroup(lsk_posix_spawnattr_t *attr, int32_t pgroup) __asm__("_posix_spawnattr_setpgroup");
int lsk_posix_spawnattr_setpgroup(lsk_posix_spawnattr_t *attr, int32_t pgroup) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || pgroup < 0) return 22; /* EINVAL */
    a->pgroup = pgroup;
    return 0;
}

int lsk_posix_spawnattr_getpgroup(const lsk_posix_spawnattr_t *attr, int32_t *pgroup) __asm__("_posix_spawnattr_getpgroup");
int lsk_posix_spawnattr_getpgroup(const lsk_posix_spawnattr_t *attr, int32_t *pgroup) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !pgroup) return 22; /* EINVAL */
    long r = lsk_copy_bytes(pgroup, &a->pgroup, sizeof(a->pgroup));
    if (r < 0) return linux_to_darwin_errno(r);
    return 0;
}

int lsk_posix_spawnattr_setbinpref_np(lsk_posix_spawnattr_t *attr, size_t count,
                                      int32_t *pref, size_t *ocount) __asm__("_posix_spawnattr_setbinpref_np");
int lsk_posix_spawnattr_setbinpref_np(lsk_posix_spawnattr_t *attr, size_t count,
                                      int32_t *pref, size_t *ocount) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a) return 22; /* EINVAL */
    if (count > 0 && !pref) return 22;
    size_t n = count > 4 ? 4 : count;
    for (size_t i = 0; i < n; i++) {
        long r = lsk_copy_bytes(&a->binpref[i], pref + i, sizeof(int32_t));
        if (r < 0) return linux_to_darwin_errno(r);
    }
    a->binpref_count = (uint32_t)n;
    if (ocount) {
        long r = lsk_copy_bytes(ocount, &n, sizeof(n));
        if (r < 0) return linux_to_darwin_errno(r);
    }
    return 0;
}

int lsk_posix_spawnattr_getbinpref_np(const lsk_posix_spawnattr_t *attr, size_t count,
                                      int32_t *pref, size_t *ocount) __asm__("_posix_spawnattr_getbinpref_np");
int lsk_posix_spawnattr_getbinpref_np(const lsk_posix_spawnattr_t *attr, size_t count,
                                      int32_t *pref, size_t *ocount) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a) return 22; /* EINVAL */
    size_t n = a->binpref_count;
    if (n > count) n = count;
    if (n > 0 && !pref) return 22;
    for (size_t i = 0; i < n; i++) {
        long r = lsk_copy_bytes(pref + i, &a->binpref[i], sizeof(int32_t));
        if (r < 0) return linux_to_darwin_errno(r);
    }
    if (ocount) {
        long r = lsk_copy_bytes(ocount, &n, sizeof(n));
        if (r < 0) return linux_to_darwin_errno(r);
    }
    return 0;
}

int lsk_posix_spawnattr_setmacpolicyinfo_np(lsk_posix_spawnattr_t *attr, const char *policyname,
                                            void *datap, size_t datalen) __asm__("_posix_spawnattr_setmacpolicyinfo_np");
int lsk_posix_spawnattr_setmacpolicyinfo_np(lsk_posix_spawnattr_t *attr, const char *policyname,
                                            void *datap, size_t datalen) {
    struct lsk_spawnattr *a = get_attr(attr);
    if (!a || !policyname) return 22; /* EINVAL */
    (void)datap;
    a->mac_policy_len = (uint32_t)datalen;
    return 0;
}

/* ---------- posix_spawn_file_actions ---------- */

int lsk_posix_spawn_file_actions_init(lsk_posix_spawn_file_actions_t *fa) __asm__("_posix_spawn_file_actions_init");
int lsk_posix_spawn_file_actions_init(lsk_posix_spawn_file_actions_t *fa) {
    if (!fa) return 22; /* EINVAL */
    void *p = sys_mmap(0, LSK_SPAWN_FA_ALLOC_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)p < 0) return 12; /* ENOMEM */
    struct lsk_spawn_fa *f = (struct lsk_spawn_fa *)p;
    spawn_zero(f, sizeof(*f));
    f->magic = LSK_SPAWN_FA_MAGIC;
    *fa = f;
    return 0;
}

int lsk_posix_spawn_file_actions_destroy(lsk_posix_spawn_file_actions_t *fa) __asm__("_posix_spawn_file_actions_destroy");
int lsk_posix_spawn_file_actions_destroy(lsk_posix_spawn_file_actions_t *fa) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f) return 22; /* EINVAL */
    f->magic = 0;
    sys_munmap(f, LSK_SPAWN_FA_ALLOC_SIZE);
    *fa = NULL;
    return 0;
}

int lsk_posix_spawn_file_actions_adddup2(lsk_posix_spawn_file_actions_t *fa, int fd, int newfd) __asm__("_posix_spawn_file_actions_adddup2");
int lsk_posix_spawn_file_actions_adddup2(lsk_posix_spawn_file_actions_t *fa, int fd, int newfd) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f) return 22; /* EINVAL */
    if (fd < 0 || newfd < 0) return 9; /* EBADF */
    if (f->count >= LSK_SPAWN_FA_MAX_ENTRIES) return 12; /* ENOMEM */
    struct lsk_spawn_fa_entry *e = &f->entries[f->count++];
    spawn_zero(e, sizeof(*e));
    e->op = LSK_FA_DUP2;
    e->fd = fd;
    e->newfd = newfd;
    return 0;
}

int lsk_posix_spawn_file_actions_addclose(lsk_posix_spawn_file_actions_t *fa, int fd) __asm__("_posix_spawn_file_actions_addclose");
int lsk_posix_spawn_file_actions_addclose(lsk_posix_spawn_file_actions_t *fa, int fd) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f) return 22; /* EINVAL */
    if (fd < 0) return 9; /* EBADF */
    if (f->count >= LSK_SPAWN_FA_MAX_ENTRIES) return 12; /* ENOMEM */
    struct lsk_spawn_fa_entry *e = &f->entries[f->count++];
    spawn_zero(e, sizeof(*e));
    e->op = LSK_FA_CLOSE;
    e->fd = fd;
    return 0;
}

int lsk_posix_spawn_file_actions_addopen(lsk_posix_spawn_file_actions_t *fa, int fd,
                                         const char *path, int oflag, unsigned int mode) __asm__("_posix_spawn_file_actions_addopen");
int lsk_posix_spawn_file_actions_addopen(lsk_posix_spawn_file_actions_t *fa, int fd,
                                         const char *path, int oflag, unsigned int mode) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f || !path) return 22; /* EINVAL */
    if (fd < 0) return 9; /* EBADF */
    if (f->count >= LSK_SPAWN_FA_MAX_ENTRIES) return 12; /* ENOMEM */
    char tmp[LSK_SPAWN_FA_PATH_MAX];
    long r = lsk_copy_path(tmp, path, sizeof(tmp));
    if (r < 0) return linux_to_darwin_errno(r);
    struct lsk_spawn_fa_entry *e = &f->entries[f->count++];
    spawn_zero(e, sizeof(*e));
    e->op = LSK_FA_OPEN;
    e->fd = fd;
    e->oflag = oflag;
    e->mode = mode;
    for (size_t i = 0; i < sizeof(e->path); i++) {
        e->path[i] = tmp[i];
        if (!tmp[i]) break;
    }
    return 0;
}

int lsk_posix_spawn_file_actions_addchdir_np(lsk_posix_spawn_file_actions_t *fa, const char *path) __asm__("_posix_spawn_file_actions_addchdir_np");
int lsk_posix_spawn_file_actions_addchdir_np(lsk_posix_spawn_file_actions_t *fa, const char *path) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f || !path) return 22; /* EINVAL */
    if (f->count >= LSK_SPAWN_FA_MAX_ENTRIES) return 12; /* ENOMEM */
    char tmp[LSK_SPAWN_FA_PATH_MAX];
    long r = lsk_copy_path(tmp, path, sizeof(tmp));
    if (r < 0) return linux_to_darwin_errno(r);
    struct lsk_spawn_fa_entry *e = &f->entries[f->count++];
    spawn_zero(e, sizeof(*e));
    e->op = LSK_FA_CHDIR;
    for (size_t i = 0; i < sizeof(e->path); i++) {
        e->path[i] = tmp[i];
        if (!tmp[i]) break;
    }
    return 0;
}

int lsk_posix_spawn_file_actions_addchdir(lsk_posix_spawn_file_actions_t *fa, const char *path) __asm__("_posix_spawn_file_actions_addchdir");
int lsk_posix_spawn_file_actions_addchdir(lsk_posix_spawn_file_actions_t *fa, const char *path) {
    return lsk_posix_spawn_file_actions_addchdir_np(fa, path);
}

int lsk_posix_spawn_file_actions_addfchdir_np(lsk_posix_spawn_file_actions_t *fa, int fd) __asm__("_posix_spawn_file_actions_addfchdir_np");
int lsk_posix_spawn_file_actions_addfchdir_np(lsk_posix_spawn_file_actions_t *fa, int fd) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f) return 22; /* EINVAL */
    if (fd < 0) return 9; /* EBADF */
    if (f->count >= LSK_SPAWN_FA_MAX_ENTRIES) return 12; /* ENOMEM */
    struct lsk_spawn_fa_entry *e = &f->entries[f->count++];
    spawn_zero(e, sizeof(*e));
    e->op = LSK_FA_FCHDIR;
    e->fd = fd;
    return 0;
}

int lsk_posix_spawn_file_actions_addfchdir(lsk_posix_spawn_file_actions_t *fa, int fd) __asm__("_posix_spawn_file_actions_addfchdir");
int lsk_posix_spawn_file_actions_addfchdir(lsk_posix_spawn_file_actions_t *fa, int fd) {
    return lsk_posix_spawn_file_actions_addfchdir_np(fa, fd);
}

int lsk_posix_spawn_file_actions_addinherit_np(lsk_posix_spawn_file_actions_t *fa, int fd) __asm__("_posix_spawn_file_actions_addinherit_np");
int lsk_posix_spawn_file_actions_addinherit_np(lsk_posix_spawn_file_actions_t *fa, int fd) {
    struct lsk_spawn_fa *f = get_fa(fa);
    if (!f) return 22; /* EINVAL */
    if (fd < 0) return 9; /* EBADF */
    if (f->count >= LSK_SPAWN_FA_MAX_ENTRIES) return 12; /* ENOMEM */
    struct lsk_spawn_fa_entry *e = &f->entries[f->count++];
    spawn_zero(e, sizeof(*e));
    e->op = LSK_FA_INHERIT;
    e->fd = fd;
    return 0;
}

/* ---------- posix_spawn / posix_spawnp ---------- */

int lsk_posix_spawn(int *pid, const char *path,
                    const lsk_posix_spawn_file_actions_t *fa,
                    const lsk_posix_spawnattr_t *attr,
                    char *const argv[], char *const envp[]) __asm__("_posix_spawn");
int lsk_posix_spawn(int *pid, const char *path,
                    const lsk_posix_spawn_file_actions_t *fa,
                    const lsk_posix_spawnattr_t *attr,
                    char *const argv[], char *const envp[]) {
    (void)pid;
    (void)argv;
    (void)envp;
    if (!path) return 14; /* EFAULT */
    char pbuf[LSK_SPAWN_FA_PATH_MAX];
    long r = lsk_copy_path(pbuf, path, sizeof(pbuf));
    if (r < 0) return linux_to_darwin_errno(r);
    if (pbuf[0] == '\0') return 2; /* ENOENT */
    if (fa && *fa && !get_fa(fa)) return 22; /* EINVAL */
    if (attr && *attr && !get_attr(attr)) return 22; /* EINVAL */
    return 1; /* EPERM: sandboxed iOS apps cannot spawn child processes */
}

int lsk_posix_spawnp(int *pid, const char *file,
                     const lsk_posix_spawn_file_actions_t *fa,
                     const lsk_posix_spawnattr_t *attr,
                     char *const argv[], char *const envp[]) __asm__("_posix_spawnp");
int lsk_posix_spawnp(int *pid, const char *file,
                     const lsk_posix_spawn_file_actions_t *fa,
                     const lsk_posix_spawnattr_t *attr,
                     char *const argv[], char *const envp[]) {
    return lsk_posix_spawn(pid, file, fa, attr, argv, envp);
}

int lsk_posix_spawn_raw(int *pid, const char *path, const void *adesc,
                        char *const argv[], char *const envp[]) __asm__("___posix_spawn");
int lsk_posix_spawn_raw(int *pid, const char *path, const void *adesc,
                        char *const argv[], char *const envp[]) {
    (void)pid;
    (void)adesc;
    (void)argv;
    (void)envp;
    if (!path) return 14; /* EFAULT */
    char pbuf[LSK_SPAWN_FA_PATH_MAX];
    long r = lsk_copy_path(pbuf, path, sizeof(pbuf));
    if (r < 0) return linux_to_darwin_errno(r);
    if (pbuf[0] == '\0') return 2; /* ENOENT */
    return 1; /* EPERM */
}
