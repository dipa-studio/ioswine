#pragma once
#include <stddef.h>
#include <stdint.h>

int lsk_necp_open(int flags) __asm__("_necp_open");
int lsk_necp_client_action(int fd, uint32_t action, void *id, size_t idlen,
                           void *buffer, size_t size) __asm__("_necp_client_action");
int lsk_necp_match_policy(const void *, size_t, void *) __asm__("_necp_match_policy");
int lsk_necp_session_open(uint32_t flags) __asm__("_necp_session_open");
int lsk_necp_session_action(int, uint32_t, void *, size_t, void *, size_t) __asm__("_necp_session_action");

/* Internal SOL_SOCKET adapter. id is staged by bsd.c; returns raw Linux errno. */
int lsk_necp_socket_uuid(int fd, uint8_t id[16], int set);
int lsk_socket_cookie(int fd, uint64_t *cookie);
uint32_t lsk_necp_functional_type(const char *name, unsigned linux_flags);
int lsk_socket_cookie_is_open(int hint, uint64_t cookie);
