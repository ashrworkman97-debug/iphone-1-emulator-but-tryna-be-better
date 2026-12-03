#import "iphone1_camera.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <stdio.h>
#include <string.h>

#define CAMERA_WIDTH 320
#define CAMERA_HEIGHT 240
#define CAMERA_BYTES (CAMERA_WIDTH * CAMERA_HEIGHT * 4)

@interface IPhone1CameraDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end

static AVCaptureSession *g_session;
static AVCaptureVideoDataOutput *g_output;
static IPhone1CameraDelegate *g_delegate;
static dispatch_queue_t g_capture_queue;
static uint8_t g_latest[CAMERA_BYTES];
static uint64_t g_sequence;
static uint64_t g_delivered_sequence;
static int g_state;
static uint64_t g_generation;
static char g_error[192];

static void camera_error_for_generation(uint64_t generation, const char *message) {
    @synchronized ([IPhone1CameraDelegate class]) {
        if (generation != g_generation) return;
        snprintf(g_error, sizeof g_error, "%s", message ? message : "Camera error.");
        g_state = -1;
    }
}

@implementation IPhone1CameraDelegate

- (void)captureOutput:(AVCaptureOutput *)output
 didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
        fromConnection:(AVCaptureConnection *)connection {
    (void)output;
    (void)connection;
    CVPixelBufferRef pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pixelBuffer || CVPixelBufferGetPixelFormatType(pixelBuffer) != kCVPixelFormatType_32BGRA)
        return;
    if (CVPixelBufferLockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return;
    const uint8_t *source = (const uint8_t *)CVPixelBufferGetBaseAddress(pixelBuffer);
    const size_t sourceWidth = CVPixelBufferGetWidth(pixelBuffer);
    const size_t sourceHeight = CVPixelBufferGetHeight(pixelBuffer);
    const size_t stride = CVPixelBufferGetBytesPerRow(pixelBuffer);
    if (!source || sourceWidth < 1 || sourceHeight < 1) {
        CVPixelBufferUnlockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
        return;
    }

    /* Match the original camera's 4:3 preview: center-crop, then sample 320x240. */
    size_t cropWidth = sourceWidth, cropHeight = sourceHeight;
    if (sourceWidth * 3u > sourceHeight * 4u) cropWidth = sourceHeight * 4u / 3u;
    else if (sourceHeight * 4u > sourceWidth * 3u) cropHeight = sourceWidth * 3u / 4u;
    const size_t cropX = (sourceWidth - cropWidth) / 2u;
    const size_t cropY = (sourceHeight - cropHeight) / 2u;
    uint8_t frame[CAMERA_BYTES];
    for (size_t y = 0; y < CAMERA_HEIGHT; y++) {
        size_t sy = cropY + y * cropHeight / CAMERA_HEIGHT;
        const uint8_t *row = source + sy * stride;
        for (size_t x = 0; x < CAMERA_WIDTH; x++) {
            size_t sx = cropX + x * cropWidth / CAMERA_WIDTH;
            const uint8_t *pixel = row + sx * 4u; /* BGRA */
            uint8_t *out = frame + (y * CAMERA_WIDTH + x) * 4u;
            out[0] = pixel[2];
            out[1] = pixel[1];
            out[2] = pixel[0];
            out[3] = 255u;
        }
    }
    CVPixelBufferUnlockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
    @synchronized ([IPhone1CameraDelegate class]) {
        memcpy(g_latest, frame, sizeof frame);
        g_sequence++;
    }
}
@end

static void configure_camera(uint64_t generation) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            @synchronized ([IPhone1CameraDelegate class]) {
                if (generation != g_generation || g_state != 1) return;
            }
            AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
            if (!device) {
                camera_error_for_generation(generation,"No camera device is available.");
                return;
            }
            NSError *error = nil;
            AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
            if (!input) {
                camera_error_for_generation(generation,error.localizedDescription.UTF8String ?: "Could not open the camera.");
                return;
            }
            AVCaptureSession *session = [[AVCaptureSession alloc] init];
            AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
            output.alwaysDiscardsLateVideoFrames = YES;
            output.videoSettings = @{
                (NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)
            };
            if (![session canSetSessionPreset:AVCaptureSessionPreset640x480]) {
                camera_error_for_generation(generation,"The camera does not support a 4:3 preview mode.");
                return;
            }
            session.sessionPreset = AVCaptureSessionPreset640x480;
            if (![session canAddInput:input] || ![session canAddOutput:output]) {
                camera_error_for_generation(generation,"The camera could not be attached to the capture session.");
                return;
            }
            [session addInput:input];
            [session addOutput:output];
            IPhone1CameraDelegate *delegate = [[IPhone1CameraDelegate alloc] init];
            dispatch_queue_t queue = dispatch_queue_create("mobile.2007.iphoneos1.camera", DISPATCH_QUEUE_SERIAL);
            [output setSampleBufferDelegate:delegate queue:queue];
            @synchronized ([IPhone1CameraDelegate class]) {
                if (generation != g_generation || g_state != 1) return;
                g_session = session;
                g_output = output;
                g_delegate = delegate;
                g_capture_queue = queue;
                g_sequence = 0;
                g_delivered_sequence = 0;
                g_error[0] = '\0';
            }
            [session startRunning];
            BOOL shouldStop = NO;
            @synchronized ([IPhone1CameraDelegate class]) {
                if (generation != g_generation || g_session != session) {
                    shouldStop = YES;
                } else if (session.isRunning) {
                    g_state = 2;
                } else {
                    snprintf(g_error,sizeof g_error,"%s","The camera session did not start.");
                    g_state = -1;
                }
            }
            if (shouldStop) [session stopRunning];
        }
    });
}

int iphone1_camera_start(void) {
    @autoreleasepool {
        uint64_t generation;
        @synchronized ([IPhone1CameraDelegate class]) {
            if (g_state == 1 || g_state == 2) return 1;
            generation = ++g_generation;
            g_state = 1;
            g_error[0] = '\0';
        }
        AVAuthorizationStatus authorization =
            [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
        if (authorization == AVAuthorizationStatusDenied ||
            authorization == AVAuthorizationStatusRestricted) {
            camera_error_for_generation(generation,
                "Camera permission is denied. Enable it in System Settings > Privacy & Security > Camera.");
            return -1;
        }
        if (authorization == AVAuthorizationStatusNotDetermined) {
            [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
                if (granted) configure_camera(generation);
                else camera_error_for_generation(generation,"Camera permission was not granted.");
            }];
            return 1;
        }
        configure_camera(generation);
        return 1;
    }
}

int iphone1_camera_poll(char *message, size_t capacity) {
    int state;
    @synchronized ([IPhone1CameraDelegate class]) {
        state = g_state;
        if (message && capacity) {
            const char *text = state == -1 ? g_error :
                state == 2 ? "Webcam connected. 320 x 240 frames feed the iPhone MT9D112 sensor." :
                state == 1 ? "Waiting for macOS camera permission and camera startup..." :
                "Webcam disconnected.";
            snprintf(message, capacity, "%s", text);
        }
    }
    return state;
}

int iphone1_camera_read(uint8_t *rgba, size_t capacity) {
    if (!rgba || capacity < CAMERA_BYTES) return -1;
    @synchronized ([IPhone1CameraDelegate class]) {
        if (g_state != 2 || g_sequence == g_delivered_sequence) return 0;
        memcpy(rgba, g_latest, CAMERA_BYTES);
        g_delivered_sequence = g_sequence;
        return 1;
    }
}

void iphone1_camera_stop(void) {
    AVCaptureSession *session = nil;
    @synchronized ([IPhone1CameraDelegate class]) {
        g_generation++;
        session = g_session;
        g_session = nil;
        g_output = nil;
        g_delegate = nil;
        g_capture_queue = nil;
        g_state = 0;
        g_sequence = g_delivered_sequence = 0;
        g_error[0] = '\0';
    }
    if (session) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [session stopRunning];
    });
}
