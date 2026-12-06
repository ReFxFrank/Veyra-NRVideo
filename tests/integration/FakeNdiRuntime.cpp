// SPDX-License-Identifier: GPL-3.0-only
// Test double for the NDI(R) Runtime (fork-only NDI output tests): the eight C
// functions NdiRuntime.cpp binds, recording what a sender hands over, plus
// fake_* controls for the test. Not NDI code; built only as a test target.
#include "veyra/engine/NdiRuntime.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

using namespace veyra::engine::ndi;

namespace {
struct Fake {
    std::mutex mutex;
    int connections=0;
    int senders=0,created=0,destroyed=0;
    bool clockVideo=true,clockAudio=true;
    std::string name;
    // Video: every frame's header; the newest frame's bytes; the buffer NDI holds.
    std::vector<VideoFrameV2> video;
    std::vector<uint8_t> last;
    const uint8_t* held=nullptr;size_t heldSize=0;uint64_t heldSum=0;
    int flushes=0,violations=0;
    // Audio: every block's header and its first sample of each plane.
    std::vector<AudioFrameV3> audio;
    std::vector<float> audioFirst;
};
Fake& fake(){static Fake f;return f;}
uint64_t checksum(const uint8_t* data,size_t size){
    uint64_t h=1469598103934665603ull;
    for(size_t i=0;i<size;i+=61)h=(h^data[i])*1099511628211ull;
    return h;
}
// The held buffer must be untouched until the sender lets go of it.
void releaseHeld(Fake& f){
    if(f.held&&checksum(f.held,f.heldSize)!=f.heldSum)++f.violations;
    f.held=nullptr;f.heldSize=0;f.heldSum=0;
}
int dummySender;
}

#define FAKE_EXPORT extern "C" __declspec(dllexport)
FAKE_EXPORT bool NDIlib_initialize(){return true;}
FAKE_EXPORT void NDIlib_destroy(){}
FAKE_EXPORT const char* NDIlib_version(){return "fake-ndi-runtime 0 (Veyra tests)";}
FAKE_EXPORT Sender NDIlib_send_create(const SendCreate* create){
    auto& f=fake();std::lock_guard lock(f.mutex);
    ++f.senders;++f.created;
    f.clockVideo=create&&create->clockVideo;f.clockAudio=create&&create->clockAudio;
    f.name=create&&create->name?create->name:"";
    return &dummySender;
}
FAKE_EXPORT void NDIlib_send_destroy(Sender){
    auto& f=fake();std::lock_guard lock(f.mutex);
    releaseHeld(f);--f.senders;++f.destroyed;
}
FAKE_EXPORT void NDIlib_send_send_video_async_v2(Sender,const VideoFrameV2* frame){
    auto& f=fake();std::lock_guard lock(f.mutex);
    releaseHeld(f);
    if(!frame){++f.flushes;return;}
    f.video.push_back(*frame);
    const size_t size=size_t(frame->lineStride)*frame->height*3/2;
    f.last.assign(frame->data,frame->data+size);
    f.held=frame->data;f.heldSize=size;f.heldSum=checksum(frame->data,size);
}
FAKE_EXPORT void NDIlib_send_send_audio_v3(Sender,const AudioFrameV3* frame){
    auto& f=fake();std::lock_guard lock(f.mutex);
    if(!frame)return;
    f.audio.push_back(*frame);
    for(int c=0;c<frame->channels;++c)
        f.audioFirst.push_back(*reinterpret_cast<const float*>(frame->data+size_t(c)*frame->channelStride));
}
FAKE_EXPORT int NDIlib_send_get_no_connections(Sender,uint32_t){
    auto& f=fake();std::lock_guard lock(f.mutex);return f.connections;
}

// Controls for the test (by GetProcAddress on the module the sender loaded).
FAKE_EXPORT void fake_set_connections(int n){auto& f=fake();std::lock_guard lock(f.mutex);f.connections=n;}
struct FakeCounts {int senders,created,destroyed,flushes,violations;bool clockVideo,clockAudio;size_t video,audio;};
FAKE_EXPORT FakeCounts fake_counts(){
    auto& f=fake();std::lock_guard lock(f.mutex);
    return {f.senders,f.created,f.destroyed,f.flushes,f.violations,f.clockVideo,f.clockAudio,f.video.size(),f.audio.size()};
}
FAKE_EXPORT bool fake_video(size_t index,VideoFrameV2* out){
    auto& f=fake();std::lock_guard lock(f.mutex);
    if(index>=f.video.size())return false;*out=f.video[index];return true;
}
FAKE_EXPORT size_t fake_last_bytes(uint8_t* out,size_t capacity){
    auto& f=fake();std::lock_guard lock(f.mutex);
    const size_t n=std::min(capacity,f.last.size());if(out&&n)std::memcpy(out,f.last.data(),n);return f.last.size();
}
FAKE_EXPORT bool fake_audio(size_t index,AudioFrameV3* out,float* firstPerPlane){
    auto& f=fake();std::lock_guard lock(f.mutex);
    if(index>=f.audio.size())return false;*out=f.audio[index];
    size_t at=0;for(size_t i=0;i<index;++i)at+=size_t(f.audio[i].channels);
    for(int c=0;c<out->channels;++c)firstPerPlane[c]=f.audioFirst[at+size_t(c)];
    return true;
}
