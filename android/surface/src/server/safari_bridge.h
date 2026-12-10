#ifndef ISWS_SAFARI_BRIDGE_H
#define ISWS_SAFARI_BRIDGE_H

#include <android/native_activity.h>
#include <stdbool.h>
#include <stdint.h>

bool safari_bridge_open(ANativeActivity *activity, int64_t ticket,
                        uint64_t request_id, const char *url);
bool safari_bridge_valid(int64_t ticket);
bool safari_bridge_finish(int64_t ticket, uint32_t status);

bool auth_bridge_open(ANativeActivity *activity, int64_t ticket,
                      uint64_t request_id, uint32_t flags,
                      uint8_t callback_type, const char *url,
                      const char *callback_a, const char *callback_b);
bool auth_bridge_valid(int64_t ticket);
bool auth_bridge_finish(int64_t ticket, uint32_t status, const char *callback_url);

#endif
