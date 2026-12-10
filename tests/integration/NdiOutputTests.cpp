// SPDX-License-Identifier: GPL-3.0-only
// Optional NDI(R) output (fork-only): the product sender (NdiOutput) driven with a
// real D3D12 device against a fake NDI runtime (FakeNdiRuntime.cpp, built beside
// this test), so the GPU conversion, the asynchronous readback, the zero-copy hand-
// over, receivers, audio, resets and shutdown are checked without the NDI Runtime.
#include "veyra/engine/NdiOutput.h"
#include "veyra/engine/NdiRuntime.h"
#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/gfx/CommandSlotRing.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/sink/RecordingAudioTap.h"
#include <d3d12sdklayers.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>
using namespace veyra;
using Microsoft::WRL::ComPtr;
namespace ndi=veyra::engine::ndi;

static unsigned checks=0;
static void require(bool ok,const char* why){++checks;if(!ok){std::printf("FAIL %s\n",why);throw std::runtime_error(why);}}
static bool waitFor(const std::function<bool()>& done,int ms){
    for(int i=0;i<ms/2;++i){if(done())return true;Sleep(2);}
    return done();
}
static double proxy(double x){const auto c=std::max(x*80/203,0.);const auto v=c<=.75?c:.75+.25*(1-std::exp(-5.778*(c-.75)));return v<=.0031308?12.92*v:1.055*std::pow(v,1/2.4)-.055;}
static std::array<double,3> yuv(std::array<double,3> c){const auto y=c[0]*.2126+c[1]*.7152+c[2]*.0722;return {16+219*y,128+224*(c[2]-y)/1.8556,128+224*(c[0]-y)/1.5748};}
static int64_t utcNow100(){FILETIME ft{};GetSystemTimePreciseAsFileTime(&ft);return int64_t((uint64_t(ft.dwHighDateTime)<<32)|ft.dwLowDateTime)-116444736000000000LL;}

struct FakeCounts {int senders,created,destroyed,flushes,violations;bool clockVideo,clockAudio;size_t video,audio;};
struct Fake {
    void(*setConnections)(int)=nullptr;
    FakeCounts(*counts)()=nullptr;
    bool(*video)(size_t,ndi::VideoFrameV2*)=nullptr;
    size_t(*lastBytes)(uint8_t*,size_t)=nullptr;
    bool(*audio)(size_t,ndi::AudioFrameV3*,float*)=nullptr;
    bool bind(HMODULE m){
        setConnections=reinterpret_cast<decltype(setConnections)>(GetProcAddress(m,"fake_set_connections"));
        counts=reinterpret_cast<decltype(counts)>(GetProcAddress(m,"fake_counts"));
        video=reinterpret_cast<decltype(video)>(GetProcAddress(m,"fake_video"));
        lastBytes=reinterpret_cast<decltype(lastBytes)>(GetProcAddress(m,"fake_last_bytes"));
        audio=reinterpret_cast<decltype(audio)>(GetProcAddress(m,"fake_audio"));
        return setConnections&&counts&&video&&lastBytes&&audio;
    }
};

static std::wstring besideExe(const wchar_t* name){
    wchar_t path[32768]{};GetModuleFileNameW(nullptr,path,32768);
    return (std::filesystem::path(path).parent_path()/name).wstring();
}

static void sizes(){
    struct Case {unsigned w,h,cap,ow,oh;};
    const Case cases[]{{3840,2160,1080,1920,1080},{1920,1080,1080,1920,1080},{1280,720,1080,1280,720},{2560,1440,1440,2560,1440},
        {3840,2160,1440,2560,1440},{3840,2160,2160,3840,2160},{3440,1440,1080,1920,804},{1080,1920,1080,608,1080},
        {647,363,1080,648,364},{3840,2160,720,1920,1080},{7680,4320,2160,3840,2160},{0,1080,1080,0,0}};
    for(const auto& c:cases){
        unsigned w=0,h=0;engine::NdiOutput::outputSize(c.w,c.h,c.cap,w,h);
        if(w!=c.ow||h!=c.oh)std::printf("size %ux%u cap %u -> %ux%u (expected %ux%u)\n",c.w,c.h,c.cap,w,h,c.ow,c.oh);
        require(w==c.ow&&h==c.oh,"output size: 16:9 box, aspect kept, no upscale, even sides");
    }
    require(ndi::kFourccNv12==0x3231564Eu&&ndi::kFourccFltp==0x70544C46u,"FourCC values");
    std::printf("PASS sizes\n");
}

static void runtimeLoading(const std::wstring& fakePath){
    ndi::LoadResult result=ndi::LoadResult::Loaded;std::wstring detail;
    require(!ndi::Runtime::loadFile(L"C:\\no-such-folder\\Processing.NDI.Lib.x64.dll",true,result,detail)&&result==ndi::LoadResult::NotInstalled,"missing runtime");
    require(!ndi::Runtime::loadFile(L"relative.dll",false,result,detail)&&result==ndi::LoadResult::NotInstalled,"relative path refused");
    require(!ndi::Runtime::loadFile(fakePath,true,result,detail)&&result==ndi::LoadResult::Untrusted,"unsigned runtime refused");
    {
        auto runtime=ndi::Runtime::loadFile(fakePath,false,result,detail);
        require(runtime&&result==ndi::LoadResult::Loaded,"test runtime loads without the signature requirement");
        require(runtime->version().starts_with("fake-ndi-runtime"),"runtime version read");
    }
    std::printf("PASS runtime-loading installed=%s\n",ndi::installedRuntimePath().empty()?"no":"yes");
}

static void notInstalled(){
    engine::NdiOutput::Options options;options.runtimeFile=L"C:\\no-such-folder\\Processing.NDI.Lib.x64.dll";options.tapAudio=false;
    engine::NdiOutput output(options);
    output.start(1080);
    require(waitFor([&]{return output.status().state==engine::NdiState::Failed;},3000),"missing runtime reported");
    require(output.status().error.find(L"NDI Runtime")!=std::wstring::npos,"missing runtime message");
    require(!output.needsFrame()&&!output.blocksPrepareAhead(),"a failed output never touches presentation");
    output.stop();require(output.status().state==engine::NdiState::Off&&output.status().error.empty(),"stop clears the failure");
    std::printf("PASS not-installed\n");
}

static void gpu(const std::wstring& fakePath){
    gfx::D3D12DeviceContext ctx;Status status{};gfx::DeviceContextDesc desc;desc.enableDebugLayer=true;
    require(ctx.initialize(desc,status),"D3D12 initialize");
    gfx::CommandSlotRing ring;require(ring.initialize(ctx.device(),ctx.directQueue(),ctx.fence(),ctx.fenceEvent(),4,status),"ring initialize");
    ComPtr<ID3D12InfoQueue> debug;ctx.device()->QueryInterface(IID_PPV_ARGS(&debug));if(debug)debug->ClearStoredMessages();
    {
        // A 3840x2160 picture of six vertical stripes, drawn with clears.
        const unsigned W=3840,H=2160;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;td.Width=W;td.Height=H;td.DepthOrArraySize=1;td.MipLevels=1;
        td.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;td.SampleDesc.Count=1;td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> texture;
        require(SUCCEEDED(ctx.device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&td,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&texture))),"fixture texture");
        D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=1;
        ComPtr<ID3D12DescriptorHeap> rtvs;require(SUCCEEDED(ctx.device()->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&rtvs))),"fixture RTV heap");
        const auto rtv=rtvs->GetCPUDescriptorHandleForHeapStart();ctx.device()->CreateRenderTargetView(texture.Get(),nullptr,rtv);
        const std::array<std::array<double,3>,6> sdr{{{1,0,0},{0,1,0},{0,0,1},{.375,.375,.375},{0,0,0},{1,1,1}}};
        const std::array<double,6> hdr{0,.2,1,203./80,1000./80,.5};
        auto draw=[&](ID3D12GraphicsCommandList* list,unsigned mode,float shade){
            D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition={texture.Get(),D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET};
            list->ResourceBarrier(1,&b);
            for(unsigned s=0;s<6;++s){
                const D3D12_RECT rect{LONG(s*W/6),0,LONG((s+1)*W/6),LONG(H)};
                const auto c=mode?std::array<double,3>{hdr[s],hdr[s],hdr[s]}:sdr[s];
                const float color[]{float(c[0])*shade,float(c[1])*shade,float(c[2])*shade,1};
                list->ClearRenderTargetView(rtv,color,1,&rect);
            }
            std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
        };
        engine::NdiOutput::Options options;options.runtimeFile=fakePath;options.requireSignature=false;options.sourceName="Veyra Test";
        engine::NdiOutput output(options);
        // The test holds its own reference, so the fake keeps its records across output restarts.
        Fake fake;require(fake.bind(LoadLibraryExW(fakePath.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32)),"fake controls");
        fake.setConnections(0);
        engine::PresentCapture::Frame frame{texture.Get(),td.Format,W,H,0,0,false,W,H,false};
        // Off by default.
        require(output.status().state==engine::NdiState::Off&&!output.needsFrame()&&!output.blocksPrepareAhead(),"off by default");
        unsigned slot=0;auto* list=ring.acquireNext(slot,status);require(list,"command list");
        require(!output.record(list,frame),"off: nothing recorded");require(ring.discardRecording(),"discard");

        output.start(1080);
        require(waitFor([&]{return output.status().state==engine::NdiState::Ready;},3000),"source announced");
        auto counts=fake.counts();
        require(counts.created==1&&!counts.clockVideo&&!counts.clockAudio,"one sender, clocked by the player (NDI never blocks a send)");
        // On, nobody receiving: no GPU work, no prepare-ahead block, and record() returns at once.
        require(!output.needsFrame()&&!output.blocksPrepareAhead(),"no receiver: presentation unchanged");
        list=ring.acquireNext(slot,status);require(list,"command list");
        const auto t0=std::chrono::steady_clock::now();
        for(unsigned i=0;i<100000;++i)require(!output.record(list,frame),"no receiver: nothing recorded");
        const double nsPerCall=std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-t0).count()/100000;
        require(ring.discardRecording(),"discard");
        std::printf("NO-RECEIVER record() %.1f ns/call\n",nsPerCall);
        require(nsPerCall<2000,"no receiver: record() is a couple of atomic loads");

        fake.setConnections(1);
        require(waitFor([&]{return output.status().receivers==1;},2000),"receiver seen");
        require(output.needsFrame()&&output.blocksPrepareAhead(),"receiver: one picture forced, prepare-ahead blocked");

        // Colour and size: SDR and scRGB at 3840x2160 sent at 1920x1080 (box 2:1).
        for(unsigned mode=0;mode<2;++mode){
            frame.hdrMode=mode;
            output.sessionEnded();
            const size_t before=fake.counts().video;
            bool accepted=false;
            for(unsigned attempt=0;attempt<10&&!accepted;++attempt){
                list=ring.acquireNext(slot,status);require(list,"command list");
                draw(list,mode,1.f);
                accepted=output.record(list,frame);
                require(ring.submitAndSignal(slot),"submit");
                if(accepted)output.submitted(ctx.fence(),ring.lastSignaledValue());
                else Sleep(20);
            }
            require(accepted,"receiver: picture recorded");
            require(waitFor([&]{return fake.counts().video>before;},3000),"picture sent");
            ndi::VideoFrameV2 v;require(fake.video(fake.counts().video-1,&v),"frame header");
            require(v.width==1920&&v.height==1080&&v.fourcc==ndi::kFourccNv12,"1080p NV12");
            require(v.lineStride==2048&&v.frameRateN==60&&v.frameRateD==1&&v.frameFormat==ndi::kFrameProgressive,"stride, 60 fps, progressive");
            require(std::abs(v.timecode-utcNow100())<20000000,"timecode is UTC 100 ns");
            std::vector<uint8_t> bytes(size_t(v.lineStride)*v.height*3/2);
            require(fake.lastBytes(bytes.data(),bytes.size())==bytes.size(),"picture bytes");
            double worst=0;
            for(unsigned s=0;s<6;++s){
                const unsigned x=unsigned((s+.5)*1920/6)&~1u,y=540;
                const auto c=mode?std::array<double,3>{proxy(hdr[s]),proxy(hdr[s]),proxy(hdr[s])}:sdr[s];
                const auto expected=yuv(c);
                const size_t at=size_t(y)*v.lineStride+x,uv=size_t(v.lineStride)*v.height+size_t(y/2)*v.lineStride+x;
                for(unsigned k=0;k<3;++k)worst=std::max(worst,std::abs(double(bytes[k==0?at:uv+k-1])-expected[k]));
            }
            require(worst<=2.0,"independent SDR/scRGB colour reference after the area downscale");
            std::printf("PASS colour mode=%u 3840x2160 -> %dx%d stride=%d maxError=%.3f\n",mode,v.width,v.height,v.lineStride,worst);
        }
        frame.hdrMode=0;

        // An SD picture (720x480, not scaled) goes out as BT.601, the matrix NDI receivers assume below 720 lines.
        {
            engine::PresentCapture::Frame sd{texture.Get(),td.Format,720,480,0,0,false,720,480,false};
            output.sessionEnded();
            const size_t before=fake.counts().video;bool ok=false;
            for(unsigned attempt=0;attempt<10&&!ok;++attempt){
                list=ring.acquireNext(slot,status);require(list,"command list");draw(list,0,1.f);
                ok=output.record(list,sd);require(ring.submitAndSignal(slot),"submit");
                if(ok)output.submitted(ctx.fence(),ring.lastSignaledValue());else Sleep(20);
            }
            require(ok&&waitFor([&]{return fake.counts().video>before;},3000),"SD picture sent");
            ndi::VideoFrameV2 v;require(fake.video(fake.counts().video-1,&v),"SD header");
            require(v.width==720&&v.height==480&&v.lineStride==768,"SD size kept");
            std::vector<uint8_t> bytes(size_t(v.lineStride)*v.height*3/2);fake.lastBytes(bytes.data(),bytes.size());
            // Column 360 lies in the first stripe (pure red, 0-639): BT.601 limited red is Y 81, Cb 90, Cr 240.
            const size_t at=size_t(240)*v.lineStride+360,uv=size_t(v.lineStride)*v.height+size_t(120)*v.lineStride+360;
            const double y=bytes[at],cb=bytes[uv],cr=bytes[uv+1];
            std::printf("PASS sd-matrix 720x480 red Y=%.0f Cb=%.0f Cr=%.0f (BT.601 81/90/240, BT.709 would be 63/102/240)\n",y,cb,cr);
            require(std::abs(y-81.5)<=2&&std::abs(cb-90.3)<=2&&std::abs(cr-240)<=2,"BT.601 below 720 lines");
        }

        // Subtitles and game HUD: drawn at the sent size, in the picture only while included.
        {
            auto& stack=output.overlays();
            auto box=[](unsigned w,unsigned h,unsigned x,unsigned y,unsigned rw,unsigned rh,engine::OverlayPixelFormat format,std::array<uint8_t,4> px){
                auto image=std::make_shared<engine::GpuOverlayImage>();
                image->serial=engine::GpuOverlayMailbox::nextSerial();image->canvasWidth=w;image->canvasHeight=h;
                image->rectX=x;image->rectY=y;image->rectW=rw;image->rectH=rh;image->format=format;
                image->pixels.resize(size_t(rw)*rh*4);for(size_t i=0;i<image->pixels.size();++i)image->pixels[i]=px[i%4];
                return image;
            };
            using Rgb=std::array<double,3>;
            std::vector<uint8_t> bytes;ndi::VideoFrameV2 v;
            auto send=[&]{
                const size_t before=fake.counts().video;bool ok=false;
                for(unsigned attempt=0;attempt<10&&!ok;++attempt){
                    list=ring.acquireNext(slot,status);require(list,"command list");draw(list,0,1.f);
                    ok=output.record(list,frame);require(ring.submitAndSignal(slot),"submit");
                    if(ok)output.submitted(ctx.fence(),ring.lastSignaledValue());else Sleep(20);
                }
                require(ok&&waitFor([&]{return fake.counts().video>before;},3000),"overlay picture sent");
                require(fake.video(fake.counts().video-1,&v),"overlay picture header");
                bytes.resize(size_t(v.lineStride)*v.height*3/2);require(fake.lastBytes(bytes.data(),bytes.size())==bytes.size(),"overlay picture bytes");
            };
            auto matches=[&](unsigned x,unsigned y,Rgb c){
                const auto want=yuv(c);const size_t uv=size_t(v.lineStride)*v.height+size_t(y/2)*v.lineStride+(x&~1u);
                const bool ok=std::abs(bytes[size_t(y)*v.lineStride+x]-want[0])<=2&&std::abs(bytes[uv]-want[1])<=2&&std::abs(bytes[uv+1]-want[2])<=2;
                if(!ok)std::printf("at %u,%u Y=%u Cb=%u Cr=%u expected %.1f %.1f %.1f\n",x,y,bytes[size_t(y)*v.lineStride+x],bytes[uv],bytes[uv+1],want[0],want[1],want[2]);
                return ok;
            };
            const Rgb red{1,0,0},green{0,1,0},blue{0,0,1},white{1,1,1};
            output.sessionEnded();
            require(!stack.subtitles.extent.load(),"no size asked for before a picture");
            // Switched on while paused with nothing drawn yet: one picture tells the UI the size, then it waits.
            send();require(!output.needsFrame(),"nothing pending");
            output.setIncludeOverlays(true);require(output.needsFrame(),"switched on while paused: a picture to announce the size");
            send();require(stack.subtitles.extent.load()==engine::GpuOverlayMailbox::pack(1920,1080)&&!output.needsFrame(),"size announced once");
            output.setIncludeOverlays(false);
            // Not included: whatever is in the stack stays out, and nothing is asked for.
            stack.subtitles.publish(box(1920,1080,100,900,200,100,engine::OverlayPixelFormat::Bgra8Premultiplied,{255,255,255,255}));
            send();
            require(matches(200,950,red)&&!stack.subtitles.extent.load(),"overlays off: the plain picture, nothing asked of the UI");
            require(!output.needsFrame(),"overlays off: nothing pending");
            // Included: a 3840x2160 picture sent at 1080p asks for 1920x1080. BGRA opaque white
            // over red; RGBA half-transparent blue (premultiplied) over green.
            output.setIncludeOverlays(true);
            require(output.needsFrame(),"a paused picture goes out again for changed subtitles");
            stack.gameSubHud.publish(box(1920,1080,400,100,200,100,engine::OverlayPixelFormat::Rgba8Premultiplied,{0,0,128,128}));
            send();
            require(stack.subtitles.extent.load()==engine::GpuOverlayMailbox::pack(1920,1080)&&stack.gameSubHud.extent.load()==engine::GpuOverlayMailbox::pack(1920,1080),
                    "overlays asked for at the sent size");
            require(matches(200,950,white)&&matches(100,900,white)&&matches(298,998,white),"subtitles over the picture, to the edges of their box");
            require(matches(96,950,red)&&matches(304,950,red)&&matches(200,896,red)&&matches(200,1004,red),"nothing outside the subtitle box");
            require(matches(500,150,{0,127./255,128./255})&&matches(500,300,green),"half-transparent HUD over the picture");
            require(!output.needsFrame(),"one picture is enough for a change");
            // The same picture again, then another size and position, then one discarded list.
            send();require(matches(200,950,white),"unchanged overlay is still drawn");
            stack.subtitles.publish(box(1920,1080,700,500,300,60,engine::OverlayPixelFormat::Bgra8Premultiplied,{0,0,255,255}));
            require(output.needsFrame(),"changed subtitles ask for a picture");
            bool recorded=false;
            for(unsigned attempt=0;attempt<10&&!recorded;++attempt){
                list=ring.acquireNext(slot,status);require(list,"command list");recorded=output.record(list,frame);
                if(recorded)output.discarded();
                require(ring.discardRecording(),"discard");if(!recorded)Sleep(20);
            }
            require(recorded&&output.needsFrame(),"a discarded picture does not count as sent");
            send();require(matches(850,530,red)&&matches(200,950,red),"new subtitles drawn and the old ones gone after a discarded picture");
            // Changing text while earlier pictures wait on the GPU: the queue is held, three pictures with
            // three overlay sizes are recorded, then it runs. The replaced textures must still be there.
            ComPtr<ID3D12Fence> gate;require(SUCCEEDED(ctx.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))),"gate");
            for(unsigned round=1;round<=10;++round){
                const size_t before=fake.counts().video;unsigned recordedNow=0;
                require(SUCCEEDED(ctx.directQueue()->Wait(gate.Get(),round)),"hold the queue");
                for(unsigned i=0;i<3;++i){
                    Sleep(25);
                    stack.subtitles.publish(box(1920,1080,100,900,200+round*8+i*2,40+i,engine::OverlayPixelFormat::Bgra8Premultiplied,{255,255,255,255}));
                    list=ring.acquireNext(slot,status);require(list,"command list");draw(list,0,1.f);
                    const bool ok=output.record(list,frame);require(ring.submitAndSignal(slot),"submit");
                    if(ok){output.submitted(ctx.fence(),ring.lastSignaledValue());++recordedNow;}
                }
                require(recordedNow==3&&fake.counts().video==before,"three pictures waiting on the GPU");
                require(SUCCEEDED(gate->Signal(round)),"release the queue");
                require(waitFor([&]{return fake.counts().video==before+3;},3000),"all three sent");
                require(fake.lastBytes(bytes.data(),bytes.size())==bytes.size()&&matches(200,920,white)&&matches(200,950,red),"newest overlay in the newest picture");
                require(SUCCEEDED(ctx.device()->GetDeviceRemovedReason()),"device kept");
            }
            stack.subtitles.publish(box(1920,1080,100,900,200,79,engine::OverlayPixelFormat::Bgra8Premultiplied,{255,255,255,255}));send();
            // Another output size: the old drawing is stretched until the UI has drawn the new one.
            output.setMaxHeight(1440);send();
            require(v.width==2560&&stack.subtitles.extent.load()==engine::GpuOverlayMailbox::pack(2560,1440),"new size asked for after a size switch");
            require(matches(268,1226,white),"old drawing in the same place at the new size");
            output.setMaxHeight(1080);
            stack.subtitles.publish({});stack.gameSubHud.publish({});send();
            require(matches(200,920,red)&&matches(500,150,green),"cleared overlays leave the plain picture");
            stack.subtitles.publish(box(1920,1080,100,900,200,100,engine::OverlayPixelFormat::Bgra8Premultiplied,{255,255,255,255}));
            send();require(matches(200,950,white),"subtitles back");
            output.setIncludeOverlays(false);
            require(!stack.subtitles.extent.load()&&output.needsFrame(),"switching off asks for a clean picture");
            send();require(matches(200,950,red)&&!output.needsFrame(),"switched off: the plain picture");
            // The receiver leaving stops the drawing too.
            output.setIncludeOverlays(true);send();require(stack.subtitles.extent.load()!=0,"included again");
            fake.setConnections(0);require(waitFor([&]{return output.status().receivers==0&&!stack.subtitles.extent.load();},2000),"no receiver: nothing asked of the UI");
            fake.setConnections(1);require(waitFor([&]{return output.status().receivers==1;},2000),"receiver back");
            output.setIncludeOverlays(false);stack.subtitles.publish({});
            std::printf("PASS overlays\n");
        }

        // Cadence and sound: 240 presented frames at 120 fps (jittered +-0.75 ms), stereo
        // in 10 ms blocks; a second endpoint's 5.1 must be ignored while the first plays.
        {
            output.discontinuity();
            const auto c0=fake.counts();
            HANDLE timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);require(timer,"timer");
            const auto origin=std::chrono::steady_clock::now()+std::chrono::milliseconds(20);
            unsigned accepted=0;int a=0,b=0;
            std::vector<float> stereo(480*2),surround(480*6,0.f);
            for(size_t i=0;i<480;++i){stereo[2*i]=.25f;stereo[2*i+1]=-.5f;}
            auto audioSink=sink::recordingAudioSink();require(bool(audioSink),"output listens to the audio tap while on");
            const sink::AudioFormat fmt2{};sink::AudioFormat fmt6;fmt6.channels=6;fmt6.mask=0x3F;
            int64_t nextAudioUs=sink::recordingClockUs()+30000;const int64_t audioStartUs=nextAudioUs;
            std::vector<int64_t> recordTimes;
            for(unsigned i=1;i<=240;++i){
                const auto due=origin+std::chrono::microseconds(int64_t(i)*1000000/120+(i%2?750:-750));
                const auto left=std::chrono::duration_cast<std::chrono::microseconds>(due-std::chrono::steady_clock::now()).count();
                if(left>0){LARGE_INTEGER wait{};wait.QuadPart=-left*10;SetWaitableTimer(timer,&wait,0,nullptr,nullptr,FALSE);WaitForSingleObject(timer,100);}
                list=ring.acquireNext(slot,status);require(list,"command list");
                draw(list,0,float(i%7+1)/8.f);
                const int64_t recordAt=std::chrono::duration_cast<std::chrono::duration<int64_t,std::ratio<1,10000000>>>(std::chrono::steady_clock::now().time_since_epoch()).count();
                const bool ok=output.record(list,frame);accepted+=ok;if(ok)recordTimes.push_back(recordAt);
                require(ring.submitAndSignal(slot),"submit");
                if(ok)output.submitted(ctx.fence(),ring.lastSignaledValue());
                while(nextAudioUs<sink::recordingClockUs()+40000){
                    audioSink->renderedPcm(stereo.data(),480,fmt2,nextAudioUs,&a);
                    audioSink->renderedPcm(surround.data(),480,fmt6,nextAudioUs,&b);
                    nextAudioUs+=10000;
                }
            }
            CloseHandle(timer);
            require(ring.waitIdle(),"GPU idle");
            Sleep(200);
            const auto c1=fake.counts();
            const size_t sent=c1.video-c0.video;
            std::vector<int64_t> stamps;
            for(size_t i=c0.video;i<c1.video;++i){ndi::VideoFrameV2 v;fake.video(i,&v);stamps.push_back(v.timecode);}
            std::vector<double> gaps;
            for(size_t i=1;i<stamps.size();++i)gaps.push_back(double(stamps[i]-stamps[i-1])/1e4);
            std::sort(gaps.begin(),gaps.end());
            const double median=gaps.empty()?0:gaps[gaps.size()/2];
            bool monotonic=true;for(size_t i=1;i<stamps.size();++i)monotonic=monotonic&&stamps[i]>stamps[i-1];
            std::printf("CADENCE presented=240@120fps accepted=%u sent=%zu medianGapMs=%.3f dropped=%llu\n",accepted,sent,median,(unsigned long long)output.status().dropped);
            require(accepted>=115&&accepted<=125,"every second presented frame taken for 60 fps");
            require(sent==accepted,"every accepted frame sent");
            require(monotonic&&std::abs(median-16.667)<1.0,"timecodes on an even 60 fps grid");
            // Sound.
            size_t blocks=0,stereoBlocks=0;bool planar=true,timed=true,surroundSeen=false;int64_t lastTc=0;
            for(size_t i=c0.audio;i<c1.audio;++i){
                ndi::AudioFrameV3 f;float first[8]{};require(fake.audio(i,&f,first),"audio header");++blocks;
                if(f.channels==6)surroundSeen=true;
                if(f.channels==2){
                    ++stereoBlocks;
                    planar=planar&&f.fourcc==ndi::kFourccFltp&&f.sampleRate==48000&&f.samples==480&&f.channelStride==480*4&&first[0]==.25f&&first[1]==-.5f;
                    timed=timed&&(!lastTc||f.timecode-lastTc==100000);lastTc=f.timecode;
                }
            }
            std::printf("AUDIO blocks=%zu stereo=%zu planar=%d evenTimecodes=%d secondEndpointIgnored=%d\n",blocks,stereoBlocks,planar,timed,!surroundSeen);
            require(stereoBlocks>=150,"stereo sent alongside the pictures");
            require(planar,"FLTP planes deinterleaved in channel order");
            require(timed,"audio timecodes 10 ms apart");
            require(!surroundSeen,"one endpoint at a time");
            // One clock for both: audio timecode - playout and picture timecode - presentation
            // time are the same UTC offset (a picture's stamp is its 60 fps grid point, within
            // half a 120 fps interval of when it was presented).
            ndi::AudioFrameV3 firstBlock{};float planes[8]{};
            for(size_t i=c0.audio;i<c1.audio;++i){require(fake.audio(i,&firstBlock,planes),"audio header");if(firstBlock.channels==2)break;}
            const int64_t audioOffset=firstBlock.timecode-audioStartUs*10;
            std::vector<double> skew;
            for(size_t i=0;i<stamps.size()&&i<recordTimes.size();++i)skew.push_back(double(stamps[i]-recordTimes[i]-audioOffset)/1e4);
            std::sort(skew.begin(),skew.end());
            const double skewMedian=skew.empty()?1e9:skew[skew.size()/2],skewMax=skew.empty()?1e9:std::max(std::abs(skew.front()),std::abs(skew.back()));
            std::printf("AV same-clock picture-vs-sound offset median=%.3f ms max=%.3f ms\n",skewMedian,skewMax);
            require(std::abs(skewMedian)<2.0&&skewMax<9.0,"pictures and sound stamped on one clock");
        }

        // A new source: a picture still in flight is not sent; NDI lets go of the old one.
        {
            const auto c0=fake.counts();
            list=ring.acquireNext(slot,status);require(list,"command list");
            draw(list,0,.5f);
            Sleep(20);
            require(output.record(list,frame),"in-flight picture");
            output.sessionEnded();
            require(ring.submitAndSignal(slot),"submit");output.submitted(ctx.fence(),ring.lastSignaledValue());
            require(ring.waitIdle(),"GPU idle");Sleep(150);
            const auto c1=fake.counts();
            require(c1.video==c0.video,"old source's picture dropped");
            require(c1.flushes>c0.flushes,"held picture released on the source switch");
        }

        // Size switch: 1440p.
        {
            output.setMaxHeight(1440);
            bool switched=false;
            for(unsigned i=0;i<30&&!switched;++i){
                list=ring.acquireNext(slot,status);require(list,"command list");draw(list,0,1.f);
                const bool ok=output.record(list,frame);require(ring.submitAndSignal(slot),"submit");
                if(ok)output.submitted(ctx.fence(),ring.lastSignaledValue());
                Sleep(25);
                ndi::VideoFrameV2 v{};const auto n=fake.counts().video;
                switched=n&&fake.video(n-1,&v)&&v.width==2560&&v.height==1440&&v.lineStride==2560;
            }
            require(switched,"1440p after the size switch");
            std::printf("PASS size-switch 2560x1440\n");
        }

        // The last receiver leaves: the held picture is released and nothing more is recorded.
        {
            const auto c0=fake.counts();
            fake.setConnections(0);
            require(waitFor([&]{return output.status().receivers==0;},2000),"receiver left");
            require(waitFor([&]{return fake.counts().flushes>c0.flushes;},1000),"held picture released");
            list=ring.acquireNext(slot,status);require(list,"command list");
            require(!output.record(list,frame)&&!output.blocksPrepareAhead()&&!output.needsFrame(),"nobody receiving: no GPU work");
            require(ring.discardRecording(),"discard");
        }

        // A quick off/on while the output thread is mid-loop still ends Ready with one sender.
        for(unsigned i=0;i<20;++i){
            output.stop();output.start(1080);
            require(waitFor([&]{return output.status().state==engine::NdiState::Ready;},3000),"quick off/on reaches Ready");
        }
        require(waitFor([&]{return fake.counts().senders==1;},2000),"quick off/on: one sender");

        // Stop and start again: one sender at a time, the old one destroyed.
        output.stop();
        require(waitFor([&]{return fake.counts().senders==0;},2000),"sender destroyed on stop");
        require(output.status().state==engine::NdiState::Off,"off after stop");
        output.start(1080);
        require(waitFor([&]{return output.status().state==engine::NdiState::Ready&&fake.counts().senders==1;},3000),"restart");
        output.stop();
        require(waitFor([&]{return fake.counts().senders==0;},2000),"stopped again");
        const auto final=fake.counts();
        require(final.violations==0,"NDI's buffer untouched until released (zero-copy hand-over)");
        std::printf("PASS lifecycle created=%d destroyed=%d flushes=%d heldViolations=%d\n",final.created,final.destroyed,final.flushes,final.violations);
        require(ring.drainQueue(),"final GPU drain");
    }
    unsigned errors=0;
    if(debug)for(UINT64 i=0;i<debug->GetNumStoredMessagesAllowedByRetrievalFilter();++i){
        SIZE_T n=0;debug->GetMessage(i,nullptr,&n);std::vector<uint8_t> bytes(n);auto* m=reinterpret_cast<D3D12_MESSAGE*>(bytes.data());debug->GetMessage(i,m,&n);
        if(m->Severity<=D3D12_MESSAGE_SEVERITY_ERROR){++errors;std::printf("D3D12 %.*s\n",int(m->DescriptionByteLength),m->pDescription);}
    }
    require(errors==0,"D3D12 debug errors");
    ring.shutdown();
    std::printf("PASS gpu debugErrors=%u\n",errors);
}

int main(){
    try{
        const auto fakePath=besideExe(L"veyra_fake_ndi_runtime.dll");
        require(std::filesystem::is_regular_file(fakePath),"fake runtime beside the test");
        sizes();
        runtimeLoading(fakePath);
        notInstalled();
        gpu(fakePath);
        std::printf("PASS checks=%u\n",checks);
        return 0;
    }catch(const std::exception& e){
        std::printf("FAILED after %u checks: %s\n",checks,e.what());
        return 1;
    }
}
