/* Socket-side helpers shared by the Android and Linux presenters. */
#pragma once

#include "protocol.h"
#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

/* Once per presenter incarnation, before accepting clients. */
static inline int isws_init_visibility_epoch(isws_visibility_t *current) {
    do {
        if (getentropy(&current->epoch, sizeof(current->epoch)) != 0) return -1;
    } while (!current->epoch);
    return 0;
}

/* Caller holds the send lock across the state change/subscription and this
 * write. Do not wait for space in a stalled reader's socket on the Activity thread.
 * The reader thread owns cleanup; shutdown wakes it even on a short write. */
static inline int isws_flush_visibility_locked(int fd, isws_visibility_peer_t *peer,
                                               const isws_visibility_t *current) {
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_VISIBILITY_PAYLOAD_SIZE];
    size_t n = isws_encode_pending_visibility(msg + ISWS_HEADER_SIZE,
                                              ISWS_VISIBILITY_PAYLOAD_SIZE, peer, current);
    if (!n) return 0;
    isws_encode_header(msg, ISWS_MSG_VISIBILITY, 0, (uint32_t)n);
    ssize_t written;
    do {
        written = send(fd, msg, ISWS_HEADER_SIZE + n, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (written < 0 && errno == EINTR);
    if (written == (ssize_t)(ISWS_HEADER_SIZE + n)) return 0;
    shutdown(fd, SHUT_RDWR);
    return -1;
}
