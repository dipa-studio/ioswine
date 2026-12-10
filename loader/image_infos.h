#pragma once
#include <stddef.h>
#include <stdint.h>

/* LP64 <mach-o/dyld_images.h>, version 17 (the layout dyld4 publishes on
 * iOS 26). Crash reporters read it through TASK_DYLD_INFO: Crashpad takes
 * the image array, dyldImageLoadAddress and dyldPath; KSCrash and
 * PLCrashReporter also read the shared cache fields. Fields the loader does
 * not maintain stay zero. Image records are append-only for the process
 * lifetime. */
struct iosw_dyld_image_info {
    uint64_t load_address;
    const char *path;
    uint64_t file_mod_date;
};

#define IOSW_DYLD_ALL_IMAGE_INFOS_VERSION 17
#define IOSW_PLATFORM_IOS 2

struct __attribute__((aligned(16))) iosw_dyld_all_image_infos {
    uint32_t version;
    uint32_t image_count;
    const struct iosw_dyld_image_info *images;
    uintptr_t notification;
    uint8_t detached_from_shared_region;
    uint8_t libsystem_initialized;
    uint64_t dyld_load_address;
    /* version 3+ */
    uintptr_t jit_info;
    /* version 5+ */
    const char *dyld_version;
    const char *error_message;
    uintptr_t termination_flags;
    /* version 6+ */
    uintptr_t core_symbolication_shm_page;
    /* version 7+ */
    uintptr_t system_order_flag;
    /* version 8+: images outside the shared cache with their UUIDs */
    uintptr_t uuid_array_count;
    const void *uuid_array;
    /* version 9+ */
    const struct iosw_dyld_all_image_infos *self;
    /* version 10+ */
    uintptr_t initial_image_count;
    /* version 11+ */
    uintptr_t error_kind;
    const char *error_client_of_dylib_path;
    const char *error_target_dylib_path;
    const char *error_symbol;
    /* version 12+ */
    uintptr_t shared_cache_slide;
    /* version 13+ */
    uint8_t shared_cache_uuid[16];
    /* version 15+ */
    uintptr_t shared_cache_base_address;
    uint64_t info_array_change_timestamp; /* mach_absolute_time */
    const char *dyld_path;
    uint32_t notify_ports[8];
    uintptr_t reserved[7];
    /* version 16+ */
    uintptr_t compact_dyld_image_info_addr;
    size_t compact_dyld_image_info_size;
    uint32_t platform;
    /* version 17+ */
    uint32_t aot_info_count;
    const void *aot_info_array;
    uint64_t aot_info_array_change_timestamp;
    uintptr_t aot_shared_cache_base_address;
    uint8_t aot_shared_cache_uuid[16];
};

_Static_assert(sizeof(struct iosw_dyld_image_info) == 24, "dyld_image_info LP64");
_Static_assert(offsetof(struct iosw_dyld_all_image_infos, libsystem_initialized) == 25 &&
               offsetof(struct iosw_dyld_all_image_infos, dyld_load_address) == 32 &&
               offsetof(struct iosw_dyld_all_image_infos, dyld_version) == 48 &&
               offsetof(struct iosw_dyld_all_image_infos, self) == 104 &&
               offsetof(struct iosw_dyld_all_image_infos, shared_cache_slide) == 152 &&
               offsetof(struct iosw_dyld_all_image_infos, shared_cache_uuid) == 160 &&
               offsetof(struct iosw_dyld_all_image_infos, shared_cache_base_address) == 176 &&
               offsetof(struct iosw_dyld_all_image_infos, info_array_change_timestamp) == 184 &&
               offsetof(struct iosw_dyld_all_image_infos, dyld_path) == 192 &&
               offsetof(struct iosw_dyld_all_image_infos, compact_dyld_image_info_addr) == 288 &&
               offsetof(struct iosw_dyld_all_image_infos, platform) == 304 &&
               offsetof(struct iosw_dyld_all_image_infos, aot_info_array) == 312 &&
               sizeof(struct iosw_dyld_all_image_infos) == 352, "dyld_all_image_infos v17 LP64");
