#ifndef RK_NATIVE_IPC_H
#define RK_NATIVE_IPC_H
#include "RKAudioCodec.h"
#include <xpc/xpc.h>

#define RKNativeService "org.rigkontrol2.audio-broker"
#define RKNativeDeviceUID "org.rigkontrol2.coreaudio.device"
#define RKNativeProtocol 4u

typedef struct {
    uint32_t protocol;
    _Atomic uint32_t requestedRate, streamingRate;
    _Atomic bool bridgeConnected;
    _Atomic bool driverRunning;
    _Atomic uint64_t lastCaptureReadNS;
    _Atomic uint64_t captureFrames;
    _Atomic uint64_t playbackFrames;
    _Atomic uint64_t inputMissingFrames;
    _Atomic uint64_t outputDroppedFrames;
    _Atomic uint64_t inputDroppedFrames;
    _Atomic uint64_t outputMissingFrames;
    _Atomic uint64_t streamEpoch;
    _Atomic uint32_t playbackCallbackFrames;
    _Atomic int32_t captureRatePPM;
    _Atomic int32_t playbackRatePPM;
    RKAudioRing capture;
    RKAudioRing playback;
} RKNativeMemory;

// An output-only client can keep the device running without reading capture.
static inline bool RKCaptureActive(uint64_t lastRead, uint64_t now)
{
    return lastRead && now >= lastRead && now - lastRead < 60000000ull;
}

typedef struct {
#ifdef __OBJC__
    __unsafe_unretained xpc_connection_t connection;
#else
    xpc_connection_t connection;
#endif
    RKNativeMemory *memory;
    size_t mappedSize;
} RKNativeConnection;

bool RKNativeConnect(RKNativeConnection *client, const char *role);
void RKNativeDisconnect(RKNativeConnection *client);
#endif
