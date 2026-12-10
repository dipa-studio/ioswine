/*
 * audiosession.h: in-process com.apple.audio.AudioSession service (083).
 *
 * 23G90 AudioSession.framework talks to its server over NSXPC: an
 * NSXPCConnection to the Mach service "com.apple.audio.AudioSession"
 * with remote interface SessionManagerXPCProtocol (defined in
 * AudioSessionServer.framework). Every invocation is an XPC dictionary
 * whose "root" data value is a Foundation bplist17 stream; the reply
 * is a dictionary with a bplist17 "root" of the form
 * [null, reply-signature, [reply-arguments]]. The byte format and the
 * selectors this service answers are listed below.
 *
 * The service keeps a small per-process session table (category, mode,
 * active state, preferred sample rate, IO buffer duration and output
 * channels, plus a generic property store) and reports a stereo
 * 48 kHz output route. It answers on the svchost thread; handlers are
 * pure dictionary transforms.
 *
 * Freestanding C. No libc. No em dashes are used in this file.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "svchost.h"
#include "xpcwire.h"

#define AUDIOSESSION_SERVICE_NAME "com.apple.audio.AudioSession"

/* IOSWINE_AUDIOSESSION=0 leaves the service unregistered (clients then
 * get NSXPCConnectionInvalid as before). IOSWINE_AUDIOSESSION_TRACE=1
 * logs one line per invocation to stderr. */
#define AUDIOSESSION_ENV_ENABLE "IOSWINE_AUDIOSESSION"
#define AUDIOSESSION_ENV_TRACE  "IOSWINE_AUDIOSESSION_TRACE"

/* Reported route. */
#define AUDIOSESSION_HW_SAMPLE_RATE        48000.0
#define AUDIOSESSION_HW_OUTPUT_CHANNELS    2u
#define AUDIOSESSION_HW_INPUT_CHANNELS     1u
#define AUDIOSESSION_DEFAULT_IO_FRAMES     256u
#define AUDIOSESSION_DEFAULT_IO_DURATION   (256.0 / 48000.0)
#define AUDIOSESSION_OUTPUT_VOLUME         1.0

/* Session type four-char codes (createSession: first argument). */
#define AUDIOSESSION_TYPE_PRIMARY 0x7072696du /* 'prim' */

/* Error codes returned in the reply NSError (NSOSStatusErrorDomain). */
#define AUDIOSESSION_ERROR_DOMAIN       "NSOSStatusErrorDomain"
#define AUDIOSESSION_ERR_BAD_PARAM      (-50)
#define AUDIOSESSION_ERR_EXPIRED        0x21736573 /* '!ses' */
#define AUDIOSESSION_ERR_NO_RESOURCE    0x21726573 /* '!res' */

#define AUDIOSESSION_MAX_SESSIONS 16
#define AUDIOSESSION_NAME_MAX     48

/* Snapshot of one session, for tests and diagnostics. */
typedef struct {
    uint32_t session_id;
    uint32_t session_type;
    uint32_t source_session_id;
    int is_primary;
    int active;
    uint32_t activations;
    uint32_t deactivations;
    char category[AUDIOSESSION_NAME_MAX]; /* MX name, e.g. "MediaPlayback" */
    char mode[AUDIOSESSION_NAME_MAX];     /* MX name, e.g. "Default" */
    uint32_t route_sharing_policy;
    int64_t interruption_style;           /* MX category options value */
    double preferred_sample_rate;
    double preferred_io_buffer_duration;
    uint32_t preferred_output_channels;
} audiosession_info_t;

/* Register com.apple.audio.AudioSession with svchost (idempotent).
 * Returns KERN_SUCCESS, or the svchost_register error. */
int audiosession_init(void);

/* svchost handler. Builds the NSXPC reply dictionary ({"root": data})
 * and returns 0, or returns SVCHOST_ERR_BAD_MESSAGE for input that is
 * not a well-formed NSXPC invocation and SVCHOST_ERR_NO_MEMORY when the
 * reply does not fit. */
int audiosession_svchost_handler(xw_reader *msg, xw_builder *reply,
                                 void *ctx);

/* Drop every session and restore the defaults (tests). */
void audiosession_reset(void);

/* Copy the state of session_id into *out. Returns 0, or -1 if the
 * session does not exist. */
int audiosession_get_info(uint32_t session_id, audiosession_info_t *out);

/* Number of live sessions. */
uint32_t audiosession_session_count(void);
