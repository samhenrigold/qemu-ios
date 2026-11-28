/* Exercise production Core Audio output initialization and device switching:
 * fixed-format 16 kHz MFi hearing aids that reject stream-format writes,
 * single-channel devices that reject stream-format writes, and recovery on a
 * later default-device switch after an incompatible boot-time output device.
 * SLICE audio/coreaudio.m fn coreaudio_get_out_streamformat coreaudio_set_out_streamformat coreaudio_streamformat_compatible init_out_device fini_out_device update_out_device_playback_state handle_voice_out_change coreaudio_init_out
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 */
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))

typedef uint32_t UInt32;
typedef int32_t OSStatus;
typedef double Float64;
typedef UInt32 AudioObjectID;
typedef UInt32 AudioDeviceID;
typedef void *AudioDeviceIOProcID;

enum {
    kAudioHardwareNoError = 0,
    kAudioHardwareIllegalOperationError = 0x6e6f7065,
    kAudioHardwareBadObjectError = 0x216f626a,
    kAudioHardwareBadDeviceError = 0x21646576,
    kAudioDeviceUnknown = 0,
    kAudioObjectSystemObject = 1,
    kAudioFormatLinearPCM = 0x6c70636d,
    kLinearPCMFormatFlagIsFloat = 1u << 0,
    kLinearPCMFormatFlagIsBigEndian = 1u << 1,
    kLinearPCMFormatFlagIsNonInterleaved = 1u << 5,
    kAudioDevicePropertyStreamFormat = 0x73666d74,
    kAudioDevicePropertyScopeOutput = 0x6f757470,
    kAudioObjectPropertyElementMain = 0,
    kAudioHardwarePropertyDefaultOutputDevice = 0x644f7574,
    kAudioObjectPropertyScopeGlobal = 0x676c6f62,
    kAudioDevicePropertyNominalSampleRate = 0x6e737274,
};

typedef struct {
    UInt32 mSelector;
    UInt32 mScope;
    UInt32 mElement;
} AudioObjectPropertyAddress;

typedef struct {
    Float64 mSampleRate;
    UInt32 mFormatID;
    UInt32 mFormatFlags;
    UInt32 mBytesPerPacket;
    UInt32 mFramesPerPacket;
    UInt32 mBytesPerFrame;
    UInt32 mChannelsPerFrame;
    UInt32 mBitsPerChannel;
    UInt32 mReserved;
} AudioStreamBasicDescription;

typedef struct {
    Float64 mMinimum;
    Float64 mMaximum;
} AudioValueRange;

typedef OSStatus (*AudioObjectPropertyListenerProc)(
    AudioObjectID, UInt32, const AudioObjectPropertyAddress *, void *);

typedef enum { AUDIO_FORMAT_F32 = 1 } AudioFormat;

struct audsettings {
    int freq;
    int nchannels;
    AudioFormat fmt;
};

struct audio_pcm_info {
    int freq;
    unsigned nchannels;
    unsigned bytes_per_frame;
    AudioFormat af;
};

typedef struct {
    bool has_buffer_count;
    uint32_t buffer_count;
} AudiodevCoreaudioPerDirectionOptions;

typedef struct {
    struct {
        struct {
            AudiodevCoreaudioPerDirectionOptions *out;
        } coreaudio;
    } u;
} Audiodev;

typedef struct {
    Audiodev *dev;
} AudioBackend;

typedef struct {
    AudioBackend *s;
    struct audio_pcm_info info;
    size_t samples;
} HWVoiceOut;

typedef struct coreaudioVoiceOut {
    HWVoiceOut hw;
    pthread_mutex_t buf_mutex;
    AudioDeviceID device_id;
    int frame_size_setting;
    uint32_t buffer_count;
    UInt32 device_frame_size;
    AudioDeviceIOProcID ioprocid;
    bool enabled;
    UInt32 dev_nchannels;
} CoreaudioVoiceOut;

static const AudioObjectPropertyAddress voice_out_addr = {
    kAudioHardwarePropertyDefaultOutputDevice,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain
};
static const AudioObjectPropertyAddress rate_addr = {
    kAudioDevicePropertyNominalSampleRate,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain
};

typedef struct {
    AudioDeviceID id;
    Float64 rate;
    AudioStreamBasicDescription format;
    OSStatus set_format_status;
    bool running;
} FakeDevice;

static FakeDevice fake_dev;
static unsigned set_format_calls;
static unsigned start_calls;
static unsigned stop_calls;
static unsigned create_ioproc_calls;
static unsigned destroy_ioproc_calls;
static unsigned default_listener_added;
static unsigned default_listener_removed;
static unsigned buf_init_calls;

static unsigned audio_format_bits(AudioFormat af)
{
    return af == AUDIO_FORMAT_F32 ? 32 : 16;
}

static void audio_pcm_init_info(struct audio_pcm_info *info,
                                const struct audsettings *as)
{
    info->freq = as->freq;
    info->nchannels = as->nchannels;
    info->af = as->fmt;
    info->bytes_per_frame = as->nchannels * (audio_format_bits(as->fmt) / 8);
}

static void audio_pcm_hw_set_freq_out(HWVoiceOut *hw, int freq)
{
    hw->info.freq = freq;
}

static int audio_buffer_frames(const void *base, const struct audsettings *as,
                               int def_usecs)
{
    return 512;
}

static const void *qapi_AudiodevCoreaudioPerDirectionOptions_base(
    const AudiodevCoreaudioPerDirectionOptions *o)
{
    return o;
}

static void audio_generic_initialize_buffer_out(HWVoiceOut *hw)
{
    buf_init_calls++;
}

static void ca_tap_init(HWVoiceOut *hw) {}
static void bql_lock(void) {}
static void bql_unlock(void) {}
static void error_report(const char *fmt, ...) {}
static void warn_report(const char *fmt, ...) {}
static void info_report(const char *fmt, ...) {}
static void coreaudio_playback_logerr(OSStatus status, const char *fmt, ...) {}
static void coreaudio_logerr(OSStatus status, const char *fmt, ...) {}

static OSStatus coreaudio_get_voice_out(AudioDeviceID *id)
{
    *id = fake_dev.id;
    return kAudioHardwareNoError;
}

static OSStatus coreaudio_get_rate(AudioDeviceID id, Float64 *rate)
{
    if (id != fake_dev.id) {
        return kAudioHardwareBadObjectError;
    }
    *rate = fake_dev.rate;
    return kAudioHardwareNoError;
}

static OSStatus coreaudio_get_out_framesizerange(AudioDeviceID id,
                                                 AudioValueRange *r)
{
    r->mMinimum = 64;
    r->mMaximum = 4096;
    return kAudioHardwareNoError;
}

static OSStatus coreaudio_set_out_framesize(AudioDeviceID id, UInt32 *fs)
{
    return kAudioHardwareNoError;
}

static OSStatus coreaudio_get_out_framesize(AudioDeviceID id, UInt32 *fs)
{
    *fs = 512;
    return kAudioHardwareNoError;
}

static OSStatus coreaudio_get_out_isrunning(AudioDeviceID id, UInt32 *res)
{
    if (id != fake_dev.id) {
        return kAudioHardwareBadObjectError;
    }
    *res = fake_dev.running ? 1 : 0;
    return kAudioHardwareNoError;
}

static OSStatus AudioObjectGetPropertyData(AudioObjectID id,
                                           const AudioObjectPropertyAddress *a,
                                           UInt32 qsz, const void *qdata,
                                           UInt32 *sz, void *out)
{
    if (id != fake_dev.id || a->mSelector != kAudioDevicePropertyStreamFormat) {
        return kAudioHardwareBadObjectError;
    }
    *(AudioStreamBasicDescription *)out = fake_dev.format;
    *sz = sizeof(fake_dev.format);
    return kAudioHardwareNoError;
}

static OSStatus AudioObjectSetPropertyData(AudioObjectID id,
                                           const AudioObjectPropertyAddress *a,
                                           UInt32 qsz, const void *qdata,
                                           UInt32 sz, const void *in)
{
    if (id != fake_dev.id || a->mSelector != kAudioDevicePropertyStreamFormat) {
        return kAudioHardwareBadObjectError;
    }
    set_format_calls++;
    return fake_dev.set_format_status;
}

static OSStatus out_device_ioproc(void) { return 0; }
static OSStatus handle_rate_change(AudioObjectID id, UInt32 n,
                                   const AudioObjectPropertyAddress *a,
                                   void *d)
{
    return 0;
}

static OSStatus AudioDeviceCreateIOProcID(AudioDeviceID id, void *proc,
                                          void *data,
                                          AudioDeviceIOProcID *out)
{
    create_ioproc_calls++;
    *out = (AudioDeviceIOProcID)(uintptr_t)0x1234;
    return kAudioHardwareNoError;
}

static OSStatus AudioDeviceDestroyIOProcID(AudioDeviceID id,
                                           AudioDeviceIOProcID proc)
{
    destroy_ioproc_calls++;
    return kAudioHardwareNoError;
}

static OSStatus AudioDeviceStart(AudioDeviceID id, AudioDeviceIOProcID proc)
{
    start_calls++;
    fake_dev.running = true;
    return kAudioHardwareNoError;
}

static OSStatus AudioDeviceStop(AudioDeviceID id, AudioDeviceIOProcID proc)
{
    stop_calls++;
    fake_dev.running = false;
    return kAudioHardwareNoError;
}

static OSStatus AudioObjectAddPropertyListener(
    AudioObjectID id, const AudioObjectPropertyAddress *a,
    AudioObjectPropertyListenerProc proc, void *data)
{
    if (id == kAudioObjectSystemObject &&
        a->mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
        default_listener_added++;
    }
    return kAudioHardwareNoError;
}

static OSStatus AudioObjectRemovePropertyListener(
    AudioObjectID id, const AudioObjectPropertyAddress *a,
    AudioObjectPropertyListenerProc proc, void *data)
{
    if (id == kAudioObjectSystemObject &&
        a->mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
        default_listener_removed++;
    }
    return kAudioHardwareNoError;
}

#include "slice.h"

static void reset_counters(void)
{
    set_format_calls = 0;
    start_calls = 0;
    stop_calls = 0;
    create_ioproc_calls = 0;
    destroy_ioproc_calls = 0;
    default_listener_added = 0;
    default_listener_removed = 0;
    buf_init_calls = 0;
}

static void setup_voice(CoreaudioVoiceOut *core, AudioBackend *backend,
                        Audiodev *dev,
                        AudiodevCoreaudioPerDirectionOptions *cpdo)
{
    memset(core, 0, sizeof(*core));
    memset(cpdo, 0, sizeof(*cpdo));
    memset(dev, 0, sizeof(*dev));
    dev->u.coreaudio.out = cpdo;
    backend->dev = dev;
    core->hw.s = backend;
}

int main(void)
{
    CoreaudioVoiceOut core;
    AudioBackend backend;
    Audiodev dev;
    AudiodevCoreaudioPerDirectionOptions cpdo;
    struct audsettings as = {
        .freq = 44100, .nchannels = 2, .fmt = AUDIO_FORMAT_F32
    };

    /* 1. 16 kHz stereo float32 MFi hearing aids that reject stream-format set */
    reset_counters();
    setup_voice(&core, &backend, &dev, &cpdo);
    fake_dev = (FakeDevice){
        .id = 42,
        .rate = 16000.0,
        .format = {
            .mSampleRate = 16000.0,
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kLinearPCMFormatFlagIsFloat,
            .mBytesPerPacket = 8,
            .mFramesPerPacket = 1,
            .mBytesPerFrame = 8,
            .mChannelsPerFrame = 2,
            .mBitsPerChannel = 32,
        },
        .set_format_status = kAudioHardwareIllegalOperationError,
    };
    assert(coreaudio_init_out(&core.hw, &as) == 0);
    assert(core.device_id == 42);
    assert(core.hw.info.freq == 16000);
    assert(core.dev_nchannels == 2);
    assert(set_format_calls == 0);
    assert(create_ioproc_calls == 1 && start_calls == 1);
    assert(default_listener_added == 1 && default_listener_removed == 0);
    pthread_mutex_destroy(&core.buf_mutex);

    /* 2. 16 kHz mono float32 device that rejects stream-format set */
    reset_counters();
    setup_voice(&core, &backend, &dev, &cpdo);
    fake_dev = (FakeDevice){
        .id = 43,
        .rate = 16000.0,
        .format = {
            .mSampleRate = 16000.0,
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kLinearPCMFormatFlagIsFloat,
            .mBytesPerPacket = 4,
            .mFramesPerPacket = 1,
            .mBytesPerFrame = 4,
            .mChannelsPerFrame = 1,
            .mBitsPerChannel = 32,
        },
        .set_format_status = kAudioHardwareIllegalOperationError,
    };
    assert(coreaudio_init_out(&core.hw, &as) == 0);
    assert(core.device_id == 43);
    assert(core.hw.info.freq == 16000);
    assert(core.dev_nchannels == 1);
    assert(set_format_calls == 1);
    assert(create_ioproc_calls == 1 && start_calls == 1);
    pthread_mutex_destroy(&core.buf_mutex);

    /* 3. Incompatible boot-time device keeps listener alive and recovers on switch */
    reset_counters();
    setup_voice(&core, &backend, &dev, &cpdo);
    fake_dev = (FakeDevice){
        .id = 44,
        .rate = 16000.0,
        .format = {
            .mSampleRate = 16000.0,
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kLinearPCMFormatFlagIsFloat |
                            kLinearPCMFormatFlagIsNonInterleaved,
            .mBytesPerPacket = 4,
            .mFramesPerPacket = 1,
            .mBytesPerFrame = 4,
            .mChannelsPerFrame = 2,
            .mBitsPerChannel = 32,
        },
        .set_format_status = kAudioHardwareIllegalOperationError,
    };
    assert(coreaudio_init_out(&core.hw, &as) == 0);
    assert(core.device_id == kAudioDeviceUnknown);
    assert(core.hw.samples > 0 && buf_init_calls == 1);
    assert(default_listener_added == 1 && default_listener_removed == 0);
    assert(create_ioproc_calls == 0 && start_calls == 0);

    /* Switch default output to built-in speakers (48 kHz stereo float32) */
    fake_dev = (FakeDevice){
        .id = 50,
        .rate = 48000.0,
        .format = {
            .mSampleRate = 48000.0,
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kLinearPCMFormatFlagIsFloat,
            .mBytesPerPacket = 8,
            .mFramesPerPacket = 1,
            .mBytesPerFrame = 8,
            .mChannelsPerFrame = 2,
            .mBitsPerChannel = 32,
        },
        .set_format_status = kAudioHardwareNoError,
    };
    assert(handle_voice_out_change(kAudioObjectSystemObject, 1,
                                   &voice_out_addr, &core) == 0);
    assert(core.device_id == 50);
    assert(core.hw.info.freq == 48000);
    assert(core.dev_nchannels == 2);
    assert(create_ioproc_calls == 1 && start_calls == 1);
    pthread_mutex_destroy(&core.buf_mutex);

    puts("PASS: CoreAudio fixed-format 16 kHz output and boot-time device recovery");
}
