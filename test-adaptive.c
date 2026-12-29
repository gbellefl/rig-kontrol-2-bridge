#include "source/RKAudioCodec.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static void testClock(double ppm, bool capture)
{
    RKAudioRing ring;
    RKAudioRingInit(&ring);
    RKAudioAdaptiveReader reader;
    RKAudioAdaptiveReset(&reader);
    RKAudioFrame source[512], out[512];
    for (size_t i=0;i<512;i++) source[i]=(RKAudioFrame){0.25f,-0.5f};
    const size_t consumerBlock=capture?512:44;
    const double producerRate=capture?44100*(1+ppm/1000000.0):44100;
    const double consumerRate=capture?44100:44100*(1+ppm/1000000.0);
    const size_t producerBlock=capture?44:512;
    const size_t target=capture?consumerBlock+384:640;
    const size_t prime=capture?target:896;
    double nextProducer=0, nextConsumer=0;
    size_t missing=0,dropped=0,primedFrames=0,maxDepth=0;
    while (nextProducer<180.0 || nextConsumer<180.0) {
        if (nextProducer <= nextConsumer) {
            assert(RKAudioRingWrite(&ring,source,producerBlock)==producerBlock);
            nextProducer += producerBlock/producerRate;
        } else {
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
    printf("%s %.0f ppm: missing %zu, discarded %zu, max queue %zu, estimated ratio %.5f\n",
        capture?"capture":"playback",ppm,missing,dropped,maxDepth,reader.rate);
    assert(missing==0 && dropped==0 && primedFrames>7000000);
}

int main(void)
{
    for(int ppm=-2000;ppm<=2000;ppm+=1000){
        testClock(ppm,true);
        testClock(ppm,false);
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
