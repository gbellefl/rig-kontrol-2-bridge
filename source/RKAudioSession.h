#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>

@interface RKAudioSession : NSObject
+ (int)listCoreAudioDevices;
// All paths/device UIDs are optional, but at least one direction must be configured.
+ (instancetype)sessionFromArguments:(NSArray<NSString *> *)arguments error:(NSError **)error;
- (NSString *)startWithInterface:(IOUSBHostInterface *)interface
                       alignment:(unsigned)alignment
                          status:(void (^)(NSString *))status;
- (dispatch_queue_t)usbQueue;
- (unsigned)prepareRate;
- (BOOL)rateChanged;
- (BOOL)isStreaming;
- (BOOL)usesNativeAudio;
- (void)requestRecovery;
- (void)noteRecovery;
- (void)stop;
@end
