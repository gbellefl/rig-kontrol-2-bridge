#import "RKAudioSession.m"
#include <assert.h>

static void expectFrame(RKAudioRing *ring, float left, float right)
{
    RKAudioFrame frame = {0};
    assert(RKAudioRingRead(ring, &frame, 1) == 1);
    assert(fabsf(frame.left - left) < 0.000001f);
    assert(fabsf(frame.right - right) < 0.000001f);
}

static void testCodec(void)
{
    RKAudioRing ring;
    RKAudioRingInit(&ring);
    RKAudioCodec codec;
    uint8_t reply[15] = {1, 1, 0, 0, 0, 0, 0, 0, 2, 2, 0, 0, 0, 0, 3};
    unsigned alignment = 0;
    assert(RKAudioDeviceInfo(reply, sizeof(reply), &alignment) && alignment == 3);
    assert(!RKAudioDeviceInfo(reply, 14, &alignment));
    reply[14] = 1;
    assert(!RKAudioDeviceInfo(reply, sizeof(reply), &alignment));
    assert(RKAudioPacketRequest(0, 48000) == 66 && RKAudioPacketRequest(3, 48000) == 88);
    assert(RKAudioPacketRequest(0, 44100) == 60 && RKAudioPacketRequest(3, 44100) == 80);

    // Mode 3: two 24-bit big-endian samples, each followed by its channel marker.
    assert(RKAudioCodecInit(&codec, 3));
    uint8_t packet[] = {0x20,0,0,0, 0xc0,0,0,1, 0x7f,0xff,0xff,0, 0x80,0,0,1};
    for (int i = 0; i < 5; ++i) {
        assert(RKAudioDecode(&codec, packet, sizeof(packet), &ring));
        expectFrame(&ring, 0.25f, -0.5f);
        expectFrame(&ring, 8388607.0f / 8388608.0f, -1.0f);
    }
    packet[3] = 9;
    assert(!RKAudioDecode(&codec, packet, sizeof(packet), &ring));
    assert(RKAudioRingAvailable(&ring) == 0);
    assert(!RKAudioDecode(&codec, packet, 7, &ring));

    // Mode 0: one leading partial byte followed by stereo frames; packet
    // boundaries may split the PCM data.
    assert(RKAudioCodecInit(&codec, 0));
    uint8_t first[] = {0, 0x20,0};
    uint8_t second[] = {0,0xc0,0,0};
    assert(RKAudioDecode(&codec, first, sizeof(first), &ring));
    assert(RKAudioDecode(&codec, second, sizeof(second), &ring));
    expectFrame(&ring, -0.5f, 0.25f);

    // Mode 2: input checks precede each 3 bytes; first half-frame is discarded.
    assert(RKAudioCodecInit(&codec, 2));
    uint8_t mode2[] = {1,0,0,0, 0,0x20,0,0, 1,0xc0,0,0};
    assert(RKAudioDecode(&codec, mode2, sizeof(mode2), &ring));
    expectFrame(&ring, 0.25f, -0.5f);
    mode2[0] |= 0x80;
    assert(!RKAudioDecode(&codec, mode2, sizeof(mode2), &ring));

    RKAudioFrame frame = {0.25f, -0.5f};
    uint8_t output[16] = {0};
    assert(RKAudioCodecInit(&codec, 3));
    assert(RKAudioRingWrite(&ring, &frame, 1) == 1);
    assert(RKAudioEncode(&codec, output, sizeof(output), &ring));
    uint8_t expected3[] = {0x20,0,0,0, 0xc0,0,0,1, 0,0,0,0, 0,0,0,1};
    assert(memcmp(output, expected3, sizeof(output)) == 0);
    assert(RKAudioCodecInit(&codec, 2));
    assert(RKAudioRingWrite(&ring, &frame, 1) == 1);
    assert(RKAudioEncode(&codec, output, 12, &ring));
    uint8_t expected2[] = {0,0,1,0x20, 0,0,0,0xc0, 0,0,1,0};
    assert(memcmp(output, expected2, sizeof(expected2)) == 0);
}

static void testRing(void)
{
    RKAudioRing ring;
    RKAudioRingInit(&ring);
    RKAudioFrame frame = {0.125f, -0.125f};
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 0; i < RKAudioRingFrames; ++i)
            assert(RKAudioRingWrite(&ring, &frame, 1) == 1);
        assert(RKAudioRingWrite(&ring, &frame, 1) == 0);
        for (unsigned i = 0; i < RKAudioRingFrames; ++i)
            expectFrame(&ring, frame.left, frame.right);
        assert(RKAudioRingRead(&ring, &frame, 1) == 0);
    }
}

static void testCoreAudioRoute(void)
{
    RKAudioRing ring;
    RKAudioRingInit(&ring);
    RKAudioFrame expected[] = {{0.125f,-0.25f},{0.5f,0.75f}};
    RKAudioPort port = {&ring, false};
    AudioBufferList input = {.mNumberBuffers = 1, .mBuffers = {{2, sizeof(expected), expected}}};
    assert(audioPortIO(0, NULL, &input, NULL, NULL, NULL, &port) == noErr);
    expectFrame(&ring, 0.125f, -0.25f);
    expectFrame(&ring, 0.5f, 0.75f);
    assert(RKAudioRingWrite(&ring, expected, 2) == 2);
    port.captureToDevice = true;
    float out[6] = {1,1,1,1,1,1};
    AudioBufferList output = {.mNumberBuffers = 1, .mBuffers = {{2, sizeof(out), out}}};
    assert(audioPortIO(0, NULL, NULL, NULL, &output, NULL, &port) == noErr);
    assert(out[0] == 0.125f && out[1] == -0.25f && out[2] == 0.5f && out[3] == 0.75f);
    assert(out[4] == 0 && out[5] == 0);
    struct { UInt32 mNumberBuffers; AudioBuffer mBuffers[2]; } planar = {.mNumberBuffers = 2};
    float left[2] = {0}, right[2] = {0};
    planar.mBuffers[0] = (AudioBuffer){1, sizeof(left), left};
    planar.mBuffers[1] = (AudioBuffer){1, sizeof(right), right};
    assert(RKAudioRingWrite(&ring, expected, 2) == 2);
    assert(audioPortIO(0, NULL, NULL, NULL, (AudioBufferList *)&planar, NULL, &port) == noErr);
    assert(left[0] == 0.125f && right[0] == -0.25f && left[1] == 0.5f && right[1] == 0.75f);
}

int main(void)
{
    @autoreleasepool {
        testCodec();
        testRing();
        testCoreAudioRoute();
        puts("PASS: 24-bit PCM packet fixtures, framing and rejection, playback silence, ring wrap, stereo Core Audio I/O callbacks.");
    }
    return 0;
}
