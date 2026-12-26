/*
 * The microphone behind an I2S port: what the capture side of a board's codec port hears. The two port models share
 * it (hw/arm/s5l8930_i2s.c, hw/arm/ipod_touch_i2s.c).
 *
 * It is the host's input (an audio backend's input voice: the Mac's microphone under coreaudio, where the host allows
 * it), and that is open from the guest's start of a recording to its stop, never between. The host hands its sound
 * over in blocks (CoreAudio's 512 frames, on a 10 ms timer) and the guest takes it a frame at a time, so a recording
 * starts, and starts again after the host fell behind, once I2S_MIC_LEAD is queued: without a lead every block
 * boundary was a click.
 *
 * "mic-file" puts sound a headless run can choose in the host's place, a 16-bit PCM WAV file: the guest hears it
 * once, from the moment the property is set (at any time: qom-set /machine mic-file) or, if the guest isn't recording
 * then, from when it starts; then silence. "" goes back to the host's input. A guest can record on and on (iOS 5's
 * Siri keeps the port running between questions), so its start alone is no cue.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/bswap.h"
#include "hw/arm/i2s_mic.h"
#include "hw/core/qdev.h"

#define I2S_MIC_LEAD(rate) ((rate) / 25 * 4)    /* 40 ms */

static void i2s_mic_in_cb(void *opaque, int avail)
{
    I2SMic *m = opaque;

    while (avail > 0 && m->level < I2S_MIC_RING) {
        uint32_t head = (m->tail + m->level) % I2S_MIC_RING;
        size_t got = audio_be_read(m->audio_be, m->voice, m->ring + head,
                                   MIN(MIN((uint32_t)avail, I2S_MIC_RING - m->level), I2S_MIC_RING - head));

        if (!got) {
            break;
        }
        m->level += got;
        avail -= got;
    }
}

/* Follows what the port hears and whether the guest is recording. */
static void i2s_mic_update(I2SMic *m)
{
    bool open = m->running && m->audio_be && !m->file;

    if (open && m->voice_rate != m->rate) {
        struct audsettings as = {
            .freq = m->rate, .nchannels = 2, .fmt = AUDIO_FORMAT_S16, .big_endian = false,
        };

        m->voice = audio_be_open_in(m->audio_be, m->voice, "i2s-mic", m, i2s_mic_in_cb, &as);
        m->voice_rate = m->rate;
    }
    if (m->voice) {
        audio_be_set_active_in(m->audio_be, m->voice, open);
    }
    if (!open) {
        if (!m->voice) {
            m->voice_rate = 0;      /* the host had none to give: ask again at the next recording */
        }
        m->tail = m->level = 0;
        m->primed = false;
    }
}

void i2s_mic_run(I2SMic *m, unsigned rate, bool run)
{
    m->rate = rate;
    m->running = run;
    i2s_mic_update(m);
}

void i2s_mic_frame(I2SMic *m, uint8_t stereo[4])
{
    memset(stereo, 0, 4);
    if (!m->running) {
        return;
    }
    if (m->file) {
        uint64_t at = m->frame++ * m->file_rate / m->rate;

        if (at < m->frames) {
            const uint8_t *frame = m->pcm + at * 2 * m->channels;

            memcpy(stereo, frame, 2);
            memcpy(stereo + 2, frame + (m->channels > 1 ? 2 : 0), 2);
        }
    } else if (m->level >= (m->primed ? 4 : I2S_MIC_LEAD(m->rate))) {
        m->primed = true;
        memcpy(stereo, m->ring + m->tail, 4);
        m->tail = (m->tail + 4) % I2S_MIC_RING;
        m->level -= 4;
    } else {
        m->primed = false;
    }
}

/* Takes the file at path ("": none). A file that isn't one leaves what the guest hears alone. */
static bool i2s_mic_load(I2SMic *m, const char *path, Error **errp)
{
    g_autofree char *wav = NULL;
    gsize size;
    g_autoptr(GError) err = NULL;
    const uint8_t *b;
    unsigned channels = 0;
    uint32_t rate = 0;

    if (!*path) {
        g_clear_pointer(&m->file, g_free);
        g_clear_pointer(&m->wav, g_free);
        return true;
    }
    if (!g_file_get_contents(path, &wav, &size, &err)) {
        error_setg(errp, "mic-file: %s", err->message);
        return false;
    }
    b = (const uint8_t *)wav;
    if (size >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WAVE", 4)) {
        for (gsize at = 12; size - at >= 8;) {
            const uint8_t *chunk = b + at;
            gsize len = MIN(ldl_le_p(chunk + 4), size - at - 8);

            if (!memcmp(chunk, "fmt ", 4) && len >= 16 && lduw_le_p(chunk + 22) == 16) {
                channels = lduw_le_p(chunk + 10);
                rate = ldl_le_p(chunk + 12);
            } else if (!memcmp(chunk, "data", 4) && channels && rate) {
                g_free(m->wav);
                m->wav = g_steal_pointer(&wav);
                m->pcm = chunk + 8;
                m->channels = channels;
                m->file_rate = rate;
                m->frames = len / (2 * channels);
                m->frame = 0;
                g_free(m->file);
                m->file = g_strdup(path);
                return true;
            }
            at += MIN(8 + len + (len & 1), size - at);
        }
    }
    error_setg(errp, "mic-file: %s is not a 16-bit PCM WAV file", path);
    return false;
}

static void i2s_mic_get_file(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    I2SMic *m = opaque;
    char *path = m->file ? m->file : (char *)"";

    visit_type_str(v, name, &path, errp);
}

static void i2s_mic_set_file(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    I2SMic *m = opaque;
    g_autofree char *path = NULL;

    if (visit_type_str(v, name, &path, errp) && i2s_mic_load(m, path, errp)) {
        i2s_mic_update(m);
    }
}

void i2s_mic_init(Object *port, I2SMic *m)
{
    object_property_add(port, "mic-file", "string", i2s_mic_get_file, i2s_mic_set_file, NULL, m);
}

void i2s_mic_realize(Object *port, I2SMic *m, AudioBackend *be)
{
    m->audio_be = be;
    object_property_add_alias(qdev_get_machine(), "mic-file", port, "mic-file");
}
