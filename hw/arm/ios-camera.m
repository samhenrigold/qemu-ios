/*
 * The Mac's camera, as the guest's (hw/arm/ios-camera.h). As the microphone (audio/coreaudio.m), it is open only while
 * the guest uses it and the host application allows it, and macOS asks the user the first time it would be. Opening
 * one takes up to a second and the user's answer minutes, so both happen on a queue of their own.
 *
 * The machine's "camera-file" puts a picture a headless run can choose in the camera's place, whether it is allowed or
 * not (qom-set /machine camera-file, at any time); "" goes back to the camera.
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/arm/ios-camera.h"
#include "hw/core/boards.h"
#include "hw/core/qdev.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "system/runstate.h"
#import <AVFoundation/AVFoundation.h>
#import <CoreImage/CoreImage.h>

/* The camera app stops its stream to change modes and starts it again: the camera isn't closed for that. */
#define CLOSE_DELAY_NS (2 * NSEC_PER_SEC)

static bool camera_allowed, camera_streaming, camera_paused, camera_open;
static CIImage *camera_newest;              /* under @synchronized(CIImage.class) */
static CIImage *camera_file;                /* under the BQL */
static char *camera_file_path;
static AVCaptureSession *camera_session;    /* on camera_work() */

static void camera_update(void);

static dispatch_queue_t camera_work(void)
{
    static dispatch_queue_t work;
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        work = dispatch_queue_create("qemu.camera", DISPATCH_QUEUE_SERIAL);
    });
    return work;
}

static void camera_set_newest(CIImage *image)
{
    @synchronized(CIImage.class) {
        [camera_newest release];
        camera_newest = [image retain];
    }
}

@interface IosCameraOutput : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end
@implementation IosCameraOutput
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection *)connection
{
    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);

    if (pixels && camera_session) {
        camera_set_newest([CIImage imageWithCVPixelBuffer:pixels]);
    }
}
@end

static bool camera_permitted(void)
{
    switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]) {
    case AVAuthorizationStatusAuthorized:
        return true;
    case AVAuthorizationStatusNotDetermined:
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
            dispatch_async(camera_work(), ^{
                camera_update();
            });
        }];
        return false;
    default:
        warn_report_once("camera: macOS doesn't allow it; the guest sees a test pattern");
        return false;
    }
}

/* Opens or closes the camera, as the guest and the application's permission now stand. On camera_work(). */
static void camera_update(void)
{
    static IosCameraOutput *delegate;
    bool want = qatomic_read(&camera_streaming) && qatomic_read(&camera_allowed) && !qatomic_read(&camera_paused);

    if (!want) {
        [camera_session stopRunning];       /* no picture arrives once this returns */
        [camera_session release];
        camera_session = nil;
        qatomic_set(&camera_open, false);
        camera_set_newest(nil);
        return;
    }
    if (qatomic_read(&camera_open)) {
        return;
    }
    if (!camera_permitted()) {
        return;
    }

    /* The one the user picked in the Mac's camera menu, else the built-in. */
    AVCaptureDevice *device = AVCaptureDevice.systemPreferredCamera;
    NSError *error = nil;
    AVCaptureDeviceInput *input = device ? [AVCaptureDeviceInput deviceInputWithDevice:device error:&error] : nil;
    AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
    AVCaptureSession *session = [[AVCaptureSession alloc] init];

    if (!delegate) {
        delegate = [[IosCameraOutput alloc] init];
    }
    output.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
    [output setSampleBufferDelegate:delegate queue:camera_work()];
    if (input && [session canAddInput:input] && [session canAddOutput:output]) {
        [session addInput:input];
        [session addOutput:output];
        camera_session = [session retain];
        qatomic_set(&camera_open, true);
        [session startRunning];
    } else {
        warn_report("camera: %s", error ? error.localizedDescription.UTF8String : "this Mac has none to open");
    }
    [output release];
    [session release];
}

static void camera_changed(uint64_t delay)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), camera_work(), ^{
        @autoreleasepool {
            camera_update();
        }
    });
}

void ios_camera_set_allowed(bool allowed)
{
    qatomic_set(&camera_allowed, allowed);
    camera_changed(0);
}

static void camera_vm_state(void *opaque, bool running, RunState state)
{
    qatomic_set(&camera_paused, !running);
    camera_changed(0);
}

void ios_camera_stream(bool on)
{
    static bool watching;

    if (qatomic_read(&camera_streaming) == on) {
        return;
    }
    if (!watching) {
        watching = true;
        qemu_add_vm_change_state_handler(camera_vm_state, NULL);
    }
    qatomic_set(&camera_streaming, on);
    camera_changed(on ? 0 : CLOSE_DELAY_NS);
}

/*
 * The device turns and the world doesn't: an upright picture, as the sensor of a device held this way sees it. The
 * sensors lie on their side, the front one the other way round; a photo's orientation tag turns it back.
 * shortcut: quarter turns only, a freely tilted device's camera stays level; follow accel-roll if one asks.
 */
static CGImagePropertyOrientation camera_orientation(bool front)
{
    switch (object_property_get_int(OBJECT(qdev_get_machine()), "accel-orientation", NULL)) {
    case 2:
        return kCGImagePropertyOrientationRight;
    case 3:
        return front ? kCGImagePropertyOrientationDown : kCGImagePropertyOrientationUp;
    case 4:
        return front ? kCGImagePropertyOrientationUp : kCGImagePropertyOrientationDown;
    default:
        return kCGImagePropertyOrientationLeft;
    }
}

static CVPixelBufferRef camera_render(CIImage *image, const IosCameraView *v)
{
    static CIContext *context;
    static CVPixelBufferRef frame;
    OSType format = v->video_range ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                                   : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;

    if (!context) {     /* no color management: the picture's own values */
        context = [[CIContext contextWithOptions:@{ kCIContextWorkingColorSpace: NSNull.null,
                                                    kCIContextCacheIntermediates: @NO }] retain];
    }
    if (!frame || CVPixelBufferGetWidth(frame) != v->w || CVPixelBufferGetHeight(frame) != v->h ||
        CVPixelBufferGetPixelFormatType(frame) != format) {
        CVPixelBufferRelease(frame);
        frame = NULL;
        if (CVPixelBufferCreate(NULL, v->w, v->h, format,
                                (CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &frame)) {
            return NULL;
        }
        CVBufferSetAttachment(frame, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                              kCVAttachmentMode_ShouldPropagate);
    }
    image = [image imageByApplyingCGOrientation:camera_orientation(v->front)];

    /* The picture fills the sensor, centered; the frame is the crop of it. Core Image counts rows from the bottom. */
    CGRect e = image.extent;
    double sw = v->sensor_w, sh = v->sensor_h, fill = MAX(sw / e.size.width, sh / e.size.height);
    double cw = v->crop_w ? v->crop_w : sw, ch = v->crop_w ? v->crop_h : sh;
    double left = v->crop_w ? v->x : 0, bottom = sh - (v->crop_w ? v->y : 0) - ch;
    CGAffineTransform t = CGAffineTransformMakeTranslation(-CGRectGetMidX(e), -CGRectGetMidY(e));

    t = CGAffineTransformConcat(t, CGAffineTransformMakeScale(fill, fill));
    t = CGAffineTransformConcat(t, CGAffineTransformMakeTranslation(sw / 2 - left, sh / 2 - bottom));
    t = CGAffineTransformConcat(t, CGAffineTransformMakeScale(v->w / cw, v->h / ch));
    [context render:[[image imageByClampingToExtent] imageByApplyingTransform:t] toCVPixelBuffer:frame
             bounds:CGRectMake(0, 0, v->w, v->h) colorSpace:NULL];
    return frame;
}

bool ios_camera_frame(const IosCameraView *v, uint8_t *luma, uint8_t *chroma)
{
    bool shown = false;

    if (!camera_file && !qatomic_read(&camera_open)) {
        return false;
    }
    @autoreleasepool {
        CIImage *image = camera_file;
        CVPixelBufferRef frame;

        if (!image) {
            @synchronized(CIImage.class) {
                image = [[camera_newest retain] autorelease];
            }
        }
        frame = image ? camera_render(image, v) : NULL;
        if (frame && !CVPixelBufferLockBaseAddress(frame, kCVPixelBufferLock_ReadOnly)) {
            for (int plane = 0; plane < 2; plane++) {
                const uint8_t *from = CVPixelBufferGetBaseAddressOfPlane(frame, plane);
                uint8_t *to = plane ? chroma : luma;

                for (unsigned y = 0; y < v->h >> plane; y++) {
                    memcpy(to + y * v->w, from + y * CVPixelBufferGetBytesPerRowOfPlane(frame, plane), v->w);
                }
            }
            CVPixelBufferUnlockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
            shown = true;
        }
    }
    if (!shown) {
        memset(luma, v->video_range ? 16 : 0, v->w * v->h);
        memset(chroma, 128, v->w * v->h / 2);
    }
    return true;
}

static char *camera_get_file(Object *obj, Error **errp)
{
    return g_strdup(camera_file_path ? camera_file_path : "");
}

static void camera_set_file(Object *obj, const char *path, Error **errp)
{
    @autoreleasepool {
        CIImage *image = *path ? [CIImage imageWithContentsOfURL:[NSURL fileURLWithPath:@(path)]] : nil;

        if (*path && !image) {
            error_setg(errp, "camera-file: %s is not a picture", path);
            return;
        }
        [camera_file release];
        camera_file = [image retain];
        g_free(camera_file_path);
        camera_file_path = g_strdup(path);
    }
}

void ios_camera_add_file(Object *machine)
{
    object_property_add_str(machine, "camera-file", camera_get_file, camera_set_file);
}
