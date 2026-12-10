/* Late-loaded, thin guest images. Only configured sysroot files are opened. */
#pragma once
#include "macho.h"

#define PLUGIN_PATH_MAX 1024
int plugin_address(uint64_t addr);
const char *plugin_guest_path(const char *root, const char *path);
const char *plugin_bundle_path(const char *bundle, const char *path);
int plugin_map_bundle(const char *bundle, const char *path, struct image *img, int preflight);
int plugin_map(const char *root, const char *guest_path, struct image *img, int preflight);
void plugin_unmap(struct image *img);
/* Short reason for the last failed plugin_map / plugin_map_bundle ("" on success). */
extern const char *plugin_error;
