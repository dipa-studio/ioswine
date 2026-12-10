/*
 * AudioRemoteIOProbe - Real public Apple AudioToolbox AURemoteIO guest probe.
 *
 * Calls ONLY public Apple AudioToolbox C APIs. Default bring-up:
 *   AudioComponentFindNext('auou'/'rioc'/'appl')
 *   AudioComponentInstanceNew
 *   AudioUnitSetProperty(kAudioUnitProperty_StreamFormat, Input, bus 0)
 *   AudioUnitSetProperty(kAudioUnitProperty_SetRenderCallback, Input, bus 0)
 *   AudioUnitInitialize
 *   AudioOutputUnitStart -> renders bounded 440 Hz stereo sine in callback
 *   AudioOutputUnitStop  -> optional --restart second Start/Stop cycle
 *   AudioUnitUninitialize
 *   AudioComponentInstanceDispose
 * --mpv-order initializes the unit and queries its output channel layout
 * before setting either input-scope property, as in mpv's iOS audio driver.
 *
 * Links ONLY against AudioToolbox.framework and libSystem.B.dylib. Zero
 * private APIs, zero symbol interposition, zero raw svc #0 instructions.
 */
#include <stdint.h>
#include <stddef.h>

extern int printf(const char *, ...);
extern int fflush(void *);
extern int strcmp(const char *, const char *);
extern int usleep(unsigned int);

typedef int32_t OSStatus;
typedef void *AudioComponent;
typedef void *AudioComponentInstance;
typedef AudioComponentInstance AudioUnit;

typedef struct {
    uint32_t componentType;
    uint32_t componentSubType;
    uint32_t componentManufacturer;
    uint32_t componentFlags;
    uint32_t componentFlagsMask;
} AudioComponentDescription;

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
} AudioStreamBasicDescription;

typedef struct {
    uint32_t mNumberChannels;
    uint32_t mDataByteSize;
    void    *mData;
} AudioBuffer;

typedef struct {
    uint32_t    mNumberBuffers;
    AudioBuffer mBuffers[1];
} AudioBufferList;

typedef struct {
    double   mSampleTime;
    uint64_t mHostTime;
    double   mRateScalar;
    uint64_t mWordClockTime;
    uint8_t  mSMPTETime[24];
    uint32_t mFlags;
    uint32_t mReserved;
} AudioTimeStamp;

typedef OSStatus (*AURenderCallback)(void *inRefCon,
                                     uint32_t *ioActionFlags,
                                     const AudioTimeStamp *inTimeStamp,
                                     uint32_t inBusNumber,
                                     uint32_t inNumberFrames,
                                     AudioBufferList *ioData);

typedef struct {
    AURenderCallback inputProc;
    void            *inputProcRefCon;
} AURenderCallbackStruct;

_Static_assert(sizeof(AudioComponentDescription) == 20, "ACD ABI");
_Static_assert(sizeof(AudioStreamBasicDescription) == 40, "ASBD ABI");
_Static_assert(sizeof(AudioBuffer) == 16, "AudioBuffer arm64 ABI");
_Static_assert(offsetof(AudioBufferList, mBuffers) == 8, "ABL mBuffers offset");
_Static_assert(sizeof(AudioTimeStamp) == 64, "AudioTimeStamp ABI");
_Static_assert(sizeof(AURenderCallbackStruct) == 16, "AURenderCallbackStruct ABI");

extern AudioComponent AudioComponentFindNext(AudioComponent inComponent,
                                             const AudioComponentDescription *inDesc);
extern OSStatus AudioComponentInstanceNew(AudioComponent inComponent,
                                          AudioComponentInstance *outInstance);
extern OSStatus AudioComponentInstanceDispose(AudioComponentInstance inInstance);
extern OSStatus AudioUnitSetProperty(AudioUnit inUnit,
                                     uint32_t inID,
                                     uint32_t inScope,
                                     uint32_t inElement,
                                     const void *inData,
                                     uint32_t inDataSize);
extern OSStatus AudioUnitGetPropertyInfo(AudioUnit, uint32_t, uint32_t, uint32_t,
                                         uint32_t *, uint8_t *);
extern OSStatus AudioUnitGetProperty(AudioUnit, uint32_t, uint32_t, uint32_t,
                                     void *, uint32_t *);
extern OSStatus AudioUnitInitialize(AudioUnit inUnit);
extern OSStatus AudioUnitUninitialize(AudioUnit inUnit);
extern OSStatus AudioOutputUnitStart(AudioUnit ci);
extern OSStatus AudioOutputUnitStop(AudioUnit ci);

#define kAudioUnitType_Output               0x61756f75u /* 'auou' */
#define kAudioUnitSubType_RemoteIO          0x72696f63u /* 'rioc' */
#define kAudioUnitManufacturer_Apple        0x6170706cu /* 'appl' */
#define kAudioFormatLinearPCM               0x6c70636du /* 'lpcm' */

#define kAudioFormatFlagIsFloat             (1u << 0)
#define kAudioFormatFlagIsSignedInteger     (1u << 2)
#define kAudioFormatFlagIsPacked            (1u << 3)
#define kAudioFormatFlagIsNonInterleaved    (1u << 5)

#define kAudioUnitScope_Input               1u
#define kAudioUnitScope_Output              2u
#define kAudioUnitProperty_StreamFormat     8u
#define kAudioUnitProperty_AudioChannelLayout 19u
#define kAudioChannelLayoutTag_Stereo       ((101u << 16) | 2u)
#define kAudioUnitProperty_SetRenderCallback 23u
#define kAudioOutputUnitProperty_EnableIO   2003u

#define kAudioUnitRenderAction_OutputIsSilence (1u << 4)

typedef struct {
    uint32_t          rate;
    uint32_t          channels;
    uint32_t          freq_hz;
    uint32_t          is_float;
    uint32_t          non_interleaved;
    uint32_t          target_frames;
    volatile uint32_t rendered_frames;
    volatile uint32_t callbacks;
    volatile uint32_t phase_frame;
} probe_render_ctx_t;

static int parse_u32(const char *s, uint32_t *out) {
    uint64_t v = 0u;
    if (!s || s[0] == '\0') return 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10u + (uint64_t)(s[i] - '0');
        if (v > 0xffffffffu) return 0;
    }
    *out = (uint32_t)v;
    return 1;
}

static double probe_sin(double x) {
    const double pi = 3.14159265358979323846;
    const double two_pi = 6.28318530717958647692;
    const double half_pi = 1.57079632679489661923;
    int64_t k = (int64_t)(x / two_pi);
    x -= (double)k * two_pi;
    if (x < 0.0) x += two_pi;
    if (x > pi) x -= two_pi;
    if (x > half_pi) x = pi - x;
    else if (x < -half_pi) x = -pi - x;
    double x2 = x * x;
    return x * (1.0 - (x2 / 6.0) * (1.0 - (x2 / 20.0) * (1.0 - (x2 / 42.0) * (1.0 - (x2 / 72.0)))));
}

static OSStatus render_callback(void *inRefCon,
                                uint32_t *ioActionFlags,
                                const AudioTimeStamp *inTimeStamp,
                                uint32_t inBusNumber,
                                uint32_t inNumberFrames,
                                AudioBufferList *ioData) {
    probe_render_ctx_t *ctx = (probe_render_ctx_t *)inRefCon;
    (void)inTimeStamp;
    (void)inBusNumber;
    if (!ctx || !ioData || ioData->mNumberBuffers == 0u) return -50;

    uint32_t start_frame = __atomic_load_n(&ctx->phase_frame, __ATOMIC_RELAXED);
    const double two_pi = 6.28318530717958647692;
    uint32_t fade = ctx->rate / 200u; /* 5 ms fade-in */

    if (ctx->non_interleaved) {
        uint32_t nb = ioData->mNumberBuffers;
        for (uint32_t i = 0u; i < inNumberFrames; i++) {
            uint32_t idx = start_frame + i;
            double env = (fade > 0u && idx < fade) ? ((double)idx / (double)fade) : 1.0;
            double phase = two_pi * (double)ctx->freq_hz * (double)idx / (double)ctx->rate;
            double sample = 0.25 * env * probe_sin(phase);
            if (ctx->is_float) {
                float fv = (float)sample;
                for (uint32_t b = 0u; b < nb; b++) {
                    float *dst = (float *)ioData->mBuffers[b].mData;
                    if (dst) dst[i] = fv;
                }
            } else {
                double scaled = sample * 32767.0;
                int16_t sv = (int16_t)(scaled >= 0.0 ? (scaled + 0.5) : (scaled - 0.5));
                for (uint32_t b = 0u; b < nb; b++) {
                    int16_t *dst = (int16_t *)ioData->mBuffers[b].mData;
                    if (dst) dst[i] = sv;
                }
            }
        }
        uint32_t bps = ctx->is_float ? 4u : 2u;
        for (uint32_t b = 0u; b < nb; b++) {
            ioData->mBuffers[b].mDataByteSize = inNumberFrames * bps;
        }
    } else {
        uint32_t ch = ctx->channels;
        if (ctx->is_float) {
            float *dst = (float *)ioData->mBuffers[0].mData;
            for (uint32_t i = 0u; i < inNumberFrames; i++) {
                uint32_t idx = start_frame + i;
                double env = (fade > 0u && idx < fade) ? ((double)idx / (double)fade) : 1.0;
                double phase = two_pi * (double)ctx->freq_hz * (double)idx / (double)ctx->rate;
                float fv = (float)(0.25 * env * probe_sin(phase));
                for (uint32_t c = 0u; c < ch; c++) {
                    if (dst) dst[i * ch + c] = fv;
                }
            }
            ioData->mBuffers[0].mDataByteSize = inNumberFrames * ch * 4u;
        } else {
            int16_t *dst = (int16_t *)ioData->mBuffers[0].mData;
            for (uint32_t i = 0u; i < inNumberFrames; i++) {
                uint32_t idx = start_frame + i;
                double env = (fade > 0u && idx < fade) ? ((double)idx / (double)fade) : 1.0;
                double phase = two_pi * (double)ctx->freq_hz * (double)idx / (double)ctx->rate;
                double scaled = 0.25 * env * probe_sin(phase) * 32767.0;
                int16_t sv = (int16_t)(scaled >= 0.0 ? (scaled + 0.5) : (scaled - 0.5));
                for (uint32_t c = 0u; c < ch; c++) {
                    if (dst) dst[i * ch + c] = sv;
                }
            }
            ioData->mBuffers[0].mDataByteSize = inNumberFrames * ch * 2u;
        }
    }

    if (ioActionFlags) *ioActionFlags &= ~kAudioUnitRenderAction_OutputIsSilence;
    __atomic_store_n(&ctx->phase_frame, start_frame + inNumberFrames, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ctx->rendered_frames, inNumberFrames, __ATOMIC_RELEASE);
    __atomic_add_fetch(&ctx->callbacks, 1u, __ATOMIC_RELEASE);
    return 0;
}

static OSStatus initialize_unit(AudioUnit unit) {
    OSStatus err = AudioUnitInitialize(unit);
    printf("AudioRemoteIOProbe: AudioUnitInitialize status=%d\n", (int)err);
    fflush(NULL);
    return err;
}

static int check_output_layout(AudioUnit unit) {
    /* AudioChannelLayout header: tag, bitmap, description count. Reserve
     * 20 bytes per AudioChannelDescription for up to eight output channels. */
    uint32_t layout[3 + 8 * 5] = {0, UINT32_MAX, UINT32_MAX};
    uint32_t size = 0;
    OSStatus err = AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_AudioChannelLayout,
                                            kAudioUnitScope_Output, 0, &size, NULL);
    printf("AudioRemoteIOProbe: GetPropertyInfo(AudioChannelLayout Output 0) status=%d size=%u\n",
           (int)err, size);
    fflush(NULL);
    if (err || size < 12 || size > sizeof(layout)) return 0;
    uint32_t capacity = size;
    err = AudioUnitGetProperty(unit, kAudioUnitProperty_AudioChannelLayout,
                               kAudioUnitScope_Output, 0, layout, &size);
    printf("AudioRemoteIOProbe: GetProperty(AudioChannelLayout Output 0) status=%d size=%u "
           "tag=0x%x bitmap=0x%x descriptions=%u\n", (int)err, size, layout[0], layout[1], layout[2]);
    fflush(NULL);
    return !err && size >= 12 && size <= capacity &&
           layout[0] == kAudioChannelLayoutTag_Stereo && layout[1] == 0 && layout[2] == 0;
}

static int run_burst(AudioUnit unit, probe_render_ctx_t *ctx, const char *label) {
    __atomic_store_n(&ctx->rendered_frames, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->callbacks, 0u, __ATOMIC_RELEASE);

    OSStatus err = AudioOutputUnitStart(unit);
    printf("AudioRemoteIOProbe: [%s] AudioOutputUnitStart status=%d\n", label, (int)err);
    fflush(NULL);
    if (err != 0) return (int)err;

    /* Wait up to 3 seconds for target_frames to render via real AURemoteIO::IOThread. */
    for (int i = 0; i < 300; i++) {
        if (__atomic_load_n(&ctx->rendered_frames, __ATOMIC_ACQUIRE) >= ctx->target_frames) {
            break;
        }
        usleep(10000u);
    }

    uint32_t frames = __atomic_load_n(&ctx->rendered_frames, __ATOMIC_ACQUIRE);
    uint32_t cbs = __atomic_load_n(&ctx->callbacks, __ATOMIC_ACQUIRE);

    err = AudioOutputUnitStop(unit);
    printf("AudioRemoteIOProbe: [%s] AudioOutputUnitStop status=%d callbacks=%u frames=%u\n",
           label, (int)err, cbs, frames);
    fflush(NULL);
    if (err != 0) return (int)err;
    if (cbs == 0u || frames < ctx->target_frames) return -1;
    return 0;
}

int main(int argc, char **argv) {
    uint32_t rate = 48000u;
    uint32_t duration_ms = 160u;
    uint32_t freq_hz = 440u;
    uint32_t is_float = 1u;
    uint32_t non_interleaved = 0u;
    int do_restart = 0;
    int expect_fail = 0;
    int mpv_order = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "f32") == 0) is_float = 1u;
            else if (strcmp(argv[i], "s16") == 0) is_float = 0u;
            else {
                printf("AudioRemoteIOProbe: unsupported --format %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--non-interleaved") == 0) {
            non_interleaved = 1u;
        } else if (strcmp(argv[i], "--interleaved") == 0) {
            non_interleaved = 0u;
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            i++;
            if (!parse_u32(argv[i], &rate) || rate < 8000u || rate > 192000u) {
                printf("AudioRemoteIOProbe: invalid --rate %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--ms") == 0 && i + 1 < argc) {
            i++;
            if (!parse_u32(argv[i], &duration_ms) || duration_ms < 20u || duration_ms > 2000u) {
                printf("AudioRemoteIOProbe: invalid --ms %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--freq") == 0 && i + 1 < argc) {
            i++;
            if (!parse_u32(argv[i], &freq_hz) || freq_hz < 50u || freq_hz > 8000u) {
                printf("AudioRemoteIOProbe: invalid --freq %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--restart") == 0) {
            do_restart = 1;
        } else if (strcmp(argv[i], "--mpv-order") == 0) {
            mpv_order = 1;
        } else if (strcmp(argv[i], "--expect-fail") == 0) {
            expect_fail = 1;
        } else {
            printf("AudioRemoteIOProbe: unknown arg %s\n", argv[i]);
            return 2;
        }
    }

    AudioComponentDescription desc = {
        .componentType = kAudioUnitType_Output,
        .componentSubType = kAudioUnitSubType_RemoteIO,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
        .componentFlags = 0u,
        .componentFlagsMask = 0u,
    };

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    printf("AudioRemoteIOProbe: AudioComponentFindNext comp=%p\n", comp);
    fflush(NULL);
    if (!comp) {
        printf("AudioRemoteIOProbe: FAIL RemoteIO component not found\n");
        return 1;
    }

    AudioUnit unit = NULL;
    OSStatus err = AudioComponentInstanceNew(comp, &unit);
    printf("AudioRemoteIOProbe: AudioComponentInstanceNew status=%d unit=%p\n", (int)err, unit);
    fflush(NULL);
    if (err != 0 || !unit) {
        if (expect_fail) {
            printf("AudioRemoteIOProbe: PASS expect_fail at New status=%d\n", (int)err);
            return 0;
        }
        printf("AudioRemoteIOProbe: FAIL AudioComponentInstanceNew status=%d\n", (int)err);
        return 1;
    }

    if (mpv_order) {
        if (initialize_unit(unit) != 0) {
            (void)AudioComponentInstanceDispose(unit);
            return 1;
        }
        if (!check_output_layout(unit)) {
            (void)AudioUnitUninitialize(unit);
            (void)AudioComponentInstanceDispose(unit);
            return 1;
        }
    } else {
        uint32_t enable_out = 1u;
        (void)AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO,
                                   kAudioUnitScope_Output, 0u,
                                   &enable_out, (uint32_t)sizeof(enable_out));
    }

    uint32_t bps = is_float ? 4u : 2u;
    uint32_t ch = 2u;
    uint32_t bpf = non_interleaved ? bps : (bps * ch);
    uint32_t flags = (is_float ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger) |
                     kAudioFormatFlagIsPacked |
                     (non_interleaved ? kAudioFormatFlagIsNonInterleaved : 0u);

    AudioStreamBasicDescription asbd = {
        .mSampleRate = (double)rate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = flags,
        .mBytesPerPacket = bpf,
        .mFramesPerPacket = 1u,
        .mBytesPerFrame = bpf,
        .mChannelsPerFrame = ch,
        .mBitsPerChannel = bps * 8u,
        .mReserved = 0u,
    };

    err = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                               kAudioUnitScope_Input, 0u,
                               &asbd, (uint32_t)sizeof(asbd));
    printf("AudioRemoteIOProbe: SetProperty(StreamFormat rate=%u ch=%u %s %s) status=%d\n",
           rate, ch, is_float ? "f32" : "s16",
           non_interleaved ? "planar" : "interleaved", (int)err);
    fflush(NULL);
    if (err != 0) {
        if (mpv_order) (void)AudioUnitUninitialize(unit);
        (void)AudioComponentInstanceDispose(unit);
        return 1;
    }

    probe_render_ctx_t ctx = {
        .rate = rate,
        .channels = ch,
        .freq_hz = freq_hz,
        .is_float = is_float,
        .non_interleaved = non_interleaved,
        .target_frames = (uint32_t)(((uint64_t)rate * (uint64_t)duration_ms) / 1000u),
        .rendered_frames = 0u,
        .callbacks = 0u,
        .phase_frame = 0u,
    };

    AURenderCallbackStruct cb = {
        .inputProc = render_callback,
        .inputProcRefCon = &ctx,
    };
    err = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                               kAudioUnitScope_Input, 0u,
                               &cb, (uint32_t)sizeof(cb));
    printf("AudioRemoteIOProbe: SetProperty(SetRenderCallback) status=%d\n", (int)err);
    fflush(NULL);
    if (err != 0) {
        if (mpv_order) (void)AudioUnitUninitialize(unit);
        (void)AudioComponentInstanceDispose(unit);
        return 1;
    }

    if (!mpv_order && (err = initialize_unit(unit)) != 0) {
        (void)AudioComponentInstanceDispose(unit);
        if (expect_fail) {
            printf("AudioRemoteIOProbe: PASS expect_fail at Initialize status=%d\n", (int)err);
            return 0;
        }
        return 1;
    }

    int rc = run_burst(unit, &ctx, "burst1");
    if (rc != 0) {
        (void)AudioUnitUninitialize(unit);
        (void)AudioComponentInstanceDispose(unit);
        if (expect_fail) {
            printf("AudioRemoteIOProbe: PASS expect_fail at Start status=%d\n", rc);
            return 0;
        }
        printf("AudioRemoteIOProbe: FAIL burst1 rc=%d\n", rc);
        return 1;
    }

    if (expect_fail) {
        (void)AudioUnitUninitialize(unit);
        (void)AudioComponentInstanceDispose(unit);
        printf("AudioRemoteIOProbe: FAIL unexpected success in --expect-fail mode\n");
        return 1;
    }

    if (do_restart) {
        rc = run_burst(unit, &ctx, "burst2");
        if (rc != 0) {
            (void)AudioUnitUninitialize(unit);
            (void)AudioComponentInstanceDispose(unit);
            printf("AudioRemoteIOProbe: FAIL burst2 rc=%d\n", rc);
            return 1;
        }
    }

    err = AudioUnitUninitialize(unit);
    printf("AudioRemoteIOProbe: AudioUnitUninitialize status=%d\n", (int)err);
    OSStatus derr = AudioComponentInstanceDispose(unit);
    printf("AudioRemoteIOProbe: AudioComponentInstanceDispose status=%d\n", (int)derr);
    fflush(NULL);
    if (err != 0 || derr != 0) return 1;

    printf("AudioRemoteIOProbe: PASS rate=%u fmt=%s layout=%s target_frames=%u restart=%d\n",
           rate, is_float ? "f32" : "s16",
           non_interleaved ? "planar" : "interleaved",
           ctx.target_frames, do_restart);
    fflush(NULL);
    return 0;
}
