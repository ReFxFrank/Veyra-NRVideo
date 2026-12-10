// SPDX-License-Identifier: GPL-3.0-only
// Optional NDI(R) output controls (fork-only); the sender is owned by the engine (NdiOutput.h).
// The switch is not remembered: the output is off at every start, like the virtual camera.
#include "../QmlPlayerBridge_p.h"
#include "veyra/ui/UiLanguage.h"
#include "veyra/Log.h"
#include <exception>
namespace veyra::ui {
namespace {
QString stateName(engine::NdiState state){
    switch(state){
    case engine::NdiState::Starting:return QStringLiteral("starting");
    case engine::NdiState::Ready:return QStringLiteral("ready");
    case engine::NdiState::Failed:return QStringLiteral("failed");
    default:return QStringLiteral("off");
    }
}
}
bool QmlPlayerBridge::ndiOutputEnabled()const{return impl_->ndiOutputState.value("enabled").toBool();}
QVariantMap QmlPlayerBridge::ndiOutputState()const{return impl_->ndiOutputState;}
int QmlPlayerBridge::ndiOutputSize()const{
    const int n=impl_->prefInt("ndiOutputSize",1080);return n==1440||n==2160?n:1080;
}
void QmlPlayerBridge::setNdiOutputEnabled(bool enabled){
    try{
        impl_->engine.setNdiOutputIncludeOverlays(impl_->prefBool("ndiOutputSubtitles",true));
        impl_->engine.setNdiOutput(enabled,uint32_t(ndiOutputSize()));
    }
    catch(const std::exception& e){log::error("ndi",e.what());emit notice(tr("NDI 输出操作失败，请查看日志"),true);}
    catch(...){log::error("ndi","unknown NDI output action failure");emit notice(tr("NDI 输出操作失败，请查看日志"),true);}
    pollNdiOutput();
}
void QmlPlayerBridge::pollNdiOutput(){
    const auto s=impl_->engine.ndiOutputSnapshot();
    const bool enabled=s.state!=engine::NdiState::Off;
    // Idle ticks with the output off allocate nothing.
    if(!enabled&&!impl_->ndiOutputState.isEmpty()&&!impl_->ndiOutputState.value("enabled").toBool()&&
       impl_->ndiOutputState.value("installed").toBool()==s.installed&&impl_->ndiOutputState.value("maxHeight").toUInt()==s.maxHeight)return;
    QVariantMap state{{"enabled",enabled},{"state",stateName(s.state)},{"installed",s.installed},
        {"receivers",s.receivers},{"width",s.width},{"height",s.height},{"maxHeight",s.maxHeight},
        {"audioChannels",s.audioChannels},
        {"frames",QVariant::fromValue(qulonglong(s.frames))},{"dropped",QVariant::fromValue(qulonglong(s.dropped))},
        {"audioDropped",QVariant::fromValue(qulonglong(s.audioDropped))},
        {"runtimeVersion",QString::fromStdString(s.runtimeVersion)},
        {"sourceName",QString::fromStdWString(s.sourceName)},
        {"error",s.error.empty()?QString():i18n::text(s.error)}};
    if(state==impl_->ndiOutputState)return;
    const auto old=impl_->ndiOutputState;impl_->ndiOutputState=state;
    syncNdiOverlays();
    emit ndiOutputChanged();
    if(!s.error.empty()&&old.value("error")!=state.value("error"))emit notice(state.value("error").toString(),true);
}
bool QmlPlayerBridge::ndiOverlaysNeeded()const{
    return ndiOutputEnabled()&&impl_->ndiOutputState.value("receivers").toUInt()>0&&impl_->prefBool("ndiOutputSubtitles",true);
}
void QmlPlayerBridge::syncNdiOverlays(){
    auto& i=*impl_;
    const bool needed=ndiOverlaysNeeded();
    if(needed==i.ndiOverlaysOn)return;
    i.ndiOverlaysOn=needed;
    updateNdiHud();
    if(needed)drawSubtitleOverlay();else i.clearNdiSubtitles();
}
// The game HUD at the sent size, with its own offscreen renderer: the capture renderer
// draws at the recording's and the virtual camera's size.
void QmlPlayerBridge::updateNdiHud(){
    auto& i=*impl_;
    if(!ndiOverlaysNeeded())i.ndiHud.reset();   // clears what it published
    else if(!i.captureHudState.value(QStringLiteral("active")).toBool()){
        if(i.ndiHud)i.ndiHud->setState(i.captureHudState);
    }else{
        const QUrl source=gameSubHudSource();
        if(!i.ndiHud)i.ndiHud=std::make_unique<RecordingHudRenderer>(&i.engine.ndiOverlays().gameSubHud,source,/*displayMode=*/false);
        else i.ndiHud->setSource(source);
        i.ndiHud->setState(i.captureHudState);
    }
    updateGameSubGpuPriorityCap();
}
void QmlPlayerBridge::Impl::clearNdiSubtitles(){
    ndiSubtitleRasterizer.clearCache();
    if(engine.ndiOverlays().subtitles.serial()!=0)engine.ndiOverlays().subtitles.publish({});
}
// `view` is the capture view: no window zoom and no room for on-screen controls.
void QmlPlayerBridge::Impl::drawNdiSubtitles(const std::vector<SubtitleLine>& lines,const SubtitleView& view){
    if(!ndiOverlaysOn)return;
    if(ndiHud)ndiHud->syncOverlayExtent();
    auto& mailbox=engine.ndiOverlays().subtitles;
    const uint64_t extent=mailbox.extent.load(std::memory_order_relaxed);
    // Between sources: the HUD renderer waits for a size and would leave its last picture for the
    // next source; it draws again by itself once there is one.
    if(!extent&&engine.ndiOverlays().gameSubHud.serial()!=0)engine.ndiOverlays().gameSubHud.publish({});
    if(!extent||lines.empty()){
        if(mailbox.serial()!=0)clearNdiSubtitles();
        return;
    }
    std::shared_ptr<const engine::GpuOverlayImage> image;bool unchanged=true;
    ndiSubtitleRasterizer.rasterize(int(extent>>32),int(uint32_t(extent)),96u,lines,view,image,unchanged);
    if(!unchanged)mailbox.publish(std::move(image));
}
}
