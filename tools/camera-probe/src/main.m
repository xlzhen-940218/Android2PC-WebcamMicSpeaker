#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

static const char *kOutPath = "/tmp/lwmmic_camera_probe.png";
static const char *kUID = "7626645E-4425-469E-9D8B-97E0FA59AC75";

@interface Grabber : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, strong) dispatch_semaphore_t sem;
@property(nonatomic) CVPixelBufferRef pixel;
@end

@implementation Grabber

- (instancetype)init
{
    self = [super init];
    _sem = dispatch_semaphore_create(0);
    return self;
}

- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection *)connection
{
    if (self.pixel) {
        return;
    }
    CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (buffer) {
        self.pixel = CVPixelBufferRetain(buffer);
        dispatch_semaphore_signal(self.sem);
    }
}

@end

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        AVCaptureDeviceDiscoverySession *discovery = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeBuiltInWideAngleCamera,
                                              AVCaptureDeviceTypeExternalUnknown ]
                                  mediaType:AVMediaTypeVideo
                                   position:AVCaptureDevicePositionUnspecified];
        AVCaptureDevice *target = nil;
        printf("video devices:\n");
        for (AVCaptureDevice *device in discovery.devices) {
            printf("  %s uid=%s\n", device.localizedName.UTF8String,
                   device.uniqueID.UTF8String);
            if ([device.uniqueID isEqualToString:@(kUID)] ||
                [device.localizedName containsString:@"OBS Virtual Camera"]) {
                target = device;
            }
        }
        if (!target) {
            fprintf(stderr, "OBS Virtual Camera not found\n");
            return 2;
        }
        printf("using: %s\n", target.localizedName.UTF8String);

        NSError *error = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:target
                                                                          error:&error];
        if (!input) {
            fprintf(stderr, "deviceInput failed: %s\n", error.description.UTF8String);
            return 3;
        }
        AVCaptureSession *session = [[AVCaptureSession alloc] init];
        session.sessionPreset = AVCaptureSessionPreset1920x1080;
        if (![session canAddInput:input]) {
            fprintf(stderr, "cannot add input\n");
            return 3;
        }
        [session addInput:input];

        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        output.videoSettings = @{
            (id) kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)
        };
        Grabber *grabber = [[Grabber alloc] init];
        dispatch_queue_t queue = dispatch_queue_create("camera.probe", DISPATCH_QUEUE_SERIAL);
        [output setSampleBufferDelegate:grabber queue:queue];
        [session addOutput:output];
        [session startRunning];
        printf("session running, waiting for first frame...\n");
        fflush(stdout);
        dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC);
        long waited = dispatch_semaphore_wait(grabber.sem, deadline);
        [session stopRunning];
        if (waited != 0 || !grabber.pixel) {
            fprintf(stderr, "no frame received (TCC denied or feed stopped)\n");
            return 4;
        }
        CVPixelBufferRef pixel = grabber.pixel;
        CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
        size_t width = CVPixelBufferGetWidth(pixel);
        size_t height = CVPixelBufferGetHeight(pixel);
        size_t row = CVPixelBufferGetBytesPerRow(pixel);
        void *base = CVPixelBufferGetBaseAddress(pixel);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            base, width, height, 8, row, cs,
            kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGColorSpaceRelease(cs);
        if (!ctx) {
            fprintf(stderr, "bitmap context failed\n");
            return 5;
        }
        CGImageRef image = CGBitmapContextCreateImage(ctx);
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:image];
        NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG
                                        properties:@{}];
        BOOL ok = [png writeToFile:@(kOutPath) atomically:YES];
        printf("wrote %s (%zux%zu) ok=%d\n", kOutPath, width, height, (int) ok);
        CGImageRelease(image);
        CGContextRelease(ctx);
        CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(pixel);
        return ok ? 0 : 6;
    }
}
