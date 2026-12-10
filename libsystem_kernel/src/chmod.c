/* Darwin chmod follows the final symlink, relative to the current directory. */
int lsk_fchmodat(int fd, const char *path, int mode, int flags) __asm__("_fchmodat");

int lsk_chmod(const char *path, unsigned short mode) __asm__("_chmod");
int lsk_chmod(const char *path, unsigned short mode) {
    return lsk_fchmodat(-2 /* Darwin AT_FDCWD */, path, mode, 0);
}

int lsk_chmod_m(const char *path, unsigned short mode) __asm__("___chmod");
int lsk_chmod_m(const char *path, unsigned short mode) {
    return lsk_chmod(path, mode);
}
