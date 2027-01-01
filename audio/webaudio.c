/*
 * Audio output of a browser build: the page's AudioWorklet reads what the guest plays from a ring in shared memory
 * (docs/spikes/wasm/audio-worklet.mjs).
 *
 * The writer never waits and never looks at the reader: it overwrites the oldest frames, whether the page plays them,
 * is still waiting for the user gesture a browser wants first, or has fallen behind. The reader decides how far it
 * stays behind the newest frame, so no backlog can build up on this side.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <emscripten.h>
#include "qemu/atomic.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "qemu/audio.h"
#include "qom/object.h"
#include "audio_int.h"

#define TYPE_AUDIO_WEBAUDIO "audio-webaudio"
OBJECT_DECLARE_SIMPLE_TYPE(AudioWebaudio, AUDIO_WEBAUDIO)

struct AudioWebaudio {
    AudioMixengBackend parent_obj;
};

#define WEB_RING_FRAMES 16384       /* a power of two: `written` wraps */

/* The page's view of this is an Int32Array and an Int16Array over the same bytes. */
static struct {
    uint32_t written;               /* frames, ever */
    uint32_t playing;               /* the guest's stream is on */
    int16_t frames[WEB_RING_FRAMES][2];
    uint32_t sounds;                /* writes that were not silence, ever: a guest keeps its stream on after a sound */
} web_ring;

static uint32_t web_quiet;         /* frames of silence since the last sound, up to a second of them */

static size_t web_write(HWVoiceOut *hw, void *buf, size_t len)
{
    const int16_t (*in)[2] = buf;
    uint32_t written = web_ring.written, n = len / sizeof(*in);

    if (!buffer_is_zero(buf, len)) {
        /* The page's audio may be asleep by now. */
        if (web_quiet >= hw->info.freq) {
            MAIN_THREAD_ASYNC_EM_ASM({ Module.onSound?.(); });
        }
        web_quiet = 0;
        qatomic_set(&web_ring.sounds, web_ring.sounds + 1);
    } else {
        web_quiet = MIN(web_quiet + n, hw->info.freq);
    }
    for (uint32_t i = 0; i < n; i++) {
        memcpy(web_ring.frames[(written + i) % WEB_RING_FRAMES], in[i], sizeof(*in));
    }
    qatomic_store_release(&web_ring.written, written + n);
    return len;
}

static int web_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    struct audsettings obtained = { .freq = as->freq, .nchannels = 2, .fmt = AUDIO_FORMAT_S16 };

    audio_pcm_init_info(&hw->info, &obtained);
    hw->samples = 1024;
    MAIN_THREAD_ASYNC_EM_ASM({
        Module.onAudio?.(HEAPU8.buffer, $0, $1, $2);
    }, (double)(uintptr_t)&web_ring, WEB_RING_FRAMES, as->freq);
    return 0;
}

static void web_fini_out(HWVoiceOut *hw)
{
}

static void web_enable_out(HWVoiceOut *hw, bool enable)
{
    qatomic_set(&web_ring.playing, enable);
    web_quiet = hw->info.freq;      /* it may have ended without any */
}

static void audio_webaudio_class_init(ObjectClass *klass, const void *data)
{
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    k->max_voices_out = 1;
    k->voice_size_out = sizeof(HWVoiceOut);
    k->init_out = web_init_out;
    k->fini_out = web_fini_out;
    k->write = web_write;
    k->buffer_get_free = audio_generic_buffer_get_free;
    k->run_buffer_out = audio_generic_run_buffer_out;
    k->enable_out = web_enable_out;
}

static const TypeInfo audio_types[] = {
    {
        .name = TYPE_AUDIO_WEBAUDIO,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioWebaudio),
        .class_init = audio_webaudio_class_init,
    },
};

DEFINE_TYPES(audio_types)
module_obj(TYPE_AUDIO_WEBAUDIO);
