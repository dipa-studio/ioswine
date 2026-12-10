#pragma once
#include <stdint.h>
#include <stddef.h>
#include "ipc.h"

#define BKS_DISPLAY_MIG_GET_MAIN_SCREEN_INFO 6001012
#define BKS_DISPLAY_MIG_REPLY_BASE           6001112

#define CAS_DISPLAY_SERVICE "com.apple.CARenderServer"
#define CAS_GET_DISPLAYS 40231

int cas_display_enabled(void);
int cas_display_register_locked(mach_port_name_t service);
/* A complex reply borrows immutable plist bytes until IPC copyout. */
int cas_display_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                            uint8_t *reply_buf, uint32_t max_reply_size,
                            uint32_t *out_reply_size);

int bks_display_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                            uint8_t *reply_buf, uint32_t max_reply_size,
                            uint32_t *out_reply_size);
