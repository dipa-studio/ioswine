#pragma once
#include <stddef.h>

#define LSK_PATH_MAX 1024

/*
 * Remap an iOS root-filesystem path (e.g. /System/..., /usr/share/...,
 * /Library/..., /var/db/timezone/...) to <IOSWINE_SYSROOT><norm> when the
 * remapped path exists on the host/device filesystem.
 *
 * Input paths are lexically normalized (collapsing redundant slashes and
 * '.'/'..' components) before prefix matching. Traversal that climbs above
 * '/' or follows a symlink out of <IOSWINE_SYSROOT> is refused.
 *
 * Timezone lookups under /var/db/timezone/zoneinfo, /private/var/db/timezone/zoneinfo,
 * and /usr/share/zoneinfo fall back to <IOSWINE_SYSROOT>/usr/share/zoneinfo.default
 * when the primary path is missing or a dangling symlink.
 *
 * Returns `in` unchanged (without modifying `buf`) if not remappable, if
 * traversal/symlink escape is detected, if the remapped path does not exist,
 * or if `buf` is too small.
 */
const char *lsk_path_remap(const char *in, char *buf, size_t cap);

/*
 * Reverse-remap an in-place buffer (e.g. from F_GETPATH) if it begins with
 * <IOSWINE_SYSROOT> followed by one of the remappable prefixes.
 */
void lsk_path_unmap_inplace(char *path);
