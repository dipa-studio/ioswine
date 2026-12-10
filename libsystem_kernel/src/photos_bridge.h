/* ISWS gallery extension. Wire bodies only; the existing 12-byte ISWS header
 * supplies type and length. No Apple, Android, or host filesystem ABI on wire. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define ISWS_MSG_PHOTO_PICK_OPEN 0x0bu
#define ISWS_MSG_MEDIA_SAVE 0x0cu
#define ISWS_MSG_PHOTO_PICK_RESULT 0x8eu
#define ISWS_MSG_MEDIA_SAVE_RESULT 0x8fu
#define ISWS_READY_FLAG_PHOTO_PICK 0x00080000u
#define ISWS_READY_FLAG_MEDIA_SAVE 0x00100000u

#define PHOTO_MAX_ITEMS 8u
#define PHOTO_MAX_LEAF 96u
#define PHOTO_MAX_BYTES (64u * 1024u * 1024u) /* aggregate per operation */
#define PHOTO_INLINE_MAX 32768u
#define PHOTO_MAX_WIRE (PHOTO_INLINE_MAX + 16u + 6u + PHOTO_MAX_LEAF)
#define PHOTO_TIMEOUT_MS 300000u
enum { PHOTO_IMAGES = 1, PHOTO_VIDEOS = 2, PHOTO_BOTH = 3 };
enum { PHOTO_JPEG = 1, PHOTO_PNG, PHOTO_MP4 };
enum { PHOTO_OK, PHOTO_CANCEL, PHOTO_DENIED, PHOTO_UNAVAILABLE, PHOTO_INVALID, PHOTO_IO };

typedef struct {
    uint32_t size;
    uint8_t format;
    char leaf[PHOTO_MAX_LEAF + 1];
} photo_item;

typedef struct {
    uint64_t id;
    uint16_t type;
    uint8_t status, filter, limit, count;
    photo_item items[PHOTO_MAX_ITEMS];
    const uint8_t *bytes; /* optional inline MEDIA_SAVE only; decode borrows body */
    size_t bytes_len;     /* actual accessible bytes, independent of declared item size */
} photo_message;

/* No partial decode. Zero on invalid arguments, format, truncation or capacity.
 * Define PHOTOS_WIRE_ONLY to build just the portable codec for a presenter. */
size_t photos_encode(const photo_message *m, uint8_t *body, size_t cap);
int photos_decode(uint16_t type, const uint8_t *body, size_t len, photo_message *m);
int photos_format_for_mime(const char *mime);
const char *photos_mime(unsigned format);

/* Counterpart for the staging worker: resolve and validate a committed file
 * in a ticket directory relative to this session's trusted container home.
 * Returns a CLOEXEC fd at offset zero. Close it after streaming, check total
 * again and publish MediaStore IS_PENDING=0 only after successful close. */
int photos_open_staged(const char *home, uint16_t request_type, uint64_t id, const photo_item *item,
                       char *path, size_t path_cap);
/* Copy a complete, validated selection into a fresh private tmp/Inbox ticket.
 * fds are the worker's bounded spools at offset zero (never provider paths).
 * Return 1 only when all copies are closed; partial writes roll back. The
 * caller owns the fds. PHOTOS_STAGING_ONLY builds codec + staging on Android. */
int photos_stage_picked(const char *home, const photo_message *picked, const int *fds);

/* Bind once after guest Foundation is ready. Functions from lookup are normal
 * callable (PAC signed) C pointers; lookup_data returns unmodified addresses
 * of data symbols such as the concrete stack-block class. send copies the encoded body before it
 * returns; 0 means accepted. All guest hooks, tick and receive run serialized
 * on the main queue, outside presenter socket locks. home stays valid. */
typedef void *(*photos_lookup_fn)(const char *symbol);
typedef int (*photos_send_fn)(uint16_t type, const uint8_t *body, size_t len);
int photos_bind(photos_lookup_fn lookup, photos_lookup_fn lookup_data, photos_send_fn send, const char *home);
void photos_tick(uint64_t epoch, unsigned ready_flags, uint64_t monotonic_ms);
void photos_receive(uint64_t epoch, uint16_t type, const uint8_t *body, size_t len);

/* Call exactly once per UIKit presentation, with a retained modal identity.
 * Returns 0 for camera/unrelated controllers; 1 owns completion incl. cancel.
 * The teardown hook cancels a still-pending presentation; late packets are ignored. */
int photos_pick(void *picker);
void photos_picker_dismissed(void *picker);
/* Early adapters: consume -[PHPickerViewController _setup:] and gallery-only
 * -[UIImagePickerController _setupControllersForCurrentSourceTypeWithCompletion:].
 * Resume the supplied setup block, without notifying a not-yet-set delegate.
 * Return 0 to call the original for a camera or a different controller. */
int photos_suppress_remote_setup(void *picker, void *setup_completion);
int photos_gallery_source(long source_type);

/* ABI adapters for the two UIKit C functions, and for PhotoKit method hooks.
 * selector/context are opaque: send back the original image or video path.
 * accessLevel: 1=addOnly, 2=readWrite; a selected file is not library access. */
void photos_write_image(void *image, void *target, void *selector, void *context);
void photos_save_video(void *path, void *target, void *selector, void *context);
void photos_request_authorization(long access_level, void *handler);
void photos_perform_changes(void *changes, void *completion);
int photos_perform_changes_and_wait(void *changes, void **error);
/* PHOTO_FROM_DATA: an NSData resource. PHOTO_FROM_RESOURCES: an empty
 * +[PHAssetCreationRequest creationRequestForAsset] that receives its media
 * through -addResourceWithType:data:options: or ...:fileURL:options:. */
enum { PHOTO_FROM_IMAGE, PHOTO_FROM_IMAGE_URL, PHOTO_FROM_VIDEO_URL, PHOTO_FROM_DATA, PHOTO_FROM_RESOURCES };
void *photos_creation_request(unsigned source, void *object);
void *photos_auxiliary_request(void);

/* Lookup for the framework adapter after bind. NULL class_name selects the
 * two C exports; otherwise class_method distinguishes +/- ObjC methods. The
 * returned IMP includes self and _cmd. Marshal calls to the main queue. */
typedef void (*photos_hook_fn)(void);
photos_hook_fn photos_save_hook(const char *class_name, int class_method, const char *entry);
#ifdef __cplusplus
}
#endif
