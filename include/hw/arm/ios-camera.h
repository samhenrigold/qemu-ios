/*
 * The Mac's camera, as the guest's: what the ISP models (s5l8940_isp.c, s5l8930_isp.c) put in a frame.
 */
#ifndef HW_ARM_IOS_CAMERA_H
#define HW_ARM_IOS_CAMERA_H

#include "qom/object.h"

typedef struct IosCameraView {
    bool front;
    bool video_range;                   /* 16..235, else 0..255 */
    unsigned sensor_w, sensor_h;        /* the whole sensor, on its side in a device held upright */
    unsigned crop_w, crop_h;            /* the middle of it, which the frame shows; 0: all */
    unsigned w, h;                      /* the frame, both even */
} IosCameraView;

#ifdef CONFIG_DARWIN
/* Whether the host application lets the guest see the camera; off at first. Any thread. */
void ios_camera_set_allowed(bool allowed);
/* The guest's cameras stream, or no longer do: the Mac's is open only then. */
void ios_camera_stream(bool on);
/*
 * The camera's newest picture as BT.601 NV12, tightly packed: w * h luma bytes and w * h / 2 of chroma; black while it
 * opens. False where there is none to show (not allowed, no camera): the sensor's own pattern stands. Under the BQL.
 */
bool ios_camera_frame(const IosCameraView *view, uint8_t *luma, uint8_t *chroma);
/* The machine's "camera-file": a picture in the camera's place. */
void ios_camera_add_file(Object *machine);
#else
static inline void ios_camera_add_file(Object *machine) {}
static inline void ios_camera_stream(bool on) {}
static inline bool ios_camera_frame(const IosCameraView *view, uint8_t *luma, uint8_t *chroma) { return false; }
#endif

#endif
