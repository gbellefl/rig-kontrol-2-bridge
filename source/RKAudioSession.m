#import "RKAudioSession.h"
#import "RKAudioCodec.h"
#import "RKNativeIPC.h"
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#include <math.h>

enum { BatchTransactions = 8, InputBatches = 16, OutputDelayMilliseconds = 8, TransferSlots = 32 };
typedef struct {
    RKAudioRing *ring;
    bool captureToDevice;
} RKAudioPort;

static NSString *audioError(NSString *step, OSStatus result)
{
    return [NSString stringWithFormat:@"%@ (%d)", step, (int)result];
}

static AudioStreamBasicDescription floatFormat(void)
{
    return (AudioStreamBasicDescription) {
        .mSampleRate = RKAudioRate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked, .mBytesPerPacket = 8,
        .mFramesPerPacket = 1, .mBytesPerFrame = 8, .mChannelsPerFrame = 2, .mBitsPerChannel = 32
    };
}

static AudioDeviceID deviceForUID(NSString *uid)
{
    AudioObjectPropertyAddress address = {kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef value = (__bridge CFStringRef)uid;
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address,
                                   sizeof(value), &value, &size, &device) != noErr)
        return kAudioObjectUnknown;
    return device;
}

static bool isStereoFloatDevice(AudioDeviceID device, AudioObjectPropertyScope scope)
{
    AudioObjectPropertyAddress address = {kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    Float64 rate = 0;
    UInt32 size = sizeof(rate);
    if (AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &rate) != noErr ||
        rate != RKAudioRate)
        return false;

    address = (AudioObjectPropertyAddress){kAudioDevicePropertyStreamConfiguration,
        scope, kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyDataSize(device, &address, 0, NULL, &size) != noErr ||
        size < sizeof(AudioBufferList))
        return false;
    AudioBufferList *list = malloc(size);
    if (!list) return false;
    bool supported = false;
    if (AudioObjectGetPropertyData(device, &address, 0, NULL, &size, list) == noErr) {
        supported = (list->mNumberBuffers == 1 && list->mBuffers[0].mNumberChannels == 2) ||
                    (list->mNumberBuffers == 2 && list->mBuffers[0].mNumberChannels == 1 &&
                     list->mBuffers[1].mNumberChannels == 1);
    }
    free(list);
    if (!supported) return false;

    address.mSelector = kAudioDevicePropertyStreamFormat;
    AudioStreamBasicDescription format = {0};
    size = sizeof(format);
    return AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &format) == noErr &&
        format.mSampleRate == RKAudioRate && format.mFormatID == kAudioFormatLinearPCM &&
        (format.mFormatFlags & kAudioFormatFlagIsFloat) && format.mBitsPerChannel == 32;
}

static OSStatus audioPortIO(AudioDeviceID device, const AudioTimeStamp *now,
                            const AudioBufferList *input, const AudioTimeStamp *inputTime,
                            AudioBufferList *output, const AudioTimeStamp *outputTime, void *context)
{
    (void)device; (void)now; (void)inputTime; (void)outputTime;
    RKAudioPort *port = context;
    for (UInt32 i = 0; output && i < output->mNumberBuffers; ++i)
        if (output->mBuffers[i].mData)
            memset(output->mBuffers[i].mData, 0, output->mBuffers[i].mDataByteSize);

    const AudioBufferList *list = port->captureToDevice ? output : input;
    if (!list || list->mNumberBuffers == 0 || !list->mBuffers[0].mData) return noErr;
    const bool planar = list->mNumberBuffers == 2 && list->mBuffers[0].mNumberChannels == 1 &&
                        list->mBuffers[1].mNumberChannels == 1 && list->mBuffers[1].mData;
    if (!planar && (list->mNumberBuffers != 1 || list->mBuffers[0].mNumberChannels != 2))
        return noErr;
    size_t count = list->mBuffers[0].mDataByteSize / (planar ? 4 : 8);
    if (planar && count > list->mBuffers[1].mDataByteSize / 4)
        count = list->mBuffers[1].mDataByteSize / 4;

    float *first = list->mBuffers[0].mData;
    float *second = planar ? list->mBuffers[1].mData : NULL;
    RKAudioFrame frames[128];
    for (size_t offset = 0; offset < count; ) {
        size_t chunk = MIN(count - offset, 128);
        if (port->captureToDevice) {
            const size_t actual = RKAudioRingRead(port->ring, frames, chunk);
            for (size_t i = 0; i < actual; ++i) {
                first[planar ? offset + i : 2 * (offset + i)] = frames[i].left;
                if (planar) second[offset + i] = frames[i].right;
                else first[2 * (offset + i) + 1] = frames[i].right;
            }
        } else {
            for (size_t i = 0; i < chunk; ++i) {
                frames[i].left = first[planar ? offset + i : 2 * (offset + i)];
                frames[i].right = planar ? second[offset + i] : first[2 * (offset + i) + 1];
            }
            RKAudioRingWrite(port->ring, frames, chunk);
        }
        offset += chunk;
    }
    return noErr;
}

@implementation RKAudioSession {
    NSString *_recordPath;
    NSString *_playPath;
    NSString *_captureUID;
    NSString *_playbackUID;
    BOOL _native;
    BOOL _nativePlaybackPrimed;
    BOOL _nativeWasActive;
    unsigned _sampleRate;
    BOOL _standardPlaybackMargin;
    BOOL _hasDiagnosticBaseline;
    uint64_t _baselineInputGaps, _baselineOutputGaps;
    RKAudioAdaptiveReader _playbackReader;
    uint64_t _usbInputErrors, _usbOutputErrors, _usbScheduleErrors;
    uint64_t _recoveries, _lastStats, _codecEmptyWhileActive, _previousCodecEmpty;
    uint64_t _testRecoveries;
    dispatch_queue_t _diagnosticQueue;
    NSString *_diagnosticPath;
    RKNativeConnection _nativeConnection;
    IOUSBHostInterface *_audioInterface;
    NSMutableData *_inputData[TransferSlots], *_inputDescriptors[TransferSlots];
    NSMutableData *_outputData[TransferSlots], *_outputDescriptors[TransferSlots];
    BOOL _outputPending[TransferSlots];
    int64_t _minimumLead;
    uint64_t _lateBatches;
    IOUSBHostPipe *_inputPipe;
    IOUSBHostPipe *_outputPipe;
    dispatch_queue_t _queue;
    RKAudioCodec _codec;
    RKAudioRing _capture;
    RKAudioRing _playback;
    ExtAudioFileRef _recordFile;
    ExtAudioFileRef _playFile;
    AudioDeviceID _captureDevice;
    AudioDeviceID _playbackDevice;
    AudioDeviceIOProcID _captureProc;
    AudioDeviceIOProcID _playbackProc;
    BOOL _captureStarted;
    BOOL _playbackStarted;
    RKAudioPort _capturePort;
    RKAudioPort _playbackPort;
    BOOL _running;
    BOOL _reportedFirstAudio;
    unsigned _badBatches;
    uint64_t _generation;
    uint64_t _nextCompletedFrame;
    uint64_t _lastUSBProgress;
    uint32_t _inputPacketSize;
    uint32_t _outputPacketSize;
    BOOL _playEOF;
    void (^_status)(NSString *);
}

+ (int)listCoreAudioDevices
{
    AudioObjectPropertyAddress address = {kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    OSStatus result = AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, NULL, &size);
    if (result != noErr) {
        fprintf(stderr, "Unable to enumerate Core Audio devices (%d)\n", (int)result);
        return 1;
    }
    if (size == 0) return 0;
    AudioDeviceID *devices = malloc(size);
    if (!devices) return 1;
    result = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, devices);
    if (result != noErr) { free(devices); return 1; }
    for (unsigned i = 0; i < size / sizeof(AudioDeviceID); ++i) {
        CFStringRef uid = NULL;
        CFStringRef name = NULL;
        UInt32 valueSize = sizeof(uid);
        address.mSelector = kAudioDevicePropertyDeviceUID;
        if (AudioObjectGetPropertyData(devices[i], &address, 0, NULL, &valueSize, &uid) != noErr || !uid)
            continue;
        valueSize = sizeof(name);
        address.mSelector = kAudioObjectPropertyName;
        AudioObjectGetPropertyData(devices[i], &address, 0, NULL, &valueSize, &name);
        NSString *deviceName = name ? (__bridge NSString *)name : @"Unnamed device";
        printf("%s\n  UID: %s\n  44.1 kHz stereo float: input=%s output=%s\n",
            deviceName.UTF8String, ((__bridge NSString *)uid).UTF8String,
            isStereoFloatDevice(devices[i], kAudioDevicePropertyScopeInput) ? "yes" : "no",
            isStereoFloatDevice(devices[i], kAudioDevicePropertyScopeOutput) ? "yes" : "no");
        if (name) CFRelease(name);
        CFRelease(uid);
    }
    free(devices);
    return 0;
}

+ (instancetype)sessionFromArguments:(NSArray<NSString *> *)arguments error:(NSError **)error
{
    RKAudioSession *session = [self new];
    BOOL midiOnly = [arguments containsObject:@"--midi-only"];
    BOOL requestedNative = [arguments containsObject:@"--audio-native"];
    for (NSUInteger i = 1; i < arguments.count; ++i) {
        NSString *argument = arguments[i];
        if (![argument isEqualToString:@"--audio-record"] &&
            ![argument isEqualToString:@"--audio-play"] &&
            ![argument isEqualToString:@"--audio-capture-device"] &&
            ![argument isEqualToString:@"--audio-playback-device"]) continue;
        if (++i == arguments.count || [arguments[i] hasPrefix:@"--"]) {
            if (error) *error = [NSError errorWithDomain:@"Rig Kontrol 2 Audio" code:1
                userInfo:@{NSLocalizedDescriptionKey:[NSString stringWithFormat:@"Missing value for %@", argument]}];
            return nil;
        }
        if ([argument isEqualToString:@"--audio-record"]) session->_recordPath = arguments[i];
        else if ([argument isEqualToString:@"--audio-play"]) session->_playPath = arguments[i];
        else if ([argument isEqualToString:@"--audio-capture-device"]) session->_captureUID = arguments[i];
        else session->_playbackUID = arguments[i];
    }
    const BOOL otherRoute = session->_recordPath || session->_playPath || session->_captureUID || session->_playbackUID;
    if (midiOnly && !otherRoute && !requestedNative) return nil;
    session->_native = requestedNative || !otherRoute;
    if ((session->_native && otherRoute) || (midiOnly && (session->_native || otherRoute))) {
        if (error) *error = [NSError errorWithDomain:@"Rig Kontrol 2 Audio" code:3
            userInfo:@{NSLocalizedDescriptionKey:@"Choose native audio, file/loopback audio, or MIDI-only mode."}];
        return nil;
    }
    if ((session->_recordPath && session->_captureUID) || (session->_playPath && session->_playbackUID) ||
        (session->_captureUID && [session->_captureUID isEqualToString:session->_playbackUID])) {
        if (error) *error = [NSError errorWithDomain:@"Rig Kontrol 2 Audio" code:2
            userInfo:@{NSLocalizedDescriptionKey:@"Choose one sink and one source. Use distinct Core Audio devices to avoid feedback."}];
        return nil;
    }
    session->_queue = dispatch_queue_create("org.rigkontrol2.audio.usb", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    if (session->_native) {
        session->_diagnosticQueue = dispatch_queue_create("org.rigkontrol2.audio.diagnostics", DISPATCH_QUEUE_SERIAL);
        NSString *directory = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/Rig Kontrol 2 Bridge"];
        [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:nil];
        session->_diagnosticPath = [directory stringByAppendingPathComponent:@"Audio Diagnostics.csv"];
        [@"uptime_ns,active,usb_input_errors,usb_output_errors,usb_schedule_errors,recoveries,test_recoveries,codec_empty_active,hal_input_missing,hal_input_dropped,output_missing,output_dropped,capture_frames,playback_frames,capture_depth,playback_depth,local_playback_depth,capture_ppm,playback_ppm,host_callback_frames,standard_playback_margin,min_usb_lead_ms,near_deadline_batches,sample_rate\n"
            writeToFile:session->_diagnosticPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
    return session;
}

- (unsigned)prepareRate
{
    _sampleRate = RKAudioRate;
    if (_native) {
        RKNativeConnection control;
        if (!RKNativeConnect(&control, "bridge")) return 0;
        _sampleRate = atomic_load(&control.memory->requestedRate);
        RKNativeDisconnect(&control);
    }
    return _sampleRate;
}

- (BOOL)rateChanged
{
    return _nativeConnection.memory && atomic_load(&_nativeConnection.memory->requestedRate) != _sampleRate;
}

- (NSString *)openRoutes
{
    if (_native) {
        if (!RKNativeConnect(&_nativeConnection, "bridge"))
            return @"Native audio driver service unavailable. Check the driver installation.";
        _nativePlaybackPrimed = NO;
        _nativeWasActive = NO;
        RKAudioAdaptiveReset(&_playbackReader);
        _playbackReader.sampleRate = _sampleRate;
        RKNativeMemory *shared = _nativeConnection.memory;
        if (atomic_load(&shared->requestedRate) != _sampleRate) return @"Audio rate changed during setup.";
        if (!_hasDiagnosticBaseline) {
            _baselineInputGaps = atomic_load(&shared->inputMissingFrames) + atomic_load(&shared->inputDroppedFrames);
            _baselineOutputGaps = atomic_load(&shared->outputMissingFrames) + atomic_load(&shared->outputDroppedFrames);
            _hasDiagnosticBaseline = YES;
        }
        atomic_store(&shared->bridgeConnected, false);
        atomic_fetch_add(&shared->streamEpoch, 1);
        RKAudioFrame stale[256];
        while (RKAudioRingRead(&shared->playback, stale, 256)) {}
        return nil;
    }
    AudioStreamBasicDescription client = floatFormat();
    OSStatus result;
    if (_recordPath) {
        AudioStreamBasicDescription wave = {.mSampleRate = RKAudioRate, .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
            .mBytesPerPacket = 6, .mFramesPerPacket = 1, .mBytesPerFrame = 6,
            .mChannelsPerFrame = 2, .mBitsPerChannel = 24};
        NSURL *url = [NSURL fileURLWithPath:_recordPath.stringByStandardizingPath];
        result = ExtAudioFileCreateWithURL((__bridge CFURLRef)url, kAudioFileWAVEType, &wave,
                                           NULL, 0, &_recordFile);
        if (result != noErr) return audioError(@"Create recording (choose a new filename)", result);
        result = ExtAudioFileSetProperty(_recordFile, kExtAudioFileProperty_ClientDataFormat, sizeof(client), &client);
        if (result != noErr) return audioError(@"Set recording format", result);
        result = ExtAudioFileWriteAsync(_recordFile, 0, NULL);
        if (result != noErr) return audioError(@"Initialize recording", result);
    }
    if (_playPath) {
        NSURL *url = [NSURL fileURLWithPath:_playPath.stringByStandardizingPath];
        result = ExtAudioFileOpenURL((__bridge CFURLRef)url, &_playFile);
        if (result != noErr) return audioError(@"Open playback file", result);
        result = ExtAudioFileSetProperty(_playFile, kExtAudioFileProperty_ClientDataFormat, sizeof(client), &client);
        if (result != noErr) return audioError(@"Set playback format", result);
    }
    if (_captureUID) {
        _captureDevice = deviceForUID(_captureUID);
        if (!_captureDevice || !isStereoFloatDevice(_captureDevice, kAudioDevicePropertyScopeOutput))
            return @"Capture destination must be a 44.1 kHz stereo float Core Audio output.";
        _capturePort = (RKAudioPort){&_capture, true};
        result = AudioDeviceCreateIOProcID(_captureDevice, audioPortIO, &_capturePort, &_captureProc);
        if (result != noErr) return audioError(@"Create Core Audio capture route", result);
        result = AudioDeviceStart(_captureDevice, _captureProc);
        if (result != noErr) return audioError(@"Start Core Audio capture route", result);
        _captureStarted = YES;
    }
    if (_playbackUID) {
        _playbackDevice = deviceForUID(_playbackUID);
        if (!_playbackDevice || !isStereoFloatDevice(_playbackDevice, kAudioDevicePropertyScopeInput))
            return @"Playback source must be a 44.1 kHz stereo float Core Audio input.";
        _playbackPort = (RKAudioPort){&_playback, false};
        result = AudioDeviceCreateIOProcID(_playbackDevice, audioPortIO, &_playbackPort, &_playbackProc);
        if (result != noErr) return audioError(@"Create Core Audio playback route", result);
        result = AudioDeviceStart(_playbackDevice, _playbackProc);
        if (result != noErr) return audioError(@"Start Core Audio playback route", result);
        _playbackStarted = YES;
    }
    return nil;
}

- (void)publishDiagnostics:(RKNativeMemory *)shared active:(BOOL)active force:(BOOL)force
{
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!force && now - _lastStats < 1000000000ull) return;
    _lastStats = now;
    const uint64_t inputMissing = atomic_load(&shared->inputMissingFrames);
    const uint64_t inputDropped = atomic_load(&shared->inputDroppedFrames);
    const uint64_t outputMissing = atomic_load(&shared->outputMissingFrames);
    const uint64_t outputDropped = atomic_load(&shared->outputDroppedFrames);
    const uint32_t callbackFrames = atomic_load(&shared->playbackCallbackFrames);
    const BOOL standardMargin = _standardPlaybackMargin || callbackFrames > 128;
    NSString *line = [NSString stringWithFormat:@"%llu,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%zu,%zu,%zu,%d,%d,%u,%d,%lld,%llu,%u\n",
        now, active, _usbInputErrors, _usbOutputErrors, _usbScheduleErrors, _recoveries, _testRecoveries,
        _codecEmptyWhileActive, inputMissing, inputDropped, outputMissing, outputDropped,
        atomic_load(&shared->captureFrames), atomic_load(&shared->playbackFrames),
        RKAudioRingAvailable(&shared->capture), RKAudioRingAvailable(&shared->playback),
        RKAudioRingAvailable(&_playback), atomic_load(&shared->captureRatePPM),
        atomic_load(&shared->playbackRatePPM), callbackFrames, standardMargin, _minimumLead, _lateBatches, _sampleRate];
    _minimumLead = INT64_MAX;
    NSString *path = _diagnosticPath;
    dispatch_async(_diagnosticQueue, ^{
        FILE *file = fopen(path.fileSystemRepresentation, "a");
        if (file) { fputs(line.UTF8String, file); fclose(file); }
    });
    if (_running && _reportedFirstAudio) {
        _status([NSString stringWithFormat:@"Native %g kHz · %@ · recoveries %llu\nUSB errors %llu · Buffer gaps I %llu / O %llu",
            _sampleRate / 1000.0, standardMargin ? @"Standard" : @"Low latency", _recoveries,
            _usbInputErrors + _usbOutputErrors + _usbScheduleErrors,
            inputMissing + inputDropped - _baselineInputGaps,
            outputMissing + outputDropped - _baselineOutputGaps + _codecEmptyWhileActive]);
    }
}

- (void)serviceNative
{
    RKNativeMemory *shared = _nativeConnection.memory;
    if (!shared) return;
    RKAudioFrame frames[256];
    size_t count;
    const bool active = atomic_load_explicit(&shared->driverRunning, memory_order_acquire) &&
        atomic_load(&shared->requestedRate) == _sampleRate;
    if (active && _nativeWasActive && _nativePlaybackPrimed) {
        uint64_t gaps = _codec.emptyPlaybackFrames - _previousCodecEmpty;
        _codecEmptyWhileActive += gaps;
        if (gaps) _standardPlaybackMargin = YES;
    }
    _previousCodecEmpty = _codec.emptyPlaybackFrames;
    _nativeWasActive = active;
    const bool captureActive = active && RKCaptureActive(atomic_load(&shared->lastCaptureReadNS),
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    while ((count = RKAudioRingRead(&_capture, frames, 256))) {
        if (captureActive) {
            size_t written = RKAudioRingWrite(&shared->capture, frames, count);
            atomic_fetch_add(&shared->captureFrames, written);
            atomic_fetch_add(&shared->inputDroppedFrames, count - written);
        }
    }
    if (!active) {
        while (RKAudioRingRead(&shared->playback, frames, 256)) {}
        while (RKAudioRingRead(&_playback, frames, 256)) {}
        _nativePlaybackPrimed = NO;
        RKAudioAdaptiveReset(&_playbackReader);
        _playbackReader.sampleRate = _sampleRate;
        [self publishDiagnostics:shared active:NO force:NO];
        return;
    }

    // The host supplies blocks, while the USB device consumes irregular
    // microframe packets. Keep USB-side headroom and match their mean rates.
    size_t callbackFrames = atomic_load(&shared->playbackCallbackFrames);
    if (!callbackFrames) callbackFrames = 512;
    // Low-latency playback profile. If the host or USB source starves,
    // restore the validated 0.5.1 headroom for the rest of this launch.
    const BOOL standardMargin = _standardPlaybackMargin || callbackFrames > 128;
    const size_t margin = standardMargin ? 384 : (callbackFrames == 64 && _sampleRate == RKAudioRate ? 112 : 128);
    const size_t localTarget = standardMargin ? 256 : 96;
    const size_t target = callbackFrames / 2 + margin;
    const size_t primeThreshold = callbackFrames + margin;
    size_t pending = RKAudioRingAvailable(&shared->playback);
    size_t local = RKAudioRingAvailable(&_playback);
    // A new host can deliver its first few callbacks in bursts. Start with
    // extra reserve, then let the rate controller settle to the normal target.
    const size_t startupReserve = standardMargin ? 0 : 384;
    if (!_nativePlaybackPrimed && pending >= primeThreshold + startupReserve) {
        // Discard only the pre-roll before the first audible frame. Avoid
        // carrying a large startup surplus into the drift controller.
        if (startupReserve) {
            size_t preRoll = pending - primeThreshold;
            while (preRoll) {
                size_t read = RKAudioRingRead(&shared->playback, frames, MIN(preRoll, 256));
                if (!read) break;
                preRoll -= read;
            }
        }
        _nativePlaybackPrimed = YES;
    }
    if (_nativePlaybackPrimed && local < localTarget) {
        count = localTarget - local;
        RKAudioReadResult result = RKAudioAdaptiveRead(&_playbackReader, &shared->playback,
            frames, count, target, primeThreshold);
        RKAudioRingWrite(&_playback, frames, count);
        atomic_fetch_add(&shared->outputMissingFrames, result.missing);
        atomic_fetch_add(&shared->outputDroppedFrames, result.discarded);
        if (result.missing || result.discarded) _standardPlaybackMargin = YES;
        atomic_fetch_add(&shared->playbackFrames, count - result.missing);
        atomic_store(&shared->playbackRatePPM, (int32_t)lrint((_playbackReader.rate - 1.0) * 1000000.0));
    }
    [self publishDiagnostics:shared active:YES force:NO];
}

- (void)serviceFiles
{
    if (_native) {
        [self serviceNative];
        return;
    }
    RKAudioFrame frames[256];
    if (!_captureUID) {
        size_t count;
        while ((count = RKAudioRingRead(&_capture, frames, 256))) {
            if (_recordFile) {
                AudioBufferList list = {.mNumberBuffers = 1,
                    .mBuffers = {{2, (UInt32)(count * sizeof(RKAudioFrame)), frames}}};
                OSStatus result = ExtAudioFileWriteAsync(_recordFile, (UInt32)count, &list);
                if (result != noErr) {
                    _running = NO;
                    _status(audioError(@"Record write failed", result));
                    return;
                }
            }
        }
    }
    if (_playFile && !_playEOF && RKAudioRingAvailable(&_playback) < 1024) {
        UInt32 count = 256;
        AudioBufferList list = {.mNumberBuffers = 1, .mBuffers = {{2, sizeof(frames), frames}}};
        OSStatus result = ExtAudioFileRead(_playFile, &count, &list);
        if (result != noErr) {
            _running = NO;
            _status(audioError(@"Playback read failed", result));
        } else if (count > 0) {
            RKAudioRingWrite(&_playback, frames, count);
        } else {
            _playEOF = YES;
        }
    }
}

- (NSString *)startWithInterface:(IOUSBHostInterface *)interface alignment:(unsigned)alignment
                          status:(void (^)(NSString *))status
{
    _status = [status copy];
    if (!RKAudioCodecInit(&_codec, alignment)) return @"Unsupported audio wire format.";
    RKAudioRingInit(&_capture);
    RKAudioRingInit(&_playback);
    _previousCodecEmpty = 0;
    _reportedFirstAudio = NO;
    _badBatches = 0;
    _playEOF = NO;
    NSError *error = nil;
    _audioInterface = interface;
    _minimumLead = INT64_MAX;
    for (unsigned i = 0; i < TransferSlots; ++i) {
        _inputData[i] = [NSMutableData dataWithLength:BatchTransactions * RKAudioPacketMax];
        _outputData[i] = [NSMutableData dataWithLength:BatchTransactions * RKAudioPacketMax];
        _inputDescriptors[i] = [NSMutableData dataWithLength:BatchTransactions * sizeof(IOUSBHostIsochronousTransaction)];
        _outputDescriptors[i] = [NSMutableData dataWithLength:BatchTransactions * sizeof(IOUSBHostIsochronousTransaction)];
        _outputPending[i] = NO;
    }
    _inputPipe = [interface copyPipeWithAddress:0x82 error:&error];
    _outputPipe = _inputPipe ? [interface copyPipeWithAddress:0x06 error:&error] : nil;
    if (!_outputPipe) return [NSString stringWithFormat:@"Audio USB endpoints unavailable: %@", error.localizedDescription];
    const IOUSBHostIOSourceDescriptors *inDescriptor = _inputPipe.descriptors;
    const IOUSBHostIOSourceDescriptors *outDescriptor = _outputPipe.descriptors;
    if (!inDescriptor || !outDescriptor ||
        (inDescriptor->descriptor.bmAttributes & 3) != 1 ||
        (outDescriptor->descriptor.bmAttributes & 3) != 1 ||
        inDescriptor->descriptor.bInterval != 1 || outDescriptor->descriptor.bInterval != 1)
        return @"Expected high-speed isochronous audio endpoints with one microframe interval.";
    _inputPacketSize = MIN((uint32_t)(inDescriptor->descriptor.wMaxPacketSize & 0x7ff), RKAudioPacketMax);
    _outputPacketSize = MIN((uint32_t)(outDescriptor->descriptor.wMaxPacketSize & 0x7ff), RKAudioPacketMax);
    if (_inputPacketSize < RKAudioPacketRequest(alignment, _sampleRate) ||
        _outputPacketSize < RKAudioPacketRequest(alignment, _sampleRate))
        return @"Audio endpoint maximum packet size is smaller than the proposed stream.";
    NSString *routeError = [self openRoutes];
    if (routeError) { [self stop]; return routeError; }

    __block BOOL submitted = YES;
    dispatch_sync(_queue, ^{
        ++self->_generation;
        self->_running = YES;
        // Pre-buffer file playback before the USB exchange begins.
        for (unsigned i = 0; i < 4; ++i) [self serviceFiles];
        const uint64_t first = [interface frameNumberWithTime:NULL] + 24;
        self->_nextCompletedFrame = first;
        self->_lastUSBProgress = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned batch = 0; batch < InputBatches && self->_running; ++batch)
            [self queueInputAt:first + batch];
        submitted = self->_running;
    });
    if (!submitted) { [self stop]; return @"Could not schedule USB audio transfers."; }
    return nil;
}

- (void)streamFailed:(NSString *)message
{
    _running = NO;
    if (_nativeConnection.memory) {
        atomic_store_explicit(&_nativeConnection.memory->bridgeConnected, false, memory_order_release);
        [self publishDiagnostics:_nativeConnection.memory active:NO force:YES];
    }
    _status(message);
}

- (void)queueInputAt:(uint64_t)frame
{
    if (!_running) return;
    const unsigned slot = frame % TransferSlots;
    NSMutableData *data = _inputData[slot];
    NSMutableData *descriptors = _inputDescriptors[slot];
    memset(descriptors.mutableBytes, 0, descriptors.length);
    IOUSBHostIsochronousTransaction *transactions = descriptors.mutableBytes;
    for (unsigned i = 0; i < BatchTransactions; ++i) {
        transactions[i].requestCount = _inputPacketSize;
        transactions[i].offset = i * RKAudioPacketMax;
    }
    const uint64_t generation = _generation;
    NSError *error = nil;
    BOOL queued = [_inputPipe enqueueIORequestWithData:data transactionList:transactions
        transactionListCount:BatchTransactions firstFrameNumber:frame
        options:IOUSBHostIsochronousTransferOptionsNone error:&error
        completionHandler:^(IOReturn result, IOUSBHostIsochronousTransaction *completed) {
            (void)completed;
            if (generation == self->_generation)
                [self handleInput:data descriptors:descriptors frame:frame result:result];
        }];
    if (!queued) {
        ++_usbScheduleErrors;
        [self streamFailed:[NSString stringWithFormat:@"Schedule USB input failed: %@", error.localizedDescription]];
    }
}

- (void)handleInput:(NSData *)data descriptors:(NSData *)descriptors frame:(uint64_t)frame result:(IOReturn)result
{
    if (!_running) return;
    _lastUSBProgress = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (frame != _nextCompletedFrame++) {
        ++_usbInputErrors;
        [self streamFailed:@"USB audio completed out of order."];
        return;
    }
    const IOUSBHostIsochronousTransaction *input = descriptors.bytes;
    const unsigned slot = frame % TransferSlots;
    if (_outputPending[slot]) {
        ++_usbScheduleErrors;
        [self streamFailed:@"USB playback slot still busy."];
        return;
    }
    NSMutableData *outputData = _outputData[slot];
    NSMutableData *outputDesc = _outputDescriptors[slot];
    memset(outputDesc.mutableBytes, 0, outputDesc.length);
    IOUSBHostIsochronousTransaction *output = outputDesc.mutableBytes;
    BOOL valid = result == kIOReturnSuccess;
    unsigned goodPackets = 0;
    for (unsigned i = 0; i < BatchTransactions; ++i) {
        const size_t length = input[i].completeCount;
        output[i].offset = i * RKAudioPacketMax;
        if (input[i].status != kIOReturnSuccess || length > _inputPacketSize || length > _outputPacketSize) {
            ++_usbInputErrors;
            valid = NO;
            continue;
        }
        if (!length) continue;
        const uint8_t *bytes = (const uint8_t *)data.bytes + input[i].offset;
        uint8_t *out = (uint8_t *)outputData.mutableBytes + output[i].offset;
        if (!RKAudioDecode(&_codec, bytes, length, &_capture) ||
            !RKAudioEncode(&_codec, out, length, &_playback)) {
            ++_usbInputErrors;
            [self streamFailed:@"Audio packet framing mismatch."];
            return;
        }
        output[i].requestCount = (uint32_t)length;
        ++goodPackets;
    }
    if (!valid && _native) {
        if (result != kIOReturnSuccess) ++_usbInputErrors;
        [self streamFailed:@"USB input transaction failed."];
        return;
    }
    if (valid && goodPackets) _badBatches = 0;
    else if (++_badBatches >= 8) {
        ++_usbInputErrors;
        [self streamFailed:@"USB audio stopped after repeated missing or failed packets."];
        return;
    }
    if (goodPackets) {
        if (!_reportedFirstAudio) {
            _reportedFirstAudio = YES;
            if (_nativeConnection.memory) {
                atomic_store(&_nativeConnection.memory->streamingRate, _sampleRate);
                atomic_store_explicit(&_nativeConnection.memory->bridgeConnected, true, memory_order_release);
                _status([NSString stringWithFormat:@"Native %g kHz audio connected · 2 inputs / 2 outputs.", _sampleRate / 1000.0]);
            } else {
                _status(@"Experimental 44.1 kHz audio packets received.");
            }
        }
        NSError *error = nil;
        const uint64_t generation = _generation;
        const uint64_t deadline = frame + OutputDelayMilliseconds;
        const int64_t lead = (int64_t)deadline - (int64_t)[_audioInterface frameNumberWithTime:NULL];
        _minimumLead = MIN(_minimumLead, lead);
        if (lead <= 1) ++_lateBatches;
        _outputPending[slot] = YES;
        BOOL queued = [_outputPipe enqueueIORequestWithData:outputData transactionList:output
            transactionListCount:BatchTransactions firstFrameNumber:deadline
            options:IOUSBHostIsochronousTransferOptionsNone error:&error
            completionHandler:^(IOReturn status, IOUSBHostIsochronousTransaction *done) {
                BOOL failed = status != kIOReturnSuccess;
                for (unsigned i = 0; done && i < BatchTransactions; ++i)
                    if (done[i].requestCount && (done[i].status != kIOReturnSuccess ||
                                              done[i].completeCount != done[i].requestCount))
                        failed = YES;
                // Keep the transfer's backing allocations alive until completion.
                (void)outputData.length; (void)outputDesc.length;
                if (generation != self->_generation) return;
                self->_outputPending[slot] = NO;
                if (self->_running && failed) {
                    ++self->_usbOutputErrors;
                    [self streamFailed:audioError(@"USB audio output transaction failed", status)];
                }
            }];
        if (!queued) {
            ++_usbScheduleErrors;
            [self streamFailed:[NSString stringWithFormat:@"Schedule USB output failed: %@", error.localizedDescription]];
        }
    }
    [self serviceFiles];
    if (_running) [self queueInputAt:frame + InputBatches];
}

- (dispatch_queue_t)usbQueue { return _queue; }
- (BOOL)usesNativeAudio { return _native; }

- (void)requestRecovery
{
    if (!_native) return;
    dispatch_async(_queue, ^{
        if (!self->_running) return;
        ++self->_testRecoveries;
        [self streamFailed:@"Audio recovery requested."];
    });
}

- (void)noteRecovery
{
    if (!_native) return;
    dispatch_sync(_queue, ^{ ++self->_recoveries; });
}

- (BOOL)isStreaming
{
    __block BOOL running;
    dispatch_sync(_queue, ^{
        if (self->_running && self->_native &&
            clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - self->_lastUSBProgress > 1000000000ull) {
            ++self->_usbInputErrors;
            [self streamFailed:@"USB audio transfer watchdog expired."];
        }
        running = self->_running;
    });
    return running;
}

- (void)stop
{
    if (!_queue) return;
    dispatch_sync(_queue, ^{
        if (self->_nativeConnection.memory) {
            atomic_store_explicit(&self->_nativeConnection.memory->bridgeConnected, false, memory_order_release);
            atomic_fetch_add(&self->_nativeConnection.memory->streamEpoch, 1);
        }
        ++self->_generation;
        self->_running = NO;
    });
    [_inputPipe abortWithOption:IOUSBHostAbortOptionSynchronous error:nil];
    [_outputPipe abortWithOption:IOUSBHostAbortOptionSynchronous error:nil];
    if (_captureStarted) AudioDeviceStop(_captureDevice, _captureProc);
    if (_playbackStarted) AudioDeviceStop(_playbackDevice, _playbackProc);
    if (_captureProc) AudioDeviceDestroyIOProcID(_captureDevice, _captureProc);
    if (_playbackProc) AudioDeviceDestroyIOProcID(_playbackDevice, _playbackProc);
    _captureStarted = _playbackStarted = NO;
    _captureProc = _playbackProc = NULL;
    dispatch_sync(_queue, ^{
        // Drain the captured frames before closing the WAV header.
        if (self->_recordFile) {
            [self serviceFiles];
            ExtAudioFileDispose(self->_recordFile);
            self->_recordFile = NULL;
        }
        if (self->_playFile) {
            ExtAudioFileDispose(self->_playFile);
            self->_playFile = NULL;
        }
    });
    if (_nativeConnection.memory) RKNativeDisconnect(&_nativeConnection);
    _inputPipe = _outputPipe = nil;
    _audioInterface = nil;
}
@end
