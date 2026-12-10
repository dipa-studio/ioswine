/*
 * audio_remoteio.h - In-process com.apple.audio.AURemoteIOServer MIG bridge.
 *
 * Bridges Apple's unmodified 23G90 libEmbeddedSystemAUs.dylib AURemoteIO client
 * (MIG subsystem 88000..88015, callback receiver 89000..89004, SharedAudioBuffer
 * via PORT_KOBJECT_MEM_ENTRY + vm_map) directly onto the existing freestanding
 * ISWA v1 audio_bridge PCM transport (libsystem_kernel/src/audio_bridge.{h,c}).
 *
 * Gated at runtime on IOSWINE_AUDIO_SOCK being set and non-empty (and not
 * explicitly disabled with IOSWINE_AUDIO_REMOTEIO=0). When disabled, startup
 * registers no service and spawns zero threads.
 */
#ifndef IOSWINE_AUDIO_REMOTEIO_H
#define IOSWINE_AUDIO_REMOTEIO_H

#include <stddef.h>
#include <stdint.h>
#include "ipc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_REMOTEIO_SERVICE_NAME "com.apple.audio.AURemoteIOServer"

/* ------------------------------------------------------------------ */
/* Verified 23G90 libEmbeddedSystemAUs.dylib MIG message IDs          */
/* ------------------------------------------------------------------ */

/* Client -> AURemoteIOServer (reply = id + 100) */
#define RIO_MIG_GET_SERVER_PID       88000u /* 0x157c0 -> 0x15824 */
#define RIO_MIG_OPEN                 88001u /* 0x157c1 -> 0x15825 */
#define RIO_MIG_CLOSE                88002u /* 0x157c2 -> 0x15826 */
#define RIO_MIG_INITIALIZE           88003u /* 0x157c3 -> 0x15827 */
#define RIO_MIG_UNINITIALIZE         88004u /* 0x157c4 -> 0x15828 */
#define RIO_MIG_PRESTART             88005u /* 0x157c5 -> 0x15829 */
#define RIO_MIG_GET_WORKGROUP        88007u /* 0x157c7 -> 0x1582b */
#define RIO_MIG_START_IO             88008u /* 0x157c8 -> 0x1582c */
#define RIO_MIG_STOP_IO              88009u /* 0x157c9 -> 0x1582d */
#define RIO_MIG_STOP_IO_ASYNC        88010u /* 0x157ca (one-way)  */
#define RIO_MIG_GET_PROPERTY         88014u /* 0x157ce -> 0x15832 */
#define RIO_MIG_SET_PROPERTY         88015u /* 0x157cf -> 0x15833 */

/* AURemoteIOServer -> AURemoteIO::IOThread (reply = id + 100) */
#define RIO_CB_PERFORM_IO            89000u /* 0x15ba8 -> 0x15c0c */
#define RIO_CB_TERMINATE_IO_THREAD   89001u /* 0x15ba9 -> 0x15c0d */
#define RIO_CB_IO_FORMATS_CHANGED    89002u /* 0x15baa */
#define RIO_CB_MUTED_SPEECH_EVENT    89003u /* 0x15bab */
#define RIO_CB_SESSION_DEACTIVATED   89004u /* 0x15bac */

/* AudioFormat / ASBD constants */
#define RIO_FORMAT_LINEAR_PCM        0x6c70636du /* 'lpcm' */
#define RIO_LPCM_FLAG_IS_FLOAT       (1u << 0)
#define RIO_LPCM_FLAG_IS_BIG_ENDIAN  (1u << 1)
#define RIO_LPCM_FLAG_IS_SIGNED_INT  (1u << 2)
#define RIO_LPCM_FLAG_IS_PACKED      (1u << 3)
#define RIO_LPCM_FLAG_NON_INTERLEAVED (1u << 5)

/* AudioTimeStamp flags */
#define RIO_TS_SAMPLE_TIME_VALID     (1u << 0)
#define RIO_TS_HOST_TIME_VALID       (1u << 1)
#define RIO_TS_RATE_SCALAR_VALID     (1u << 2)

/* SharedAudioBuffer max frames fixed by 23G90 ChangeHardwareFormats (0x1000) */
#define RIO_SHM_MAX_FRAMES           4096u
#define RIO_DEFAULT_MAX_SLICE_FRAMES 1024u
#define RIO_DEFAULT_BURST_FRAMES     512u
#define RIO_MAX_BURST_FRAMES         1024u

/* Standard Apple OSStatus error codes returned to AURemoteIO */
#define RIO_OSSTATUS_OK              0
#define RIO_OSSTATUS_PARAM_ERR       (-50)
#define RIO_OSSTATUS_INVALID_PROP    (-10879) /* kAudioUnitErr_InvalidProperty */
#define RIO_OSSTATUS_CANNOT_DO       (-10863) /* kAudioUnitErr_CannotDoInCurrentContext */

/* ------------------------------------------------------------------ */
/* Exact 23G90 wire structs (4-byte packed; 64-bit fields copied with */
/* memcpy to stay alignment-safe under UBSan)                         */
/* ------------------------------------------------------------------ */

typedef struct {
    double   mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
} rio_asbd_t;
_Static_assert(sizeof(rio_asbd_t) == 40, "rio_asbd_t ABI size");

#pragma pack(push, 4)

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    kern_return_t     ret_code;
    uint32_t          server_pid;
} rio_mig_get_pid_rep_t;

typedef struct {
    mach_msg_base_t            base;
    mach_msg_port_descriptor_t event_port;
    NDR_record_t               ndr;
    uint32_t                   opaque_ref;
    uint32_t                   personality;
    uint32_t                   session_id;
} rio_mig_open_req_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    kern_return_t     ret_code;
    uint32_t          client_id;
} rio_mig_open_rep_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    uint32_t          client_id;
} rio_mig_client_req_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    uint32_t          client_id;
    uint32_t          enable_flags;
    uint8_t           out_asbd[40];
    uint8_t           in_asbd[40];
} rio_mig_init_req_t;

typedef struct {
    mach_msg_base_t            base;
    mach_msg_ool_descriptor_t  layout_ool;
    mach_msg_port_descriptor_t out_mem_port;
    mach_msg_port_descriptor_t in_mem_port;
    NDR_record_t               ndr;
    uint8_t                    hw_out_asbd[40];
    uint8_t                    hw_in_asbd[40];
    uint32_t                   layout_ool_size;
    uint32_t                   max_frames_per_slice;
} rio_mig_init_rep_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    kern_return_t     ret_code;
    uint32_t          needs_reinit;
} rio_mig_prestart_rep_t;

typedef struct {
    mach_msg_base_t            base;
    mach_msg_port_descriptor_t io_port;
    NDR_record_t               ndr;
    uint32_t                   client_id;
} rio_mig_start_req_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    kern_return_t     ret_code;
    int32_t           out_status;
} rio_mig_start_rep_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    uint32_t          client_id;
    uint32_t          scope;
    uint32_t          prop_id;
} rio_mig_get_prop_req_t;

typedef struct {
    mach_msg_base_t base;
    uint8_t         data_ool[16]; /* mach_msg_ool_descriptor_t */
    NDR_record_t    ndr;
    uint32_t        client_id;
    uint32_t        scope;
    uint32_t        prop_id;
    uint32_t        data_size;
} rio_mig_set_prop_req_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    uint32_t          opaque_ref;
    uint32_t          in_frames;
    uint32_t          out_frames;
    uint8_t           in_ts[32];  /* int64 sample, uint64 host, double rate, u32 flags, u32 pad */
    uint8_t           out_ts[32]; /* int64 sample, uint64 host, double rate, u32 flags, u32 pad */
} rio_cb_perform_io_req_t;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t      ndr;
    kern_return_t     ret_code;
    uint32_t          out_is_silent;
} rio_cb_perform_io_rep_t;

#pragma pack(pop)

_Static_assert(sizeof(rio_mig_get_pid_rep_t) == 0x28, "88100 reply size");
_Static_assert(sizeof(rio_mig_open_req_t) == 0x3c, "88001 req size");
_Static_assert(sizeof(rio_mig_open_rep_t) == 0x28, "88101 reply size");
_Static_assert(sizeof(rio_mig_client_req_t) == 0x24, "simple client req size");
_Static_assert(sizeof(rio_mig_init_req_t) == 0x78, "88003 req size");
_Static_assert(sizeof(rio_mig_init_rep_t) == 0xa4, "88103 reply size");
_Static_assert(offsetof(rio_mig_init_rep_t, layout_ool) == 0x1c, "88103 layout descriptor offset");
_Static_assert(offsetof(rio_mig_init_rep_t, out_mem_port) == 0x2c, "88103 out_mem_port offset");
_Static_assert(offsetof(rio_mig_init_rep_t, in_mem_port) == 0x38, "88103 in_mem_port offset");
_Static_assert(offsetof(rio_mig_init_rep_t, hw_out_asbd) == 0x4c, "88103 hw_out_asbd offset");
_Static_assert(offsetof(rio_mig_init_rep_t, hw_in_asbd) == 0x74, "88103 hw_in_asbd offset");
_Static_assert(offsetof(rio_mig_init_rep_t, layout_ool_size) == 0x9c, "88103 ool_size offset");
_Static_assert(offsetof(rio_mig_init_rep_t, max_frames_per_slice) == 0xa0, "88103 max_frames offset");
_Static_assert(sizeof(rio_mig_prestart_rep_t) == 0x28, "88105 reply size");
_Static_assert(sizeof(rio_mig_start_req_t) == 0x34, "88008 req size");
_Static_assert(sizeof(rio_mig_start_rep_t) == 0x28, "88108 reply size");
_Static_assert(sizeof(rio_mig_get_prop_req_t) == 0x2c, "88014 req size");
_Static_assert(sizeof(rio_mig_set_prop_req_t) == 0x44, "88015 req size");
_Static_assert(sizeof(rio_cb_perform_io_req_t) == 0x6c, "89000 req size");
_Static_assert(sizeof(rio_cb_perform_io_rep_t) == 0x28, "89100 reply size");

typedef struct {
    uint64_t opens;
    uint64_t closes;
    uint64_t inits;
    uint64_t uninits;
    uint64_t starts;
    uint64_t stops;
    uint64_t callbacks;
    uint64_t frames_pushed;
    uint64_t silence_frames;
    uint64_t bridge_errors;
    uint32_t active_clients;
    uint32_t running_clients;
} audio_remoteio_stats_t;

/* Called from daemons_init(). No-op (returns KERN_SUCCESS) unless
 * IOSWINE_AUDIO_SOCK is set and non-empty (and IOSWINE_AUDIO_REMOTEIO != "0"). */
int  audio_remoteio_init(void);

/* Explicit start/shutdown for host tests and custom fixtures. */
int  audio_remoteio_start(mach_port_name_t service_port, const char *sock_path);
void audio_remoteio_shutdown(void);
void audio_remoteio_get_stats(audio_remoteio_stats_t *out);

/* Pure helper exposed for unit/integration verification: computes the
 * per-plane byte stride and total 16 KiB-aligned shared-memory size matching
 * 23G90 IPCAUSharedMemoryBase::InitClient(asbd, 1, 4096, token). */
uint32_t audio_remoteio_shm_layout(const rio_asbd_t *asbd,
                                   uint32_t *plane_stride_out,
                                   uint32_t *num_planes_out,
                                   size_t *aligned_bytes_out);

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_AUDIO_REMOTEIO_H */
