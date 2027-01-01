#include "pch.h"
#include "LibraryLoad_Hooks.h"

#include <Config.h>
#include <DllNames.h>

#include <proxies/Ntdll_Proxy.h>
#include <proxies/Kernel32_Proxy.h>
#include <proxies/Dxgi_Proxy.h>
#include <proxies/D3D12_Proxy.h>

#include <proxies/XeSS_Proxy.h>
#include <proxies/XeFG_Proxy.h>
#include <proxies/XeLL_Proxy.h>
#include <inputs/FG/XeFG_Inputs_Dx12.h>
#include <proxies/Nvngx_Proxy.h>
#include <proxies/FfxApi_Proxy.h>
#include <proxies/Streamline_Proxy.h>

#include <inputs/FSR2_Dx12.h>
#include <inputs/FSR3_Dx12.h>

#include <spoofing/Dxgi_Spoofing.h>

#include <hooks/Dxgi_Hooks.h>
#include <hooks/D3D11_Hooks.h>
#include <hooks/D3D12_Hooks.h>
#include <hooks/Vulkan_Hooks.h>
#include <hooks/Gdi32_Hooks.h>
#include <hooks/Streamline_Hooks.h>
#include <hooks/Amdxc64_Hooks.h>

#include <misc/IdentifyGpu.h>
#include <low_latency/input/input_uell.h>

// #define LOG_LIB_OPERATIONS

namespace
{
std::atomic<bool> deferredStreamlineScan { false };

// Publish the deferred request with seq_cst before checking again so StoreLoad reordering
// cannot let both the scanner and the last exiting scope skip CheckModulesInMemory().
bool DeferStreamlineScan()
{
    if (!StreamlineProxy::IsInitializingOnAnyThread())
        return false;

    deferredStreamlineScan.store(true, std::memory_order_seq_cst);
    return StreamlineProxy::IsInitializingOnAnyThread();
}

bool IsInSystemDirectory(const std::filesystem::path& path)
{
    static const std::wstring sysDir = []
    {
        wchar_t buffer[MAX_PATH] {};
        GetSystemDirectoryW(buffer, MAX_PATH);
        auto dir = std::filesystem::path(buffer).lexically_normal().wstring();
        to_lower_in_place(dir);
        return dir;
    }();

    if (!path.has_parent_path())
        return false;

    auto dir = path.parent_path().lexically_normal().wstring();
    to_lower_in_place(dir);
    return dir == sysDir;
}

bool IsSystemModule(HMODULE module)
{
    wchar_t modulePath[MAX_PATH] {};
    if (module == nullptr || GetModuleFileNameW(module, modulePath, MAX_PATH) == 0)
        return false;

    return IsInSystemDirectory(modulePath);
}

bool IsLocalStreamlineModule(HMODULE module)
{
    wchar_t modulePath[MAX_PATH] {};
    if (module == nullptr || GetModuleFileNameW(module, modulePath, MAX_PATH) == 0)
        return false;

    const auto path = std::filesystem::path(modulePath).lexically_normal();
    const auto localSlPath =
        (std::filesystem::path(Config::Instance()->MainDllPath.value()) / L"streamline").lexically_normal();
    return Util::IsSubpath(path, localSlPath);
}

// sl.*.dll, or an OTA Streamline plugin like ...\NGX\models\sl_dlss_g_0\versions\...\files\*.dll
bool IsStreamlineModuleFile(HMODULE module)
{
    wchar_t modulePath[MAX_PATH] {};
    if (module == nullptr || GetModuleFileNameW(module, modulePath, MAX_PATH) == 0)
        return false;

    std::wstring path(modulePath);
    to_lower_in_place(path);

    const auto fileName = std::filesystem::path(path).filename().wstring();
    return fileName.starts_with(L"sl.") || (path.contains(L"\\versions\\") && path.contains(L"\\sl_"));
}
} // namespace

HMODULE LibraryLoadHooks::LoadLibraryCheckW(std::wstring libName, LPCWSTR lpLibFullPath)
{
    auto libNameA = wstring_to_string(libName);

#ifdef LOG_LIB_OPERATIONS
    LOG_TRACE("{}", libNameA);
#endif

    // C:\\Path\\like\\this.dll
    auto path = std::filesystem::path(libName).lexically_normal();
    auto normalizedPath = path.wstring();
    to_lower_in_place(normalizedPath);

    std::filesystem::path localSlPath(Config::Instance()->MainDllPath.value());
    localSlPath = localSlPath / L"streamline"; // Hardcoded streamline folder
    auto normalizedLocalSlPath = localSlPath.lexically_normal();

    const bool pathInsideLocalSlPath = Util::IsSubpath(path, normalizedLocalSlPath);

    const bool pathInsideExePath = Util::IsSubpath(path, Util::ExePath().parent_path());

    if (Config::Instance()->EnableDlssInputs.value_or_default() && CheckDllNameW(&libName, &nvngxNamesW) &&
        (!Config::Instance()->HookOriginalNvngxOnly.value_or_default() || !pathInsideExePath))
    {
        LOG_INFO("nvngx call: {0}, returning this dll!", libNameA);

        // if (!dontCount)
        // loadCount++;

        return dllModule;
    }

    if ((State::Instance().workingMode != WorkingMode::Dxgi || !State::Instance().skipDxgiLoadChecks) &&
        CheckDllNameW(&libName, &dllNamesW))
    {
        // A load by system directory path wants the system dll. When the chained original is not the system one
        // (DXVK's dxgi as dxgi-original.dll) serving Opti would hand it that original instead. The Vulkan loader
        // enumerates adapters through system dxgi while DXVK creates its instance, so that re-enters DXVK and
        // deadlocks.
        if (IsInSystemDirectory(path) && !IsSystemModule(originalModule))
        {
            LOG_INFO("{} call, original is not the system dll, loading the system dll", libNameA);
            return NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);
        }

        if (!State::Instance().ServeOriginal())
        {
            LOG_INFO("{} call, returning this dll!", libNameA);
            return dllModule;
        }
        else
        {
            LOG_INFO("{} call, ServeOriginal active returning original dll!", libNameA);
            return originalModule;
        }
    }

    // nvngx_dlss
    if (Config::Instance()->DLSSEnabled.value_or_default() && Config::Instance()->NVNGX_DLSS_Library.has_value() &&
        CheckDllNameW(&libName, &nvngxDlssNamesW))
    {
        auto nvngxDlss = LoadNvngxDlss(libName);

        if (nvngxDlss != nullptr)
            return nvngxDlss;
        else
            LOG_ERROR("Trying to load dll: {}", libNameA);
    }

    // NGX OTA
    // Try to catch something like this:
    // c:\programdata/nvidia/ngx/models//dlss/versions/20316673/files/160_e658700.bin
    if (libName.ends_with(L".bin"))
    {
        auto loadedBin = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        if (loadedBin && normalizedPath.contains(L"\\versions\\"))
        {
            if (normalizedPath.contains(L"\\dlss\\"))
            {
                State::Instance().NGX_OTA_Dlss = wstring_to_string(lpLibFullPath);
            }

            if (normalizedPath.contains(L"\\dlssd\\"))
            {
                State::Instance().NGX_OTA_Dlssd = wstring_to_string(lpLibFullPath);
            }
        }
        return loadedBin;
    }

    // NvApi64.dll
    if (CheckDllNameW(&libName, &nvapiNamesW))
    {
        static std::atomic<bool> nvapiCallLogged { false };
        if (!nvapiCallLogged.load(std::memory_order_relaxed) &&
            !nvapiCallLogged.exchange(true, std::memory_order_relaxed))
        {
            LOG_INFO("{} call!", libNameA);
        }

        return LibraryLoadHooks::LoadNvApi(lpLibFullPath);
    }

    const bool isOptiSlCall = StreamlineProxy::IsOwnCallOnCurrentThread();

    // Hook SL from local path if using Nvngx FG (and probably upgrading SL for it),
    // but never classify OptiScaler's own Streamline init/device loads (including OTA plugins) as the game's
    const bool shouldHookSl =
        !isOptiSlCall && (!pathInsideLocalSlPath || State::Instance().activeFgInput == FGInput::NvngxFG);

    // sl.interposer.dll
    if (CheckDllNameW(&libName, &slInterposerNamesW) && shouldHookSl)
    {
        auto streamlineModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        const auto optiInterposer = State::Instance().optiSlInterposer.load(std::memory_order_acquire);

        // A bare-name load can return Opti's already initialized interposer instead of the game's.
        // Only resolve the collision after the original load actually returned that module.
        const std::filesystem::path requestedPath(lpLibFullPath);
        if (streamlineModule != nullptr && streamlineModule == optiInterposer && !requestedPath.has_parent_path() &&
            !requestedPath.has_root_path())
        {
            // Restrict the fallback to the game's exe directory, avoiding an unrestricted DLL search.
            const auto gameInterposerPath = Util::ExePath().parent_path() / L"sl.interposer.dll";
            std::error_code ec;
            if (gameInterposerPath.is_absolute() && !Util::IsSubpath(gameInterposerPath, normalizedLocalSlPath) &&
                std::filesystem::is_regular_file(gameInterposerPath, ec))
            {
                auto gameModule = NtdllProxy::LoadLibraryExW_Ldr(gameInterposerPath.c_str(), NULL, 0);
                if (gameModule != nullptr && gameModule != optiInterposer)
                {
                    // The original load acquired a reference. Return only the game's load reference.
                    NtdllProxy::FreeLibrary_Ldr(streamlineModule);
                    streamlineModule = gameModule;
                    LOG_INFO(L"Redirected sl.interposer.dll to the game's interposer: {}",
                             gameInterposerPath.wstring());
                }
                else if (gameModule != nullptr)
                {
                    // The explicit load resolved to the same module; release only its extra reference.
                    NtdllProxy::FreeLibrary_Ldr(gameModule);
                    LOG_WARN("Game interposer resolved to Opti's module; retaining the original load");
                }
                else
                {
                    const auto error = GetLastError();
                    LOG_WARN(L"Failed to load game interposer: {} (error {}); retaining the original load",
                             gameInterposerPath.wstring(), error);
                }
            }
            else
            {
                LOG_WARN(L"No separate game interposer at {}; retaining the original load",
                         gameInterposerPath.wstring());
            }
        }

        if (streamlineModule != nullptr && streamlineModule != optiInterposer)
        {
            StreamlineHooks::hookInterposer(streamlineModule);
            slInterposerModule = streamlineModule;
        }
        else if (streamlineModule == nullptr)
        {
            LOG_ERROR("Trying to load dll: {}", libNameA);
        }
        else
        {
            State::Instance().TrackGameSlModule(streamlineModule);
            LOG_DEBUG("Not hooking Opti's own sl.interposer.dll");
        }

        return streamlineModule;
    }

    // sl.dlss.dll
    // Try to catch something like this:
    // C:\ProgramData/NVIDIA/NGX/models/sl_dlss_0/versions/133120/files/190_E658703.dll
    if (shouldHookSl && (CheckDllNameW(&libName, &slDlssNamesW) ||
                         (normalizedPath.contains(L"\\versions\\") && normalizedPath.contains(L"\\sl_dlss_0"))))
    {
        auto dlssModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        std::scoped_lock lock(StreamlineHooks::mutexHookDlss);

        if (dlssModule != nullptr)
        {
            StreamlineHooks::hookDlss(dlssModule);
        }
        else
        {
            LOG_ERROR("Trying to load dll as sl.dlss: {}", libNameA);
        }

        return dlssModule;
    }

    // sl.dlss_d.dll
    if (shouldHookSl && (CheckDllNameW(&libName, &slDlssdNamesW) ||
                         (normalizedPath.contains(L"\\versions\\") && normalizedPath.contains(L"\\sl_dlss_d_"))))
    {
        auto dlssdModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        std::scoped_lock lock(StreamlineHooks::mutexHookDlssd);

        if (dlssdModule != nullptr)
            StreamlineHooks::hookDlssd(dlssdModule);
        else
            LOG_ERROR("Trying to load dll as sl.dlss_d: {}", libNameA);

        return dlssdModule;
    }

    // sl.dlss_g.dll
    if ((CheckDllNameW(&libName, &slDlssgNamesW) ||
         (normalizedPath.contains(L"\\versions\\") && normalizedPath.contains(L"\\sl_dlss_g_"))))
    {
        auto dlssgModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        std::scoped_lock lock1(StreamlineHooks::mutexHookDlssg);
        std::scoped_lock lock2(StreamlineHooks::mutexHookLocalDlssg);

        if (dlssgModule != nullptr)
        {
            if (isOptiSlCall)
                State::Instance().TrackOptiSlModule(dlssgModule);

            // A bare-name or relative game load can return OptiScaler's bundled streamline/sl.dlss_g.dll;
            // only OptiScaler's own calls or explicit local-path loads take the local role.
            const bool localDlssg =
                isOptiSlCall || (pathInsideLocalSlPath && State::Instance().activeFgInput != FGInput::NvngxFG &&
                                 State::Instance().activeFgOutput == FGOutput::DLSSG);

            if (localDlssg)
            {
                if (State::Instance().activeFgOutput == FGOutput::DLSSG)
                    StreamlineHooks::hookLocalDlssg(dlssgModule);
            }
            else
            {
                StreamlineHooks::hookDlssg(dlssgModule);
            }
        }
        else
        {
            LOG_ERROR("Trying to load dll as sl.dlss_g: {}", libNameA);
        }

        return dlssgModule;
    }

    // sl.reflex.dll
    if (shouldHookSl && (CheckDllNameW(&libName, &slReflexNamesW) ||
                         (normalizedPath.contains(L"\\versions\\") && normalizedPath.contains(L"\\sl_reflex_"))))
    {
        auto reflexModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        std::scoped_lock lock(StreamlineHooks::mutexHookReflex);

        if (reflexModule != nullptr)
        {
            StreamlineHooks::hookReflex(reflexModule);
        }
        else
        {
            LOG_ERROR("Trying to load dll as sl.reflex: {}", libNameA);
        }

        return reflexModule;
    }

    // sl.pcl.dll
    if (shouldHookSl && (CheckDllNameW(&libName, &slPclNamesW) ||
                         (normalizedPath.contains(L"\\versions\\") && normalizedPath.contains(L"\\sl_pcl_"))))
    {
        auto pclModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        std::scoped_lock lock(StreamlineHooks::mutexHookPcl);

        if (pclModule != nullptr)
        {
            StreamlineHooks::hookPcl(pclModule);
        }
        else
        {
            LOG_ERROR("Trying to load dll as sl.pcl: {}", libNameA);
        }

        return pclModule;
    }

    // sl.common.dll
    if (shouldHookSl && (CheckDllNameW(&libName, &slCommonNamesW) ||
                         (normalizedPath.contains(L"\\versions\\") && normalizedPath.contains(L"\\sl_common_"))))
    {
        auto commonModule = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);

        std::scoped_lock lock(StreamlineHooks::mutexHookCommon);

        if (commonModule != nullptr)
        {
            StreamlineHooks::hookCommon(commonModule);
        }
        else
        {
            LOG_ERROR("Trying to load dll as sl.common: {}", libNameA);
        }

        return commonModule;
    }

    // Make EOS block separate as it's the only one having issues with non-OptiFG FGs
    if (!Config::Instance()->DisableOverlays.has_value() && State::Instance().activeFgOutput != FGOutput::NoFG &&
        CheckDllNameW(&libName, &eosOverlayNamesW))
    {
        LOG_DEBUG("Blocking overlay dll: {}", wstring_to_string(libName));
        return (HMODULE) 1337;
    }

    if (CheckDllNameW(&libName, &blockedDllNamesW))
    {
        LOG_DEBUG("Blocking dll: {}", wstring_to_string(libName));

        // MacType injects through a global window hook, win32k retries the blocked load
        // for every hooked message and that costs a lot of performance with high polling rate mice
        if (normalizedPath.contains(L"mactype"))
            macTypeRejections.fetch_add(1, std::memory_order_relaxed);

        return (HMODULE) 1337;
    }
    else if (Config::Instance()->DisableOverlays.value_or_default() && CheckDllNameW(&libName, &blockOverlayNamesW))
    {
        LOG_DEBUG("Blocking overlay dll: {}", wstring_to_string(libName));
        return (HMODULE) 1337;
    }
    else if (CheckDllNameW(&libName, &overlayNamesW))
    {
        // If we hook CreateSwapChainForHwnd & CreateSwapChainForCoreWindow here
        // Order of CreateSwapChain calls become
        // Game -> Overlay -> Opti
        // and Overlays really does not like Opti's wrapped swapchain
        // If we skip hooking here first Steam hook CreateSwapChainForHwnd & CreateSwapChainForCoreWindow
        // Then hopefully Opti hook and call order become
        // Game -> Opti -> Overlay
        // And Opti menu works with Overlay without issues

        std::filesystem::path path(libName);
        auto dllName = path.filename().string();

        thread_local bool insideThisCode = false;
        if (insideThisCode)
            return nullptr;

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        LOG_DEBUG("Overlay dll: {}, module: {:X}", wstring_to_string(libName), (size_t) module);

        if (module != nullptr)
        {
            // The Steam overlay Vulkan layer loads the overlay dll from inside vkCreateInstance. With DXVK's dxgi that
            // instance creation runs inside a factory creation of this thread (the game, IdentifyGpu, Opti's factory
            // hooks) and creating another factory there re-enters DXVK's instance creation and deadlocks.
            if (State::Instance().creatingD3DDevice || State::Instance().creatingVulkanInstance)
            {
                LOG_DEBUG("Skipping CreateDxgiFactory methods for overlay, a D3D/DXGI/Vulkan creation is in progress");
            }
            else if (DxgiProxy::Module() != nullptr)
            {
                LOG_INFO("Calling CreateDxgiFactory methods for overlay!");
                IDXGIFactory* factory = nullptr;
                IDXGIFactory1* factory1 = nullptr;
                IDXGIFactory2* factory2 = nullptr;

                // DXVK's dxgi creates a Vulkan instance here and the Steam overlay Vulkan layer loads the overlay
                // dll again from inside it, re-entering DXVK's instance creation would deadlock
                insideThisCode = true;
                bool factoryCreated = false;

                // As dxgi.dll these resolve to the original's unhooked exports. Mark the creation as Opti's own,
                // otherwise the Vulkan hooks treat DXVK's instance and device as a Vulkan game's
                ScopedCreatingD3DDevice creatingD3DDevice {};

                auto ocResult = DxgiProxy::CreateDxgiFactory_Hooked()(__uuidof(factory), &factory);
                LOG_DEBUG("CreateDxgiFactory result: {:X}", ocResult);

                if (ocResult == S_OK && factory != nullptr)
                {
                    factoryCreated = true;
                    LOG_DEBUG("CreateDxgiFactory ok");
                    factory->Release();
                }

                ocResult = DxgiProxy::CreateDxgiFactory1_Hooked()(__uuidof(factory1), &factory1);
                LOG_DEBUG("CreateDxgiFactory1 result: {:X}", ocResult);

                if (ocResult == S_OK && factory1 != nullptr)
                {
                    LOG_DEBUG("CreateDxgiFactory1 ok");
                    factory1->Release();
                }

                ocResult = DxgiProxy::CreateDxgiFactory2_Hooked()(0, __uuidof(factory2), &factory2);
                LOG_DEBUG("CreateDxgiFactory2 result: {:X}", ocResult);

                if (ocResult == S_OK && factory2 != nullptr)
                {
                    LOG_DEBUG("CreateDxgiFactory2 ok");
                    factory2->Release();
                }

                insideThisCode = factoryCreated;
            }

            return module;
        }
    }

    // Hooks
    if (CheckDllNameW(&libName, &dx11NamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
            D3D11Hooks::Hook(module);

        return module;
    }

    if (CheckDllNameW(&libName, &dx12NamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
        {
            D3d12Proxy::Init(module);
            D3D12Hooks::Hook();
        }

        return module;
    }

    if (CheckDllNameW(&libName, &dx12agilityNamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
            D3D12Hooks::HookAgility(module);

        return module;
    }

    if (CheckDllNameW(&libName, &vkNamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
        {
            // Prevent vulkan-1 from unloading so that our hooks are valid
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"vulkan-1", &module);
            VulkanHooks::Hook(module);
        }

        return module;
    }

    if (!State::Instance().skipDxgiLoadChecks && CheckDllNameW(&libName, &dxgiNamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
        {
            DxgiProxy::Init(module);
            DxgiHooks::Hook();
        }
    }

    if (CheckDllNameW(&libName, &fsr2NamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
            HookFSR2Inputs(module);

        return module;
    }

    if (CheckDllNameW(&libName, &fsr2BENamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
            HookFSR2Dx12Inputs(module);

        return module;
    }

    if (CheckDllNameW(&libName, &fsr3NamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
            HookFSR3Inputs(module);

        return module;
    }

    if (CheckDllNameW(&libName, &fsr3BENamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (module != nullptr)
            HookFSR3Dx12Inputs(module);

        return module;
    }

    if (CheckDllNameW(&libName, &xessNamesW))
    {
        if (XeSSProxy::Module() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(XeSSProxy::Module_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            XeSSProxy::InitXeSS(module);

        return module;
    }

    // Also the game's own XeFG, for its XeLL context
    if (CheckDllNameW(&libName, &xefgNamesW))
    {
        auto module = NtdllProxy::LoadLibraryExW_Ldr(lpLibFullPath, NULL, 0);
        XeFGInputs::Hook(module);
        return module;
    }

    if (CheckDllNameW(&libName, &xessDx11NamesW))
    {
        if (XeSSProxy::ModuleDx11() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(XeSSProxy::ModuleDx11_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            XeSSProxy::InitXeSSDx11(module);

        return module;
    }

    if (CheckDllNameW(&libName, &amdxc64NamesW))
    {
        HMODULE moduleAmdxc64 = nullptr;

        if (!Config::Instance()->Fsr4DoNotLoadAmdxc64.value_or_default())
            moduleAmdxc64 = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, 0);

        if (moduleAmdxc64 != nullptr)
            Amdxc64Hooks::Init();

        return moduleAmdxc64;
    }

    if (CheckDllNameW(&libName, &ffxDx12NamesW))
    {
        if (FfxApiProxy::Dx12Module() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(FfxApiProxy::Dx12Module_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            FfxApiProxy::InitFfxDx12(module);

        return module;
    }

    if (CheckDllNameW(&libName, &ffxDx12UpscalerNamesW))
    {
        if (FfxApiProxy::Dx12Module_SR() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(FfxApiProxy::Dx12Module_SR_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            FfxApiProxy::InitFfxDx12_SR(module);

        return module;
    }

    if (CheckDllNameW(&libName, &ffxDx12FGNamesW))
    {
        if (FfxApiProxy::Dx12Module_FG() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(FfxApiProxy::Dx12Module_FG_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            FfxApiProxy::InitFfxDx12_FG(module);

        return module;
    }

    if (CheckDllNameW(&libName, &ffxVkNamesW))
    {
        // FFX SDK 2.x and the legacy dll take different backend types, only the input hooks convert between them
        const bool sameBackend = CheckDllNameW(&libName, &ffxVkLegacyNamesW) != FfxApiProxy::VkModule_BackendV2();

        if (FfxApiProxy::VkModule() != nullptr &&
            (sameBackend || Config::Instance()->EnableFfxInputs.value_or_default()))
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(FfxApiProxy::VkModule_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            FfxApiProxy::InitFfxVk(module);

        return module;
    }

    if (CheckDllNameW(&libName, &ffxVkUpscalerNamesW))
    {
        if (FfxApiProxy::VkModule_SR() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(FfxApiProxy::VkModule_SR_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            FfxApiProxy::InitFfxVk_SR(module);

        return module;
    }

    if (CheckDllNameW(&libName, &ffxVkFGNamesW))
    {
        if (FfxApiProxy::VkModule_FG() != nullptr)
        {
            auto module = NtdllProxy::LoadLibraryExW_Ldr(FfxApiProxy::VkModule_FG_Path().c_str(), NULL, NULL);
            return module;
        }

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module != nullptr)
            FfxApiProxy::InitFfxVk_FG(module);

        return module;
    }

    // UeLL
    // This will try to hook all UE4SS dll mods but only our one should be exporting those functions
    if (CheckDllNameW(&libName, &uellNamesW))
    {
        LOG_INFO("{} call!", libNameA);

        auto module = NtdllProxy::LoadLibraryExW_Ldr(libName.c_str(), NULL, NULL);

        if (module)
        {
            auto setTickStartCallback =
                (PFN_setTickCallback) KernelBaseProxy::GetProcAddress_()(module, "setTickStartCallback");
            auto setTickEndCallback =
                (PFN_setTickCallback) KernelBaseProxy::GetProcAddress_()(module, "setTickEndCallback");
            auto setCameraUpdateCallback =
                (PFN_setCameraUpdateExternal) KernelBaseProxy::GetProcAddress_()(module, "setCameraUpdateCallback");

            if (setTickStartCallback)
                setTickStartCallback(InputUeLowLatency::tickStart);

            if (setTickEndCallback)
                setTickEndCallback(InputUeLowLatency::tickEnd);

            if (setCameraUpdateCallback)
                setCameraUpdateCallback(InputUeLowLatency::cameraUpdate);
        }

        return module;
    }

    CheckModulesInMemory();

    return nullptr;
}

std::optional<NTSTATUS> LibraryLoadHooks::FreeLibrary(PVOID lpLibrary)
{
    std::optional<NTSTATUS> result;

    if (lpLibrary == dllModule)
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for OptiScaler, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == FfxApiProxy::Dx12Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for FFX Dx12, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == FfxApiProxy::Dx12Module_SR())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for FFX Dx12 SR, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == FfxApiProxy::Dx12Module_FG())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for FFX Dx12 FG, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == FfxApiProxy::VkModule())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for FFX Vulkan, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == FfxApiProxy::VkModule_SR())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for FFX Vulkan SR, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == FfxApiProxy::VkModule_FG())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for FFX Vulkan FG, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == XeSSProxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for XeSS, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == XeSSProxy::ModuleDx11())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for XeSS Dx11, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == XeLLProxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for XeLL, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == XeFGProxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for XeFG, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == DxgiProxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for DXGI, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == D3d12Proxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for D3D12, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == Kernel32Proxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for Kernel32, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == KernelBaseProxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for KernelBase, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == NtdllProxy::Module())
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for ntdll, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == vulkanModule)
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for Vulkan, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }
    else if (lpLibrary == d3d11Module)
    {
#ifdef LOG_LIB_OPERATIONS
        LOG_WARN("Call for D3D11, caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));
#endif
        result = TRUE;
    }

    // FreeLibrary comes from any thread, e.g. GetFileVersionInfo inside parallel FFX context creation
    if (result.has_value())
    {
        std::scoped_lock lock(State::Instance().modulesToFreeMutex);
        State::Instance().modulesToFree.insert(lpLibrary);
    }

    return result;
}

void LibraryLoadHooks::AfterFreeLibrary(PVOID lpLibrary)
{
    if (lpLibrary == nullptr || State::Instance().isShuttingDown)
        return;

    // Streamline may unload a plugin copy it rejected (e.g. denylisted OTA plugin) while it keeps using
    // another copy of the same plugin. Hooks of copies that are really gone get dropped here.
    StreamlineHooks::onModuleFreed(lpLibrary);

    // A tracked handle must not outlive its module, another dll can be mapped at the same address later
    const auto module = (HMODULE) lpLibrary;
    wchar_t modulePath[MAX_PATH] {};
    auto& state = State::Instance();
    if ((state.IsTrackedOptiSlModule(module) || state.IsTrackedGameSlModule(module)) &&
        GetModuleFileNameW(module, modulePath, MAX_PATH) == 0)
    {
        state.ForgetSlModule(module);
    }
}

void LibraryLoadHooks::TrackStreamlineLoad(HMODULE library, std::wstring_view requestedName)
{
    if (library == nullptr || State::Instance().isShuttingDown)
        return;

    const bool own = StreamlineProxy::IsOwnCallOnCurrentThread();
    const auto name = requestedName.substr(requestedName.find_last_of(L"\\/") + 1);
    const auto equalsInsensitive = [](std::wstring_view a, std::wstring_view b)
    { return a.size() == b.size() && EndsWithInsensitive(a, b); };

    bool auxiliary = equalsInsensitive(name, L"nvngx_dlssg.dll") || equalsInsensitive(name, L"nvngx_dlssg") ||
                     equalsInsensitive(name, L"NvLowLatencyVk.dll") || equalsInsensitive(name, L"NvLowLatencyVk");

    if (!auxiliary && EndsWithInsensitive(name, L".bin"))
    {
        std::wstring normalized(requestedName);
        for (auto& ch : normalized)
            ch = ch == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(ch));

        auxiliary = normalized.contains(L"\\versions\\") && normalized.contains(L"\\dlssg\\");
    }

    // The other game plugin roles are recorded by hookPlugin. Auxiliary DLLs do not have a plugin detour.
    // Avoid inferring a game role for a dependency loaded by a worker during Opti's initialization.
    if (!own && (!auxiliary || StreamlineProxy::IsInitializingOnAnyThread()))
        return;

    const DWORD lastError = GetLastError();
    if (own && (auxiliary || IsStreamlineModuleFile(library)))
        State::Instance().TrackOptiSlModule(library);
    else if (!own && auxiliary)
        State::Instance().TrackGameSlModule(library);
    SetLastError(lastError);
}

void LibraryLoadHooks::AfterLoadLibrary(HMODULE library, std::wstring_view requestedName)
{
    if (library == nullptr || State::Instance().isShuttingDown)
        return;

    TrackStreamlineLoad(library, requestedName);

    // libxell also comes in as another library's import, which isn't loaded through here
    if (auto libxell = KernelBaseProxy::GetModuleHandleW_()(L"libxell.dll"))
        XeLLProxy::RedirectToInput(libxell);

    // Or as another copy by its full path
    wchar_t path[MAX_PATH];

    if (GetModuleFileNameW(library, path, MAX_PATH) != 0 &&
        EndsWithInsensitive(std::wstring_view(path), std::wstring_view(L"\\libxell.dll")))
    {
        XeLLProxy::RedirectToInput(library);
    }
}

HMODULE LibraryLoadHooks::LoadNvApi(LPCWSTR requestedName)
{
    LOG_FUNC();

    HMODULE nvapi = nullptr;

    // Opti exports a query function that nvapi would export.
    // Vendor is unknown when detection fails, then the real nvapi is used if it can be loaded.
    // While detecting it's only unknown when the startup check found no Nvidia GPU.
    const auto vendorId = IdentifyGpu::getPrimaryGpu().vendorId;
    const bool vendorKnown = vendorId != VendorId::Invalid || IdentifyGpu::isDetecting();

    if (Config::Instance()->UseFakenvapi.value_or_default() && vendorId != VendorId::Nvidia && vendorKnown)
    {
        nvapi = dllModule;
        fakenvapi::setUsingAsMainNvapi(true);

        if (GetModuleHandleW(L"nvapi64.dll"))
        {
            static std::atomic<bool> nvapiLoadedWarned { false };
            if (!nvapiLoadedWarned.load(std::memory_order_relaxed) &&
                !nvapiLoadedWarned.exchange(true, std::memory_order_relaxed))
            {
                LOG_WARN("nvapi64.dll is loaded when Nvidia is not the primary GPU");
            }
        }
    }

    // Same name and search order as the original call, a requested full path stays full
    if (nvapi == nullptr)
        nvapi = NtdllProxy::LoadLibraryExW_Ldr(requestedName, NULL, 0);

    // Fallback for Nvidia and unknown vendors
    if (Config::Instance()->UseFakenvapi.value_or_default() && nvapi == nullptr)
    {
        static std::atomic<bool> fallbackWarned { false };
        if (!fallbackWarned.load(std::memory_order_relaxed) &&
            !fallbackWarned.exchange(true, std::memory_order_relaxed))
        {
            LOG_WARN("Real nvapi can't be loaded, using fakenvapi as the main nvapi");
        }

        nvapi = dllModule;
        fakenvapi::setUsingAsMainNvapi(true);
    }

    if (nvapi != nullptr)
        NvApiHooks::Hook(nvapi);

    return nvapi;
}

HMODULE LibraryLoadHooks::LoadNvngxDlss(std::wstring originalPath)
{
    HMODULE nvngxDlss = nullptr;

    if (Config::Instance()->NVNGX_DLSS_Library.has_value())
    {
        nvngxDlss = NtdllProxy::LoadLibraryExW_Ldr(Config::Instance()->NVNGX_DLSS_Library.value().c_str(), NULL, 0);

        if (nvngxDlss != nullptr)
        {
            LOG_INFO("nvngx_dlss.dll loaded from {0}",
                     wstring_to_string(Config::Instance()->NVNGX_DLSS_Library.value()));
            return nvngxDlss;
        }
        else
        {
            LOG_WARN("nvngx_dlss.dll can't found at {0}",
                     wstring_to_string(Config::Instance()->NVNGX_DLSS_Library.value()));
        }
    }

    if (nvngxDlss == nullptr)
    {
        nvngxDlss = NtdllProxy::LoadLibraryExW_Ldr(originalPath.c_str(), NULL, 0);

        if (nvngxDlss != nullptr)
        {
            LOG_INFO("nvngx_dlss.dll loaded from {0}", wstring_to_string(originalPath));
            return nvngxDlss;
        }
    }

    return nullptr;
}

void LibraryLoadHooks::ResumeDeferredStreamlineScan()
{
    if (deferredStreamlineScan.exchange(false, std::memory_order_seq_cst))
        CheckModulesInMemory();
}

void LibraryLoadHooks::CheckModulesInMemory()
{
    if (State::Instance().isShuttingDown || DeferStreamlineScan())
        return;

    // The scan can itself cause nested library loads (e.g. during interposer version lookup).
    static thread_local bool scanning = false;
    if (scanning)
        return;

    struct ScanScope
    {
        bool& scanning;
        explicit ScanScope(bool& flag) : scanning(flag) { scanning = true; }
        ~ScanScope() { scanning = false; }
    } scanScope(scanning);

    // Check after each loader lookup, and again after any path lookup or hook mutex acquisition.
    // If a scope completed in the meantime, its tracked modules are visible before the count reaches zero.
    const auto canHookGameModule = [](HMODULE module) -> bool
    { return module != nullptr && !DeferStreamlineScan() && !State::Instance().IsTrackedOptiSlModule(module); };

    if (!StreamlineHooks::isInterposerHooked())
    {
        // hook streamline right away if it's already loaded
        HMODULE slModule = nullptr;
        slModule = GetDllNameWModule(&slInterposerNamesW);

        const bool gameInterposer =
            canHookGameModule(slModule) && slModule != State::Instance().optiSlInterposer &&
            (!IsLocalStreamlineModule(slModule) || State::Instance().activeFgInput == FGInput::NvngxFG);

        if (gameInterposer && canHookGameModule(slModule))
        {
            LOG_DEBUG("sl.interposer.dll already in memory");
            StreamlineHooks::hookInterposer(slModule);
            slInterposerModule = slModule;
        }
    }

    // try_lock: this runs on every load, including nested ones from threads already inside the loader.
    // A busy mutex means another thread is hooking that plugin, and the next call catches anything missed.
    // Modules are looked up before locking, GetModuleHandle/GetModuleFileName can take the loader lock.
    // The unlocked is*Hooked checks only skip the lookups, they are checked again under the lock.
    if (!StreamlineHooks::isDlssHooked())
    {
        if (HMODULE slDlss = GetDllNameWModule(&slDlssNamesW); canHookGameModule(slDlss))
        {
            std::unique_lock lock(StreamlineHooks::mutexHookDlss, std::try_to_lock);
            if (lock.owns_lock() && canHookGameModule(slDlss) && !StreamlineHooks::isDlssHooked())
            {
                LOG_DEBUG("sl.dlss.dll already in memory");
                StreamlineHooks::hookDlss(slDlss);
            }
        }
    }

    if (!StreamlineHooks::isDlssdHooked())
    {
        if (HMODULE slDlssd = GetDllNameWModule(&slDlssdNamesW); canHookGameModule(slDlssd))
        {
            std::unique_lock lock(StreamlineHooks::mutexHookDlssd, std::try_to_lock);
            if (lock.owns_lock() && canHookGameModule(slDlssd) && !StreamlineHooks::isDlssdHooked())
            {
                LOG_DEBUG("sl.dlss_d.dll already in memory");
                StreamlineHooks::hookDlssd(slDlssd);
            }
        }
    }

    // DLSS-G
    const bool wantLocalDlssg =
        State::Instance().activeFgOutput == FGOutput::DLSSG && !StreamlineHooks::isLocalDlssgHooked();
    if (!StreamlineHooks::isDlssgHooked() || wantLocalDlssg)
    {
        HMODULE slDlssg = GetDllNameWModule(&slDlssgNamesW);

        if (slDlssg != nullptr && !DeferStreamlineScan() &&
            (wantLocalDlssg || !State::Instance().IsTrackedOptiSlModule(slDlssg)))
        {
            const bool bundledDlssg = IsLocalStreamlineModule(slDlssg);
            const bool bundledForOpti = bundledDlssg && State::Instance().activeFgInput != FGInput::NvngxFG &&
                                        State::Instance().activeFgOutput == FGOutput::DLSSG;

            if (!bundledForOpti || wantLocalDlssg)
            {
                std::unique_lock lock1(StreamlineHooks::mutexHookDlssg, std::try_to_lock);
                std::unique_lock lock2(StreamlineHooks::mutexHookLocalDlssg, std::try_to_lock);
                if (lock1.owns_lock() && lock2.owns_lock() && !DeferStreamlineScan())
                {
                    const bool localDlssg = bundledForOpti || State::Instance().IsTrackedOptiSlModule(slDlssg);
                    if (localDlssg && State::Instance().activeFgOutput == FGOutput::DLSSG)
                    {
                        if (!StreamlineHooks::isLocalDlssgHooked())
                        {
                            LOG_DEBUG("local sl.dlss_g.dll already in memory");
                            StreamlineHooks::hookLocalDlssg(slDlssg);
                        }
                    }
                    else if (!localDlssg && !StreamlineHooks::isDlssgHooked())
                    {
                        LOG_DEBUG("sl.dlss_g.dll already in memory");
                        StreamlineHooks::hookDlssg(slDlssg);
                    }
                }
            }
        }
    }

    // Reflex
    if (!StreamlineHooks::isReflexHooked())
    {
        HMODULE slReflex = GetDllNameWModule(&slReflexNamesW);

        if (canHookGameModule(slReflex))
        {
            const bool localReflex = IsLocalStreamlineModule(slReflex);

            if (!localReflex || State::Instance().activeFgOutput != FGOutput::DLSSG)
            {
                std::unique_lock lock(StreamlineHooks::mutexHookReflex, std::try_to_lock);
                if (lock.owns_lock() && canHookGameModule(slReflex) && !StreamlineHooks::isReflexHooked())
                {
                    if (localReflex)
                        LOG_DEBUG("local sl.reflex.dll already in memory");
                    else
                        LOG_DEBUG("sl.reflex.dll already in memory");

                    StreamlineHooks::hookReflex(slReflex);
                }
            }
        }
    }

    // PCL
    if (!StreamlineHooks::isPclHooked())
    {
        HMODULE slPcl = GetDllNameWModule(&slPclNamesW);

        if (canHookGameModule(slPcl))
        {
            const bool localPcl = IsLocalStreamlineModule(slPcl);

            if (!localPcl || State::Instance().activeFgOutput != FGOutput::DLSSG)
            {
                std::unique_lock lock(StreamlineHooks::mutexHookPcl, std::try_to_lock);
                if (lock.owns_lock() && canHookGameModule(slPcl) && !StreamlineHooks::isPclHooked())
                {
                    if (localPcl)
                        LOG_DEBUG("local sl.pcl.dll already in memory");
                    else
                        LOG_DEBUG("sl.pcl.dll already in memory");

                    StreamlineHooks::hookPcl(slPcl);
                }
            }
        }
    }

    if (!StreamlineHooks::isCommonHooked())
    {
        HMODULE slCommon = GetDllNameWModule(&slCommonNamesW);

        if (canHookGameModule(slCommon))
        {
            std::unique_lock lock(StreamlineHooks::mutexHookCommon, std::try_to_lock);
            if (lock.owns_lock() && canHookGameModule(slCommon) && !StreamlineHooks::isCommonHooked())
            {
                LOG_DEBUG("sl.common.dll already in memory");
                StreamlineHooks::hookCommon(slCommon);
            }
        }
    }
}

bool LibraryLoadHooks::EndsWithInsensitive(std::wstring_view text, std::wstring_view suffix)
{
    if (suffix.size() > text.size())
        return false;

    if (suffix.empty())
        return true;

    const wchar_t* tail = text.data() + (text.size() - suffix.size());
    const int res =
        CompareStringOrdinal(tail, static_cast<int>(suffix.size()), suffix.data(), static_cast<int>(suffix.size()),
                             TRUE); // case-insensitive
    return res == CSTR_EQUAL;
}

bool LibraryLoadHooks::EndsWithInsensitive(const UNICODE_STRING& text, std::wstring_view suffix)
{
    return EndsWithInsensitive(std::wstring_view { text.Buffer, static_cast<size_t>(text.Length) / sizeof(wchar_t) },
                               suffix);
}

bool LibraryLoadHooks::StartsWithInsensitive(std::wstring_view str, std::wstring_view prefix)
{
    if (str.size() < prefix.size())
        return false;

    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (std::towlower(str[i]) != std::towlower(prefix[i]))
            return false;
    }

    return true;
}

bool LibraryLoadHooks::IsApiSetName(const std::wstring_view& n)
{
    return StartsWithInsensitive(n, L"api-ms-win-") || StartsWithInsensitive(n, L"ext-ms-") ||
           StartsWithInsensitive(n, L"api-ms-onecore-");
}
