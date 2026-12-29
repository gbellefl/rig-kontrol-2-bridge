#include "RKNativeIPC.h"
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <math.h>
#include <string.h>

enum { PluginID = kAudioObjectPlugInObject, DeviceID = 2, InputID = 3, OutputID = 4,
       TimestampPeriod = 16384, CaptureTarget = 384, InitialBufferSize = 256 };

static AudioServerPlugInDriverInterface driverInterface;
static AudioServerPlugInDriverInterface *driverPointer = &driverInterface;
static _Atomic uint32_t references = 1;
static _Atomic uint32_t runningClients;
static _Atomic uint32_t bufferSize = InitialBufferSize;
static _Atomic bool inputActive = true, outputActive = true;
static _Atomic uint64_t startHostTime, clockSeed;
static double ticksPerSecond;
static _Atomic uint32_t sampleRate = RKAudioRate;
static const AudioValueRange availableRates[] = {
    {RKAudioRate, RKAudioRate}, {RKAudioRate48, RKAudioRate48}
};
static AudioServerPlugInHostRef host;
static RKNativeConnection broker;
static pthread_mutex_t controlLock = PTHREAD_MUTEX_INITIALIZER;
static RKAudioAdaptiveReader captureReader;
static uint64_t captureEpoch;
static bool captureNeedsHeadroom;
static unsigned captureWarmup;
static size_t previousCaptureDepth;

static void resetCapture(void)
{
    RKAudioAdaptiveReset(&captureReader);
    captureReader.sampleRate = atomic_load(&sampleRate);
    captureWarmup = 0;
    previousCaptureDepth = 0;
}

// Keep the output silent until capture has filled across several callbacks.
// Only the HAL consumer advances the read index. Trim startup audio before
// the first fade-in, leaving the usual steady-state latency target.
static bool primeCapture(RKAudioRing *ring, size_t target)
{
    const size_t depth = RKAudioRingAvailable(ring);
    if (depth > previousCaptureDepth) {
        if (captureWarmup < 6) ++captureWarmup;
    } else {
        captureWarmup = 0;
    }
    previousCaptureDepth = depth;
    if (captureWarmup < 6 || depth < target + 384) return false;
    atomic_fetch_add_explicit(&ring->read, depth - target, memory_order_release);
    return true;
}

static AudioStreamBasicDescription streamFormat(void)
{
    return (AudioStreamBasicDescription){
        .mSampleRate = atomic_load(&sampleRate), .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
        .mBytesPerPacket = 8, .mFramesPerPacket = 1, .mBytesPerFrame = 8,
        .mChannelsPerFrame = 2, .mBitsPerChannel = 32
    };
}

static HRESULT query(void *driver, REFIID requested, LPVOID *out)
{
    (void)driver;
    if (!out) return E_POINTER;
    *out = NULL;
    CFUUIDRef uuid = CFUUIDCreateFromUUIDBytes(NULL, requested);
    bool valid = uuid && (CFEqual(uuid, IUnknownUUID) || CFEqual(uuid, kAudioServerPlugInDriverInterfaceUUID));
    if (uuid) CFRelease(uuid);
    if (!valid) return E_NOINTERFACE;
    atomic_fetch_add(&references, 1);
    *out = &driverPointer;
    return S_OK;
}
static ULONG addRef(void *driver) { (void)driver; return atomic_fetch_add(&references, 1) + 1; }
static ULONG releaseRef(void *driver)
{
    (void)driver;
    uint32_t current = atomic_load(&references);
    while (current && !atomic_compare_exchange_weak(&references, &current, current - 1)) {}
    return current ? current - 1 : 0;
}
static OSStatus initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef h)
{
    (void)d;
    host = h;
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    ticksPerSecond = 1.0e9 * timebase.denom / timebase.numer;
    // The broker may be installed before the bridge is started. The device is
    // published even if the broker is temporarily unavailable.
    if (RKNativeConnect(&broker, "driver"))
        atomic_store(&broker.memory->requestedRate, atomic_load(&sampleRate));
    return noErr;
}
static OSStatus createDevice(AudioServerPlugInDriverRef d, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo *client, AudioObjectID *out)
{ (void)d; (void)description; (void)client; (void)out; return kAudioHardwareUnsupportedOperationError; }
static OSStatus destroyDevice(AudioServerPlugInDriverRef d, AudioObjectID object)
{ (void)d; (void)object; return kAudioHardwareUnsupportedOperationError; }
static OSStatus deviceClient(AudioServerPlugInDriverRef d, AudioObjectID object,
                             const AudioServerPlugInClientInfo *client)
{ (void)d; (void)client; return object == DeviceID ? noErr : kAudioHardwareBadDeviceError; }
static OSStatus requestRate(Float64 rate)
{
    if (rate != RKAudioRate && rate != RKAudioRate48)
        return kAudioHardwareUnsupportedOperationError;
    if (rate == atomic_load(&sampleRate)) return noErr;
    if (!host) return kAudioHardwareIllegalOperationError;
    return host->RequestDeviceConfigurationChange(host, DeviceID, (UInt64)rate, NULL);
}

static OSStatus configuration(AudioServerPlugInDriverRef d, AudioObjectID object, UInt64 action, void *info)
{
    (void)d; (void)info;
    if (object != DeviceID) return kAudioHardwareBadDeviceError;
    if (action != RKAudioRate && action != RKAudioRate48)
        return kAudioHardwareUnsupportedOperationError;
    pthread_mutex_lock(&controlLock);
    atomic_store(&sampleRate, (uint32_t)action);
    atomic_store(&startHostTime, mach_absolute_time());
    atomic_fetch_add(&clockSeed, 1);
    if (broker.memory) atomic_store(&broker.memory->requestedRate, (uint32_t)action);
    pthread_mutex_unlock(&controlLock);
    return noErr;
}

static OSStatus abortConfiguration(AudioServerPlugInDriverRef d, AudioObjectID object, UInt64 action, void *info)
{
    (void)d; (void)action; (void)info;
    return object == DeviceID ? noErr : kAudioHardwareBadDeviceError;
}

static bool isObject(AudioObjectID object) { return object >= PluginID && object <= OutputID; }
static bool isDeviceScope(AudioObjectPropertyScope scope)
{
    return scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeWildcard || scope == kAudioObjectPropertyScopeInput ||
           scope == kAudioObjectPropertyScopeOutput;
}
static UInt32 objectCount(AudioObjectID object, AudioObjectPropertyScope scope)
{
    if (object == PluginID) return (scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeWildcard) ? 1 : 0;
    if (object == DeviceID) {
        if (scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeWildcard) return 2;
        return isDeviceScope(scope) ? 1 : 0;
    }
    return 0;
}

static UInt32 propertySize(AudioObjectID object, const AudioObjectPropertyAddress *a)
{
    if (!isObject(object) || !isDeviceScope(a->mScope)) return UINT32_MAX;
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
            return sizeof(UInt32);
        case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer:
            return sizeof(CFStringRef);
        case kAudioObjectPropertyOwnedObjects:
            return objectCount(object, a->mScope) * sizeof(AudioObjectID);
        default: break;
    }
    if (object == PluginID) {
        switch (a->mSelector) {
            case kAudioPlugInPropertyBundleID: case kAudioPlugInPropertyResourceBundle: return sizeof(CFStringRef);
            case kAudioPlugInPropertyDeviceList: case kAudioPlugInPropertyTranslateUIDToDevice: return sizeof(AudioObjectID);
            case kAudioPlugInPropertyBoxList: case kAudioPlugInPropertyClockDeviceList: return 0;
            case kAudioPlugInPropertyTranslateUIDToBox: case kAudioPlugInPropertyTranslateUIDToClockDevice: return sizeof(AudioObjectID);
            default: return UINT32_MAX;
        }
    }
    if (object == DeviceID) {
        switch (a->mSelector) {
            case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID:
            case kAudioDevicePropertyConfigurationApplication: case kAudioObjectPropertyModelName:
            case kAudioObjectPropertyElementName: return sizeof(CFStringRef);
            case kAudioDevicePropertyRelatedDevices: return sizeof(AudioObjectID);
            case kAudioDevicePropertyStreams: return objectCount(object, a->mScope) * sizeof(AudioObjectID);
            case kAudioObjectPropertyControlList: return 0;
            case kAudioDevicePropertyTransportType: case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive: case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice: case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency: case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod:
            case kAudioDevicePropertyClockAlgorithm: case kAudioDevicePropertyClockIsStable:
            case kAudioDevicePropertyBufferFrameSize: case kAudioDevicePropertyUsesVariableBufferFrameSizes:
            case kAudioDevicePropertyWantsControlsRestored: case kAudioDevicePropertyWantsStreamFormatsRestored:
                return sizeof(UInt32);
            case kAudioDevicePropertyNominalSampleRate: case kAudioDevicePropertyActualSampleRate:
                return sizeof(Float64);
            case kAudioDevicePropertyAvailableNominalSampleRates: return sizeof(availableRates);
            case kAudioDevicePropertyBufferFrameSizeRange:
                return sizeof(AudioValueRange);
            case kAudioDevicePropertyPreferredChannelsForStereo: return 2 * sizeof(UInt32);
            case kAudioDevicePropertyPreferredChannelLayout: return offsetof(AudioChannelLayout, mChannelDescriptions);
            case kAudioDevicePropertyStreamConfiguration: return sizeof(AudioBufferList);
            default: return UINT32_MAX;
        }
    }
    switch (a->mSelector) {
        case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType: case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency: return sizeof(UInt32);
        case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
            return sizeof(AudioStreamBasicDescription);
        case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
            return 2 * sizeof(AudioStreamRangedDescription);
        default: return UINT32_MAX;
    }
}
static Boolean hasProperty(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                           const AudioObjectPropertyAddress *a)
{ (void)d; (void)pid; return propertySize(object, a) != UINT32_MAX; }

static OSStatus settable(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                         const AudioObjectPropertyAddress *a, Boolean *out)
{
    (void)d; (void)pid;
    if (!isObject(object)) return kAudioHardwareBadObjectError;
    if (propertySize(object, a) == UINT32_MAX) return kAudioHardwareUnknownPropertyError;
    *out = (object == DeviceID && (a->mSelector == kAudioDevicePropertyNominalSampleRate ||
                                 a->mSelector == kAudioDevicePropertyBufferFrameSize)) ||
           ((object == InputID || object == OutputID) && (a->mSelector == kAudioStreamPropertyIsActive ||
               a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat));
    return noErr;
}

static OSStatus getSize(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                        const AudioObjectPropertyAddress *a, UInt32 qualifierSize,
                        const void *qualifier, UInt32 *out)
{
    (void)d; (void)pid; (void)qualifierSize; (void)qualifier;
    if (!isObject(object)) return kAudioHardwareBadObjectError;
    UInt32 size = propertySize(object, a);
    if (size == UINT32_MAX) return kAudioHardwareUnknownPropertyError;
    *out = size;
    return noErr;
}

static void writeObjects(AudioObjectID object, AudioObjectPropertyScope scope, void *out, UInt32 count)
{
    AudioObjectID *values = out;
    if (!count) return;
    if (object == PluginID) values[0] = DeviceID;
    else if (object == DeviceID) {
        values[0] = scope == kAudioObjectPropertyScopeOutput ? OutputID : InputID;
        if (count > 1) values[1] = OutputID;
    }
}

static OSStatus getData(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                        const AudioObjectPropertyAddress *a, UInt32 qualifierSize, const void *qualifier,
                        UInt32 offered, UInt32 *outSize, void *out)
{
    (void)d; (void)pid;
    if (!isObject(object)) return kAudioHardwareBadObjectError;
    UInt32 size = propertySize(object,a);
    if (size == UINT32_MAX) return kAudioHardwareUnknownPropertyError;
    if (a->mSelector == kAudioObjectPropertyOwnedObjects || a->mSelector == kAudioDevicePropertyStreams ||
        a->mSelector == kAudioPlugInPropertyDeviceList) {
        size = (size < offered ? size : offered) / sizeof(AudioObjectID) * sizeof(AudioObjectID);
        writeObjects(object, a->mScope, out, size / sizeof(AudioObjectID));
        *outSize = size;
        return noErr;
    }
    if (offered < size) return kAudioHardwareBadPropertySizeError;
    *outSize = size;
    if (!size) return noErr;
    const bool isStream = object == InputID || object == OutputID;
    UInt32 value = 0;
    CFStringRef string = NULL;
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: value = kAudioObjectClassID; break;
        case kAudioObjectPropertyClass:
            value = object == PluginID ? kAudioPlugInClassID : object == DeviceID ? kAudioDeviceClassID : kAudioStreamClassID; break;
        case kAudioObjectPropertyOwner:
            value = object == PluginID ? kAudioObjectUnknown : object == DeviceID ? PluginID : DeviceID; break;
        case kAudioObjectPropertyName:
            string = object == InputID ? CFSTR("Rig Kontrol 2 Inputs") :
                     object == OutputID ? CFSTR("Rig Kontrol 2 Outputs") : CFSTR("Rig Kontrol 2");
            break;
        case kAudioObjectPropertyManufacturer: string = CFSTR("Rig Kontrol 2 Bridge"); break;
        default:
            if (object == PluginID) {
                switch (a->mSelector) {
                    case kAudioPlugInPropertyBundleID: string = CFSTR("org.rigkontrol2.audio-hal"); break;
                    case kAudioPlugInPropertyResourceBundle: string = CFSTR(""); break;
                    case kAudioPlugInPropertyTranslateUIDToDevice:
                        if (qualifierSize == sizeof(CFStringRef) && qualifier &&
                            CFEqual(*(CFStringRef const *)qualifier, CFSTR(RKNativeDeviceUID))) value = DeviceID;
                        break;
                    default: value = kAudioObjectUnknown; break;
                }
            } else if (object == DeviceID) {
                switch (a->mSelector) {
                    case kAudioObjectPropertyModelName: string = CFSTR("Rig Kontrol 2"); break;
                    case kAudioObjectPropertyElementName:
                        string = a->mElement == 1 ? CFSTR("Channel 1") :
                                 a->mElement == 2 ? CFSTR("Channel 2") : CFSTR("Main"); break;
                    case kAudioDevicePropertyDeviceUID: string = CFSTR(RKNativeDeviceUID); break;
                    case kAudioDevicePropertyModelUID: string = CFSTR("org.rigkontrol2.coreaudio.model"); break;
                    case kAudioDevicePropertyConfigurationApplication: string = CFSTR("org.rigkontrol2.midi-bridge"); break;
                    case kAudioDevicePropertyRelatedDevices: value = DeviceID; break;
                    case kAudioDevicePropertyTransportType: value = kAudioDeviceTransportTypeUSB; break;
                    case kAudioDevicePropertyDeviceIsAlive: value = 1; break;
                    case kAudioDevicePropertyDeviceIsRunning: value = atomic_load(&runningClients) != 0; break;
                    case kAudioDevicePropertyDeviceCanBeDefaultDevice: value = 1; break;
                    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: value = 0; break;
                    // Initial estimates, measured physical round-trip latency can refine these.
                    case kAudioDevicePropertyLatency: value = a->mScope == kAudioObjectPropertyScopeInput ? 256 : 512; break;
                    case kAudioDevicePropertyZeroTimeStampPeriod: value = TimestampPeriod; break;
                    case kAudioDevicePropertyClockAlgorithm: value = kAudioDeviceClockAlgorithmSimpleIIR; break;
                    case kAudioDevicePropertyClockIsStable: value = 1; break;
                    case kAudioDevicePropertyBufferFrameSize: value = atomic_load(&bufferSize); break;
                    case kAudioDevicePropertyNominalSampleRate: case kAudioDevicePropertyActualSampleRate:
                        *(Float64 *)out = atomic_load(&sampleRate); return noErr;
                    case kAudioDevicePropertyAvailableNominalSampleRates:
                        memcpy(out, availableRates, sizeof(availableRates)); return noErr;
                    case kAudioDevicePropertyBufferFrameSizeRange:
                        *(AudioValueRange *)out = (AudioValueRange){64,1024}; return noErr;
                    case kAudioDevicePropertyPreferredChannelsForStereo:
                        ((UInt32 *)out)[0]=1; ((UInt32 *)out)[1]=2; return noErr;
                    case kAudioDevicePropertyPreferredChannelLayout: {
                        AudioChannelLayout *layout=out;
                        layout->mChannelLayoutTag=kAudioChannelLayoutTag_Stereo;
                        layout->mChannelBitmap=0; layout->mNumberChannelDescriptions=0; return noErr;
                    }
                    case kAudioDevicePropertyStreamConfiguration: {
                        AudioBufferList *list=out;
                        list->mNumberBuffers=1;
                        list->mBuffers[0]=(AudioBuffer){2,0,NULL}; return noErr;
                    }
                    default: value = 0; break;
                }
            } else if (isStream) {
                switch (a->mSelector) {
                    case kAudioStreamPropertyIsActive: value = atomic_load(object == InputID ? &inputActive : &outputActive); break;
                    case kAudioStreamPropertyDirection: value = object == InputID ? 1 : 0; break;
                    case kAudioStreamPropertyTerminalType: value = kAudioStreamTerminalTypeLine; break;
                    case kAudioStreamPropertyStartingChannel: value = 1; break;
                    case kAudioStreamPropertyLatency: value = 0; break;
                    case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
                        *(AudioStreamBasicDescription *)out=streamFormat(); return noErr;
                    case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
                        for (unsigned i = 0; i < 2; ++i) {
                            AudioStreamRangedDescription *format = &((AudioStreamRangedDescription *)out)[i];
                            format->mFormat = streamFormat();
                            format->mFormat.mSampleRate = availableRates[i].mMinimum;
                            format->mSampleRateRange = availableRates[i];
                        }
                        return noErr;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            }
    }
    if (string) *(CFStringRef *)out = CFRetain(string);
    else *(UInt32 *)out = value;
    return noErr;
}

static OSStatus setData(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                        const AudioObjectPropertyAddress *a, UInt32 qualifierSize,
                        const void *qualifier, UInt32 size, const void *value)
{
    (void)d; (void)pid; (void)qualifierSize; (void)qualifier;
    Boolean canSet = false;
    OSStatus err = settable(d,object,pid,a,&canSet);
    if (err) return err;
    if (!canSet) return kAudioHardwareIllegalOperationError;
    if (size != propertySize(object,a)) return kAudioHardwareBadPropertySizeError;
    if (a->mSelector == kAudioDevicePropertyNominalSampleRate)
        return requestRate(*(const Float64 *)value);
    if (a->mSelector == kAudioDevicePropertyBufferFrameSize) {
        UInt32 frames=*(const UInt32*)value;
        if (frames < 64 || frames > 1024) return kAudioHardwareIllegalOperationError;
        atomic_store(&bufferSize,frames);
    } else if (a->mSelector == kAudioStreamPropertyIsActive) {
        atomic_store(object == InputID ? &inputActive : &outputActive, *(const UInt32*)value != 0);
    } else {
        AudioStreamBasicDescription proposed=*(const AudioStreamBasicDescription*)value;
        AudioStreamBasicDescription actual=streamFormat();
        if (proposed.mFormatID!=actual.mFormatID ||
            proposed.mFormatFlags!=actual.mFormatFlags || proposed.mChannelsPerFrame!=2 ||
            proposed.mBytesPerFrame!=8 || proposed.mBitsPerChannel!=32)
            return kAudioHardwareUnsupportedOperationError;
        return requestRate(proposed.mSampleRate);
    }
    if (host) host->PropertiesChanged(host,object,1,a);
    return noErr;
}

static OSStatus startIO(AudioServerPlugInDriverRef d, AudioObjectID object, UInt32 client)
{
    (void)d; (void)client;
    if (object != DeviceID) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&controlLock);
    if (atomic_load(&runningClients) == 0) {
        if (!broker.memory && RKNativeConnect(&broker, "driver"))
            atomic_store(&broker.memory->requestedRate, atomic_load(&sampleRate));
        atomic_store(&startHostTime, mach_absolute_time());
        atomic_fetch_add(&clockSeed, 1);
        resetCapture();
        captureEpoch = 0;
        captureNeedsHeadroom = false;
        if (broker.memory) {
            RKAudioFrame discarded[128];
            while (RKAudioRingRead(&broker.memory->capture, discarded, 128)) {}
            atomic_store(&broker.memory->lastCaptureReadNS, 0);
            atomic_store(&broker.memory->driverRunning, true);
        }
    }
    atomic_fetch_add(&runningClients, 1);
    pthread_mutex_unlock(&controlLock);
    return noErr;
}
static OSStatus stopIO(AudioServerPlugInDriverRef d, AudioObjectID object, UInt32 client)
{
    (void)d; (void)client;
    if (object != DeviceID) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&controlLock);
    if (atomic_load(&runningClients) && atomic_fetch_sub(&runningClients,1) == 1)
        if (broker.memory) atomic_store(&broker.memory->driverRunning,false);
    pthread_mutex_unlock(&controlLock);
    return noErr;
}
static OSStatus zeroTime(AudioServerPlugInDriverRef d, AudioObjectID object, UInt32 client,
                         Float64 *sample, UInt64 *time, UInt64 *seed)
{
    (void)d; (void)client;
    if (object != DeviceID) return kAudioHardwareBadDeviceError;
    uint64_t anchor=atomic_load(&startHostTime), now=mach_absolute_time();
    if (!anchor || anchor>now) anchor=now;
    const double ticksPerSample = ticksPerSecond / atomic_load(&sampleRate);
    const double ticks = (double)(now-anchor);
    const uint64_t periods=(uint64_t)(ticks/(TimestampPeriod*ticksPerSample));
    *sample=(Float64)(periods*TimestampPeriod);
    *time=anchor+(uint64_t)(*sample*ticksPerSample);
    *seed=atomic_load(&clockSeed);
    return noErr;
}
static OSStatus willIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 c, UInt32 operation,
                       Boolean *will, Boolean *inPlace)
{
    (void)d; (void)c;
    if(o!=DeviceID)return kAudioHardwareBadDeviceError;
    *will=operation==kAudioServerPlugInIOOperationReadInput || operation==kAudioServerPlugInIOOperationWriteMix;
    *inPlace=true;
    return noErr;
}
static OSStatus beginEnd(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 c, UInt32 operation,
                         UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle)
{ (void)d;(void)c;(void)operation;(void)frames;(void)cycle;return o==DeviceID?noErr:kAudioHardwareBadDeviceError; }

static OSStatus doIO(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream, UInt32 c,
                     UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle,
                     void *mainBuffer, void *secondary)
{
    (void)d;(void)c;(void)cycle;(void)secondary;
    if(o!=DeviceID)return kAudioHardwareBadDeviceError;
    if(!mainBuffer)return kAudioHardwareIllegalOperationError;
    RKAudioFrame *samples=mainBuffer;
    RKNativeMemory *shared=broker.memory;
    bool connected=shared && atomic_load_explicit(&shared->bridgeConnected,memory_order_acquire) &&
        atomic_load(&shared->streamingRate) == atomic_load(&sampleRate);
    if (operation==kAudioServerPlugInIOOperationReadInput && stream==InputID) {
        const uint64_t epoch = shared ? atomic_load(&shared->streamEpoch) : 0;
        const bool reading = connected && atomic_load(&inputActive);
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t lastRead = shared ? atomic_exchange(&shared->lastCaptureReadNS, reading ? now : 0) : 0;
        const bool resuming = reading && !RKCaptureActive(lastRead, now);
        if (resuming) captureNeedsHeadroom = false;
        if (!reading || resuming || captureEpoch != epoch) {
            memset(samples,0,(size_t)frames*sizeof(*samples));
            resetCapture();
            captureEpoch = epoch;
            if (shared) {
                RKAudioFrame stale[128];
                // Drop stale data on a transport transition, with only the
                // HAL consumer advancing the shared capture read index.
                size_t remaining = RKAudioRingAvailable(&shared->capture);
                while (remaining) {
                    size_t discarded = RKAudioRingRead(&shared->capture, stale,
                        remaining < 128 ? remaining : 128);
                    if (!discarded) break;
                    remaining -= discarded;
                }
            }
            return noErr;
        }
        const size_t margin = frames <= 128 && !captureNeedsHeadroom ? (frames == 64 ? 96 : 112) : CaptureTarget;
        if (frames <= 128 && !captureNeedsHeadroom && !captureReader.primed &&
            !primeCapture(&shared->capture, frames + margin)) {
            memset(samples, 0, (size_t)frames * sizeof(*samples));
            return noErr;
        }
        RKAudioReadResult result = RKAudioAdaptiveRead(&captureReader, &shared->capture,
            samples, frames, frames + margin, frames + margin);
        if (result.missing || result.discarded) captureNeedsHeadroom = true;
        atomic_fetch_add(&shared->inputMissingFrames, result.missing);
        atomic_fetch_add(&shared->inputDroppedFrames, result.discarded);
        atomic_store(&shared->captureRatePPM, (int32_t)lrint((captureReader.rate - 1.0) * 1000000.0));
        return noErr;
    }
    if (operation==kAudioServerPlugInIOOperationWriteMix && stream==OutputID) {
        if (connected && atomic_load(&outputActive)) {
            atomic_store(&shared->playbackCallbackFrames, frames);
            size_t count=RKAudioRingWrite(&shared->playback,samples,frames);
            if(count<frames)atomic_fetch_add(&shared->outputDroppedFrames,frames-count);
        }
        return noErr;
    }
    return kAudioHardwareUnsupportedOperationError;
}

static AudioServerPlugInDriverInterface driverInterface={
    NULL, query, addRef, releaseRef, initialize, createDevice, destroyDevice,
    deviceClient, deviceClient, configuration, abortConfiguration, hasProperty, settable,
    getSize, getData, setData, startIO, stopIO, zeroTime, willIO,
    beginEnd, doIO, beginEnd
};

__attribute__((visibility("default"))) void *RKHALFactory(CFAllocatorRef allocator, CFUUIDRef type)
{
    (void)allocator;
    if (!type || !CFEqual(type,kAudioServerPlugInTypeUUID)) return NULL;
    addRef(&driverPointer);
    return &driverPointer;
}
