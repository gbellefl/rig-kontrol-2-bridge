#include "RKAudioCodec.h"
#include <math.h>
#include <string.h>

// RK2 protocol facts: Linux snd-usb-caiaq device.h / audio.c. Independent
// stereo PCM implementation; the firmware reports the packet alignment.
void RKAudioRingInit(RKAudioRing *ring)
{
    atomic_init(&ring->written, 0);
    atomic_init(&ring->read, 0);
}

size_t RKAudioRingAvailable(const RKAudioRing *ring)
{
    const uint64_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    const uint64_t written = atomic_load_explicit(&ring->written, memory_order_acquire);
    return written >= read ? (size_t)(written - read) : 0;
}

size_t RKAudioRingWrite(RKAudioRing *ring, const RKAudioFrame *frames, size_t count)
{
    const uint64_t written = atomic_load_explicit(&ring->written, memory_order_relaxed);
    const uint64_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    size_t freeFrames = RKAudioRingFrames - (size_t)(written - read);
    if (count > freeFrames) count = freeFrames;
    for (size_t i = 0; i < count; ++i)
        ring->data[(written + i) % RKAudioRingFrames] = frames[i];
    atomic_store_explicit(&ring->written, written + count, memory_order_release);
    return count;
}

size_t RKAudioRingRead(RKAudioRing *ring, RKAudioFrame *frames, size_t count)
{
    const uint64_t read = atomic_load_explicit(&ring->read, memory_order_relaxed);
    const uint64_t written = atomic_load_explicit(&ring->written, memory_order_acquire);
    size_t available = (size_t)(written - read);
    if (count > available) count = available;
    for (size_t i = 0; i < count; ++i)
        frames[i] = ring->data[(read + i) % RKAudioRingFrames];
    atomic_store_explicit(&ring->read, read + count, memory_order_release);
    return count;
}

// The fractional position is relative to the ring's consumer index. Only the
// consumer advances that index; the producer may continue writing concurrently.
void RKAudioAdaptiveReset(RKAudioAdaptiveReader *reader)
{
    memset(reader, 0, sizeof(*reader));
    reader->rate = 1.0;
    reader->sampleRate = RKAudioRate;
}

RKAudioReadResult RKAudioAdaptiveRead(RKAudioAdaptiveReader *reader, RKAudioRing *ring,
    RKAudioFrame *output, size_t count, size_t target, size_t primeThreshold)
{
    RKAudioReadResult result = {0};
    if (!count) return result;
    uint64_t read = atomic_load_explicit(&ring->read, memory_order_relaxed);
    const uint64_t written = atomic_load_explicit(&ring->written, memory_order_acquire);
    size_t available = (size_t)(written - read);
    // A prolonged client stall must not leave seconds of stale audio queued.
    if (available > target + 2048) {
        result.discarded = available - target;
        read += result.discarded;
        available -= result.discarded;
        const unsigned rate = reader->sampleRate;
        RKAudioAdaptiveReset(reader);
        reader->sampleRate = rate;
    }
    if (!reader->primed && available >= primeThreshold && available > count + 1) {
        reader->primed = true;
        reader->fadeIn = 64;
    }
    // The controller reacts to mean occupancy, not the individual host block
    // sawtooth. A small continuously varying ratio avoids dropping/repeating
    // complete samples as the USB and host clocks drift.
    const double error = (double)available - (double)target;
    const double alpha = fmin(1.0, (double)count / (reader->sampleRate * 0.25));
    reader->smoothedError += alpha * (error - reader->smoothedError);
    if (reader->primed) {
        reader->drift += reader->smoothedError * 0.00002 * count / reader->sampleRate;
        reader->drift = fmax(-0.004, fmin(0.004, reader->drift));
    }
    const double correction = reader->smoothedError * 0.000025 + reader->drift;
    reader->rate = 1.0 + fmax(-0.006, fmin(0.006, correction));

    size_t produced = 0, consumed = 0;
    if (reader->primed) {
        for (; produced < count && consumed + 1 < available; ++produced) {
            const RKAudioFrame a = ring->data[(read + consumed) % RKAudioRingFrames];
            const RKAudioFrame b = ring->data[(read + consumed + 1) % RKAudioRingFrames];
            const float fraction = (float)reader->fraction;
            RKAudioFrame frame = {a.left + fraction * (b.left - a.left),
                                  a.right + fraction * (b.right - a.right)};
            if (reader->fadeIn) {
                float gain = (64 - reader->fadeIn) / 64.0f;
                --reader->fadeIn;
                frame.left *= gain;
                frame.right *= gain;
            }
            output[produced] = reader->last = frame;
            reader->fraction += reader->rate;
            const size_t advance = (size_t)reader->fraction;
            consumed += advance;
            reader->fraction -= advance;
        }
        if (produced < count) {
            result.missing = count - produced;
            reader->primed = false;
            reader->fraction = 0;
        }
    }
    // If transport is starved, ramp the last sample toward silence across a
    // short interval. Re-priming uses the inverse fade to avoid a hard edge.
    for (size_t i = produced; i < count; ++i) {
        reader->last.left *= 0.92f;
        reader->last.right *= 0.92f;
        output[i] = reader->last;
    }
    atomic_store_explicit(&ring->read, read + consumed, memory_order_release);
    return result;
}

bool RKAudioDeviceInfo(const uint8_t *reply, size_t length, unsigned *alignment)
{
    // Command, firmware (2 bytes), subtype and controller counts, followed by
    // analog out/in, digital out/in, MIDI out/in, and alignment.
    if (length < 15 || reply[0] != 1 || reply[8] != 2 || reply[9] != 2 ||
        reply[10] > 2 || reply[11] > 2)
        return false;
    *alignment = reply[14];
    return *alignment == 0 || *alignment == 2 || *alignment == 3;
}

bool RKAudioCodecInit(RKAudioCodec *codec, unsigned alignment)
{
    if (alignment != 0 && alignment != 2 && alignment != 3)
        return false;
    memset(codec, 0, sizeof(*codec));
    codec->alignment = alignment;
    codec->warmupPackets = alignment == 3 ? 4 : (alignment == 2 ? 1 : 0);
    // The older formats start partway through a stereo PCM frame.
    codec->inputDiscardBytes = alignment == 0 ? 1 : (alignment == 2 ? 3 : 0);
    codec->outPosition = alignment == 3 ? 6 : 4;
    return true;
}

size_t RKAudioPacketRequest(unsigned alignment, unsigned rate)
{
    return (rate / 8000 + 5) * RKAudioChannels * (alignment == 0 ? 3 : 4);
}

static float decodeSample(const uint8_t *bytes)
{
    int32_t sample = (int32_t)((uint32_t)bytes[0] << 16 | (uint32_t)bytes[1] << 8 | bytes[2]);
    if (sample >= 0x800000) sample -= 0x1000000;
    return (float)sample / 8388608.0f;
}

static void encodeSample(float value, uint8_t *bytes)
{
    if (!isfinite(value)) value = 0;
    value = fmaxf(-1.0f, fminf(value, 8388607.0f / 8388608.0f));
    const uint32_t sample = (uint32_t)lrintf(value * 8388608.0f);
    bytes[0] = (uint8_t)(sample >> 16);
    bytes[1] = (uint8_t)(sample >> 8);
    bytes[2] = (uint8_t)sample;
}

static void captureByte(RKAudioCodec *codec, uint8_t byte, RKAudioRing *capture)
{
    if (codec->inputDiscardBytes) {
        --codec->inputDiscardBytes;
        return;
    }
    codec->inFrame[codec->inCount++] = byte;
    if (codec->inCount == 6) {
        const float first = decodeSample(codec->inFrame);
        const float second = decodeSample(codec->inFrame + 3);
        // Hardware test: the RK2 legacy alignment orders analog input 2 first.
        const RKAudioFrame frame = codec->alignment == 0
            ? (RKAudioFrame){second, first} : (RKAudioFrame){first, second};
        RKAudioRingWrite(capture, &frame, 1);
        codec->inCount = 0;
    }
}

bool RKAudioDecode(RKAudioCodec *codec, const uint8_t *packet, size_t length, RKAudioRing *capture)
{
    if (length > RKAudioPacketMax || (codec->alignment == 2 && length % 4) ||
        (codec->alignment == 3 && length % 8)) return false;
    const bool warmup = codec->warmupPackets > 0;
    if (warmup) --codec->warmupPackets;
    if (codec->alignment != 0 && !warmup) {
        for (size_t i = codec->alignment == 2 ? 0 : 3; i < length; i += 4) {
            const unsigned expected = codec->alignment == 2 ? (1u - (unsigned)(i / 4) % 2u)
                                                           : (unsigned)(i / 4) % 2u;
            if (codec->alignment == 2 ? ((packet[i] & 0x3f) != expected || (packet[i] & 0x80))
                                     : packet[i] != expected)
                return false;
        }
    }
    for (size_t i = 0; i < length; ++i) {
        if (codec->alignment == 2 && i % 4 == 0) continue;
        if (codec->alignment == 3 && i % 4 == 3) continue;
        captureByte(codec, packet[i], capture);
    }
    return true;
}

static uint8_t playbackByte(RKAudioCodec *codec, RKAudioRing *playback)
{
    if (codec->outPosition == 6) {
        RKAudioFrame frame = {0};
        if (!RKAudioRingRead(playback, &frame, 1)) ++codec->emptyPlaybackFrames;
        encodeSample(frame.left, codec->outFrame);
        encodeSample(frame.right, codec->outFrame + 3);
        codec->outPosition = 0;
    }
    return codec->outFrame[codec->outPosition++];
}

bool RKAudioEncode(RKAudioCodec *codec, uint8_t *packet, size_t length, RKAudioRing *playback)
{
    if (length > RKAudioPacketMax || (codec->alignment == 2 && length % 4) ||
        (codec->alignment == 3 && length % 8)) return false;
    for (size_t i = 0; i < length; ++i) {
        if (codec->alignment == 2 && i % 4 == 2)
            packet[i] = (uint8_t)(1u - (unsigned)(i / 4) % 2u);
        else if (codec->alignment == 3 && i % 4 == 3)
            packet[i] = (uint8_t)((i / 4) % 2u);
        else
            packet[i] = playbackByte(codec, playback);
    }
    return true;
}
