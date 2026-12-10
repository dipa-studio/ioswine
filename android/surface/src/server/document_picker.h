#ifndef ISWS_DOCUMENT_PICKER_H
#define ISWS_DOCUMENT_PICKER_H

#include <android/native_activity.h>
#include <stdint.h>
#include "sysinfo.h"

bool document_picker_open(ANativeActivity *activity, int64_t ticket, isws_app_t app);
bool document_picker_open_guest(ANativeActivity *activity, int64_t ticket,
                                isws_app_t app, uint64_t request_id, const char *mime);
int document_import_target(void);
bool document_import_start(isws_app_t expected);
bool document_import_valid(int64_t ticket);
bool document_import_finish(int64_t ticket, const char *message);
bool document_guest_import_valid(int64_t ticket);
bool document_guest_import_finish(int64_t ticket, uint32_t status,
                                  const char *subdir, const char *leaf,
                                  const char *message);

#endif
