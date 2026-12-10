/*
 * containermanager.h: in-process fake containermanagerd XPC service for ioswine.
 *
 * Implements the 23G90 libsystem_containermanager.dylib XPC protocol over
 * svchost on both Mach services:
 *   - com.apple.containermanagerd        (user/app/app-group containers)
 *   - com.apple.containermanagerd.system (system/bundle containers)
 *
 * Primarily handles:
 *   - Command 38 (0x26): container_create_or_lookup_app_group_path_by_app_group_identifier
 *     Called directly by -[NSFileManager containerURLForSecurityApplicationGroupIdentifier:]
 *     and CoreFoundation.
 *   - Command 39 (0x27): container_query_execute
 *     Called by container_create_or_lookup_path_for_current_user,
 *     container_query_iterate_results_sync, container_query_get_single_result,
 *     and app/system group container queries. Replies with a binary
 *     container_frozenset ("CSet" + embedded "SROM" string ROM).
 *   - Command 45 (0x2d): __container_init
 *     Replies with ReplyErrorExtended ErrorType 96 (NOT_CONTAINERIZED) so
 *     dyld init completes cleanly while keeping launcher-set HOME/CFFIXED_USER_HOME.
 *
 * Security & isolation:
 *   - Group containers resolve under pre-registered container_group() entries
 *     first, otherwise strictly under <container_home()>/Library/SharedResources/
 *     AppGroups/<id> (or SystemGroups/<id>, SystemContainers/<id>).
 *   - Identifiers are strictly validated ([A-Za-z0-9._-], no leading '.' or '-',
 *     no ".." anywhere, length 1..127).
 *   - All directory creation and traversal uses private raw Linux syscalls
 *     (openat/mkdirat with O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) anchored at
 *     container_home(), never following symlinks and never entering the guest
 *     BSD fd table under ipc_lock.
 *
 * Freestanding C. No libc. No em dashes are used in this file.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "svchost.h"
#include "xpcwire.h"

/* Mach service names (verified from 23G90 libsystem_containermanager.dylib). */
#define CM_SVC_USER   "com.apple.containermanagerd"
#define CM_SVC_SYSTEM "com.apple.containermanagerd.system"

/* Environment controls. */
#define CM_ENV_ENABLE "IOSWINE_CONTAINERMANAGER"       /* "0" disables registration */
#define CM_ENV_TRACE  "IOSWINE_CONTAINERMANAGER_TRACE" /* "1" logs requests to stderr */

/* XPC command numbers (verified from 23G90 libsystem_containermanager.dylib). */
#define CM_CMD_APP_GROUP_PATH 38ULL /* 0x26 */
#define CM_CMD_QUERY          39ULL /* 0x27 */
#define CM_CMD_INIT           45ULL /* 0x2d */

/* Container classes (1..14, verified from 23G90 disposition table). */
#define CM_CLASS_MIN           1ULL
#define CM_CLASS_APP_BUNDLE    1ULL
#define CM_CLASS_APP_DATA      2ULL
#define CM_CLASS_APP_GROUP     7ULL
#define CM_CLASS_SYSTEM        12ULL
#define CM_CLASS_SYSTEM_GROUP  13ULL
#define CM_CLASS_MAX           14ULL

/* Command 39 query flags. */
#define CM_QUERY_FLAG_CREATE   0x1ULL

/* Container error types (verified from 23G90 _container_get_error_description). */
#define CM_ERR_CREATE_CLASS_DIR  3ULL
#define CM_ERR_UNDEFINED_CLASS   20ULL
#define CM_ERR_NOT_FOUND         21ULL
#define CM_ERR_INVALID_PARAMS    38ULL
#define CM_ERR_INVALID_COMMAND   49ULL
#define CM_ERR_PATH_NOT_FOUND    71ULL
#define CM_ERR_NOT_CONTAINERIZED 96ULL
#define CM_ERR_INVALID_IDENT     138ULL

/* Container error categories. */
#define CM_ERR_CAT_POSIX  1ULL
#define CM_ERR_CAT_XPC    2ULL
#define CM_ERR_CAT_CLIENT 3ULL
#define CM_ERR_CAT_DAEMON 4ULL

/* Limits. */
#define CM_MAX_IDENT         128u /* max identifier length including NUL */
#define CM_MAX_QUERY_RESULTS 4u   /* max containers packed in one 1 KiB reply */

/* Register com.apple.containermanagerd and com.apple.containermanagerd.system
 * with svchost (idempotent). Resolves container_home() via container_setup()
 * if not yet set. Returns KERN_SUCCESS or the first registration error. */
int containermanager_init(void);

/* svchost request handler for both containermanagerd services. */
int containermanager_svchost_handler(xw_reader *msg, xw_builder *reply,
                                     void *ctx);

/* Strict container/group identifier validation. Returns 1 if valid, 0 if not. */
int containermanager_valid_identifier(const char *id);

/* Reset initialization state (host tests only). */
void containermanager_reset(void);
