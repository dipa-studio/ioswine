#pragma once
#include <stdint.h>

/* Public AudioStreamBasicDescription layout, also carried in NewQueue's
 * inline XPC data on the pinned arm64e client. */
typedef struct {
    double mSampleRate;
    uint32_t mFormatID, mFormatFlags;
    uint32_t mBytesPerPacket, mFramesPerPacket, mBytesPerFrame;
    uint32_t mChannelsPerFrame, mBitsPerChannel, mReserved;
} AudioStreamBasicDescription;

_Static_assert(sizeof(AudioStreamBasicDescription) == 40, "arm64 ASBD");

static inline AudioStreamBasicDescription fixture_format(double rate) {
    return (AudioStreamBasicDescription){
        .mSampleRate = rate,
        .mFormatID = 0x6c70636d, /* 'lpcm' */
        .mFormatFlags = 12,      /* signed integer | packed */
        .mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4,
        .mChannelsPerFrame = 2, .mBitsPerChannel = 16
    };
}

/* Private errors selected by the service from the *received* format.
 * Neither is an Apple status or a successful queue creation. */
enum { RECEIPT_48000 = -80480, RECEIPT_44100 = -80441 };
