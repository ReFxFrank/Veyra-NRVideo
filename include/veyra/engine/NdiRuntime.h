// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Optional NDI(R) output (fork-only). The NDI runtime is the user's own
// installation of the NDI Runtime; it is loaded at run time and nothing of the
// NDI SDK is part of this source tree. The few declarations below are written
// by hand for the eight C functions used, from the documented x64 ABI, and
// their layouts are pinned with static_assert (tests/unit/NdiOutputTests.cpp
// checks them again). NDI(R) is a registered trademark of Vizrt NDI AB.
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace veyra::engine::ndi {

constexpr uint32_t fourcc(char a,char b,char c,char d){
    return uint32_t(uint8_t(a))|uint32_t(uint8_t(b))<<8|uint32_t(uint8_t(c))<<16|uint32_t(uint8_t(d))<<24;
}
constexpr uint32_t kFourccNv12=fourcc('N','V','1','2');
constexpr uint32_t kFourccFltp=fourcc('F','L','T','p');   // planar 32-bit float audio
constexpr int kFrameProgressive=1;
constexpr int64_t kTimecodeSynthesize=INT64_MAX;

// x64 C ABI. Field names are this project's own.
struct SendCreate {
    const char* name=nullptr;
    const char* groups=nullptr;
    bool clockVideo=false;
    bool clockAudio=false;
};
struct VideoFrameV2 {
    int width=0,height=0;
    uint32_t fourcc=0;
    int frameRateN=0,frameRateD=0;
    float pictureAspectRatio=0;
    int frameFormat=kFrameProgressive;
    int64_t timecode=kTimecodeSynthesize;     // 100 ns since the Unix epoch (UTC)
    const uint8_t* data=nullptr;
    int lineStride=0;                         // bytes; NV12: the UV plane follows Y at data+lineStride*height
    const char* metadata=nullptr;
    int64_t timestamp=0;                      // filled in by the receiver side
};
struct AudioFrameV3 {
    int sampleRate=48000,channels=0,samples=0;
    int64_t timecode=kTimecodeSynthesize;
    uint32_t fourcc=kFourccFltp;
    const uint8_t* data=nullptr;
    int channelStride=0;                      // bytes between planes
    const char* metadata=nullptr;
    int64_t timestamp=0;
};
static_assert(sizeof(SendCreate)==24&&offsetof(SendCreate,groups)==8&&offsetof(SendCreate,clockVideo)==16&&offsetof(SendCreate,clockAudio)==17);
static_assert(sizeof(VideoFrameV2)==72&&offsetof(VideoFrameV2,fourcc)==8&&offsetof(VideoFrameV2,frameRateN)==12&&
              offsetof(VideoFrameV2,frameRateD)==16&&offsetof(VideoFrameV2,pictureAspectRatio)==20&&offsetof(VideoFrameV2,frameFormat)==24&&
              offsetof(VideoFrameV2,timecode)==32&&offsetof(VideoFrameV2,data)==40&&offsetof(VideoFrameV2,lineStride)==48&&
              offsetof(VideoFrameV2,metadata)==56&&offsetof(VideoFrameV2,timestamp)==64);
static_assert(sizeof(AudioFrameV3)==64&&offsetof(AudioFrameV3,channels)==4&&offsetof(AudioFrameV3,samples)==8&&
              offsetof(AudioFrameV3,timecode)==16&&offsetof(AudioFrameV3,fourcc)==24&&offsetof(AudioFrameV3,data)==32&&
              offsetof(AudioFrameV3,channelStride)==40&&offsetof(AudioFrameV3,metadata)==48&&offsetof(AudioFrameV3,timestamp)==56);

using Sender=void*;
struct Functions {
    bool(*initialize)()=nullptr;
    void(*destroy)()=nullptr;
    const char*(*version)()=nullptr;
    Sender(*sendCreate)(const SendCreate*)=nullptr;
    void(*sendDestroy)(Sender)=nullptr;
    // Zero-copy: the buffer stays in use until the next video send or a send of nullptr.
    void(*sendVideoAsync)(Sender,const VideoFrameV2*)=nullptr;
    void(*sendAudio)(Sender,const AudioFrameV3*)=nullptr;
    int(*connections)(Sender,uint32_t timeoutMs)=nullptr;
};

enum class LoadResult {Loaded,NotInstalled,Untrusted,MissingExport,InitFailed};

// One loaded runtime. Destruction ends the library (NDIlib_destroy) and unloads it;
// every sender must be destroyed first.
class Runtime {
public:
    // The installed NDI 6 (else 5) runtime: NDI_RUNTIME_DIR_V6/V5 from this process's
    // environment, else from the machine environment in the registry (an install made
    // while the player runs). The DLL must carry a valid Authenticode signature.
    static std::unique_ptr<Runtime> loadInstalled(LoadResult& result,std::wstring& detail);
    // Tests: a given file, optionally without the signature requirement.
    static std::unique_ptr<Runtime> loadFile(const std::wstring& path,bool requireSignature,LoadResult& result,std::wstring& detail);
    ~Runtime();
    Runtime(const Runtime&)=delete;
    Runtime& operator=(const Runtime&)=delete;
    const Functions& fn()const{return fn_;}
    const std::string& version()const{return version_;}
    const std::wstring& path()const{return path_;}
private:
    Runtime()=default;
    HMODULE module_=nullptr;
    Functions fn_;
    std::string version_;
    std::wstring path_;
};

// Where the installed runtime would be loaded from, empty when no NDI Runtime is installed.
std::wstring installedRuntimePath();

} // namespace veyra::engine::ndi
