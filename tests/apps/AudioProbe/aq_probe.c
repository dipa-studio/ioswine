/*
 * AudioQueueProbe - Non-intercepting probe of Apple's real 23G90 AudioToolbox
 * AudioQueueNewOutput -> AudioQueueStart public C API path.
 *
 * Strictly honest: does NOT intercept or fake AudioQueue* success.
 *   - Before com.apple.audio.AudioQueueServer is wired in lsk/launchd,
 *     AudioQueueNewOutput is expected to fail with a non-zero OSStatus while
 *     generating a real IOSWINE_IPC_TRACE=1 lookup for com.apple.audio.AudioQueueServer.
 *   - Default mode exits non-zero if AudioQueueNewOutput fails or callbacks do not run.
 *   - Pass --expect-unwired to capture the pre-wiring baseline cleanly (exits 0 only
 *     when AudioQueueNewOutput returns a real non-zero OSStatus without crashing).
 *
 * Struct layouts verified against pinned 23G90 AudioToolbox
 * (AQClientBuffer::checkCopyFromClientToShared @ 0x1bc34d03c).
 */
#include <stdint.h>
#include <stddef.h>

extern int printf(const char *, ...);
extern int fflush(void *);
extern int strcmp(const char *, const char *);
extern int usleep(unsigned int);

typedef int32_t OSStatus;
typedef void *AudioQueueRef;
typedef void *CFRunLoopRef;
typedef void *CFStringRef;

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
    const uint32_t mAudioDataBytesCapacity;
    void          *mAudioData;
    uint32_t       mAudioDataByteSize;
    void          *mUserData;
    const uint32_t mPacketDescriptionCapacity;
    void          *mPacketDescriptions;
    uint32_t       mPacketDescriptionCount;
} AudioQueueBuffer;

typedef AudioQueueBuffer *AudioQueueBufferRef;

_Static_assert(sizeof(AudioStreamBasicDescription) == 40, "ASBD arm64 ABI");
_Static_assert(offsetof(AudioQueueBuffer, mAudioData) == 8, "AQB mAudioData offset");
_Static_assert(offsetof(AudioQueueBuffer, mAudioDataByteSize) == 16, "AQB mAudioDataByteSize offset");
_Static_assert(offsetof(AudioQueueBuffer, mPacketDescriptionCapacity) == 32, "AQB pkt cap offset");
_Static_assert(offsetof(AudioQueueBuffer, mPacketDescriptions) == 40, "AQB pkts offset");
_Static_assert(offsetof(AudioQueueBuffer, mPacketDescriptionCount) == 48, "AQB pkt count offset");

typedef void (*AudioQueueOutputCallback)(void *inUserData,
                                         AudioQueueRef inAQ,
                                         AudioQueueBufferRef inBuffer);

extern OSStatus AudioQueueNewOutput(const AudioStreamBasicDescription *inFormat,
                                    AudioQueueOutputCallback inCallbackProc,
                                    void *inUserData,
                                    CFRunLoopRef inCallbackRunLoop,
                                    CFStringRef inCallbackRunLoopMode,
                                    uint32_t inFlags,
                                    AudioQueueRef *outAQ);
extern OSStatus AudioQueueAllocateBuffer(AudioQueueRef inAQ,
                                         uint32_t inBufferByteSize,
                                         AudioQueueBufferRef *outBuffer);
extern OSStatus AudioQueueEnqueueBuffer(AudioQueueRef inAQ,
                                        AudioQueueBufferRef inBuffer,
                                        uint32_t inNumPacketDescs,
                                        const void *inPacketDescs);
extern OSStatus AudioQueueStart(AudioQueueRef inAQ, const void *inStartTime);
extern OSStatus AudioQueueStop(AudioQueueRef inAQ, uint8_t inImmediate);
extern OSStatus AudioQueueDispose(AudioQueueRef inAQ, uint8_t inImmediate);

#define kAudioFormatLinearPCM             0x6c70636du /* 'lpcm' */
#define kLinearPCMFormatFlagIsSignedInt   (1u << 2)
#define kLinearPCMFormatFlagIsPacked      (1u << 3)

typedef struct {
    volatile uint32_t callbacks;
    uint32_t          total_frames;
    uint32_t          written_frames;
} aq_state_t;

static double aq_sin(double x) {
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

static void fill_s16_stereo(AudioQueueBufferRef buf, uint32_t frames, uint32_t start_frame) {
    const double two_pi = 6.28318530717958647692;
    int16_t *dst = (int16_t *)buf->mAudioData;
    for (uint32_t i = 0; i < frames; i++) {
        double phase = two_pi * 440.0 * (double)(start_frame + i) / 48000.0;
        int16_t v = (int16_t)(0.25 * 32767.0 * aq_sin(phase));
        dst[i * 2u + 0u] = v;
        dst[i * 2u + 1u] = v;
    }
    buf->mAudioDataByteSize = frames * 4u;
}

static void aq_output_cb(void *user, AudioQueueRef aq, AudioQueueBufferRef buf) {
    aq_state_t *st = (aq_state_t *)user;
    (void)aq;
    (void)buf;
    if (st) {
        __atomic_add_fetch(&st->callbacks, 1u, __ATOMIC_RELAXED);
    }
}

int main(int argc, char **argv) {
    int expect_unwired = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--expect-unwired") == 0) {
            expect_unwired = 1;
        } else {
            printf("AudioQueueProbe: unknown arg %s\n", argv[i]);
            return 2;
        }
    }

    AudioStreamBasicDescription asbd = {
        .mSampleRate = 48000.0,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kLinearPCMFormatFlagIsSignedInt | kLinearPCMFormatFlagIsPacked,
        .mBytesPerPacket = 4u,
        .mFramesPerPacket = 1u,
        .mBytesPerFrame = 4u,
        .mChannelsPerFrame = 2u,
        .mBitsPerChannel = 16u,
        .mReserved = 0u,
    };

    aq_state_t st = { .callbacks = 0u, .total_frames = 7680u, .written_frames = 0u };
    AudioQueueRef queue = NULL;
    OSStatus err = AudioQueueNewOutput(&asbd, aq_output_cb, &st, NULL, NULL, 0u, &queue);
    printf("AudioQueueProbe: AudioQueueNewOutput status=%d queue=%p\n", (int)err, queue);

    if (err != 0 || !queue) {
        if (expect_unwired) {
            printf("AudioQueueProbe: PASS expect_unwired (status=%d; com.apple.audio.AudioQueueServer not wired)\n",
                   (int)err);
            fflush(NULL);
            return 0;
        }
        printf("AudioQueueProbe: BLOCKED status=%d (requires com.apple.audio.AudioQueueServer)\n",
               (int)err);
        fflush(NULL);
        return 1;
    }

    if (expect_unwired) {
        printf("AudioQueueProbe: unexpected success in --expect-unwired mode\n");
        (void)AudioQueueDispose(queue, 1u);
        return 1;
    }

    /* Two 80 ms buffers = 160 ms total (7,680 frames @ 48 kHz stereo S16LE). */
    const uint32_t chunk_frames = 3840u;
    const uint32_t chunk_bytes = chunk_frames * 4u;
    AudioQueueBufferRef bufs[2] = { NULL, NULL };
    for (int i = 0; i < 2; i++) {
        err = AudioQueueAllocateBuffer(queue, chunk_bytes, &bufs[i]);
        if (err != 0 || !bufs[i] || !bufs[i]->mAudioData) {
            printf("AudioQueueProbe: FAIL AudioQueueAllocateBuffer[%d] status=%d\n", i, (int)err);
            (void)AudioQueueDispose(queue, 1u);
            return 1;
        }
        fill_s16_stereo(bufs[i], chunk_frames, (uint32_t)i * chunk_frames);
        err = AudioQueueEnqueueBuffer(queue, bufs[i], 0u, NULL);
        if (err != 0) {
            printf("AudioQueueProbe: FAIL AudioQueueEnqueueBuffer[%d] status=%d\n", i, (int)err);
            (void)AudioQueueDispose(queue, 1u);
            return 1;
        }
    }

    err = AudioQueueStart(queue, NULL);
    printf("AudioQueueProbe: AudioQueueStart status=%d\n", (int)err);
    if (err != 0) {
        (void)AudioQueueDispose(queue, 1u);
        return 1;
    }

    /* Wait up to 600 ms for both 80 ms buffers to complete callbacks. */
    for (int i = 0; i < 60; i++) {
        if (__atomic_load_n(&st.callbacks, __ATOMIC_RELAXED) >= 2u) break;
        usleep(10000u);
    }
    uint32_t cbs = __atomic_load_n(&st.callbacks, __ATOMIC_RELAXED);
    (void)AudioQueueStop(queue, 0u);
    (void)AudioQueueDispose(queue, 1u);

    if (cbs < 2u) {
        printf("AudioQueueProbe: FAIL callbacks=%u want>=2\n", cbs);
        return 1;
    }
    printf("AudioQueueProbe: PASS callbacks=%u frames=7680\n", cbs);
    return 0;
}
