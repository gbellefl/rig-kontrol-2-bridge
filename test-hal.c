#include "source/RKHALDriver.c"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    AudioObjectPropertyAddress a={kAudioPlugInPropertyDeviceList,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
    UInt32 size=0, value=0;
    assert(getData(&driverPointer,PluginID,0,&a,0,NULL,sizeof(value),&size,&value)==noErr);
    assert(value==DeviceID && size==sizeof(value));
    a.mSelector=kAudioDevicePropertyStreams;a.mScope=kAudioObjectPropertyScopeInput;
    assert(getData(&driverPointer,DeviceID,0,&a,0,NULL,sizeof(value),&size,&value)==noErr && value==InputID);
    a.mScope=kAudioObjectPropertyScopeOutput;
    assert(getData(&driverPointer,DeviceID,0,&a,0,NULL,sizeof(value),&size,&value)==noErr && value==OutputID);
    a=(AudioObjectPropertyAddress){kAudioStreamPropertyVirtualFormat,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
    AudioStreamBasicDescription format;
    assert(getData(&driverPointer,InputID,0,&a,0,NULL,sizeof(format),&size,&format)==noErr);
    assert(format.mSampleRate==44100 && format.mChannelsPerFrame==2 && format.mBytesPerFrame==8);
    a=(AudioObjectPropertyAddress){kAudioDevicePropertyAvailableNominalSampleRates,kAudioObjectPropertyScopeWildcard,kAudioObjectPropertyElementMain};
    AudioValueRange rates[2];
    assert(getData(&driverPointer,DeviceID,0,&a,0,NULL,sizeof(rates),&size,&rates)==noErr);
    assert(rates[0].mMinimum==44100 && rates[0].mMaximum==44100 && rates[1].mMinimum==48000 && rates[1].mMaximum==48000);
    RKNativeMemory shared={0};
    RKAudioRingInit(&shared.capture); RKAudioRingInit(&shared.playback);
    atomic_init(&shared.bridgeConnected,true);
    atomic_init(&shared.driverRunning,true);
    broker.memory=&shared;
    atomic_init(&shared.streamingRate,44100);
    atomic_init(&shared.lastCaptureReadNS,0);
    a.mSelector=kAudioDevicePropertyNominalSampleRate;
    Float64 badRate=96000;
    assert(setData(&driverPointer,DeviceID,0,&a,0,NULL,sizeof(badRate),&badRate)==kAudioHardwareUnsupportedOperationError);
    assert(configuration(&driverPointer,DeviceID,48000,NULL)==noErr);
    assert(shared.requestedRate==48000 && streamFormat().mSampleRate==48000);
    assert(abortConfiguration(&driverPointer,DeviceID,44100,NULL)==noErr);
    assert(shared.requestedRate==48000);
    RKAudioFrame silent[64];
    assert(doIO(&driverPointer,DeviceID,InputID,1,kAudioServerPlugInIOOperationReadInput,64,NULL,silent,NULL)==noErr);
    assert(!captureReader.primed);
    assert(configuration(&driverPointer,DeviceID,44100,NULL)==noErr);
    assert(shared.requestedRate==44100 && streamFormat().mSampleRate==44100);
    a.mSelector=kAudioStreamPropertyAvailablePhysicalFormats;
    AudioStreamRangedDescription formats[2];
    assert(getData(&driverPointer,InputID,0,&a,0,NULL,sizeof(formats),&size,formats)==noErr);
    assert(formats[0].mFormat.mSampleRate==44100 && formats[1].mFormat.mSampleRate==48000);
    RKAudioFrame in[640], out[128];
    for (unsigned i=0;i<640;++i)in[i]=(RKAudioFrame){0.25f,-0.5f};
    assert(!RKCaptureActive(0, 1000000));
    assert(!RKCaptureActive(1000000, 61000000));
    assert(RKCaptureActive(1000000, 60999999));
    // Resume after output-only operation. Stale audio should be silently drained.
    assert(RKAudioRingWrite(&shared.capture,in,640)==640);
    atomic_store(&shared.lastCaptureReadNS,0);
    assert(doIO(&driverPointer,DeviceID,InputID,1,kAudioServerPlugInIOOperationReadInput,128,NULL,out,NULL)==noErr);
    assert(shared.lastCaptureReadNS!=0 && RKAudioRingAvailable(&shared.capture)==0);
    // An initial burst followed by a pause must remain silent.
    assert(RKAudioRingWrite(&shared.capture,in,640)==640);
    for (unsigned i=0;i<8;++i) {
        if (i>=3) assert(RKAudioRingWrite(&shared.capture,in,128)==128);
        assert(doIO(&driverPointer,DeviceID,InputID,1,kAudioServerPlugInIOOperationReadInput,128,NULL,out,NULL)==noErr);
        for (unsigned j=0;j<128;++j) assert(out[j].left==0 && out[j].right==0);
    }
    assert(RKAudioRingWrite(&shared.capture,in,128)==128);
    assert(doIO(&driverPointer,DeviceID,InputID,1,kAudioServerPlugInIOOperationReadInput,128,NULL,out,NULL)==noErr);
    assert(out[0].left==0 && out[0].right==0);
    assert(RKAudioRingAvailable(&shared.capture)==112);
    assert(!captureNeedsHeadroom && !shared.inputMissingFrames && !shared.inputDroppedFrames);
    for (unsigned i=64;i<128;++i)assert(out[i].left==0.25f&&out[i].right==-0.5f);
    assert(doIO(&driverPointer,DeviceID,OutputID,1,kAudioServerPlugInIOOperationWriteMix,128,NULL,out,NULL)==noErr);
    assert(RKAudioRingRead(&shared.playback,out,128)==128);
    for (unsigned i=64;i<128;++i)assert(out[i].left==0.25f&&out[i].right==-0.5f);
    // A real underrun after fade-in must still activate the safety margin.
    assert(doIO(&driverPointer,DeviceID,InputID,1,kAudioServerPlugInIOOperationReadInput,128,NULL,out,NULL)==noErr);
    assert(captureNeedsHeadroom && shared.inputMissingFrames>0);
    atomic_store(&shared.bridgeConnected,false);
    assert(doIO(&driverPointer,DeviceID,InputID,1,kAudioServerPlugInIOOperationReadInput,128,NULL,out,NULL)==noErr);
    for(unsigned i=0;i<128;++i)assert(out[i].left==0&&out[i].right==0);
    assert(doIO(&driverPointer,DeviceID,OutputID,1,kAudioServerPlugInIOOperationWriteMix,128,NULL,in,NULL)==noErr);
    assert(RKAudioRingAvailable(&shared.playback)==0);
    puts("PASS: HAL device and stream discovery, stereo 44.1 kHz format, both shared audio directions and disconnected silence.");
    return 0;
}
