#ifndef HW_ARM_I2S_MIC_H
#define HW_ARM_I2S_MIC_H

#include "qom/object.h"
#include "qemu/audio.h"

/* ~370 ms at 44.1 kHz stereo, whole frames. */
#define I2S_MIC_RING (64 * 1024)

/* What an I2S port's capture side hears (hw/arm/i2s_mic.c), stereo S16LE at the port's frame rate. */
typedef struct I2SMic {
    AudioBackend *audio_be;
    SWVoiceIn *voice;
    unsigned voice_rate;            /* what the voice was opened for */
    unsigned rate;                  /* the port's */
    bool running;                   /* the guest is recording */
    bool primed;                    /* the ring has its lead */
    uint8_t ring[I2S_MIC_RING];
    uint32_t tail, level;

    char *file;                     /* "mic-file" */
    char *wav;                      /* its bytes */
    const uint8_t *pcm;
    uint32_t frames, file_rate;
    unsigned channels;
    uint64_t frame;                 /* frames of it handed out */
} I2SMic;

/* Adds the port's "mic-file". */
void i2s_mic_init(Object *port, I2SMic *mic);
/* This port is the one the guest records from: its mic-file is the machine's too. */
void i2s_mic_realize(Object *port, I2SMic *mic, AudioBackend *be);
/* The guest starts or stops recording at the port's frame rate; the host's input is open only in between. */
void i2s_mic_run(I2SMic *mic, unsigned rate, bool run);
/* The next frame the guest records: left, right. */
void i2s_mic_frame(I2SMic *mic, uint8_t stereo[4]);

#endif
