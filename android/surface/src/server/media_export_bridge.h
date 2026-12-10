/*
 * media_export_bridge.h - presenter side of the 082 file export, share
 * sheet, gallery import and save-to-gallery requests.
 *
 * Wire codecs come straight from the guest headers (export_share_bridge.h
 * built with ESB_CODEC_ONLY, photos_bridge.h built with PHOTOS_WIRE_ONLY),
 * so the two ends cannot diverge. One request is in flight at a time; it is
 * identified by a process-lifetime ticket and the client fd/session that
 * sent it. meb_reset() (session end, presenter stop) invalidates the ticket,
 * so a late Activity completion is dropped instead of reaching a new guest.
 */
#ifndef ISWS_MEDIA_EXPORT_BRIDGE_H
#define ISWS_MEDIA_EXPORT_BRIDGE_H

#include <android/native_activity.h>
#include <stdbool.h>
#include <stdint.h>

#ifndef ESB_CODEC_ONLY
#define ESB_CODEC_ONLY 1 /* the presenter never stages guest files itself */
#endif
#include "export_share_bridge.h"
#include "photos_bridge.h"
#include "sysinfo.h"

#define MEB_READY_FLAGS (ISWS_READY_FLAG_FILE_EXPORT | ISWS_READY_FLAG_SHARE | \
                         ISWS_READY_FLAG_PHOTO_PICK | ISWS_READY_FLAG_MEDIA_SAVE)

enum {
    MEB_KIND_NONE = 0,
    MEB_KIND_EXPORT,
    MEB_KIND_SHARE,
    MEB_KIND_PHOTO_PICK,
    MEB_KIND_MEDIA_SAVE,
};

/* Reader thread, no presenter lock held. activity is NULL (and app is
 * ISWS_APP_COUNT) when the request cannot be admitted: another Android UI
 * flow is open, no Activity, or an unknown guest container. Returns 1 when
 * the message was one of ours, 0 for another type and -1 for a malformed
 * payload (the caller sends ISWS_MSG_ERROR and disconnects). */
int meb_handle(int fd, uint16_t type, uint16_t flags, const uint8_t *payload, uint32_t len,
               isws_app_t app, ANativeActivity *activity);

/* A request is waiting for Android (pins the Activity's picker slot). */
bool meb_busy(void);
/* Session end or presenter stop: forget the request and the replay list. */
void meb_reset(void);
/* The ticket is current and its guest connection is still the live client. */
bool meb_valid(int64_t ticket);

/* Single-shot completions; false for a stale, duplicate or wrong-kind ticket. */
bool meb_finish_export(int64_t ticket, uint32_t status, uint16_t exported);
bool meb_finish_share(int64_t ticket, uint32_t status);
bool meb_finish_photo_pick(int64_t ticket, uint32_t status, unsigned count, const photo_item *items);
bool meb_finish_media_save(int64_t ticket, uint32_t status);

/* Diagnostics for presenter_state_json and tests. */
int meb_current_kind(void);

/* Provided by server.c (host tests stub them). Neither is called while the
 * bridge holds its own lock. */
bool meb_client_live(int fd);
int meb_send(int fd, uint16_t type, const uint8_t *payload, uint32_t len);

/* Activity hand-off (JNI in media_export_bridge.c; host tests define
 * MEB_NO_JNI and supply their own). false = nothing was queued. */
bool meb_open_export(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                     const esb_export_open_t *req);
bool meb_open_share(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                    const esb_share_open_t *req);
bool meb_open_photo_pick(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                         uint64_t request_id, unsigned filter, unsigned limit);
bool meb_open_media_save(ANativeActivity *activity, int64_t ticket, isws_app_t app,
                         const photo_message *req);

#endif
