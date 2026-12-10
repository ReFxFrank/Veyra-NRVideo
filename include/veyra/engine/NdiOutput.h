// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Optional NDI(R) output (fork-only, off by default): the processed, presented
// frame as NV12 plus the rendered audio, sent over the network with the user's
// installed NDI Runtime (NdiRuntime.h). The picture path is the virtual
// camera's: GPU conversion in the presentation command list, bounded
// asynchronous readback (five slots), frames dropped and counted when every
// slot is busy. The engine thread never waits: record() only records commands,
// and with the output on but nobody receiving it returns before touching the GPU.
#include "veyra/engine/GpuOverlay.h"
#include "veyra/engine/PresentCapture.h"
#include <cstdint>
#include <memory>
#include <string>

namespace veyra::engine {

enum class NdiState {Off,Starting,Ready,Failed};

struct NdiOutputStatus {
    NdiState state=NdiState::Off;
    bool installed=false;            // an NDI Runtime was found
    uint32_t receivers=0;
    uint32_t width=0,height=0;       // what is sent, 0 before the first frame
    uint32_t maxHeight=1080;         // the size picked: 1080, 1440 or 2160
    uint32_t audioChannels=0;
    uint64_t frames=0,dropped=0,audioBlocks=0,audioDropped=0;
    std::string runtimeVersion;
    std::wstring sourceName;         // as receivers list it: "<computer> (Veyra)"
    std::wstring error;              // Chinese source text (translated by the interface)
};

class NdiOutput final : public PresentCapture {
public:
    struct Options {
        std::wstring runtimeFile;        // tests: load this file instead of the installed runtime
        bool requireSignature=true;
        std::string sourceName="Veyra";  // the NDI source name on this computer
        bool tapAudio=true;              // tests can leave the global audio tap alone
    };
    NdiOutput();
    explicit NdiOutput(Options options);
    ~NdiOutput() override;
    NdiOutput(const NdiOutput&)=delete;
    NdiOutput& operator=(const NdiOutput&)=delete;

    // UI thread. Loading the runtime and announcing the source happen on the
    // output's own thread; status() reports Starting, Ready or Failed.
    void start(uint32_t maxHeight);
    void stop();
    void setMaxHeight(uint32_t maxHeight);
    // Engine thread: seek, pause, capture drop, resize: the picture timing restarts
    // and queued audio is dropped. The source and its receivers stay.
    void discontinuity();
    // A new source or the end of playback: pictures still in flight are not sent.
    void sessionEnded();
    NdiOutputStatus status()const;

    // Subtitles and the game HUD in the sent picture. The output has its own overlay stack,
    // apart from the one recordings and the virtual camera share: the UI draws into it at
    // `extent`, the exact size sent, which is 0 while nothing is wanted (off, or no receiver).
    void setIncludeOverlays(bool include);
    OverlayStack& overlays();

    // The size sent for a frame of `width` x `height` with the cap `maxHeight`
    // (a 16:9 box): aspect kept, never larger than the frame, even sides.
    static void outputSize(uint32_t width,uint32_t height,uint32_t maxHeight,uint32_t& outWidth,uint32_t& outHeight);

    bool needsFrame()const override;
    bool blocksPrepareAhead()const override;
    bool record(ID3D12GraphicsCommandList* list,const Frame& frame) override;
    void submitted(ID3D12Fence* fence,uint64_t value) override;
    void discarded() override;
private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace veyra::engine
