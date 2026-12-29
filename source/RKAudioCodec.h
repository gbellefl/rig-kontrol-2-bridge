#ifndef RK_AUDIO_CODEC_H
#define RK_AUDIO_CODEC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

enum { RKAudioRate = 44100, RKAudioRate48 = 48000, RKAudioChannels = 2, RKAudioPacketMax = 512,
       RKAudioRingFrames = 16384 };

typedef struct { float left, right; } RKAudioFrame;

typedef struct {
    _Atomic uint64_t written, read;
    RKAudioFrame data[RKAudioRingFrames];
} RKAudioRing;

typedef struct {
    unsigned alignment;
    unsigned warmupPackets;
    unsigned inputDiscardBytes;
    uint8_t inFrame[6];
    unsigned inCount;
    uint8_t outFrame[6];
    unsigned outPosition;
    uint64_t emptyPlaybackFrames;
} RKAudioCodec;

// Consumer-side adaptive asynchronous sample rate matching.
typedef struct {
    double fraction, smoothedError, rate, drift;
    RKAudioFrame last;
    unsigned fadeIn, sampleRate;
    bool primed;
} RKAudioAdaptiveReader;

typedef struct {
    size_t missing, discarded;
} RKAudioReadResult;

void RKAudioAdaptiveReset(RKAudioAdaptiveReader *reader);
RKAudioReadResult RKAudioAdaptiveRead(RKAudioAdaptiveReader *reader, RKAudioRing *ring,
    RKAudioFrame *output, size_t count, size_t target, size_t primeThreshold);

bool RKAudioCodecInit(RKAudioCodec *codec, unsigned alignment);
bool RKAudioDeviceInfo(const uint8_t *reply, size_t length, unsigned *alignment);
size_t RKAudioPacketRequest(unsigned alignment, unsigned rate);
bool RKAudioDecode(RKAudioCodec *codec, const uint8_t *packet, size_t length, RKAudioRing *capture);
bool RKAudioEncode(RKAudioCodec *codec, uint8_t *packet, size_t length, RKAudioRing *playback);
void RKAudioRingInit(RKAudioRing *ring);
size_t RKAudioRingWrite(RKAudioRing *ring, const RKAudioFrame *frames, size_t count);
size_t RKAudioRingRead(RKAudioRing *ring, RKAudioFrame *frames, size_t count);
size_t RKAudioRingAvailable(const RKAudioRing *ring);
#endif
