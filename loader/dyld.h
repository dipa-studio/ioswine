/* dyld-light (libSystem mode). Orchestrator-owned. */
#pragma once
#include <stddef.h>
#include <stdint.h>
/* Prepare everything on the loader stack. Returns exe main; *boot_fn = function to call on the Darwin
   stack as boot(argc, argv, envp, apple) (it runs initializers, main and exit). */
uint64_t dyld_setup(const char *exe_path, const char *dsc_path, char **envp, uint64_t *boot_fn);
/* Install the fake dyld4::gAPIs object (loader/dyld_apis.c). */
void dyld_apis_setup(void);
/* Loaded image list (index 0 = main executable). */
uint32_t dyld_image_count(void);
uint64_t dyld_image_mh(uint32_t i);
int dyld_image_index_containing(uint64_t addr);
const char *dyld_image_path(uint32_t i);
struct iosw_dyld_all_image_infos;
/* libobjc's version-4 image notification ABI, pinned to 23G90. */
struct objc_mapped_info { uint64_t mh; const char *path; uint64_t section_meta; uint32_t flags, pad; };
const struct iosw_dyld_all_image_infos *dyld_all_image_infos(void);
uint64_t dyld_dlopen(const char *path, int mode);
/* dyld_dlopen that also copies a short failure reason ("missing-dependency:<name>",
   "missing-symbol:<sym>", "not-found", ...) into why (empty on success). */
uint64_t dyld_dlopen_why(const char *path, int mode, char *why, size_t cap);
int dyld_dlopen_preflight(const char *path);
uint64_t dyld_dlsym(uint64_t handle, const char *name);
/* RTLD_NEXT / RTLD_SELF search relative to the image containing caller (the
   return address of the guest's dlsym call); 0 = unknown caller. */
uint64_t dyld_dlsym_from(uint64_t handle, const char *name, uint64_t caller);
/* Main executable Mach header (0 before dyld_setup). */
uint64_t dyld_exe_mh(void);
/* Map ObjC metadata first. Dispatch +load later, in dependency initialization order. */
void dyld_objc_notify_new(uint32_t from);
void dyld_objc_init_image(uint32_t index);

/* Dry-run load plan generator. Outputs plan to stdout and returns. */
void dyld_print_plan(const char *target, const char *dsc_path, char **envp);
