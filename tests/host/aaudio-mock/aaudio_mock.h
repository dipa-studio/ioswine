/*
 * aaudio_mock.h - Control & inspection API of the host AAudio mock.
 *
 * The mock models an output device that consumes frames on CLOCK_MONOTONIC
 * (optionally sped up), keeps every stream's bytes in a real ring buffer of
 * `capacity` frames, records what the "hardware" consumed, counts one xrun
 * per starvation episode (or per burst), and can simulate route changes by
 * disconnecting streams and calling their error callbacks.
 */
#ifndef IOSWINE_AAUDIO_MOCK_H
#define IOSWINE_AAUDIO_MOCK_H

#include <stddef.h>
#include <stdint.h>

#include <aaudio/AAudio.h>

typedef struct {
    int32_t         force_rate;        /* 0 = honour the builder */
    int32_t         force_channels;    /* 0 = honour the builder */
    aaudio_format_t force_format;      /* AAUDIO_FORMAT_UNSPECIFIED = honour */
    int32_t         burst_frames;      /* default 192 */
    int32_t         capacity_frames;   /* 0 = builder request or 16 bursts */
    int32_t         device_id;         /* device for new streams, default 3 */
    int             exclusive_unavailable;
    int             no_error_callback; /* disconnects are silent (no callback) */
    int             xrun_per_burst;    /* shared-mixer style counting */
    double          speed;             /* device clock multiplier, default 1.0 */
} aaudio_mock_config_t;

typedef struct {
    int32_t                   rate;
    int32_t                   channels;
    aaudio_format_t           format;
    aaudio_sharing_mode_t     sharing;
    aaudio_performance_mode_t perf;
    int32_t                   device_id;
    int32_t                   burst;
    int32_t                   capacity;
    int32_t                   buffer_size;
    int32_t                   initial_buffer_size;
    int32_t                   max_buffer_size;
    aaudio_stream_state_t     state;
    int                       closed;
    int                       has_error_callback;
    int64_t                   frames_written;
    int64_t                   frames_read;
    int64_t                   max_pending;
    int64_t                   underflow_frames;
    int32_t                   xruns;
    int                       starts;
    int                       starts_empty;   /* requestStart with nothing buffered */
    int                       pauses;
    int                       flushes;
    int                       stops;
    size_t                    captured_bytes;
} aaudio_mock_stream_info_t;

void   aaudio_mock_config_default(aaudio_mock_config_t *cfg);
/* Forget all streams (none may be open). */
void   aaudio_mock_reset(const aaudio_mock_config_t *cfg);
void   aaudio_mock_set_fail_opens(int count, aaudio_result_t result);
void   aaudio_mock_set_force_rate(int32_t rate);
void   aaudio_mock_set_device(int32_t device_id);
/* Route change: every open stream becomes DISCONNECTED; new opens use
 * `new_device_id`. Error callbacks run synchronously on the caller's thread.
 * Returns the number of streams disconnected. */
int    aaudio_mock_disconnect_all(int32_t new_device_id);
int    aaudio_mock_stream_count(void);    /* streams opened since reset */
int    aaudio_mock_open_count(void);      /* streams currently open */
int    aaudio_mock_open_attempts(void);   /* openStream calls since reset */
int    aaudio_mock_stream_info(int idx, aaudio_mock_stream_info_t *out);
/* Copies up to `cap` bytes the device consumed from stream `idx`. */
size_t aaudio_mock_capture(int idx, uint8_t *out, size_t cap);
/* Index of the most recently opened stream, or -1. */
int    aaudio_mock_last_stream(void);

#endif /* IOSWINE_AAUDIO_MOCK_H */
