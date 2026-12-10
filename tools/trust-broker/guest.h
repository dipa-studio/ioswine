#pragma once
#include <sys/types.h>

enum { PROBE_UID = 60001, LIVE_APP_UID = 2000, TRUSTD_UID = 282 };
int guest_proc(const char *root);
int guest_filter(pid_t self, int offline_app);
int secure_guest_stage(void);
int check_guest_uids(void);
