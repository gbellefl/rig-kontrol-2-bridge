#import <Cocoa/Cocoa.h>
#import <CoreAudio/CoreAudio.h>
#import <stdatomic.h>
#import <mach/mach_time.h>
#import <unistd.h>

enum { Rate = 48000, ReferenceFrames = Rate * 9, RunFrames = Rate * 30 };
typedef struct {
    double inputSample, outputSample;
    uint64_t inputHost, outputHost;
    uint32_t frames, inputFrames;
} CallbackStamp;

static float reference[ReferenceFrames];
static float captured[RunFrames*2];
static float emitted[RunFrames];
static CallbackStamp stamps[RunFrames/32+100];
static _Atomic size_t position, callbacks;
static _Atomic bool stopRequested;
static unsigned minFrames, maxFrames;
static NSString *directory;
static NSTextField *statusLabel;
static NSButton *startButton;
static NSButton *stopButton;

static float playbackSample(size_t i)
{
    if (i < Rate * 2 || i >= Rate * 29) return 0;
    return reference[(i-Rate*2) % ReferenceFrames];
}

static OSStatus ioProc(AudioObjectID device, const AudioTimeStamp *now,
    const AudioBufferList *input, const AudioTimeStamp *inputTime,
    AudioBufferList *output, const AudioTimeStamp *outputTime, void *context)
{
    (void)device; (void)now; (void)context;
    if (!output || !output->mNumberBuffers || !output->mBuffers[0].mNumberChannels)
        return noErr;
    const size_t start=atomic_load_explicit(&position,memory_order_relaxed);
    const size_t frames=output->mBuffers[0].mDataByteSize/
        (sizeof(float)*output->mBuffers[0].mNumberChannels);
    const size_t stamp=atomic_load_explicit(&callbacks,memory_order_relaxed);
    if (frames<minFrames) minFrames=(unsigned)frames;
    if (frames>maxFrames) maxFrames=(unsigned)frames;
    size_t inputFrames=0;
    UInt32 outputChannel = 0;
    for (UInt32 b=0;b<output->mNumberBuffers;b++) {
        AudioBuffer *buffer=&output->mBuffers[b];
        float *dst=buffer->mData;
        if (!dst || !buffer->mNumberChannels) continue;
        const size_t count=buffer->mDataByteSize/(sizeof(float)*buffer->mNumberChannels);
        for(size_t i=0;i<count;i++)
            for(UInt32 c=0;c<buffer->mNumberChannels;c++) {
                float value=(outputChannel+c==0 && start+i<RunFrames) ? playbackSample(start+i) : 0;
                dst[i*buffer->mNumberChannels+c]=value;
                if(outputChannel+c==0 && start+i<RunFrames) emitted[start+i]=value;
            }
        outputChannel += buffer->mNumberChannels;
    }
    if(input){
        UInt32 channel=0;
        for(UInt32 b=0;b<input->mNumberBuffers;b++) {
            const AudioBuffer *buffer=&input->mBuffers[b];
            const float *src=buffer->mData;
            if(!src || !buffer->mNumberChannels) continue;
            const size_t count=buffer->mDataByteSize/(sizeof(float)*buffer->mNumberChannels);
            if(b==0)inputFrames=count;
            for(UInt32 c=0;c<buffer->mNumberChannels;c++,channel++)
                if(channel<2)
                    for(size_t i=0;i<count && i<frames && start+i<RunFrames;i++)
                        captured[(start+i)*2+channel]=src[i*buffer->mNumberChannels+c];
        }
    }
    if(stamp<sizeof(stamps)/sizeof(stamps[0]))
        stamps[stamp]=(CallbackStamp){inputTime->mSampleTime,outputTime->mSampleTime,
            inputTime->mHostTime,outputTime->mHostTime,(uint32_t)frames,(uint32_t)inputFrames};
    atomic_store_explicit(&position,start+frames,memory_order_release);
    atomic_store_explicit(&callbacks,stamp+1,memory_order_release);
    return noErr;
}

static void setStatus(NSString *text)
{
    dispatch_async(dispatch_get_main_queue(),^{statusLabel.stringValue=text;});
}

static void report(FILE *log, NSString *text)
{
    fprintf(log,"%s\n",text.UTF8String);
    fflush(log);
    setStatus(text);
}

static BOOL runOne(AudioDeviceID device,UInt32 requested,FILE *log)
{
    if (atomic_load(&stopRequested)) return NO;
    memset(captured,0,sizeof(captured));
    memset(emitted,0,sizeof(emitted));
    atomic_store(&position,0);
    atomic_store(&callbacks,0);
    minFrames=UINT32_MAX;maxFrames=0;
    AudioObjectPropertyAddress a={kAudioDevicePropertyBufferFrameSize,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
    OSStatus status=AudioObjectSetPropertyData(device,&a,0,NULL,sizeof(requested),&requested);
    UInt32 reported=0,n=sizeof(reported);
    OSStatus getStatus=AudioObjectGetPropertyData(device,&a,0,NULL,&n,&reported);
    report(log,[NSString stringWithFormat:@"Requested %u samples; set %d, property %u (status %d)",requested,status,reported,getStatus]);
    if(status || getStatus) return NO;

    AudioDeviceIOProcID proc=NULL;
    status=AudioDeviceCreateIOProcID(device,ioProc,NULL,&proc);
    if(status){report(log,[NSString stringWithFormat:@"IOProc create error %d",status]);return NO;}
    status=AudioDeviceStart(device,proc);
    if(status){report(log,[NSString stringWithFormat:@"IOProc start error %d",status]);AudioDeviceDestroyIOProcID(device,proc);return NO;}
    n=sizeof(reported);
    getStatus=AudioObjectGetPropertyData(device,&a,0,NULL,&n,&reported);
    report(log,[NSString stringWithFormat:@"Running requested %u, active buffer %u (status %d)",requested,reported,getStatus]);
    uint64_t start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    size_t previousSecond=SIZE_MAX;
    while (!atomic_load(&stopRequested) && atomic_load(&position)<RunFrames &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start<40000000000ull) {
        size_t seconds=atomic_load(&position)/Rate;
        if(seconds!=previousSecond){
            previousSecond=seconds;
            setStatus([NSString stringWithFormat:@"Buffer %u samples · %zu / 30 seconds",requested,seconds]);
        }
        usleep(25000);
    }
    OSStatus stopStatus=AudioDeviceStop(device,proc);
    AudioDeviceDestroyIOProcID(device,proc);
    size_t frames=atomic_load(&position);
    size_t count=atomic_load(&callbacks);
    report(log,[NSString stringWithFormat:@"Run %u: %zu frames, %zu callbacks, actual frames %u..%u, stop %d",requested,frames,count,minFrames,maxFrames,stopStatus]);
    NSString *prefix=[directory stringByAppendingPathComponent:[NSString stringWithFormat:@"buffer-%u",requested]];
    FILE *f=fopen([[prefix stringByAppendingString:@"-capture.raw"] fileSystemRepresentation],"wb");
    if(f){fwrite(captured,sizeof(float),RunFrames*2,f);fclose(f);}
    f=fopen([[prefix stringByAppendingString:@"-emitted.raw"] fileSystemRepresentation],"wb");
    if(f){fwrite(emitted,sizeof(float),RunFrames,f);fclose(f);}
    f=fopen([[prefix stringByAppendingString:@"-timestamps.csv"] fileSystemRepresentation],"w");
    if(f){
        fputs("input_sample,output_sample,input_host,output_host,output_frames,input_frames\n",f);
        for(size_t i=0;i<count && i<sizeof(stamps)/sizeof(stamps[0]);i++)
            fprintf(f,"%.0f,%.0f,%llu,%llu,%u,%u\n",stamps[i].inputSample,stamps[i].outputSample,
                stamps[i].inputHost,stamps[i].outputHost,stamps[i].frames,stamps[i].inputFrames);
        fclose(f);
    }
    return frames>=RunFrames;
}

@interface ProbeDelegate : NSObject <NSApplicationDelegate>
@end
@implementation ProbeDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)notification
{
    (void)notification;
    NSWindow *window=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,540,170)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    window.title=@"Rig Kontrol 2 Latency Measurements";
    window.releasedWhenClosed=NO;
    NSTextField *label=[NSTextField wrappingLabelWithString:@"Output 1 to input 1 loopback. Test levels are moderate."];
    label.frame=NSMakeRect(20,76,500,75);
    statusLabel=label;
    [window.contentView addSubview:label];
    startButton=[NSButton buttonWithTitle:@"Run 64 at 48 kHz" target:self action:@selector(start:)];
    startButton.frame=NSMakeRect(20,20,250,36);
    [window.contentView addSubview:startButton];
    stopButton=[NSButton buttonWithTitle:@"Stop" target:self action:@selector(stop:)];
    stopButton.frame=NSMakeRect(285,20,110,36);
    stopButton.enabled=NO;
    [window.contentView addSubview:stopButton];
    [window center]; [window makeKeyAndOrderFront:nil]; [NSApp activateIgnoringOtherApps:YES];
}
- (void)start:(id)sender
{
    (void)sender;
    startButton.enabled=NO;stopButton.enabled=YES;
    atomic_store(&stopRequested,false);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
        FILE *log=fopen([[directory stringByAppendingPathComponent:@"probe.log"] fileSystemRepresentation],"w");
        if(!log){setStatus(@"Could not open the test log.");return;}
        FILE *ref=fopen([[directory stringByAppendingPathComponent:@"reference.raw"] fileSystemRepresentation],"rb");
        if(!ref || fread(reference,sizeof(float),ReferenceFrames,ref)!=ReferenceFrames){
            if(ref)fclose(ref);report(log,@"Reference file missing.");fclose(log);return;
        }
        fclose(ref);
        CFStringRef uid=CFSTR("org.rigkontrol2.coreaudio.device");
        AudioObjectID device=0;
        AudioObjectPropertyAddress a={kAudioHardwarePropertyTranslateUIDToDevice,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
        UInt32 n=sizeof(device);
        OSStatus status=AudioObjectGetPropertyData(kAudioObjectSystemObject,&a,sizeof(uid),&uid,&n,&device);
        report(log,[NSString stringWithFormat:@"Found device %u, status %d",device,status]);
        if(!status && device){
            a.mSelector=kAudioDevicePropertyNominalSampleRate;
            Float64 rate=0;n=sizeof(rate);
            status=AudioObjectGetPropertyData(device,&a,0,NULL,&n,&rate);
            report(log,[NSString stringWithFormat:@"Nominal sample rate %.0f, status %d",rate,status]);
            if(!status && rate==Rate){
                UInt32 sizes[]={64};
                for(size_t i=0;i<1 && !atomic_load(&stopRequested);i++){
                    runOne(device,sizes[i],log);
                    usleep(350000);
                }
            }
        }
        fclose(log);
        dispatch_async(dispatch_get_main_queue(),^{
            statusLabel.stringValue=@"Measurement complete. Output stopped.";
            stopButton.enabled=NO;startButton.enabled=YES;
        });
    });
}
- (void)stop:(id)sender { (void)sender; atomic_store(&stopRequested,true); }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender { (void)sender; return YES; }
@end

int main(void)
{
    @autoreleasepool {
        directory=[[[NSBundle mainBundle] bundlePath] stringByDeletingLastPathComponent];
        NSApplication *app=[NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSMenu *menu=[NSMenu new];
        NSMenuItem *appItem=[NSMenuItem new];
        [menu addItem:appItem];
        NSMenu *appMenu=[NSMenu new];
        [appMenu addItemWithTitle:@"Quit RK2 Latency Measurements" action:@selector(terminate:) keyEquivalent:@"q"];
        appItem.submenu=appMenu;
        app.mainMenu=menu;
        ProbeDelegate *delegate=[ProbeDelegate new];
        app.delegate=delegate;
        [app run];
        (void)delegate;
    }
    return 0;
}
