// Only the helper asks, and only on a capture open. Poll while the prompt
// is up so permission never holds the helper's command channel.
#import <AVFoundation/AVFoundation.h>
#include <errno.h>

int snd_permission(void) {
  @autoreleasepool {
    switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
      case AVAuthorizationStatusAuthorized: return 0;
      case AVAuthorizationStatusNotDetermined: {
        if (![[NSBundle mainBundle] objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"]) return -EACCES;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
          [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL allowed) {}];
        });
        return -11;  // pending
      }
      default: return -EACCES;
    }
  }
}
