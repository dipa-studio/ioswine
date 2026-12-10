/* cc -Wall -Wextra -Werror tests/host/chmod_test.c libsystem_kernel/src/chmod.c -o build/chmod_test
 * Run from a writable scratch directory. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int guest_chmod(const char *path, unsigned short mode) __asm__("_chmod");
int guest_raw_chmod(const char *path, unsigned short mode) __asm__("___chmod");

/* Host side of the existing Darwin fchmodat interface in bsd.c. */
int _fchmodat(int fd, const char *path, int mode, int flags) {
    assert(fd == -2 && flags == 0);
    return fchmodat(AT_FDCWD, path, mode, flags);
}

int main(void) {
    char directory[] = "chmod-test-XXXXXX";
    assert(mkdtemp(directory) != NULL && chdir(directory) == 0);
    int fd = open("page.png", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && symlink("page.png", "page-link") == 0);

    struct stat st;
    assert(guest_chmod("page.png", 0644) == 0);
    assert(fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0644);
    assert(guest_raw_chmod("page-link", 0400) == 0);
    assert(fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0400);
    assert(unlink("page.png") == 0);
    assert(guest_chmod("page-link", 0644) == -1 && errno == ENOENT);

    assert(close(fd) == 0 && unlink("page-link") == 0);
    assert(chdir("..") == 0 && rmdir(directory) == 0);
    puts("chmod: both exports, target mode, symlink and ENOENT passed");
    return 0;
}
