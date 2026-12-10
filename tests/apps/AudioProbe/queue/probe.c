#include "fixture.h"
#include <stddef.h>

typedef struct OpaqueAudioQueue *AudioQueueRef;
typedef struct AudioQueueBuffer *AudioQueueBufferRef;
typedef void (*OutputCallback)(void *, AudioQueueRef, AudioQueueBufferRef);
extern int32_t AudioQueueNewOutput(const AudioStreamBasicDescription *, OutputCallback,
                                   void *, void *, const void *, uint32_t, AudioQueueRef *);
extern int32_t AudioQueueDispose(AudioQueueRef, unsigned char);
extern int printf(const char *, ...);
extern int fflush(void *);

static void output(void *user, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    (void)user;
    (void)queue;
    (void)buffer;
}

static int check_rate(unsigned rate, int32_t expected) {
    AudioStreamBasicDescription format = fixture_format(rate);
    AudioQueueRef queue = NULL;
    int32_t status = AudioQueueNewOutput(&format, output, NULL, NULL, NULL, 0, &queue);
    printf("AQReceipt: AudioQueueNewOutput rate=%u status=%d queue=%s\n",
           rate, status, queue ? "present" : "null");
    fflush(NULL);
    if (status == 0 && queue) (void)AudioQueueDispose(queue, 1);
    return status == expected && queue == NULL;
}

int main(void) {
    if (!check_rate(48000, RECEIPT_48000) || !check_rate(44100, RECEIPT_44100)) return 1;
    printf("AQReceipt: both NewQueue error replies reached the public API\n");
    fflush(NULL);
    return 0;
}
