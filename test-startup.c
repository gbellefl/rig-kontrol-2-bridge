#include "source/RKHALDriver.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static void testClock(double ppm, bool capture, size_t hostBlock, unsigned rate)
{
    RKAudioRing ring;
    RKAudioRingInit(&ring);
    atomic_store(&sampleRate,rate);
    resetCapture();
    RKAudioAdaptiveReader reader;
    RKAudioAdaptiveReset(&reader);
    reader.sampleRate=rate;
    RKAudioFrame source[512], out[512];
    for (size_t i=0;i<512;i++) source[i]=(RKAudioFrame){0.25f,-0.5f};
    const size_t consumerBlock=capture?hostBlock:rate/1000;
    const double producerRate=capture?rate*(1+ppm/1000000.0):rate;
    const double consumerRate=capture?rate:rate*(1+ppm/1000000.0);
    const size_t producerBlock=capture?rate/1000:hostBlock;
    const size_t target=capture?consumerBlock+(hostBlock==64?96:112):hostBlock/2+(hostBlock==64 && rate==44100?112:128);
    const size_t prime=capture?target:hostBlock+(hostBlock==64 && rate==44100?112:128);
    double nextProducer=0, nextConsumer=0;
    size_t sequence=0;
    size_t missing=0,dropped=0,primedFrames=0,maxDepth=0;
    while (nextProducer<180.0 || nextConsumer<180.0) {
        if (nextProducer <= nextConsumer) {
            assert(RKAudioRingWrite(&ring,source,producerBlock)==producerBlock);
            sequence++;
            // Vary individual callback delivery while preserving mean rate.
            const double jitter = capture ? 0.0005 : fmin(0.0008, 0.2*producerBlock/producerRate);
            const double phase = (double)((sequence*17)%23)/22.0 - 0.5;
            nextProducer = sequence*producerBlock/producerRate + jitter*phase;
        } else {
            if (capture && !reader.primed && !primeCapture(&ring, target)) {
                nextConsumer+=consumerBlock/consumerRate;
                continue;
            }
            if (!capture && !reader.primed) {
                size_t ready=RKAudioRingAvailable(&ring);
                if(ready<prime+384) { nextConsumer+=consumerBlock/consumerRate; continue; }
                assert(RKAudioRingRead(&ring,out,ready-prime)==ready-prime);
            }
            RKAudioReadResult result=RKAudioAdaptiveRead(&reader,&ring,out,consumerBlock,target,prime);
            missing+=result.missing;
            dropped+=result.discarded;
            if(reader.primed)primedFrames+=consumerBlock;
            if(nextConsumer>1)assert(reader.primed);
            nextConsumer+=consumerBlock/consumerRate;
        }
        size_t depth=RKAudioRingAvailable(&ring);
        if(depth>maxDepth)maxDepth=depth;
    }
    printf("%u Hz %s %zu frames %.0f ppm: missing %zu, discarded %zu, max queue %zu, estimated ratio %.5f\n",
        rate,capture?"capture":"playback",hostBlock,ppm,missing,dropped,maxDepth,reader.rate);
    assert(missing==0 && dropped==0 && primedFrames>7000000);
}

int main(void)
{
    setbuf(stdout,NULL);
    for(unsigned rate=44100;rate<=48000;rate+=3900)
    for(size_t size=64;size<=128;size*=2)
        for(int ppm=-2000;ppm<=2000;ppm+=1000){
            testClock(ppm,true,size,rate);
            testClock(ppm,false,size,rate);
        }
    RKAudioRing ring;
    RKAudioRingInit(&ring);
    RKAudioAdaptiveReader reader;
    RKAudioAdaptiveReset(&reader);
    RKAudioFrame data[512], out[512];
    for(size_t i=0;i<512;i++)data[i]=(RKAudioFrame){0.25f,-0.5f};
    assert(RKAudioRingWrite(&ring,data,512)==512);
    RKAudioReadResult r=RKAudioAdaptiveRead(&reader,&ring,out,256,512,512);
    assert(!r.missing && reader.primed && out[0].left==0);
    r=RKAudioAdaptiveRead(&reader,&ring,out,512,512,512);
    assert(r.missing>0 && !reader.primed);
    assert(fabsf(out[511].left)<0.0001f);
    assert(RKAudioRingWrite(&ring,data,512)==512);
    r=RKAudioAdaptiveRead(&reader,&ring,out,256,512,512);
    assert(reader.primed && !r.missing && out[0].left==0);
    puts("PASS: independent clock simulation, bounded queues, fade-out and automatic re-prime.");
}
