/* When the Mac's input device is open, without one: only while the guest records and the application allows it and
 * macOS does, whichever comes last; asked for once the first is true and not before; closed as soon as one isn't.
 * And the backend has an input voice whose buffer something fills: without run_buffer_in the first recording aborted.
 *
 * SLICE audio/coreaudio.m fn coreaudio_in_update coreaudio_set_microphone coreaudio_enable_in coreaudio_fini_in
 * SLICE:init audio/coreaudio.m fn audio_coreaudio_class_init
 * CFLAGS -Wall -Werror -Wno-unused-variable -Wno-unused-function
 */
#include <assert.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#define qatomic_read(p) (*(p))
#define qatomic_set(p, v) (*(p) = (v))
#define error_report(...) (reported++)
#define g_free free
typedef struct Queue *AudioQueueRef;
typedef struct Buffer *AudioQueueBufferRef;
typedef int OSStatus;
typedef struct {
    double mSampleRate;
    int mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket, mBytesPerFrame, mChannelsPerFrame, mBitsPerChannel;
} AudioStreamBasicDescription;
enum { kAudioFormatLinearPCM, kAudioFormatFlagIsSignedInteger = 4, kAudioFormatFlagIsPacked = 8 };
typedef struct {
    struct { int freq, nchannels, bytes_per_frame; } info;
} HWVoiceIn;
typedef struct {
    HWVoiceIn hw;
    AudioQueueRef queue;
    pthread_mutex_t mutex;
    uint8_t *ring;
    size_t capacity, head, tail, level;
    bool enabled;
} CoreaudioVoiceIn;
static CoreaudioVoiceIn *coreaudio_in;
static bool coreaudio_microphone;
static int open_devices, running, asked, reported;
static bool permitted, broken;
static dispatch_queue_t work;
static dispatch_queue_t coreaudio_in_work(void) { return work; }
static bool coreaudio_in_permitted(void) { asked++; return permitted; }
static void coreaudio_capture(void) {}
static OSStatus AudioQueueNewInput(AudioStreamBasicDescription *f, void (*cb)(void), void *o, void *l, void *m,
                                   int flags, AudioQueueRef *queue)
{
    assert(f->mSampleRate == 44100 && f->mChannelsPerFrame == 1 && f->mBytesPerFrame == 2);
    open_devices++;
    *queue = (AudioQueueRef)&open_devices;
    return 0;
}
static OSStatus AudioQueueAllocateBuffer(AudioQueueRef q, int size, AudioQueueBufferRef *b) { return 0; }
static OSStatus AudioQueueEnqueueBuffer(AudioQueueRef q, AudioQueueBufferRef b, int n, void *d) { return 0; }
static OSStatus AudioQueueStart(AudioQueueRef q, void *at) { running += !broken; return broken ? -50 : 0; }
static OSStatus AudioQueueDispose(AudioQueueRef q, bool now) { assert(now); open_devices--; running = 0; return 0; }
#include "slice.h"

typedef struct {
    int max_voices_out, max_voices_in, voice_size_out, voice_size_in;
    void *init_in, *fini_in, *read, *run_buffer_in, *enable_in, *init_out, *fini_out, *write, *buffer_get_free;
    void *get_buffer_out, *put_buffer_out, *enable_out;
} AudioMixengBackendClass;
typedef AudioMixengBackendClass ObjectClass;
typedef int CoreaudioVoiceOut;
#define AUDIO_MIXENG_BACKEND_CLASS(k) (k)
#define object_class_property_add_bool(...) ((void)0)
static char coreaudio_init_in[1], coreaudio_read[1], audio_generic_run_buffer_in[1], coreaudio_init_out[1];
static char coreaudio_fini_out[1], coreaudio_write[1], coreaudio_buffer_get_free[1], coreaudio_get_buffer_out[1];
static char coreaudio_put_buffer_out[1], coreaudio_enable_out[1];
#include "init.h"

static bool is_open(void)
{
    dispatch_sync(work, ^{});
    assert(running == open_devices);
    return open_devices;
}

int main(void)
{
    CoreaudioVoiceIn core = {.hw.info = {44100, 1, 2}, .mutex = PTHREAD_MUTEX_INITIALIZER};

    AudioMixengBackendClass k = {0};
    audio_coreaudio_class_init(&k, NULL);
    assert(k.max_voices_in == 1 && k.read && k.run_buffer_in);

    work = dispatch_queue_create("test", DISPATCH_QUEUE_SERIAL);
    coreaudio_set_microphone(true);                 /* before there is a voice */
    coreaudio_set_microphone(false);
    assert(!is_open());
    coreaudio_in = &core;
    coreaudio_enable_in(&core.hw, true);
    assert(!is_open() && !asked);                   /* not allowed: macOS isn't even asked */
    coreaudio_set_microphone(true);
    assert(!is_open() && asked == 1);               /* the user hasn't answered */
    permitted = true;
    dispatch_async(work, ^{ coreaudio_in_update(); });      /* the answer */
    assert(is_open());
    coreaudio_set_microphone(true);
    assert(is_open() && open_devices == 1);
    coreaudio_enable_in(&core.hw, false);           /* the guest stops */
    assert(!is_open());
    asked = 0;
    coreaudio_set_microphone(false);
    coreaudio_set_microphone(true);
    assert(!is_open() && !asked);                   /* allowed, but nobody records */
    coreaudio_enable_in(&core.hw, true);
    assert(is_open());
    coreaudio_set_microphone(false);                /* the user turns it off mid-recording */
    assert(!is_open());
    broken = true;                                  /* no input device */
    coreaudio_set_microphone(true);
    assert(!is_open() && reported == 1);
    broken = false;
    coreaudio_enable_in(&core.hw, true);
    assert(is_open());
    coreaudio_fini_in(&core.hw);
    assert(!open_devices && !coreaudio_in);
    return 0;
}
