// SPDX-License-Identifier: GPL-3.0-only
// Optional NDI(R) output (fork-only). See NdiOutput.h. The picture path follows
// VirtualCamera.cpp: the engine thread records a compute conversion and a copy
// into one of five readback slots and returns; the output's own thread waits for
// the GPU fence (an event, never the engine thread), maps the slot and hands it
// to NDI without a copy. NDI keeps the newest buffer until the next one is sent,
// so one slot is held at a time and four stay free for the GPU.
#include "veyra/engine/NdiOutput.h"
#include "veyra/engine/NdiRuntime.h"
#include "veyra/engine/CameraGrid.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/sink/RecordingAudioTap.h"
#include "veyra/Log.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

namespace veyra::engine {
namespace {
using Microsoft::WRL::ComPtr;
constexpr unsigned kSlots=5;
constexpr int kFps=60;
constexpr int64_t kInterval=(10000000+kFps/2)/kFps;   // the sent rate's grid, 100 ns
// One clock for pictures and sound: the audio tap stamps playout on steady_clock
// (QueryPerformanceCounter), in microseconds; pictures use the same clock in 100 ns.
int64_t now100(){
    return std::chrono::duration_cast<std::chrono::duration<int64_t,std::ratio<1,10000000>>>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string utf8(const std::wstring& text){
    const int n=WideCharToMultiByte(CP_UTF8,0,text.data(),int(text.size()),nullptr,0,nullptr,nullptr);
    std::string out(size_t(std::max(0,n)),'\0');
    if(n)WideCharToMultiByte(CP_UTF8,0,text.data(),int(text.size()),out.data(),n,nullptr,nullptr);
    return out;
}
unsigned validHeight(unsigned h){return h==1440||h==2160?h:1080;}

struct Surfaces {
    ComPtr<ID3D12Device> device;
    unsigned width=0,height=0,contentWidth=0,contentHeight=0,inputWidth=0,inputHeight=0,hdrMode=0,maxHeight=0;
    unsigned pitch=0;
    uint64_t uvOffset=0,bytes=0;
    pipeline::ComputePass convert;
    pipeline::DescriptorStager staging;
    pipeline::StateTracker states;
    ComPtr<ID3D12Resource> y,uv;
    // One overlay (subtitles or game HUD) on the GPU, uploaded only when its picture changes.
    struct Layer {
        ComPtr<ID3D12Resource> texture;
        unsigned width=0,height=0;
        DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
        uint64_t uploaded=0,pending=0;   // serials: on the GPU, and in the list being recorded
    };
    std::array<Layer,2> layers;
    struct Slot {
        // 0 free -> 1 recording (engine) -> 2 submitted -> 3 output thread (mapped, then
        // held by NDI until the next picture is sent) -> 0.
        std::atomic<int> state{0};
        ComPtr<ID3D12Resource> read;   // Y rows, then UV rows at uvOffset, one stride
        std::array<ComPtr<ID3D12Resource>,2> upload;     // this slot's own overlay uploads
        std::vector<ComPtr<ID3D12Resource>> retired;     // overlay textures replaced while this slot recorded
        ComPtr<ID3D12Fence> fence;
        uint64_t value=0,order=0,epoch=0;
        int64_t stamp=0;
        uint8_t* mapped=nullptr;
    };
    std::array<Slot,kSlots> slots;
    bool idle()const{for(auto& s:slots)if(s.state.load()!=0)return false;return true;}
    // NDI sends no colour description here, and receivers read YUV below 720 lines as BT.601
    // and from 720 lines up as BT.709; the conversion follows the same rule.
    bool sdMatrix()const{return height<720;}
    bool gpuPending()const{for(auto& s:slots)if(s.state.load()==2)return true;return false;}
    static void target(const PresentCapture::Frame& frame,unsigned maxHeight,unsigned& w,unsigned& h,unsigned& cw,unsigned& ch){
        const unsigned baseW=std::max(frame.width,frame.preferredWidth),baseH=std::max(frame.height,frame.preferredHeight);
        NdiOutput::outputSize(baseW,baseH,maxHeight,w,h);
        cw=std::min(w,baseW);ch=std::min(h,baseH);
    }
    bool matches(const PresentCapture::Frame& frame,ID3D12Device* d,unsigned cap)const{
        unsigned w,h,cw,ch;target(frame,cap,w,h,cw,ch);
        return device.Get()==d&&inputWidth==frame.width&&inputHeight==frame.height&&hdrMode==frame.hdrMode&&
               width==w&&height==h&&contentWidth==cw&&contentHeight==ch;
    }
    bool create(ID3D12Device* d,const PresentCapture::Frame& frame,unsigned cap){
        device=d;inputWidth=frame.width;inputHeight=frame.height;hdrMode=frame.hdrMode;maxHeight=cap;
        target(frame,cap,width,height,contentWidth,contentHeight);
        pitch=(width+255)&~255u;uvOffset=uint64_t(pitch)*height;bytes=uvOffset+uint64_t(pitch)*(height/2);
        std::vector<uint8_t> shader;
        if(!convert.loadShader("NdiNv12.dxil",shader)||!convert.create(d,shader,kSlots*3+2,3,2,16,0,true)||!staging.initialize(d,kSlots*3))return false;
        y=pipeline::makeTexture(d,width,height,DXGI_FORMAT_R8_UNORM,true);
        uv=pipeline::makeTexture(d,width/2,height/2,DXGI_FORMAT_R8G8_UNORM,true);
        if(!y||!uv)return false;
        pipeline::makeUav(d,y.Get(),DXGI_FORMAT_R8_UNORM,pipeline::cpuHandleOf(convert,kSlots*3));
        pipeline::makeUav(d,uv.Get(),DXGI_FORMAT_R8G8_UNORM,pipeline::cpuHandleOf(convert,kSlots*3+1));
        for(auto& s:slots){
            D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=bytes;
            rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            const HRESULT hr=d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&s.read));
            if(FAILED(hr)){log::error("ndi",std::format("readback allocation {}x{} hr=0x{:X}",width,height,unsigned(hr)));return false;}
        }
        return true;
    }
    static void transition(ID3D12GraphicsCommandList* list,ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};list->ResourceBarrier(1,&b);
    }
    // Brings `image` into its layer, readable by the conversion, and gives its place as a share of
    // the picture. False: nothing to draw. A replaced texture or upload buffer may still be read by
    // earlier pictures on the GPU, so this picture's slot keeps it until its own fence is reached.
    bool prepare(ID3D12GraphicsCommandList* list,Slot& slot,unsigned which,const GpuOverlayImage* image,float (&rect)[4]){
        auto& layer=layers[which];auto& upload=slot.upload[which];
        layer.pending=0;
        if(!image||!image->valid())return false;
        const DXGI_FORMAT format=image->format==OverlayPixelFormat::Bgra8Premultiplied?DXGI_FORMAT_B8G8R8A8_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;
        if(!layer.texture||layer.width!=image->rectW||layer.height!=image->rectH||layer.format!=format){
            if(layer.texture)slot.retired.push_back(std::move(layer.texture));
            layer=Layer{};
            layer.texture=pipeline::makeTexture(device.Get(),image->rectW,image->rectH,format,false);
            if(!layer.texture)return false;
            layer.width=image->rectW;layer.height=image->rectH;layer.format=format;
        }
        if(layer.uploaded!=image->serial){
            const size_t row=size_t(image->rectW)*4;
            const unsigned rowPitch=(unsigned(row)+255)&~255u;
            const uint64_t need=uint64_t(rowPitch)*image->rectH;
            if(!upload||upload->GetDesc().Width<need){
                upload=pipeline::makeUploadBuffer(device.Get(),(need+65535)&~uint64_t(65535));   // the slot is free: no GPU reader
                if(!upload)return false;
            }
            void* mapped=nullptr;const D3D12_RANGE none{0,0};
            if(FAILED(upload->Map(0,&none,&mapped)))return false;
            for(unsigned y=0;y<image->rectH;++y)std::memcpy(static_cast<uint8_t*>(mapped)+size_t(rowPitch)*y,image->pixels.data()+row*y,row);
            const D3D12_RANGE written{0,size_t(need)};upload->Unmap(0,&written);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};
            from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Footprint={format,image->rectW,image->rectH,1,rowPitch};
            to.pResource=layer.texture.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            transition(list,layer.texture.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            transition(list,layer.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            layer.pending=image->serial;
        }else transition(list,layer.texture.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        rect[0]=float(image->rectX)/float(image->canvasWidth);rect[1]=float(image->rectY)/float(image->canvasHeight);
        rect[2]=float(image->rectW)/float(image->canvasWidth);rect[3]=float(image->rectH)/float(image->canvasHeight);
        return true;
    }
    void record(ID3D12GraphicsCommandList* list,const PresentCapture::Frame& frame,unsigned index,const std::array<std::shared_ptr<const GpuOverlayImage>,2>& images){
        auto& b=slots[index];const unsigned srvs=index*3;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=frame.format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=1;
        staging.stageSrv(frame.texture,&srv,convert.heap.Get(),srvs);
        float rects[2][4]{};std::array<bool,2> drawn{};
        for(unsigned i=0;i<2;++i){
            drawn[i]=prepare(list,b,i,images[i].get(),rects[i]);
            srv.Format=drawn[i]?layers[i].format:DXGI_FORMAT_R8G8B8A8_UNORM;
            staging.stageSrv(drawn[i]?layers[i].texture.Get():nullptr,&srv,convert.heap.Get(),srvs+1+i);
        }
        D3D12_RESOURCE_BARRIER source{};source.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        source.Transition.pResource=frame.texture;source.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        source.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;source.Transition.StateAfter=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1,&source);
        states.transition(list,y.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);states.transition(list,uv.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const float constants[16]={std::bit_cast<float>(width),std::bit_cast<float>(height),std::bit_cast<float>(inputWidth),std::bit_cast<float>(inputHeight),
            std::bit_cast<float>(hdrMode),std::bit_cast<float>(unsigned(frame.highQuality)|(sdMatrix()?2u:0u)),std::bit_cast<float>(contentWidth),std::bit_cast<float>(contentHeight),
            rects[0][0],rects[0][1],rects[0][2],rects[0][3],rects[1][0],rects[1][1],rects[1][2],rects[1][3]};
        convert.bind(list,constants,pipeline::gpuHandleOf(convert,srvs).ptr,pipeline::gpuHandleOf(convert,kSlots*3).ptr);
        list->Dispatch((width+15)/16,(height+15)/16,1);
        states.uavBarrier(list,y.Get());states.uavBarrier(list,uv.Get());
        states.transition(list,y.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);states.transition(list,uv.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);
        std::swap(source.Transition.StateBefore,source.Transition.StateAfter);list->ResourceBarrier(1,&source);
        for(unsigned i=0;i<2;++i)if(drawn[i])transition(list,layers[i].texture.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        auto copy=[&](ID3D12Resource* from,DXGI_FORMAT fmt,unsigned w,unsigned h,uint64_t offset){
            D3D12_TEXTURE_COPY_LOCATION a{},z{};a.pResource=from;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            z.pResource=b.read.Get();z.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            z.PlacedFootprint.Offset=offset;z.PlacedFootprint.Footprint={fmt,w,h,1,pitch};
            list->CopyTextureRegion(&z,0,0,0,&a,nullptr);
        };
        copy(y.Get(),DXGI_FORMAT_R8_UNORM,width,height,0);
        copy(uv.Get(),DXGI_FORMAT_R8G8_UNORM,width/2,height/2,uvOffset);   // pitch*height: a multiple of 512
    }
};

// Rendered audio, from the audio owner thread (one producer: the tap serialises its
// sinks) to the output thread (one consumer). Blocks are stored whole and in order;
// a block that does not fit is dropped and counted, never waited for.
struct AudioRing {
    static constexpr size_t kSamples=size_t(1)<<19;   // 2 MiB: ~1.4 s at 7.1, ~5.5 s stereo
    static constexpr size_t kBlocks=512;
    struct Block {size_t offset=0;uint32_t frames=0,channels=0;int64_t playoutUs=0;uint64_t epoch=0;};
    std::unique_ptr<float[]> samples;
    std::array<Block,kBlocks> blocks{};
    std::atomic<uint64_t> head{0},tail{0};
    size_t writePos=0;   // producer only
    bool push(const float* pcm,uint32_t frames,uint32_t channels,int64_t playoutUs,uint64_t epoch){
        const size_t n=size_t(frames)*channels;
        const uint64_t h=head.load(std::memory_order_relaxed),t=tail.load(std::memory_order_acquire);
        if(!samples||n==0||n>kSamples/4||h-t>=kBlocks)return false;
        size_t at=0;
        if(h!=t){
            const size_t oldest=blocks[t%kBlocks].offset;
            if(writePos>=oldest){
                if(n<=kSamples-writePos)at=writePos;
                else if(n<oldest)at=0;
                else return false;
            }else if(n<oldest-writePos)at=writePos;
            else return false;
        }
        std::memcpy(samples.get()+at,pcm,n*sizeof(float));
        blocks[h%kBlocks]={at,frames,channels,playoutUs,epoch};
        writePos=at+n;
        head.store(h+1,std::memory_order_release);
        return true;
    }
    const Block* front()const{
        const uint64_t t=tail.load(std::memory_order_relaxed);
        return t==head.load(std::memory_order_acquire)?nullptr:&blocks[t%kBlocks];
    }
    void pop(){tail.store(tail.load(std::memory_order_relaxed)+1,std::memory_order_release);}
};
}

struct NdiOutput::State final : sink::RecordingAudioSink {
    Options options;
    std::atomic<bool> armed{false},shutdown{false},installed{false},needPicture{false},releaseHeld{false};
    std::atomic<int> stateCode{int(NdiState::Off)};
    std::atomic<unsigned> maxHeight{1080},receivers{0},width{0},height{0},audioChannels{0};
    std::atomic<uint64_t> epoch{1},audioEpoch{1},gridResets{0},starts{0};
    std::atomic<uint64_t> frames{0},dropped{0},audioBlocks{0},audioDropped{0},overlayFrames{0};
    OverlayStack overlays;                    // the UI draws here at `extent` (NdiOutput.h)
    std::atomic<bool> includeOverlays{false};
    mutable std::atomic<int64_t> installedProbeAt{0};mutable std::atomic<bool> installedProbe{false};
    std::atomic<std::shared_ptr<Surfaces>> surfaces;
    std::mutex control,groupMutex;
    mutable std::mutex textMutex;
    std::wstring error,sourceName;
    std::string version;
    HANDLE wake=CreateEventW(nullptr,FALSE,FALSE,nullptr),done=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    HANDLE gpuDone=CreateEventW(nullptr,FALSE,FALSE,nullptr);   // set by the GPU fence when a readback lands
    std::thread thread;
    AudioRing ring;
    // Engine thread only.
    std::shared_ptr<Surfaces> pending;
    int pendingIndex=-1;
    D3D12_RESOURCE_STATES pendingY=D3D12_RESOURCE_STATE_COMMON,pendingUV=D3D12_RESOURCE_STATE_COMMON;
    CameraGrid grid;
    uint64_t gridSeen=0,nextOrder=0;
    std::array<uint64_t,2> pendingOverlays{},sentOverlays{};   // serials in the recorded and the last submitted picture
    // Audio owner thread only.
    const void* renderer=nullptr;
    int64_t rendererLastUs=0;

    ~State() override{if(wake)CloseHandle(wake);if(done)CloseHandle(done);if(gpuDone)CloseHandle(gpuDone);}
    void overlayExtent(uint64_t packed){
        overlays.subtitles.extent.store(packed,std::memory_order_relaxed);overlays.gameSubHud.extent.store(packed,std::memory_order_relaxed);
    }
    void setError(std::wstring why){
        {std::lock_guard lock(textMutex);error=std::move(why);}
    }
    // Any thread: the output stops sending until it is switched off and on again.
    void fail(std::wstring why,const std::string& detail){
        if(stateCode.exchange(int(NdiState::Failed))!=int(NdiState::Failed))log::error("ndi",detail);
        setError(std::move(why));SetEvent(wake);
    }
    void renderedPcm(const float* pcm,size_t count,const sink::AudioFormat& format,int64_t playoutUs,const void* from) override {
        if(!armed.load(std::memory_order_relaxed)||!receivers.load(std::memory_order_relaxed)||!pcm||!count||!format.valid())return;
        // One endpoint at a time; another takes over after 500 ms of silence from the first.
        const int64_t nowUs=sink::recordingClockUs();
        if(from!=renderer){if(renderer&&nowUs-rendererLastUs<500000)return;renderer=from;}
        rendererLastUs=nowUs;
        const uint64_t generation=audioEpoch.load(std::memory_order_relaxed);
        while(count){
            const size_t n=std::min<size_t>(count,4800);   // 100 ms
            if(ring.push(pcm,uint32_t(n),format.channels,playoutUs,generation))audioChannels.store(format.channels,std::memory_order_relaxed);
            else audioDropped.fetch_add(1,std::memory_order_relaxed);
            pcm+=n*format.channels;count-=n;playoutUs+=int64_t(n)*1000000/48000;
        }
    }
    void run();
};

void NdiOutput::outputSize(uint32_t width,uint32_t height,uint32_t maxHeight,uint32_t& outWidth,uint32_t& outHeight){
    outWidth=outHeight=0;
    if(!width||!height)return;
    const uint32_t capH=validHeight(maxHeight),capW=capH*16/9;
    const double scale=std::min({1.0,double(capW)/width,double(capH)/height});
    if(scale>=1.0){outWidth=(width+1)&~1u;outHeight=(height+1)&~1u;return;}
    outWidth=std::max(2u,uint32_t(width*scale+.5)&~1u);
    outHeight=std::max(2u,uint32_t(height*scale+.5)&~1u);
}

void NdiOutput::State::run(){
    std::unique_ptr<ndi::Runtime> runtime;
    ndi::Sender sender=nullptr;
    Surfaces::Slot* held=nullptr;std::shared_ptr<Surfaces> heldGroup;
    uint64_t attempted=0;
    int64_t utcOffset=0,lastVideoStamp=0,lastPoll=0,lastReport=0;
    unsigned loggedW=0,loggedH=0;
    uint64_t reportFrames=0,reportDropped=0,reportAudio=0,reportOverlays=0;
    std::vector<float> planar;
    auto release=[&]{
        if(!held)return;
        if(sender)runtime->fn().sendVideoAsync(sender,nullptr);   // NDI lets go of the buffer
        const D3D12_RANGE none{0,0};held->read->Unmap(0,&none);held->mapped=nullptr;
        held->fence.Reset();held->state=0;held=nullptr;heldGroup.reset();
    };
    auto closeSender=[&]{
        release();
        if(sender){runtime->fn().sendDestroy(sender);sender=nullptr;log::info("ndi","source closed");}
        receivers=0;width=height=0;needPicture=false;
    };
    while(true){
        const bool want=armed.load()&&!shutdown.load()&&stateCode.load()!=int(NdiState::Failed);
        // A new start() is a restart even if this thread never saw the stop in between (a quick
        // off/on while it was busy sending): the source is announced again and reaches Ready.
        if(sender&&(!want||attempted!=starts.load()))closeSender();
        if(want&&!sender&&attempted!=starts.load()){
            attempted=starts.load();
            if(!runtime){
                ndi::LoadResult result=ndi::LoadResult::NotInstalled;std::wstring detail;
                runtime=options.runtimeFile.empty()?ndi::Runtime::loadInstalled(result,detail)
                                                   :ndi::Runtime::loadFile(options.runtimeFile,options.requireSignature,result,detail);
                installed=result!=ndi::LoadResult::NotInstalled;
                if(!runtime){
                    const wchar_t* why=result==ndi::LoadResult::NotInstalled?L"未找到 NDI Runtime，请先安装 NDI 6 Runtime":
                        result==ndi::LoadResult::Untrusted?L"NDI Runtime 的数字签名无效，已拒绝加载":
                        result==ndi::LoadResult::MissingExport?L"NDI Runtime 版本过旧，请安装 NDI 6 Runtime":
                        L"NDI Runtime 无法在这台电脑上初始化";
                    fail(why,std::format("runtime unavailable result={} detail={}",int(result),utf8(detail)));
                    continue;
                }
                std::lock_guard lock(textMutex);version=runtime->version();
            }
            ndi::SendCreate create;create.name=options.sourceName.c_str();
            create.clockVideo=false;create.clockAudio=false;   // the player paces; NDI must never block a send
            sender=runtime->fn().sendCreate(&create);
            if(!sender){fail(L"无法创建 NDI 输出源",std::string("NDIlib_send_create failed"));continue;}
            FILETIME ft{};GetSystemTimePreciseAsFileTime(&ft);
            const int64_t utc=int64_t((uint64_t(ft.dwHighDateTime)<<32)|ft.dwLowDateTime)-116444736000000000LL;
            utcOffset=utc-now100();
            {
                wchar_t host[MAX_COMPUTERNAME_LENGTH+1]{};DWORD n=MAX_COMPUTERNAME_LENGTH+1;
                GetComputerNameW(host,&n);
                const std::wstring name=std::wstring(host,n)+L" ("+std::wstring(options.sourceName.begin(),options.sourceName.end())+L")";
                std::lock_guard lock(textMutex);sourceName=name;error.clear();
            }
            lastPoll=0;lastReport=now100();reportFrames=frames;reportDropped=dropped;reportAudio=audioBlocks;reportOverlays=overlayFrames;
            stateCode=int(NdiState::Ready);
            log::info("ndi",std::format("source announced name={} clockVideo=0 clockAudio=0 fps={} slots={} maxHeight={}",options.sourceName,kFps,kSlots,maxHeight.load()));
        }
        if(releaseHeld.exchange(false))release();
        const int64_t now=now100();
        if(sender&&now-lastPoll>=1000000){   // receivers, every 100 ms; the call does not wait
            lastPoll=now;
            const unsigned before=receivers.load();
            const unsigned count=unsigned(std::max(0,runtime->fn().connections(sender,0)));
            if(count!=before){
                receivers=count;
                if(!before)needPicture=true;
                if(!count){release();overlayExtent(0);loggedW=loggedH=0;}
                log::info("ndi",std::format("connections {} -> {}",before,count));
            }
        }
        // Pictures, in record order.
        auto group=surfaces.load();bool pendingGpu=false,deviceLost=false;
        if(group){
            for(;;){
                Surfaces::Slot* pick=nullptr;
                for(auto& slot:group->slots){
                    const int stage=slot.state.load();
                    if(stage==1)pendingGpu=true;
                    if(stage==2&&(!pick||slot.order<pick->order))pick=&slot;
                }
                if(!pick)break;
                auto& b=*pick;
                const uint64_t completed=b.fence->GetCompletedValue();
                if(completed<b.value){pendingGpu=true;break;}
                b.retired.clear();
                if(completed==UINT64_MAX){deviceLost=true;b.fence.Reset();b.state=0;continue;}
                b.state=3;
                const bool send=sender&&want&&receivers.load()>0&&b.epoch==epoch.load();
                if(!send){b.fence.Reset();b.state=0;continue;}
                void* data=nullptr;const D3D12_RANGE range{0,size_t(group->bytes)};
                const HRESULT hr=b.read->Map(0,&range,&data);
                if(FAILED(hr)){
                    log::error("ndi",std::format("readback Map hr=0x{:X}",unsigned(hr)));
                    b.fence.Reset();b.state=0;++dropped;deviceLost=true;continue;
                }
                b.mapped=static_cast<uint8_t*>(data);
                ndi::VideoFrameV2 v;
                v.width=int(group->width);v.height=int(group->height);v.fourcc=ndi::kFourccNv12;
                v.frameRateN=kFps;v.frameRateD=1;v.pictureAspectRatio=float(group->width)/float(group->height);
                v.timecode=b.stamp+utcOffset;v.data=b.mapped;v.lineStride=int(group->pitch);
                runtime->fn().sendVideoAsync(sender,&v);
                // The previous buffer is NDI's no longer.
                if(held){const D3D12_RANGE none{0,0};held->read->Unmap(0,&none);held->mapped=nullptr;held->fence.Reset();held->state=0;}
                held=&b;heldGroup=group;
                lastVideoStamp=b.stamp;++frames;needPicture=false;
                width=group->width;height=group->height;
                if(loggedW!=group->width||loggedH!=group->height){
                    loggedW=group->width;loggedH=group->height;
                    log::info("ndi",std::format("NV12 {} limited {}x{} processing={}x{} hdrMode={} maxHeight={} asyncReadback=1 zeroCopy=1",
                        group->sdMatrix()?"BT601":"BT709",group->width,group->height,group->inputWidth,group->inputHeight,group->hdrMode,group->maxHeight));
                }
            }
        }
        if(deviceLost){
            release();
            log::warn("ndi","device lost: GPU surfaces dropped; the source stays and resumes on the next device");
        }
        if(group&&(!want||deviceLost)&&group->idle()){
            std::unique_lock lock(groupMutex,std::try_to_lock);
            if(lock&&surfaces.load()==group&&group->idle())surfaces.store(nullptr);
        }
        // Sound: a block goes once the picture of its moment has gone (or 100 ms late
        // without pictures), so both reach receivers with the same lag.
        bool audioWaiting=false;
        {
            const int64_t limit=std::max(lastVideoStamp,now100()-1000000);
            const uint64_t generation=audioEpoch.load();
            while(const auto* block=ring.front()){
                if(!sender||!want||!receivers.load()||block->epoch!=generation){ring.pop();continue;}
                const int64_t playout=block->playoutUs*10;
                if(playout>limit){audioWaiting=true;break;}
                const uint32_t ch=block->channels,n=block->frames;
                planar.resize(size_t(ch)*n);
                const float* in=ring.samples.get()+block->offset;
                for(uint32_t c=0;c<ch;++c){float* out=planar.data()+size_t(c)*n;for(uint32_t i=0;i<n;++i)out[i]=in[size_t(i)*ch+c];}
                ndi::AudioFrameV3 a;
                a.sampleRate=48000;a.channels=int(ch);a.samples=int(n);a.timecode=playout+utcOffset;
                a.data=reinterpret_cast<const uint8_t*>(planar.data());a.channelStride=int(n*sizeof(float));
                runtime->fn().sendAudio(sender,&a);
                ++audioBlocks;ring.pop();
            }
        }
        if(sender&&receivers.load()&&now-lastReport>=100000000){
            const double seconds=double(now-lastReport)/1e7;
            log::info("ndi",std::format("sent connections={} {}x{} video={:.1f}fps dropped={} audioBlocks={:.1f}/s audioChannels={} audioDropped={} frames={} withOverlays={}",
                receivers.load(),width.load(),height.load(),double(frames-reportFrames)/seconds,dropped-reportDropped,
                double(audioBlocks-reportAudio)/seconds,audioChannels.load(),audioDropped.load(),frames.load(),overlayFrames-reportOverlays));
            lastReport=now;reportFrames=frames;reportDropped=dropped;reportAudio=audioBlocks;reportOverlays=overlayFrames;
        }
        if(shutdown.load()){
            const bool gpu=group&&group->gpuPending();
            if(!gpu){closeSender();break;}
        }
        // The fence sets gpuDone when a readback lands; sound waits a few ms for its picture.
        HANDLE events[2]={wake,gpuDone};
        WaitForMultipleObjects(2,events,FALSE,audioWaiting?4:(sender&&receivers.load()?10:pendingGpu?50:100));
    }
    surfaces.store(nullptr);
    runtime.reset();
    SetEvent(done);
}

NdiOutput::NdiOutput():NdiOutput(Options{}){}
NdiOutput::NdiOutput(Options options):state_(std::make_shared<State>()){state_->options=std::move(options);}
NdiOutput::~NdiOutput(){
    stop();
    auto& s=*state_;
    std::lock_guard lock(s.control);
    if(!s.thread.joinable())return;
    s.shutdown=true;SetEvent(s.wake);
    if(WaitForSingleObject(s.done,8000)==WAIT_OBJECT_0)s.thread.join();
    else{s.thread.detach();log::error("ndi","GPU still pending at shutdown; resources retained by the output thread");}
}
void NdiOutput::start(uint32_t maxHeight){
    auto& s=*state_;
    std::lock_guard lock(s.control);
    s.maxHeight=validHeight(maxHeight);
    if(s.armed.load()&&s.stateCode.load()!=int(NdiState::Failed))return;
    if(!s.ring.samples)s.ring.samples=std::make_unique<float[]>(AudioRing::kSamples);
    ++s.epoch;++s.audioEpoch;++s.gridResets;++s.starts;
    s.setError({});
    s.frames=s.dropped=s.audioBlocks=s.audioDropped=s.overlayFrames=0;
    s.overlayExtent(0);
    s.stateCode=int(NdiState::Starting);
    s.armed=true;
    if(!s.thread.joinable()){
        try{s.thread=std::thread([state=state_]{state->run();});}
        // Stays armed and Failed, so the status shows why until the switch is turned off.
        catch(...){s.fail(L"无法启动 NDI 输出线程","output thread failed to start");return;}
    }
    if(s.options.tapAudio)sink::addRecordingAudioSink(state_);
    SetEvent(s.wake);
    log::info("ndi",std::format("enabled maxHeight={} (fork-only optional output)",s.maxHeight.load()));
}
void NdiOutput::stop(){
    auto& s=*state_;
    std::lock_guard lock(s.control);
    if(!s.armed.exchange(false))return;
    if(s.options.tapAudio)sink::removeRecordingAudioSink(&s);
    ++s.epoch;++s.audioEpoch;s.overlayExtent(0);
    s.stateCode=int(NdiState::Off);s.setError({});
    SetEvent(s.wake);
    log::info("ndi","disabled");
}
void NdiOutput::setMaxHeight(uint32_t maxHeight){
    auto& s=*state_;
    const unsigned h=validHeight(maxHeight);
    if(s.maxHeight.exchange(h)!=h){s.releaseHeld=true;SetEvent(s.wake);log::info("ndi",std::format("maxHeight={}",h));}
}
void NdiOutput::discontinuity(){
    auto& s=*state_;
    if(!s.armed.load(std::memory_order_relaxed))return;
    ++s.audioEpoch;++s.gridResets;
}
void NdiOutput::sessionEnded(){
    auto& s=*state_;
    ++s.epoch;++s.audioEpoch;++s.gridResets;s.overlayExtent(0);
    if(s.armed.load()){s.releaseHeld=true;SetEvent(s.wake);}
}
OverlayStack& NdiOutput::overlays(){return state_->overlays;}
void NdiOutput::setIncludeOverlays(bool include){
    auto& s=*state_;
    if(s.includeOverlays.exchange(include)==include)return;
    if(!include)s.overlayExtent(0);
    log::info("ndi",std::format("includeOverlays={}",include));
}
NdiOutputStatus NdiOutput::status()const{
    const auto& s=*state_;
    NdiOutputStatus out;
    out.state=s.armed.load()?NdiState(s.stateCode.load()):NdiState::Off;
    // Whether a runtime is installed: probed at most every 5 s (environment, registry, one file).
    if(const int64_t now=now100();!s.installedProbeAt.load()||now-s.installedProbeAt.load()>=50000000){
        s.installedProbeAt=now;s.installedProbe=!ndi::installedRuntimePath().empty();
    }
    out.installed=s.installed.load()||s.installedProbe.load();
    out.receivers=s.receivers;out.width=s.width;out.height=s.height;out.maxHeight=s.maxHeight;
    out.audioChannels=s.audioChannels;
    out.frames=s.frames;out.dropped=s.dropped;out.audioBlocks=s.audioBlocks;out.audioDropped=s.audioDropped;
    std::lock_guard lock(s.textMutex);
    out.runtimeVersion=s.version;out.sourceName=s.sourceName;
    if(s.armed.load())out.error=s.error;
    return out;
}
bool NdiOutput::needsFrame()const{
    const auto& s=*state_;
    if(!s.armed.load(std::memory_order_relaxed)||s.stateCode.load(std::memory_order_relaxed)!=int(NdiState::Ready)||
       !s.receivers.load(std::memory_order_relaxed))return false;
    if(s.needPicture.load(std::memory_order_relaxed))return true;
    // Paused: record() tells the UI the size to draw at, so one picture has to go through it once
    // overlays are wanted; and they can change while the picture does not. One more carries them.
    const bool include=s.includeOverlays.load(std::memory_order_relaxed);
    if(include&&!s.overlays.subtitles.extent.load(std::memory_order_relaxed))return true;
    return s.sentOverlays[0]!=(include?s.overlays.subtitles.serial():0)||s.sentOverlays[1]!=(include?s.overlays.gameSubHud.serial():0);
}
// A picture is stamped at its flip, so VideoPresenter::prepareAhead() must not record
// it early (#526) - but only while somebody receives: with the output on and nobody
// watching, presentation is exactly what it is with the output off.
bool NdiOutput::blocksPrepareAhead()const{
    const auto& s=*state_;
    return s.armed.load(std::memory_order_relaxed)&&s.stateCode.load(std::memory_order_relaxed)==int(NdiState::Ready)&&
           s.receivers.load(std::memory_order_relaxed);
}
bool NdiOutput::record(ID3D12GraphicsCommandList* list,const Frame& frame){
    auto& s=*state_;
    if(!s.armed.load(std::memory_order_relaxed)||!s.receivers.load(std::memory_order_relaxed))return false;
    if(!list||!frame.texture||s.pending||s.stateCode.load()!=int(NdiState::Ready))return false;
    if(const auto resets=s.gridResets.load();resets!=s.gridSeen){s.grid.reset();s.gridSeen=resets;}
    const int64_t offset=std::clamp<int64_t>(frame.pacingOffset100ns,0,500000);
    const int64_t stamp=s.grid.take(now100()+offset,kInterval);
    if(stamp<0)return false;
    std::unique_lock lock(s.groupMutex,std::try_to_lock);
    if(!lock){++s.dropped;return false;}
    if(frame.width<2||frame.height<2||frame.width>16384||frame.height>16384){++s.dropped;return false;}
    ComPtr<ID3D12Device> device;
    if(FAILED(frame.texture->GetDevice(IID_PPV_ARGS(&device)))){++s.dropped;return false;}
    const unsigned cap=s.maxHeight.load();
    auto group=s.surfaces.load();
    if(!group||!group->matches(frame,device.Get(),cap)){
        // New size or device: wait (dropping) until every slot of the old surfaces is back.
        if(group&&!group->idle()){++s.dropped;s.releaseHeld=true;SetEvent(s.wake);return false;}
        auto next=std::make_shared<Surfaces>();
        if(!next->create(device.Get(),frame,cap)){s.fail(L"NDI 输出：显卡输出初始化失败","GPU surfaces could not be created");return false;}
        s.surfaces.store(next);group=std::move(next);
    }
    const bool include=s.includeOverlays.load(std::memory_order_relaxed);
    if(include)s.overlayExtent(GpuOverlayMailbox::pack(group->contentWidth,group->contentHeight));
    unsigned index=kSlots;
    for(unsigned i=0;i<kSlots;++i){int free=0;if(group->slots[i].state.compare_exchange_strong(free,1)){index=i;break;}}
    if(index==kSlots){++s.dropped;return false;}
    s.pendingY=group->states.get(group->y.Get());s.pendingUV=group->states.get(group->uv.Get());
    std::array<std::shared_ptr<const GpuOverlayImage>,2> images;
    if(include)images={s.overlays.subtitles.snapshot(),s.overlays.gameSubHud.snapshot()};
    for(unsigned i=0;i<2;++i)s.pendingOverlays[i]=images[i]&&images[i]->valid()?images[i]->serial:0;
    group->record(list,frame,index,images);
    auto& slot=group->slots[index];
    slot.stamp=stamp;slot.order=++s.nextOrder;slot.epoch=s.epoch.load();
    s.pending=group;s.pendingIndex=int(index);
    return true;
}
void NdiOutput::submitted(ID3D12Fence* fence,uint64_t value){
    auto& s=*state_;if(!s.pending)return;
    if(!fence||!value){discarded();return;}
    for(auto& layer:s.pending->layers)if(layer.pending){layer.uploaded=layer.pending;layer.pending=0;}
    s.sentOverlays=s.pendingOverlays;
    if(s.sentOverlays[0]||s.sentOverlays[1])++s.overlayFrames;
    auto& b=s.pending->slots[size_t(s.pendingIndex)];b.fence=fence;b.value=value;b.state=2;
    if(s.gpuDone)fence->SetEventOnCompletion(value,s.gpuDone);   // wakes the output thread; nobody waits here
    s.pending.reset();s.pendingIndex=-1;SetEvent(s.wake);
}
void NdiOutput::discarded(){
    auto& s=*state_;if(!s.pending)return;
    for(auto& layer:s.pending->layers)layer.pending=0;   // never reached the GPU: uploaded again next time
    s.pending->states.set(s.pending->y.Get(),s.pendingY);s.pending->states.set(s.pending->uv.Get(),s.pendingUV);
    s.pending->slots[size_t(s.pendingIndex)].state=0;s.pending.reset();s.pendingIndex=-1;
}

} // namespace veyra::engine
