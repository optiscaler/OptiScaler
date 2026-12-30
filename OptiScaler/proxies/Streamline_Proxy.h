#pragma once

#include "SysUtils.h"
#include "Util.h"
#include "Config.h"
#include "Logger.h"

#include <proxies/Ntdll_Proxy.h>
#include <proxies/KernelBase_Proxy.h>
#include <hooks/Reflex_Hooks.h>
#include <hooks/Streamline_Hooks.h>
#include <hooks/LibraryLoad_Hooks.h>

#include <sl.h>
#include <sl_pcl.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>

#include <vulkan/vulkan.h>
#include <sl_helpers_vk.h>

#include <wrl/client.h>

#include <atomic>
#include <utility>

#pragma comment(lib, "Version.lib")

class StreamlineProxy
{
  public:
    // Interposer
    typedef decltype(&slInit) PFN_slInit;
    typedef decltype(&slShutdown) PFN_slShutdown;
    typedef decltype(&slIsFeatureSupported) PFN_slIsFeatureSupported;
    typedef decltype(&slIsFeatureLoaded) PFN_slIsFeatureLoaded;
    typedef decltype(&slSetFeatureLoaded) PFN_slSetFeatureLoaded;
    typedef decltype(&slSetTagForFrame) PFN_slSetTagForFrame;
    typedef decltype(&slSetTag) PFN_slSetTag;
    typedef decltype(&slSetConstants) PFN_slSetConstants;
    typedef decltype(&slGetFeatureRequirements) PFN_slGetFeatureRequirements;
    typedef decltype(&slGetFeatureVersion) PFN_slGetFeatureVersion;
    typedef decltype(&slAllocateResources) PFN_slAllocateResources;
    typedef decltype(&slFreeResources) PFN_slFreeResources;
    typedef decltype(&slEvaluateFeature) PFN_slEvaluateFeature;
    typedef decltype(&slUpgradeInterface) PFN_slUpgradeInterface;
    typedef decltype(&slGetNativeInterface) PFN_slGetNativeInterface;
    typedef decltype(&slGetFeatureFunction) PFN_slGetFeatureFunction;
    typedef decltype(&slGetNewFrameToken) PFN_slGetNewFrameToken;
    typedef decltype(&slSetD3DDevice) PFN_slSetD3DDevice;
    typedef PFun_slSetVulkanInfo* PFN_slSetVulkanInfo;

    typedef HRESULT (*PFN_CreateDxgiFactory)(REFIID riid, IDXGIFactory** ppFactory);
    typedef HRESULT (*PFN_CreateDxgiFactory1)(REFIID riid, IDXGIFactory1** ppFactory);
    typedef HRESULT (*PFN_CreateDxgiFactory2)(UINT Flags, REFIID riid, IDXGIFactory2** ppFactory);

    // Plugin
    typedef void* (*PFN_slGetPluginFunction)(const char* functionName);

    // DLSSG
    typedef decltype(&slDLSSGSetOptions) PFN_slDLSSGSetOptions;
    typedef decltype(&slDLSSGGetState) PFN_slDLSSGGetState;

    // Reflex
    typedef decltype(&slReflexGetState) PFN_slReflexGetState;
    typedef decltype(&slReflexSleep) PFN_slReflexSleep;
    typedef decltype(&slReflexSetOptions) PFN_slReflexSetOptions;
    typedef decltype(&slReflexSetCameraData) PFN_slReflexSetCameraData;
    typedef decltype(&slReflexGetPredictedCameraData) PFN_slReflexGetPredictedCameraData;

    // PCL
    typedef decltype(&slPCLGetState) PFN_slPCLGetState;
    typedef decltype(&slPCLSetMarker) PFN_slPCLSetMarker;
    typedef decltype(&slPCLSetOptions) PFN_slPCLSetOptions;

    static HMODULE Module() { return _dll; }

    static bool LoadStreamline()
    {
        if (_dll != nullptr)
            return true;

        ScopedInitThread initScope;
        auto owner = State::GetOwner();
        if (State::Instance().activeFgOutput == FGOutput::DLSSG)
        {
            State::DisableChecks(owner, "sl.");
        }
        else
        {
            State::DisableChecks(owner);
        }

        std::filesystem::path localSlPath(Config::Instance()->MainDllPath.value());
        localSlPath = localSlPath / L"streamline"; // Hardcoded streamline folder

        std::filesystem::path slInterposerPath = localSlPath / L"sl.interposer.dll";
        LOG_INFO(L"Trying to load sl.interposer.dll from dll path: {}", slInterposerPath.wstring());
        _dll = NtdllProxy::LoadLibraryExW_Ldr(slInterposerPath.c_str(), NULL, NULL);

        State::EnableChecks(owner);

        if (_dll != nullptr)
        {
            State::Instance().TrackOptiSlModule(_dll);
            State::Instance().optiSlInterposer = _dll;
            LoadCommon();
            auto dlssgPath = localSlPath / L"nvngx_dlssg.dll"; // TODO: maybe some search?
            State::Instance().optiDLSSG = NtdllProxy::LoadLibraryExW_Ldr(dlssgPath.c_str(), NULL, NULL);
            State::Instance().TrackOptiSlModule(State::Instance().optiDLSSG);

            return HookStreamline(_dll);
        }

        return false;
    }

    // Loaded before slInit to tell it apart from the game's
    static void LoadCommon()
    {
        auto& optiSlCommon = State::Instance().optiSlCommon;

        if (optiSlCommon != nullptr)
            return;

        ScopedInitThread initScope;
        std::filesystem::path path(Config::Instance()->MainDllPath.value());
        path = path / L"streamline" / L"sl.common.dll";
        optiSlCommon = NtdllProxy::LoadLibraryExW_Ldr(path.c_str(), NULL, NULL);
        State::Instance().TrackOptiSlModule(optiSlCommon);
    }

    static bool HookStreamline(HMODULE slModule)
    {
        // if already hooked
        if (_dll != nullptr && _slInit != nullptr)
            return true;

        spdlog::info("");

        if (slModule == nullptr)
            return false;

        _dll = slModule;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};

            if (_dll != nullptr)
            {
                // Common
                _slInit = (PFN_slInit) KernelBaseProxy::GetProcAddress_()(_dll, "slInit");
                _slShutdown = (PFN_slShutdown) KernelBaseProxy::GetProcAddress_()(_dll, "slShutdown");
                _slIsFeatureSupported =
                    (PFN_slIsFeatureSupported) KernelBaseProxy::GetProcAddress_()(_dll, "slIsFeatureSupported");
                _slIsFeatureLoaded =
                    (PFN_slIsFeatureLoaded) KernelBaseProxy::GetProcAddress_()(_dll, "slIsFeatureLoaded");
                _slSetFeatureLoaded =
                    (PFN_slSetFeatureLoaded) KernelBaseProxy::GetProcAddress_()(_dll, "slSetFeatureLoaded");
                _slSetTagForFrame = (PFN_slSetTagForFrame) KernelBaseProxy::GetProcAddress_()(_dll, "slSetTagForFrame");
                _slSetTag = (PFN_slSetTag) KernelBaseProxy::GetProcAddress_()(_dll, "slSetTag");
                _slSetConstants = (PFN_slSetConstants) KernelBaseProxy::GetProcAddress_()(_dll, "slSetConstants");
                _slGetFeatureRequirements =
                    (PFN_slGetFeatureRequirements) KernelBaseProxy::GetProcAddress_()(_dll, "slGetFeatureRequirements");
                _slGetFeatureVersion =
                    (PFN_slGetFeatureVersion) KernelBaseProxy::GetProcAddress_()(_dll, "slGetFeatureVersion");
                _slAllocateResources =
                    (PFN_slAllocateResources) KernelBaseProxy::GetProcAddress_()(_dll, "slAllocateResources");
                _slFreeResources = (PFN_slFreeResources) KernelBaseProxy::GetProcAddress_()(_dll, "slFreeResources");
                _slEvaluateFeature =
                    (PFN_slEvaluateFeature) KernelBaseProxy::GetProcAddress_()(_dll, "slEvaluateFeature");
                _slUpgradeInterface =
                    (PFN_slUpgradeInterface) KernelBaseProxy::GetProcAddress_()(_dll, "slUpgradeInterface");
                _slGetNativeInterface =
                    (PFN_slGetNativeInterface) KernelBaseProxy::GetProcAddress_()(_dll, "slGetNativeInterface");
                _slGetFeatureFunction =
                    (PFN_slGetFeatureFunction) KernelBaseProxy::GetProcAddress_()(_dll, "slGetFeatureFunction");
                _slGetNewFrameToken =
                    (PFN_slGetNewFrameToken) KernelBaseProxy::GetProcAddress_()(_dll, "slGetNewFrameToken");
                _slSetD3DDevice = (PFN_slSetD3DDevice) KernelBaseProxy::GetProcAddress_()(_dll, "slSetD3DDevice");
                _slSetVulkanInfo = (PFN_slSetVulkanInfo) KernelBaseProxy::GetProcAddress_()(_dll, "slSetVulkanInfo");
                _vkGetDeviceProcAddr =
                    (PFN_vkGetDeviceProcAddr) KernelBaseProxy::GetProcAddress_()(_dll, "vkGetDeviceProcAddr");
                _slCreateDxgiFactory =
                    (PFN_CreateDxgiFactory) KernelBaseProxy::GetProcAddress_()(_dll, "CreateDXGIFactory");
                _slCreateDxgiFactory1 =
                    (PFN_CreateDxgiFactory1) KernelBaseProxy::GetProcAddress_()(_dll, "CreateDXGIFactory1");
                _slCreateDxgiFactory2 =
                    (PFN_CreateDxgiFactory2) KernelBaseProxy::GetProcAddress_()(_dll, "CreateDXGIFactory2");
            }
        }

        bool result = _slInit != nullptr;
        LOG_INFO("Result: {}", result);
        return result;
    }

    static HMODULE HookStreamlineDLSSG()
    {
        ScopedInitThread initScope;
        spdlog::info("");

        std::filesystem::path localSlPath(Config::Instance()->MainDllPath.value());
        localSlPath = localSlPath / L"streamline" / L"sl.dlss_g.dll";
        auto dlssg = NtdllProxy::LoadLibraryExW_Ldr(localSlPath.c_str(), NULL, NULL);
        State::Instance().TrackOptiSlModule(dlssg);

        // if already hooked
        if (_slDLSSGSetOptions != nullptr)
            return dlssg;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};

            if (dlssg != nullptr)
            {
                // Common
                _slDLSSGGetPluginFunction =
                    (PFN_slGetPluginFunction) KernelBaseProxy::GetProcAddress_()(dlssg, "slGetPluginFunction");

                if (_slDLSSGGetPluginFunction != nullptr)
                {
                    _slDLSSGSetOptions = (PFN_slDLSSGSetOptions) _slDLSSGGetPluginFunction("slDLSSGSetOptions");
                    _slDLSSGGetState = (PFN_slDLSSGGetState) _slDLSSGGetPluginFunction("slDLSSGGetState");
                }
            }
        }

        bool result = _slDLSSGSetOptions != nullptr;
        LOG_INFO("Result: {}", result);
        return dlssg;
    }

    static HMODULE HookStreamlineReflex()
    {
        ScopedInitThread initScope;
        spdlog::info("");

        std::filesystem::path localSlPath(Config::Instance()->MainDllPath.value());
        localSlPath = localSlPath / L"streamline" / L"sl.reflex.dll";
        auto reflex = NtdllProxy::LoadLibraryExW_Ldr(localSlPath.c_str(), NULL, NULL);
        State::Instance().TrackOptiSlModule(reflex);

        // if already hooked
        if (_slReflexGetState != nullptr)
            return reflex;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};

            if (reflex != nullptr)
            {
                // Common
                _slReflexGetPluginFunction =
                    (PFN_slGetPluginFunction) KernelBaseProxy::GetProcAddress_()(reflex, "slGetPluginFunction");

                if (_slReflexGetPluginFunction != nullptr)
                {
                    _slReflexGetState = (PFN_slReflexGetState) _slReflexGetPluginFunction("slReflexGetState");
                    _slReflexSleep = (PFN_slReflexSleep) _slReflexGetPluginFunction("slReflexSleep");
                    _slReflexSetOptions = (PFN_slReflexSetOptions) _slReflexGetPluginFunction("slReflexSetOptions");
                    _slReflexSetCameraData =
                        (PFN_slReflexSetCameraData) _slReflexGetPluginFunction("slReflexSetCameraData");
                    _slReflexGetPredictedCameraData = (PFN_slReflexGetPredictedCameraData) _slReflexGetPluginFunction(
                        "slReflexGetPredictedCameraData");
                }
            }
        }

        bool result = _slReflexGetState != nullptr;
        LOG_INFO("Result: {}", result);
        return reflex;
    }

    static HMODULE HookStreamlinePCL()
    {
        ScopedInitThread initScope;
        spdlog::info("");

        std::filesystem::path localSlPath(Config::Instance()->MainDllPath.value());
        localSlPath = localSlPath / L"streamline" / L"sl.pcl.dll";
        auto pcl = NtdllProxy::LoadLibraryExW_Ldr(localSlPath.c_str(), NULL, NULL);
        State::Instance().TrackOptiSlModule(pcl);

        // if already hooked
        if (_slPCLSetMarker != nullptr)
            return pcl;

        {
            ScopedSkipDxgiLoadChecks skipDxgiLoadChecks {};

            if (pcl != nullptr)
            {
                // Common
                _slPCLGetPluginFunction =
                    (PFN_slGetPluginFunction) KernelBaseProxy::GetProcAddress_()(pcl, "slGetPluginFunction");

                if (_slPCLGetPluginFunction != nullptr)
                {
                    _slPCLGetState = (PFN_slPCLGetState) _slPCLGetPluginFunction("slPCLGetState");
                    _slPCLSetMarker = (PFN_slPCLSetMarker) _slPCLGetPluginFunction("slPCLSetMarker");
                    _slPCLSetOptions = (PFN_slPCLSetOptions) _slPCLGetPluginFunction("slPCLSetOptions");
                }
            }
        }

        bool result = _slReflexGetState != nullptr;
        LOG_INFO("Result: {}", result);
        return pcl;
    }

    static feature_version Version()
    {
        if (_slVersion.major == 0)
        {
            _slVersion.major = 1;
            _slVersion.minor = 0;
            _slVersion.patch = 0;
        }

        return _slVersion;
    }

    template <typename T>
    static bool ResolveActiveFeature(sl::Feature feature, const char* name, T& target, std::atomic<HMODULE>& module,
                                     bool required = true)
    {
        void* function = nullptr;
        auto result = _slGetFeatureFunction(feature, name, function);
        target = result == sl::Result::eOk ? reinterpret_cast<T>(function) : nullptr;
        if (target == nullptr)
        {
            if (required)
                LOG_ERROR("Active Streamline function {} unavailable: {}", name, (int) result);
            return !required;
        }
        HMODULE resolvedModule = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(function), &resolvedModule) ||
            resolvedModule == dllModule)
        {
            // A game hook wrapper is not an active Streamline feature and must not become its module identity.
            LOG_ERROR("Invalid module for active Streamline function {}", name);
            target = nullptr;
            return !required;
        }

        State::Instance().TrackOptiSlModule(resolvedModule);
        module = resolvedModule;
        return true;
    }

    // ReShade always passes the real queue to swapchain creation, so Streamline has to be on the real device.
    // Depending on the hook order Opti gets either the real device or ReShade's proxy.
    static sl::Result SetD3D12Device(void* device, bool bind)
    {
        auto real = Util::WithoutReShade((IUnknown*) device);

        if (real != device)
        {
            LOG_INFO("Using the real device {:X} behind ReShade's proxy {:X}", (size_t) real, (size_t) device);
            device = real;
        }

        ScopedInitThread initScope;
        return bind ? SetD3DDeviceAndBind(device) : _slSetD3DDevice(device);
    }

    static sl::Result SetD3DDeviceAndBind(void* device)
    {
        ScopedInitThread initScope;
        const auto result = _slSetD3DDevice(device);

        if (result != sl::Result::eOk || !_isD3D12Requested)
            return result;

        return BindActiveFeatures() ? sl::Result::eOk : sl::Result::eErrorFeatureMissing;
    }

    // OTA overrides may replace the bundled DLLs. Resolve only from the plugins
    // actually initialized by this interposer, after the device has been set.
    static bool BindActiveFeatures()
    {
        // Resolving the plugin functions is OptiScaler's own call, a shared OTA plugin must hand out the originals
        ScopedInitThread initScope;

        bool ok = true;
        auto& state = State::Instance();
        ok &= ResolveActiveFeature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", _slDLSSGSetOptions, state.optiSlDLSSG);
        ok &= ResolveActiveFeature(sl::kFeatureDLSS_G, "slDLSSGGetState", _slDLSSGGetState, state.optiSlDLSSG);
        ok &= ResolveActiveFeature(sl::kFeatureReflex, "slReflexGetState", _slReflexGetState, state.optiSlReflex);
        ok &= ResolveActiveFeature(sl::kFeatureReflex, "slReflexSleep", _slReflexSleep, state.optiSlReflex);
        ok &= ResolveActiveFeature(sl::kFeatureReflex, "slReflexSetOptions", _slReflexSetOptions, state.optiSlReflex);
        ResolveActiveFeature(sl::kFeatureReflex, "slReflexSetCameraData", _slReflexSetCameraData, state.optiSlReflex,
                             false);
        ResolveActiveFeature(sl::kFeatureReflex, "slReflexGetPredictedCameraData", _slReflexGetPredictedCameraData,
                             state.optiSlReflex, false);
        ResolveActiveFeature(sl::kFeaturePCL, "slPCLGetState", _slPCLGetState, state.optiSlPCL, false);
        ok &= ResolveActiveFeature(sl::kFeaturePCL, "slPCLSetMarker", _slPCLSetMarker, state.optiSlPCL);
        ok &= ResolveActiveFeature(sl::kFeaturePCL, "slPCLSetOptions", _slPCLSetOptions, state.optiSlPCL);
        LOG_INFO("Active Streamline feature binding: {}", ok);
        return ok;
    }

    static bool DisableReflex()
    {
        if (_slReflexSetOptions == nullptr)
            return false;

        sl::ReflexOptions options {};
        options.mode = sl::ReflexMode::eOff;
        options.useMarkersToOptimize = false;

        return Call(_slReflexSetOptions, options) == sl::Result::eOk;
    }

    // The part shared by D3D12 and Vulkan, before setting the device
    static bool InitStreamline(sl::RenderAPI renderApi)
    {
        ScopedInitThread initScope;
        if (!StreamlineProxy::LoadStreamline())
            return false;

        LoadCommon();

        sl::Preferences pref;

#if _DEBUG
        pref.showConsole = true;
#endif
        pref.logMessageCallback = &slLogCallback;
        pref.logLevel = sl::LogLevel::eVerbose;

        sl::Feature featuresToLoad[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };

        pref.applicationId = 0x0F71CA1E;
        pref.featuresToLoad = featuresToLoad;
        pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(featuresToLoad));
        pref.renderAPI = renderApi;

        pref.flags |= sl::PreferenceFlags::eUseManualHooking;
        pref.flags |= sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        pref.flags &= ~sl::PreferenceFlags::eAllowOTA;
        pref.flags &= ~sl::PreferenceFlags::eLoadDownloadedPlugins;

        if (renderApi == sl::RenderAPI::eD3D12)
            pref.flags |= sl::PreferenceFlags::eUseDXGIFactoryProxy;

        std::optional<std::filesystem::path> nvngxDlssPath = State::Instance().NVNGX_DLSS_Path;
        std::optional<std::filesystem::path> nvngxDlssDPath = State::Instance().NVNGX_DLSSD_Path;
        std::optional<std::filesystem::path> nvngxDlssGPath = State::Instance().NVNGX_DLSSG_Path;

        std::vector<std::wstring> pathStorage;

        std::filesystem::path mainDllPath(Config::Instance()->MainDllPath.value());
        mainDllPath = mainDllPath / L"streamline";
        pathStorage.push_back(mainDllPath.wstring());

        if (nvngxDlssGPath.has_value())
            pathStorage.push_back(nvngxDlssGPath.value().parent_path().wstring());

        if (nvngxDlssPath.has_value())
            pathStorage.push_back(nvngxDlssPath.value().parent_path().wstring());

        if (nvngxDlssDPath.has_value())
            pathStorage.push_back(nvngxDlssDPath.value().parent_path().wstring());

        if (Config::Instance()->DLSSFeaturePath.has_value())
            pathStorage.push_back(Config::Instance()->DLSSFeaturePath.value());

        // Streamline makes a copy of those
        std::vector<const wchar_t*> paths;
        paths.reserve(pathStorage.size());

        for (const auto& path : pathStorage)
            paths.push_back(path.c_str());

        pref.pathsToPlugins = paths.data();
        pref.numPathsToPlugins = (uint32_t) paths.size();

        auto owner = State::GetOwner();
        if (State::Instance().activeFgOutput == FGOutput::DLSSG)
        {
            State::DisableChecks(owner, "sl.");
        }
        else
        {
            State::DisableChecks(owner);
        }

        sl::Result initResult;
        {
            _isInitializing.store(true, std::memory_order_release);
            initResult = StreamlineProxy::Init()(pref, sl::kSDKVersion);
            _isInitializing.store(false, std::memory_order_release);
        }

        sl::AdapterInfo adapterInfo {};
        if (StreamlineProxy::IsFeatureSupported()(sl::kFeatureDLSS_G, adapterInfo) != sl::Result::eOk)
        {
            if (State::Instance().activeFgNvngx == FGNvngxReplacement::None)
            {
                Config::Instance()->FGNvngxReplacement = FGNvngxReplacement::Nukems;
                Config::Instance()->SaveIni();

                MessageBoxW(NULL,
                            L"You've tried to use real DLSSG, but it's not supported\n"
                            "Opti will try to use a replacement, restart the game",
                            L"No DLSSG Support", MB_ICONWARNING | MB_OK);

                std::exit(1);
            }
            else
            {
                LOG_ERROR("FG Nvngx replacement was selected but SL failed to init DLSSG");
            }
        }

        State::EnableChecks(owner);

        return initResult == sl::Result::eOk;
    }

    // Streamline takes one API and one device per slInit. A game that switches the API or recreates its device needs it
    // shut down in between, after the FG swapchain is gone and before the device is.
    static void Release()
    {
        if (!_isD3D12Requested && !_isVulkanRequested)
            return;

        if (_slShutdown != nullptr)
            LOG_INFO("slShutdown result: {}", (int) Call(_slShutdown));

        auto& state = State::Instance();

        // Its plugins crash when they are initialized again without being unloaded, our reference would keep this one
        if (auto common = state.optiSlCommon.load(std::memory_order_acquire); common != nullptr)
        {
            if (NT_SUCCESS(NtdllProxy::FreeLibrary_Ldr(common)))
                LibraryLoadHooks::AfterFreeLibrary(common);
        }

        state.optiSlCommon = nullptr;
        state.optiSlDLSSG = nullptr;
        state.optiSlReflex = nullptr;
        state.optiSlPCL = nullptr;
        state.optiSlLowLatencyVk = nullptr;
        state.ClearOptiSlModules();
        state.TrackOptiSlModule(state.optiSlInterposer);
        state.TrackOptiSlModule(state.optiDLSSG);

        _slDLSSGSetOptions = nullptr;
        _slDLSSGGetState = nullptr;
        _slReflexGetState = nullptr;
        _slReflexSleep = nullptr;
        _slReflexSetOptions = nullptr;
        _slReflexSetCameraData = nullptr;
        _slReflexGetPredictedCameraData = nullptr;
        _slPCLGetState = nullptr;
        _slPCLSetMarker = nullptr;
        _slPCLSetOptions = nullptr;

        _isD3D12Requested = false;
        _isD3D12Prepared = false;
        _isD3D12Inited = false;
        _isVulkanRequested = false;
        _isVulkanInited = false;
    }

    // slInit for D3D12, without a device. Streamline keeps a reference to the device it's given, and D3D12 has one
    // device object per adapter for as long as it's alive: a device the game only probes with would stay, and be what
    // the game's own D3D12CreateDevice returns afterwards. That one can come from the driver's extensions (AGS on
    // AMD) with settings the probing device wasn't created with, which costs the game performance. The device is
    // set when the swapchain is created on it (InitWithD3D12).
    static bool PrepareD3D12()
    {
        if (_isD3D12Prepared)
            return true;

        // A Vulkan game's D3D12 devices, like the ones for interop, don't get it back
        if (_isVulkanRequested)
        {
            LOG_ERROR("Streamline is already initialized for Vulkan");
            return false;
        }

        _isD3D12Requested = true;
        _isD3D12Prepared = InitStreamline(sl::RenderAPI::eD3D12);

        return _isD3D12Prepared;
    }

    static bool InitWithD3D12(ID3D12Device* device)
    {
        if (_isD3D12Inited)
            return true;

        if (!PrepareD3D12())
            return false;

        // slSetD3DDevice moved to hkD3D12CreateDevice
        if (State::Instance().gameQuirks & GameQuirk::CreateSLOnThe2ndDevice)
            _isD3D12Inited = true;
        else
            _isD3D12Inited = SetD3D12Device(device, true) == sl::Result::eOk && DisableReflex();

        return _isD3D12Inited;
    }

    // Streamline adds its queues, extensions and features to the device, so this goes before vkCreateDevice
    static bool InitWithVulkan()
    {
        if (_isVulkanRequested)
            return true;

        // The game rendered with D3D12 before and its swapchain is gone, it's switching to Vulkan.
        // Without a swapchain so far the Vulkan device can be something else's.
        if (_isD3D12Inited && State::Instance().currentFGSwapchain == nullptr)
            Release();

        if (_isD3D12Requested)
        {
            LOG_ERROR("Streamline is already initialized for D3D12");
            return false;
        }

        _isVulkanRequested = InitStreamline(sl::RenderAPI::eVulkan);
        return _isVulkanRequested;
    }

    static bool SetVulkanInfo(const sl::VulkanInfo& info)
    {
        if (_isVulkanInited)
            return true;

        if (!_isVulkanRequested || _slSetVulkanInfo == nullptr)
            return false;

        // sl.reflex sets its sleep mode in here already
        ScopedOptiScalerReflex optiScalerCall {};

        ScopedInitThread initScope;
        const auto result = _slSetVulkanInfo(info);

        LOG_INFO("slSetVulkanInfo result: {}", (int) result);

        // Loaded by it. The game's Streamline has its own.
        std::filesystem::path path(Config::Instance()->MainDllPath.value());
        path = path / L"streamline" / L"NvLowLatencyVk.dll";
        State::Instance().optiSlLowLatencyVk = KernelBaseProxy::GetModuleHandleW_()(path.c_str());
        State::Instance().TrackOptiSlModule(State::Instance().optiSlLowLatencyVk);

        _isVulkanInited = result == sl::Result::eOk && BindActiveFeatures() && DisableReflex();
        return _isVulkanInited;
    }

    static bool InitWithD3D11(ID3D11Device* device)
    {
        if (_isD3D11Inited)
            return true;

        ScopedInitThread initScope;
        if (!StreamlineProxy::LoadStreamline())
            return false;

        sl::Preferences pref;

        pref.applicationId = 0x1337AFF;

#if _DEBUG
        pref.showConsole = true;
#endif
        pref.logMessageCallback = &slLogCallback;
        pref.logLevel = sl::LogLevel::eVerbose;

        sl::Feature featuresToLoad[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };

        pref.featuresToLoad = featuresToLoad;
        pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(featuresToLoad));
        pref.renderAPI = sl::RenderAPI::eD3D12;

        pref.flags |= sl::PreferenceFlags::eUseManualHooking;
        pref.flags |= sl::PreferenceFlags::eUseFrameBasedResourceTagging;

        const auto initResult = StreamlineProxy::Init()(pref, sl::kSDKVersion);

        if (initResult == sl::Result::eOk)
        {
            StreamlineProxy::HookStreamlineDLSSG();
            StreamlineProxy::SetD3DDevice()(device);
            _isD3D11Inited = true;
        }

        return _isD3D11Inited;
    }

    static bool IsD3D11Inited() { return _isD3D11Inited; }

    static bool IsD3D12Inited() { return _isD3D12Inited; }

    // Its plugins create temporary Vulkan instances while loading
    static bool IsInitializing() { return _isInitializing.load(std::memory_order_acquire); }

    // True only on the thread currently inside OptiScaler's own Streamline init/device setup
    static bool IsInitializingOnCurrentThread() { return _initDepth > 0; }

    // Runtime call provenance is separate from initialization: do not defer scans on every frame.
    class ScopedOwnCall
    {
      public:
        explicit ScopedOwnCall(bool own = true) : _own(own)
        {
            if (_own)
                ++_ownCallDepth;
        }

        ~ScopedOwnCall()
        {
            if (_own)
                --_ownCallDepth;
        }

        ScopedOwnCall(const ScopedOwnCall&) = delete;
        ScopedOwnCall& operator=(const ScopedOwnCall&) = delete;

      private:
        bool _own;
    };

    static bool IsOwnCallOnCurrentThread() { return IsInitializingOnCurrentThread() || _ownCallDepth > 0; }

    template <typename Fn, typename... Args> static decltype(auto) Call(Fn function, Args&&... args)
    {
        ScopedOwnCall scope;
        return function(std::forward<Args>(args)...);
    }

    // Used only by the opportunistic module scanner, not for routing another thread's game calls.
    static bool IsInitializingOnAnyThread() { return _activeInitScopes.load(std::memory_order_seq_cst) != 0; }

    static PFN_slInit Init() { return _slInit; }
    static PFN_slShutdown Shutdown() { return _slShutdown; }
    static PFN_slIsFeatureSupported IsFeatureSupported() { return _slIsFeatureSupported; }
    static PFN_slIsFeatureLoaded IsFeatureLoaded() { return _slIsFeatureLoaded; }
    static PFN_slSetFeatureLoaded SetFeatureLoaded() { return _slSetFeatureLoaded; }

    static bool SetOwnFeatureLoaded(sl::Feature feature, bool loaded)
    {
        if (_slSetFeatureLoaded == nullptr)
        {
            LOG_ERROR("Streamline slSetFeatureLoaded is unavailable");
            return false;
        }

        ScopedInitThread scope;
        const auto result = _slSetFeatureLoaded(feature, loaded);
        if (result != sl::Result::eOk)
            LOG_ERROR("slSetFeatureLoaded failed: {}", (int) result);

        return result == sl::Result::eOk;
    }
    static PFN_slSetTagForFrame SetTagForFrame() { return _slSetTagForFrame; }
    static PFN_slSetTag SetTag() { return _slSetTag; }
    static PFN_slSetConstants SetConstants() { return _slSetConstants; }
    static PFN_slGetFeatureRequirements GetFeatureRequirements() { return _slGetFeatureRequirements; }
    static PFN_slGetFeatureVersion GetFeatureVersion() { return _slGetFeatureVersion; }
    static PFN_slAllocateResources AllocateResources() { return _slAllocateResources; }
    static PFN_slFreeResources FreeResources() { return _slFreeResources; }
    static PFN_slEvaluateFeature EvaluateFeature() { return _slEvaluateFeature; }
    static PFN_slUpgradeInterface UpgradeInterface() { return _slUpgradeInterface; }
    static PFN_slGetNativeInterface GetNativeInterface() { return _slGetNativeInterface; }
    static PFN_slGetFeatureFunction GetFeatureFunction() { return _slGetFeatureFunction; }
    static PFN_slGetNewFrameToken GetNewFrameToken() { return _slGetNewFrameToken; }
    static PFN_slSetD3DDevice SetD3DDevice() { return &SetD3DDeviceAndBind; }
    // Streamline's Vulkan functions, the ones it doesn't intercept come from vulkan-1.dll
    static PFN_vkGetDeviceProcAddr VkGetDeviceProcAddr() { return _vkGetDeviceProcAddr; }
    static PFN_CreateDxgiFactory CreateDxgiFactory() { return _slCreateDxgiFactory; }
    static PFN_CreateDxgiFactory1 CreateDxgiFactory1() { return _slCreateDxgiFactory1; }
    static PFN_CreateDxgiFactory2 CreateDxgiFactory2() { return _slCreateDxgiFactory2; }

    static PFN_slDLSSGSetOptions DLSSGSetOptions() { return _slDLSSGSetOptions; }
    static PFN_slDLSSGGetState DLSSGGetState() { return _slDLSSGGetState; }

    static PFN_slReflexGetState ReflexGetState() { return _slReflexGetState; }
    static PFN_slReflexSleep ReflexSleep() { return _slReflexSleep; }
    static PFN_slReflexSetOptions ReflexSetOptions() { return _slReflexSetOptions; }
    static PFN_slReflexSetCameraData ReflexSetCameraData() { return _slReflexSetCameraData; }
    static PFN_slReflexGetPredictedCameraData ReflexGetPredictedCameraData() { return _slReflexGetPredictedCameraData; }

    static PFN_slPCLGetState PCLGetState() { return _slPCLGetState; }
    static PFN_slPCLSetMarker PCLSetMarker() { return _slPCLSetMarker; }
    static PFN_slPCLSetOptions PCLSetOptions() { return _slPCLSetOptions; }

  private:
    inline static HMODULE _dll = nullptr;
    inline static feature_version _slVersion {};
    inline static bool _isInited = false;
    inline static bool _isD3D11Inited = false;
    inline static bool _isD3D12Inited = false;
    inline static bool _isD3D12Requested = false;
    inline static bool _isD3D12Prepared = false;
    inline static bool _isVulkanInited = false;
    inline static bool _isVulkanRequested = false;
    inline static std::atomic<bool> _isInitializing { false };

    // Per thread nesting depth of OptiScaler's own Streamline init/device setup scopes.
    // Each thread only touches its own counter, so overlapping scopes on other threads can't change it.
    inline static thread_local uint32_t _initDepth = 0;
    inline static thread_local uint32_t _ownCallDepth = 0;
    inline static std::atomic<uint32_t> _activeInitScopes { 0 };

    class ScopedInitThread
    {
      public:
        ScopedInitThread()
        {
            _activeInitScopes.fetch_add(1, std::memory_order_seq_cst);
            ++_initDepth;
        }

        ~ScopedInitThread()
        {
            --_initDepth;
            // Only the last scope can resume the deferred scan; ownership has been published by now.
            if (_activeInitScopes.fetch_sub(1, std::memory_order_seq_cst) == 1)
                LibraryLoadHooks::ResumeDeferredStreamlineScan();
        }

        ScopedInitThread(const ScopedInitThread&) = delete;
        ScopedInitThread& operator=(const ScopedInitThread&) = delete;
    };

    // Interposer
    inline static PFN_slInit _slInit = nullptr;
    inline static PFN_slShutdown _slShutdown = nullptr;
    inline static PFN_slIsFeatureSupported _slIsFeatureSupported = nullptr;
    inline static PFN_slIsFeatureLoaded _slIsFeatureLoaded = nullptr;
    inline static PFN_slSetFeatureLoaded _slSetFeatureLoaded = nullptr;
    inline static PFN_slSetTagForFrame _slSetTagForFrame = nullptr;
    inline static PFN_slSetTag _slSetTag = nullptr;
    inline static PFN_slSetConstants _slSetConstants = nullptr;
    inline static PFN_slGetFeatureRequirements _slGetFeatureRequirements = nullptr;
    inline static PFN_slGetFeatureVersion _slGetFeatureVersion = nullptr;
    inline static PFN_slAllocateResources _slAllocateResources = nullptr;
    inline static PFN_slFreeResources _slFreeResources = nullptr;
    inline static PFN_slEvaluateFeature _slEvaluateFeature = nullptr;
    inline static PFN_slUpgradeInterface _slUpgradeInterface = nullptr;
    inline static PFN_slGetNativeInterface _slGetNativeInterface = nullptr;
    inline static PFN_slGetFeatureFunction _slGetFeatureFunction = nullptr;
    inline static PFN_slGetNewFrameToken _slGetNewFrameToken = nullptr;
    inline static PFN_slSetD3DDevice _slSetD3DDevice = nullptr;
    inline static PFN_slSetVulkanInfo _slSetVulkanInfo = nullptr;
    inline static PFN_vkGetDeviceProcAddr _vkGetDeviceProcAddr = nullptr;
    inline static PFN_CreateDxgiFactory _slCreateDxgiFactory = nullptr;
    inline static PFN_CreateDxgiFactory1 _slCreateDxgiFactory1 = nullptr;
    inline static PFN_CreateDxgiFactory2 _slCreateDxgiFactory2 = nullptr;

    // DLSSG
    inline static PFN_slGetPluginFunction _slDLSSGGetPluginFunction = nullptr;
    inline static PFN_slDLSSGSetOptions _slDLSSGSetOptions = nullptr;
    inline static PFN_slDLSSGGetState _slDLSSGGetState = nullptr;

    // Reflex
    inline static PFN_slGetPluginFunction _slReflexGetPluginFunction = nullptr;
    inline static PFN_slReflexGetState _slReflexGetState = nullptr;
    inline static PFN_slReflexSleep _slReflexSleep = nullptr;
    inline static PFN_slReflexSetOptions _slReflexSetOptions = nullptr;
    inline static PFN_slReflexSetCameraData _slReflexSetCameraData = nullptr;
    inline static PFN_slReflexGetPredictedCameraData _slReflexGetPredictedCameraData = nullptr;

    // PCL
    inline static PFN_slGetPluginFunction _slPCLGetPluginFunction = nullptr;
    inline static PFN_slPCLGetState _slPCLGetState = nullptr;
    inline static PFN_slPCLSetMarker _slPCLSetMarker = nullptr;
    inline static PFN_slPCLSetOptions _slPCLSetOptions = nullptr;

    inline static void slLogCallback(sl::LogType type, const char* msg)
    {
        size_t len = std::strlen(msg) - 1;

        switch (type)
        {
        case sl::LogType::eInfo:
            spdlog::info("SL Log: {:.{}s}", msg, len);
            return;

        case sl::LogType::eWarn:
            spdlog::warn("SL Log: {:.{}s}", msg, len);
            return;

        default:
            spdlog::error("SL Log: {:.{}s}", msg, len);
            return;
        }
    }
};
