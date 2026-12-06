// SPDX-License-Identifier: GPL-3.0-only
// Loads the user's installed NDI(R) Runtime (fork-only optional output). See NdiRuntime.h.
#include "veyra/engine/NdiRuntime.h"
#include "veyra/FileIdentity.h"
#include "veyra/Log.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>

namespace veyra::engine::ndi {
namespace {
constexpr const wchar_t* kDll=L"Processing.NDI.Lib.x64.dll";
std::string utf8(const std::wstring& text){
    const int n=WideCharToMultiByte(CP_UTF8,0,text.data(),int(text.size()),nullptr,0,nullptr,nullptr);
    std::string out(size_t(std::max(0,n)),'\0');
    if(n)WideCharToMultiByte(CP_UTF8,0,text.data(),int(text.size()),out.data(),n,nullptr,nullptr);
    return out;
}
std::wstring processVariable(const wchar_t* name){
    wchar_t buffer[32768]{};
    const DWORD n=GetEnvironmentVariableW(name,buffer,DWORD(std::size(buffer)));
    return n&&n<std::size(buffer)?std::wstring(buffer,n):std::wstring();
}
// The installer sets the variable machine-wide; a player started before the install
// still has the old environment block, so read the registry as well.
std::wstring machineVariable(const wchar_t* name){
    wchar_t value[32768]{};DWORD bytes=sizeof(value);DWORD type=0;
    if(RegGetValueW(HKEY_LOCAL_MACHINE,L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment",name,
                    RRF_RT_REG_SZ|RRF_RT_REG_EXPAND_SZ|RRF_NOEXPAND,&type,value,&bytes)!=ERROR_SUCCESS)return {};
    std::wstring text(value);
    if(type==REG_EXPAND_SZ){
        wchar_t expanded[32768]{};
        const DWORD n=ExpandEnvironmentStringsW(text.c_str(),expanded,DWORD(std::size(expanded)));
        text=n&&n<=std::size(expanded)?std::wstring(expanded):std::wstring();
    }
    return text;
}
template<class T> bool bind(HMODULE module,const char* name,T& target){
    target=reinterpret_cast<T>(GetProcAddress(module,name));
    return target!=nullptr;
}
}

std::wstring installedRuntimePath(){
    for(const wchar_t* name:{L"NDI_RUNTIME_DIR_V6",L"NDI_RUNTIME_DIR_V5"}){
        for(const auto& dir:{processVariable(name),machineVariable(name)}){
            if(dir.empty())continue;
            const std::filesystem::path folder(dir);
            if(!folder.is_absolute())continue;
            std::error_code ec;const auto file=folder/kDll;
            if(std::filesystem::is_regular_file(file,ec))return file.wstring();
        }
    }
    return {};
}

std::unique_ptr<Runtime> Runtime::loadInstalled(LoadResult& result,std::wstring& detail){
    const auto path=installedRuntimePath();
    if(path.empty()){result=LoadResult::NotInstalled;detail=L"no NDI_RUNTIME_DIR_V6/V5";return nullptr;}
    return loadFile(path,true,result,detail);
}

std::unique_ptr<Runtime> Runtime::loadFile(const std::wstring& path,bool requireSignature,LoadResult& result,std::wstring& detail){
    std::error_code ec;
    if(path.empty()||!std::filesystem::path(path).is_absolute()||!std::filesystem::is_regular_file(path,ec)){
        result=LoadResult::NotInstalled;detail=path;return nullptr;
    }
    FileIdentity identity;IdentityError identityError=IdentityError::None;
    computeFileIdentity(path,identity,identityError);
    if(requireSignature&&!identity.signatureValid){
        result=LoadResult::Untrusted;
        detail=std::format(L"{} WinVerifyTrust=0x{:08X}",path,identity.winTrustError);
        log::warn("ndi",std::format("runtime not loaded: invalid Authenticode signature winTrust=0x{:08X} path={}",identity.winTrustError,utf8(path)));
        return nullptr;
    }
    log::info("ndi",std::format("runtime file={} version={} signed={} signer={} sha256={}",utf8(path),utf8(identity.fileVersion),
        identity.signatureValid,utf8(identity.signerSubject),identity.sha256Upper));
    const HMODULE module=LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!module){
        result=LoadResult::NotInstalled;detail=std::format(L"{} LoadLibraryEx={}",path,GetLastError());
        log::warn("ndi",std::format("runtime LoadLibraryEx failed win32={}",GetLastError()));
        return nullptr;
    }
    std::unique_ptr<Runtime> runtime(new Runtime());
    runtime->module_=module;runtime->path_=path;
    auto& f=runtime->fn_;
    const char* missing=nullptr;
    if(!bind(module,"NDIlib_initialize",f.initialize))missing="NDIlib_initialize";
    else if(!bind(module,"NDIlib_destroy",f.destroy))missing="NDIlib_destroy";
    else if(!bind(module,"NDIlib_version",f.version))missing="NDIlib_version";
    else if(!bind(module,"NDIlib_send_create",f.sendCreate))missing="NDIlib_send_create";
    else if(!bind(module,"NDIlib_send_destroy",f.sendDestroy))missing="NDIlib_send_destroy";
    else if(!bind(module,"NDIlib_send_send_video_async_v2",f.sendVideoAsync))missing="NDIlib_send_send_video_async_v2";
    else if(!bind(module,"NDIlib_send_send_audio_v3",f.sendAudio))missing="NDIlib_send_send_audio_v3";
    else if(!bind(module,"NDIlib_send_get_no_connections",f.connections))missing="NDIlib_send_get_no_connections";
    if(missing){
        result=LoadResult::MissingExport;detail=std::wstring(missing,missing+strlen(missing));
        log::warn("ndi",std::format("runtime lacks export {}",missing));
        runtime->fn_.destroy=nullptr;   // never initialised
        return nullptr;
    }
    if(!f.initialize()){
        result=LoadResult::InitFailed;detail=L"NDIlib_initialize";
        log::warn("ndi","NDIlib_initialize returned false (unsupported CPU?)");
        runtime->fn_.destroy=nullptr;
        return nullptr;
    }
    if(const char* v=f.version())runtime->version_=v;
    result=LoadResult::Loaded;detail.clear();
    log::info("ndi",std::format("runtime loaded version={}",runtime->version_));
    return runtime;
}

Runtime::~Runtime(){
    if(fn_.destroy)fn_.destroy();
    if(module_)FreeLibrary(module_);
}

} // namespace veyra::engine::ndi
