#include "pch.h"

#include <NVNGX_Parameter.h>
#include "Nvngx_FG.h"

#include "proxies/Nvngx_Proxy.h"
#include "proxies/Ntdll_Proxy.h"

#include "IFGNvngx.h"
#include "Nvngx_Nukems.h"
#include "Nvngx_Arturs.h"
#include "Nvngx_FFX.h"
#include "Nvngx_Custom.h"
#include "Nvngx_Native.h"
#include "NvngxVkLayouts.h"
#include "NvngxReprojection_Dx12.h"
#include <misc/CustomVulkan.h>
#include <framegen/overlap/FGOverlapCore_Dx12.h>
#include <framegen/overlap/FGOverlapPacer.h>
#include <shaders/hud_copy/HudCopy_Dx12.h>
#include <shaders/hud_copy/HudCopy_Vk.h>
#include <imgui/ImGuiNotify.hpp>
#include <nvsdk_ngx_vk.h>

#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace
{

// During process exit, Streamline's DLL_PROCESS_DETACH releases its features and shuts NGX down.
// Replacement DLLs are loaded after sl.dlss_g, so the loader has already detached them by then
// and their globals are freed. Calling into them at that point crashes.
bool IsProcessExiting()
{
    using PFN_RtlDllShutdownInProgress = BOOLEAN(NTAPI*)();
    static auto rtlDllShutdownInProgress = (PFN_RtlDllShutdownInProgress) KernelBaseProxy::GetProcAddress_()(
        KernelBaseProxy::GetModuleHandleW_()(L"ntdll.dll"), "RtlDllShutdownInProgress");

    return State::Instance().isShuttingDown ||
           (rtlDllShutdownInProgress != nullptr && rtlDllShutdownInProgress() != FALSE);
}

// Index of the per API state, only D3D12 and Vulkan have frame generation
int ApiSlot(API api) { return api == API::Vulkan ? 1 : 0; }

const char* ProviderName(FGNvngxReplacement type)
{
    switch (type)
    {
    case FGNvngxReplacement::None:
        return "Real DLSSG";
    case FGNvngxReplacement::Arturs:
        return "Enabler";
    case FGNvngxReplacement::FFX:
        return "Nvngx FFX";
    case FGNvngxReplacement::Nukems:
        return "Nukems";
    case FGNvngxReplacement::Custom:
        return "Custom DLSSG";
    default:
        return "???";
    }
}

struct ProviderEntry
{
    FGNvngxReplacement type = FGNvngxReplacement::None;
    std::string customName; // only for Custom

    // Never deleted: Streamline and features released later may still point into it, and a dll unloaded under them
    // crashes
    IFGNvngx* provider = nullptr;

    // The provider's own DLSSG callbacks, the first ones seen
    std::atomic<void*> getCurrentSettings = nullptr;
    std::atomic<void*> estimateVram = nullptr;

    // Per API slot: whether the provider is inited and on which device. Vulkan: also whether its init had the proc
    // addresses, Init_Ext comes without them.
    std::mutex initMutex;
    bool inited[2] {};
    bool initing[2] {};
    bool initedWithProcs[2] {};
    void* initedDevice[2] {};

    // Base frame it was last seen in use or inited on, see ShutdownUnused
    std::atomic_uint64_t lastUsed = 0;

    bool IsNative() const { return type == FGNvngxReplacement::None; }

    std::string Name() const { return type == FGNvngxReplacement::Custom ? customName : ProviderName(type); }
};

// Arguments of the last NGX init of an API, a provider picked later is inited with them
struct InitArgs
{
    unsigned long long appId = 0;
    std::wstring dataPath;
    void* device = nullptr;
    NVSDK_NGX_Version sdkVersion {};

    bool hasFeatureInfo = false;
    NVSDK_NGX_FeatureCommonInfo featureInfo {};
    std::vector<std::wstring> paths;
    std::vector<const wchar_t*> pathPointers;

    // Vulkan
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;

    void SetFeatureInfo(const NVSDK_NGX_FeatureCommonInfo* info)
    {
        if (info == nullptr)
            return;

        hasFeatureInfo = true;
        featureInfo = *info;

        // Owned by NGX's caller and only valid during its call
        featureInfo.InternalData = nullptr;

        // Some games send junk, NGX doesn't search that many paths either
        constexpr unsigned int maxPaths = 64;
        const auto& pathList = info->PathListInfo;

        if (pathList.Path != nullptr && pathList.Length <= maxPaths)
        {
            for (unsigned int i = 0; i < pathList.Length; i++)
            {
                if (pathList.Path[i] != nullptr)
                    paths.emplace_back(pathList.Path[i]);
            }
        }

        // After all strings are in, a growing vector moves them
        for (const auto& path : paths)
            pathPointers.push_back(path.c_str());

        featureInfo.PathListInfo.Path = pathPointers.empty() ? nullptr : pathPointers.data();
        featureInfo.PathListInfo.Length = static_cast<unsigned int>(pathPointers.size());
    }

    const NVSDK_NGX_FeatureCommonInfo* FeatureInfo() const { return hasFeatureInfo ? &featureInfo : nullptr; }
};

// What the game and Streamline get as NVSDK_NGX_Handle, Id stays the first member at offset 0 like there
struct ProxyHandle
{
    unsigned int Id;

    // Provider that made nativeHandle, both change together on a switch: written with handleMutex held exclusively
    // and handlesMutex held
    ProviderEntry* entry = nullptr;
    NVSDK_NGX_Handle* nativeHandle = nullptr;

    API api = API::DX12;
    NVSDK_NGX_Feature featureId = NVSDK_NGX_Feature_FrameGeneration;
    VkDevice vkDevice = VK_NULL_HANDLE;

    // Parameters the feature was created with, a switch creates the new provider's feature from them
    std::unique_ptr<NVNGX_Parameters> createParameters;

    // Vulkan: vkInputLayout() of the provider the handle ran on when the current frame set began (its evaluate with
    // DLSSG.MultiFrameIndex 1). Callers prepared the inputs of the whole set for that provider.
    std::atomic_int setInputLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    // Shared for evaluates, exclusive for release and switch. FFX is not mutex'ed and relies on it.
    std::shared_mutex handleMutex {};
};

struct RetiredFeature
{
    ProviderEntry* entry;
    NVSDK_NGX_Handle* nativeHandle;
    API api;
    VkDevice vkDevice;
    uint64_t retiredAt;
};

struct Target
{
    FGNvngxReplacement type;
    std::string customName;
};

enum class InitState
{
    Ready,
    Busy,
    Failed,
};

// Registry of every provider made, leaked on purpose (see ProviderEntry::provider)
std::mutex registryMutex;
std::vector<ProviderEntry*>& Registry()
{
    static auto* registry = new std::vector<ProviderEntry*>();
    return *registry;
}

// Held while a provider is made, which loads dlls. A custom provider can create D3D12 devices while it loads, which
// runs OptiScaler's hooks on the same thread: nested calls see preparing and don't make providers.
std::mutex prepareMutex;
thread_local bool preparing = false;
bool startupDone = false; // with prepareMutex

std::atomic<ProviderEntry*> activeEntry = nullptr;
std::atomic<ProviderEntry*> pendingTarget = nullptr;

// The provider the session started on, Streamline's DLSSG.MultiFrameCountMax came from it
std::atomic<ProviderEntry*> startupEntry = nullptr;

// The menu's request and the rollback of a failed one change together under requestMutex, a pick made while a switch
// fails can't be followed by that switch's rollback
std::mutex requestMutex;
std::optional<Target> requestedTarget;
// Provider the config goes back to after a failed switch, until the menu takes it
std::optional<Target> rollback;

std::atomic_bool pendingUnprepared = false;
std::atomic_uint32_t generation = 0;

// Managed() was true once, and the state below keeps it so while it lasts: live handles, inited providers (per API)
// and retired features
std::atomic_bool wasManaged = false;
std::atomic_int managedState = 0;

std::mutex activeNameMutex;
std::string activeCustomName;

std::mutex initArgsMutex;
std::shared_ptr<const InitArgs> initArgs[2];

std::mutex handlesMutex;
std::unordered_set<ProxyHandle*> liveHandles;
std::atomic_uint32_t lastIdCreated = 0;

// Serializes switching. Only ever try-locked: it's held across provider init and create calls.
std::mutex switchMutex;

std::mutex retireMutex;
std::vector<RetiredFeature> retiredFeatures;
std::atomic_uint64_t baseFrames = 0;

std::unique_ptr<HudCopy_Dx12> hudCopyDx12;
std::unique_ptr<HudCopy_Vk> hudCopyVk;

// Devices the HUD copies were made on, not owned
ID3D12Device* hudCopyDx12Device = nullptr;
VkDevice hudCopyVkDevice = VK_NULL_HANDLE;

// Layouts DLSSG_Vk tagged Depth, MVecs and HUDLess in for Streamline, which hands them to the evaluate as they are
std::mutex taggedLayoutsMutex;
std::unordered_map<VkImage, VkImageLayout> taggedLayouts;

using PFN_GetCurrentSettings = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*);
using PFN_EstimateVRAM = NVSDK_NGX_Result (*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                              uint32_t, uint32_t, size_t*);

constexpr const char* GetCurrentSettingsKey = "DLSSG.GetCurrentSettingsCallback";
constexpr const char* EstimateVramKey = "DLSSG.EstimateVRAMCallback";

bool Available(ProviderEntry* entry, API api)
{
    return api == API::Vulkan ? entry->provider->isVulkanAvailable() : entry->provider->isDx12Available();
}

int MaxFakeFrames(ProviderEntry* entry)
{
    const int count = entry->provider->getMaxFakeFramesCount();

    // Streamline's maximum came from a replacement when the session started on one, NVIDIA's own can be lower
    if (entry->IsNative() && count == Nvngx_Native::UnknownMaxFakeFrames && startupEntry.load() != entry)
        return 1;

    return count;
}

bool IsLive(const ProxyHandle* handle)
{
    std::scoped_lock lock(handlesMutex);
    return liveHandles.contains(const_cast<ProxyHandle*>(handle));
}

ProviderEntry* FindEntry(FGNvngxReplacement type, const std::string& customName)
{
    std::scoped_lock lock(registryMutex);

    for (auto* entry : Registry())
    {
        if (entry->type != type)
            continue;

        // Folder names in FGNvngxReplacement aren't case sensitive
        if (type != FGNvngxReplacement::Custom || _stricmp(entry->customName.c_str(), customName.c_str()) == 0)
            return entry;
    }

    return nullptr;
}

void AddEntry(ProviderEntry* entry)
{
    std::scoped_lock lock(registryMutex);
    Registry().push_back(entry);
}

// Real DLSSG's provider loads nothing, it's made without prepareMutex
ProviderEntry* NativeEntry()
{
    static ProviderEntry* native = []
    {
        auto entry = new ProviderEntry();
        entry->type = FGNvngxReplacement::None;
        entry->provider = new Nvngx_Native();
        AddEntry(entry);
        return entry;
    }();

    return native;
}

// The limits change when NVIDIA's maximum becomes known, generation tells their caches
void SetNativeMaxFakeFrames(int count)
{
    if (static_cast<Nvngx_Native*>(NativeEntry()->provider)->SetReportedMaxFakeFrames(count))
        generation++;
}

// prepareMutex held and preparing set
ProviderEntry* CreateEntryLocked(FGNvngxReplacement type, const std::string& customName)
{
    if (type == FGNvngxReplacement::None)
        return NativeEntry();

    if (auto entry = FindEntry(type, customName))
        return entry;

    if (type == FGNvngxReplacement::Custom && customName.empty())
        return nullptr;

    auto entry = new ProviderEntry();
    entry->type = type;

    switch (type)
    {
    case FGNvngxReplacement::Nukems:
        entry->provider = new Nvngx_Nukems();
        break;

    case FGNvngxReplacement::Arturs:
        entry->provider = new Nvngx_Arturs();
        break;

    case FGNvngxReplacement::FFX:
        entry->provider = new Nvngx_FFX();
        break;

    case FGNvngxReplacement::Custom:
        entry->customName = customName;
        entry->provider = new Nvngx_Custom(customName);
        break;

    default:
        delete entry;
        return nullptr;
    }

    AddEntry(entry);

    LOG_INFO("Nvngx FG provider {} loaded, DX12: {}, Vulkan: {}", entry->Name(), entry->provider->isDx12Available(),
             entry->provider->isVulkanAvailable());

    return entry;
}

// Null when it can't be made now: nested in another prepare, or wait is false and another thread prepares
ProviderEntry* GetOrCreateEntry(FGNvngxReplacement type, const std::string& customName, bool wait)
{
    if (type == FGNvngxReplacement::None)
        return NativeEntry();

    if (auto entry = FindEntry(type, customName))
        return entry;

    if (preparing)
        return nullptr;

    std::unique_lock lock(prepareMutex, std::defer_lock);

    if (wait)
        lock.lock();
    else if (!lock.try_lock())
        return nullptr;

    preparing = true;
    auto entry = CreateEntryLocked(type, customName);
    preparing = false;

    return entry;
}

// State::activeFgNvngxCustom is only written at startup: a switch runs on the rendering thread while other threads
// read the string, they read the live name through activeCustomName
void SetActive(ProviderEntry* entry, bool startup = false)
{
    {
        std::scoped_lock lock(activeNameMutex);
        activeCustomName = entry->type == FGNvngxReplacement::Custom ? entry->customName : std::string();
    }

    if (startup && entry->type == FGNvngxReplacement::Custom)
        State::Instance().activeFgNvngxCustom = entry->customName;

    State::Instance().activeFgNvngx = entry->type;

    activeEntry.store(entry);
    generation++;
}

// The provider picked at startup, with the fallbacks when it can't be used
ProviderEntry* StartupEntry()
{
    if (preparing)
        return nullptr;

    std::scoped_lock lock(prepareMutex);

    if (startupDone)
        return activeEntry.load();

    preparing = true;

    const auto selectedProvider = State::Instance().activeFgNvngx;
    ProviderEntry* entry = nullptr;

    if (selectedProvider == FGNvngxReplacement::None)
    {
        entry = NativeEntry();
    }
    else
    {
        entry = CreateEntryLocked(selectedProvider, State::Instance().activeFgNvngxCustom);

        if (entry == nullptr || (!entry->provider->isDx12Available() && !entry->provider->isVulkanAvailable()))
        {
            entry = nullptr;

            // The selected provider cannot be used, try the remaining providers as fallback, try in order
            const FGNvngxReplacement fallbacks[] = {
                FGNvngxReplacement::Arturs,
                FGNvngxReplacement::FFX,
                FGNvngxReplacement::Nukems,
            };

            for (const auto fallback : fallbacks)
            {
                if (fallback == selectedProvider)
                    continue;

                auto candidate = CreateEntryLocked(fallback, {});

                if (candidate == nullptr ||
                    (!candidate->provider->isDx12Available() && !candidate->provider->isVulkanAvailable()))
                {
                    continue;
                }

                entry = candidate;
                Config::Instance()->FGNvngxReplacement.set_volatile_value(fallback);

                LOG_WARN("Nvngx FG provider {} is not available, falling back to {}", ProviderName(selectedProvider),
                         ProviderName(fallback));

                ImGui::InsertNotification({ ImGuiToastType::Warning, 20000,
                                            std::format("{} is not available.\nFalling back to {}.",
                                                        ProviderName(selectedProvider), ProviderName(fallback))
                                                .c_str() });
                break;
            }

            if (entry == nullptr)
            {
                LOG_ERROR("Nvngx FG provider {} is not available and can't fallback", ProviderName(selectedProvider));
                ImGui::InsertNotification(
                    { ImGuiToastType::Error, 20000,
                      std::format("{} is not available and can't fallback", ProviderName(selectedProvider)).c_str() });

                Config::Instance()->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::None);
                entry = NativeEntry();
            }
        }
    }

    preparing = false;
    startupDone = true;

    startupEntry.store(entry);
    SetActive(entry, true);

    return entry;
}

ProviderEntry* ActiveEntry()
{
    if (!Nvngx_FG::Managed())
        return nullptr;

    if (auto entry = activeEntry.load())
        return entry;

    return StartupEntry();
}

void RecordInitArgs(API api, unsigned long long appId, const wchar_t* dataPath, void* device,
                    NVSDK_NGX_Version sdkVersion, const NVSDK_NGX_FeatureCommonInfo* featureInfo,
                    VkInstance instance = VK_NULL_HANDLE, VkPhysicalDevice physicalDevice = VK_NULL_HANDLE,
                    PFN_vkGetInstanceProcAddr gipa = nullptr, PFN_vkGetDeviceProcAddr gdpa = nullptr)
{
    auto args = std::make_shared<InitArgs>();
    args->appId = appId;
    args->dataPath = dataPath != nullptr ? dataPath : L"";
    args->device = device;
    args->sdkVersion = sdkVersion;
    args->SetFeatureInfo(featureInfo);
    args->instance = instance;
    args->physicalDevice = physicalDevice;
    args->gipa = gipa;
    args->gdpa = gdpa;

    std::scoped_lock lock(initArgsMutex);
    auto& slot = initArgs[ApiSlot(api)];

    // Vulkan's Init_Ext and Init_Ext2 come together for the same device, only Init_Ext2 has the proc addresses
    if (api == API::Vulkan && gipa == nullptr && slot != nullptr && slot->device == device)
    {
        args->gipa = slot->gipa;
        args->gdpa = slot->gdpa;
    }

    slot = args;
}

std::shared_ptr<const InitArgs> GetInitArgs(API api)
{
    std::scoped_lock lock(initArgsMutex);
    return initArgs[ApiSlot(api)];
}

// Inits the provider with the recorded arguments, at most once per device
InitState EnsureInited(ProviderEntry* entry, API api)
{
    // Its runtime's lifetime stays with the NGX entry points
    if (entry->IsNative())
        return Available(entry, api) ? InitState::Ready : InitState::Failed;

    if (api == API::Vulkan && entry->type == FGNvngxReplacement::Custom)
    {
        if (const auto missing = CustomVulkan::Missing(entry->customName, CustomProviders::Kind::Dlssg);
            !missing.empty())
        {
            LOG_ERROR("This device can't run {}, missing: {}", entry->Name(), missing);
            return InitState::Failed;
        }
    }

    entry->lastUsed = baseFrames.load();

    const auto args = GetInitArgs(api);

    if (args == nullptr)
    {
        LOG_WARN("No NGX init to init {} with", entry->Name());
        return InitState::Failed;
    }

    const int slot = ApiSlot(api);
    const bool withProcs = api == API::Vulkan && args->gipa != nullptr && args->gdpa != nullptr;

    // Inited on the device without the proc addresses that arrived since: inited again with them
    bool initedOnDevice;

    {
        std::scoped_lock lock(entry->initMutex);

        initedOnDevice = entry->inited[slot] && entry->initedDevice[slot] == args->device;

        if (initedOnDevice && (entry->initedWithProcs[slot] || !withProcs))
            return InitState::Ready;

        // Another thread inits it, or the init got here again on this one
        if (entry->initing[slot])
            return InitState::Busy;

        entry->initing[slot] = true;
    }

    NVSDK_NGX_Result result;

    if (api == API::DX12)
    {
        result = entry->provider->D3D12_Init_Ext(args->appId, args->dataPath.c_str(), (ID3D12Device*) args->device,
                                                 args->sdkVersion, args->FeatureInfo());
    }
    else if (withProcs)
    {
        result = entry->provider->VULKAN_Init_Ext2(args->appId, args->dataPath.c_str(), args->instance,
                                                   args->physicalDevice, (VkDevice) args->device, args->gipa,
                                                   args->gdpa, args->sdkVersion, args->FeatureInfo());
    }
    else
    {
        result =
            entry->provider->VULKAN_Init_Ext(args->appId, args->dataPath.c_str(), args->instance, args->physicalDevice,
                                             (VkDevice) args->device, args->sdkVersion, args->FeatureInfo());
    }

    const bool success = result == NVSDK_NGX_Result_Success;

    {
        std::scoped_lock lock(entry->initMutex);
        entry->initing[slot] = false;

        if (success)
        {
            if (!entry->inited[slot])
                managedState++;

            entry->inited[slot] = true;
            entry->initedDevice[slot] = args->device;
        }

        // The init without them stays in use, it isn't tried again
        if (success || initedOnDevice)
            entry->initedWithProcs[slot] = withProcs;
    }

    if (success)
    {
        LOG_INFO("{} inited for {} on device {:X}{}", entry->Name(), api == API::DX12 ? "DX12" : "Vulkan",
                 (size_t) args->device, initedOnDevice ? " again with the proc addresses" : "");
    }
    else if (initedOnDevice)
    {
        LOG_WARN("{} init with the proc addresses failed: {:X}, keeping its init without them", entry->Name(),
                 (UINT) result);
        return InitState::Ready;
    }
    else
    {
        LOG_ERROR("{} init for {} failed: {:X}", entry->Name(), api == API::DX12 ? "DX12" : "Vulkan", (UINT) result);
    }

    return success ? InitState::Ready : InitState::Failed;
}

// Shuts the provider down when it's inited on device, or on any device when anyDevice
void ShutdownProvider(ProviderEntry* entry, API api, bool anyDevice, void* device)
{
    // Its runtime's lifetime stays with the NGX entry points
    if (entry->IsNative())
        return;

    const int slot = ApiSlot(api);

    {
        std::scoped_lock lock(entry->initMutex);

        if (!entry->inited[slot] || (!anyDevice && entry->initedDevice[slot] != device))
            return;

        entry->inited[slot] = false;
        entry->initedWithProcs[slot] = false;
        entry->initedDevice[slot] = nullptr;
        managedState--;
    }

    NVSDK_NGX_Result result;

    if (api == API::DX12)
        result =
            anyDevice ? entry->provider->D3D12_Shutdown() : entry->provider->D3D12_Shutdown1((ID3D12Device*) device);
    else
        result = anyDevice ? entry->provider->VULKAN_Shutdown() : entry->provider->VULKAN_Shutdown1((VkDevice) device);

    LOG_INFO("{} shut down: {:X}", entry->Name(), (UINT) result);
}

// Shuts down the providers inited on device, or on any device when anyDevice
void ShutdownProviders(API api, bool anyDevice, void* device)
{
    std::vector<ProviderEntry*> entries;

    {
        std::scoped_lock lock(registryMutex);
        entries = Registry();
    }

    const int slot = ApiSlot(api);

    for (auto* entry : entries)
        ShutdownProvider(entry, api, anyDevice, device);

    std::scoped_lock lock(initArgsMutex);

    if (initArgs[slot] != nullptr && (anyDevice || initArgs[slot]->device == device))
        initArgs[slot].reset();
}

// The device is gone or going: a provider still inited on it isn't shut down on it, it's inited again on a device
// made later even at the same address, and the recorded init no longer inits anything
void ForgetDevice(API api, void* device)
{
    if (device == nullptr)
        return;

    std::vector<ProviderEntry*> entries;

    {
        std::scoped_lock lock(registryMutex);
        entries = Registry();
    }

    const int slot = ApiSlot(api);

    for (auto* entry : entries)
    {
        std::scoped_lock lock(entry->initMutex);

        if (!entry->inited[slot] || entry->initedDevice[slot] != device)
            continue;

        entry->inited[slot] = false;
        entry->initedWithProcs[slot] = false;
        entry->initedDevice[slot] = nullptr;
        managedState--;
    }

    std::scoped_lock lock(initArgsMutex);

    if (initArgs[slot] != nullptr && initArgs[slot]->device == device)
    {
        initArgs[slot].reset();
        LOG_INFO("{} device {:X} destroyed, the providers aren't inited on it anymore",
                 api == API::DX12 ? "DX12" : "Vulkan", (size_t) device);
    }
}

void Retire(ProviderEntry* entry, NVSDK_NGX_Handle* nativeHandle, API api, VkDevice vkDevice)
{
    std::scoped_lock lock(retireMutex);
    retiredFeatures.push_back({ entry, nativeHandle, api, vkDevice, baseFrames.load() });
    managedState++;
}

// Releases the retired features release picks
template <typename Predicate> void ReleaseRetiredIf(Predicate release)
{
    if (IsProcessExiting())
        return;

    std::vector<RetiredFeature> due;

    {
        std::scoped_lock lock(retireMutex);

        if (retiredFeatures.empty())
            return;

        std::erase_if(retiredFeatures,
                      [&](const RetiredFeature& retired)
                      {
                          if (!release(retired))
                              return false;

                          due.push_back(retired);
                          return true;
                      });
    }

    for (const auto& retired : due)
    {
        auto result = retired.api == API::DX12 ? retired.entry->provider->D3D12_ReleaseFeature(retired.nativeHandle)
                                               : retired.entry->provider->VULKAN_ReleaseFeature(retired.nativeHandle);

        managedState--;
        LOG_INFO("Released replaced {} feature: {:X}", retired.entry->Name(), (UINT) result);
    }
}

// Releases the retired features that waited long enough, or all of the API's when api is set
void DrainRetired(std::optional<API> api)
{
    const uint64_t now = baseFrames.load();

    ReleaseRetiredIf(
        [&](const RetiredFeature& retired)
        {
            return api.has_value() ? retired.api == api.value()
                                   : now - retired.retiredAt >= Nvngx_FG::RetireDelayBaseFrames;
        });
}

// A feature waits in the retire queue on the entry's provider, of either API. A new one isn't made next to it, the
// queue drains with the base frames.
bool HasRetiredFeatures(const ProviderEntry* entry)
{
    std::scoped_lock lock(retireMutex);

    return std::ranges::any_of(retiredFeatures, [&](const RetiredFeature& retired) { return retired.entry == entry; });
}

// Whose callbacks answer for features without a proxy handle: the active provider's while FrameGeneration features are
// made through here, NVIDIA's when the active replacement can't run on the API and they go to the NGX runtime directly
ProviderEntry* UnproxiedCallbackEntry()
{
    auto active = activeEntry.load();

    if (active == nullptr)
        return NativeEntry();

    if (active->IsNative())
        return active;

    {
        std::scoped_lock lock(handlesMutex);

        if (!liveHandles.empty())
            return active;
    }

    const auto api = State::Instance().swapchainApi == API::Vulkan ? API::Vulkan : API::DX12;
    return Available(active, api) ? active : NativeEntry();
}

NVSDK_NGX_Result GetCurrentSettingsWrapper(NVSDK_NGX_Handle* InHandle, NVSDK_NGX_Parameter* InParams)
{
    ProviderEntry* entry = nullptr;
    NVSDK_NGX_Handle* nativeHandle = InHandle;

    if (InHandle != nullptr && InHandle->Id >= NVNGX_PROVIDER_ID_OFFSET)
    {
        nativeHandle = nullptr;

        {
            std::scoped_lock lock(handlesMutex);
            auto handle = (ProxyHandle*) InHandle;

            if (liveHandles.contains(handle))
            {
                entry = handle->entry;
                nativeHandle = handle->nativeHandle;
            }
        }

        if (entry == nullptr)
            entry = activeEntry.load();
    }
    else if (InHandle != nullptr)
    {
        // Only the NGX runtime makes handles below the proxy ids
        entry = NativeEntry();
    }
    else
    {
        entry = UnproxiedCallbackEntry();
    }

    auto original = entry != nullptr ? (PFN_GetCurrentSettings) entry->getCurrentSettings.load() : nullptr;

    if (original != nullptr)
        return original(nativeHandle, InParams);

    if (InParams == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // The provider has none, it evaluates every frame
    InParams->Set("DLSSG.MustCallEval", 1);
    InParams->Set("DLSSG.BurstCaptureRunning", 0);

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result EstimateVramWrapper(uint32_t mvecDepthWidth, uint32_t mvecDepthHeight, uint32_t colorWidth,
                                     uint32_t colorHeight, uint32_t colorBufferFormat, uint32_t mvecBufferFormat,
                                     uint32_t depthBufferFormat, uint32_t hudLessBufferFormat, uint32_t uiBufferFormat,
                                     size_t* EstimatedSize)
{
    // It names no feature, the provider FrameGeneration features are made on answers
    auto entry = UnproxiedCallbackEntry();
    auto original = entry != nullptr ? (PFN_EstimateVRAM) entry->estimateVram.load() : nullptr;

    if (original != nullptr)
    {
        return original(mvecDepthWidth, mvecDepthHeight, colorWidth, colorHeight, colorBufferFormat, mvecBufferFormat,
                        depthBufferFormat, hudLessBufferFormat, uiBufferFormat, EstimatedSize);
    }

    // The provider has none, the same guess FFX makes
    if (EstimatedSize != nullptr)
        *EstimatedSize = 300 * 1024 * 1024;

    return NVSDK_NGX_Result_Success;
}

// Takes the callbacks in the table as the entry's and puts the wrappers in their place. Only replaces, a table without
// a callback stays without one.
void WrapCallbacks(NVSDK_NGX_Parameter* InParameters, ProviderEntry* entry)
{
    if (InParameters == nullptr)
        return;

    void* callback = nullptr;

    if (InParameters->Get(GetCurrentSettingsKey, &callback) == NVSDK_NGX_Result_Success && callback != nullptr &&
        callback != (void*) &GetCurrentSettingsWrapper)
    {
        void* expected = nullptr;
        entry->getCurrentSettings.compare_exchange_strong(expected, callback);
        InParameters->Set(GetCurrentSettingsKey, (void*) &GetCurrentSettingsWrapper);
    }

    callback = nullptr;

    if (InParameters->Get(EstimateVramKey, &callback) == NVSDK_NGX_Result_Success && callback != nullptr &&
        callback != (void*) &EstimateVramWrapper)
    {
        void* expected = nullptr;
        entry->estimateVram.compare_exchange_strong(expected, callback);
        InParameters->Set(EstimateVramKey, (void*) &EstimateVramWrapper);
    }
}

void StoreCallbacks(NVSDK_NGX_Parameter* parameters, ProviderEntry* entry)
{
    void* callback = nullptr;

    if (parameters->Get(GetCurrentSettingsKey, &callback) == NVSDK_NGX_Result_Success && callback != nullptr &&
        callback != (void*) &GetCurrentSettingsWrapper)
    {
        void* expected = nullptr;
        entry->getCurrentSettings.compare_exchange_strong(expected, callback);
    }

    callback = nullptr;

    if (parameters->Get(EstimateVramKey, &callback) == NVSDK_NGX_Result_Success && callback != nullptr &&
        callback != (void*) &EstimateVramWrapper)
    {
        void* expected = nullptr;
        entry->estimateVram.compare_exchange_strong(expected, callback);
    }
}

// The callbacks of a provider made active by a switch, Streamline keeps calling the wrappers it got before
void CaptureCallbacks(ProviderEntry* entry, API api)
{
    if (entry->IsNative())
    {
        // Its maximum is read until a table has it, the first one may not
        if (entry->getCurrentSettings.load() != nullptr &&
            static_cast<Nvngx_Native*>(entry->provider)->IsMaxFakeFramesKnown())
        {
            return;
        }

        auto getCapabilities = api == API::DX12 ? NVNGXProxy::D3D12_GetCapabilityParameters()
                                                : NVNGXProxy::VULKAN_GetCapabilityParameters();
        auto destroy =
            api == API::DX12 ? NVNGXProxy::D3D12_DestroyParameters() : NVNGXProxy::VULKAN_DestroyParameters();

        NVSDK_NGX_Parameter* parameters = nullptr;

        if (getCapabilities != nullptr && destroy != nullptr &&
            getCapabilities(&parameters) == NVSDK_NGX_Result_Success && parameters != nullptr)
        {
            StoreCallbacks(parameters, entry);

            int countMax = 0;
            if (parameters->Get("DLSSG.MultiFrameCountMax", &countMax) == NVSDK_NGX_Result_Success)
                SetNativeMaxFakeFrames(countMax);

            destroy(parameters);
        }

        return;
    }

    if (entry->getCurrentSettings.load() != nullptr)
        return;

    NVNGX_Parameters parameters(api, false);

    const auto result = api == API::Vulkan ? entry->provider->VULKAN_PopulateParameters_Impl(&parameters)
                                           : entry->provider->D3D12_PopulateParameters_Impl(&parameters);

    if (result == NVSDK_NGX_Result_Success)
        StoreCallbacks(&parameters, entry);
}

// Provider the menu asked for, an evaluate switches to it. Nothing else is a target: the config can differ from the
// active provider without the user having picked anything (GPU detection, fallbacks).
std::optional<Target> ReadTarget()
{
    std::scoped_lock lock(requestMutex);
    return requestedTarget;
}

bool IsTarget(ProviderEntry* entry, const Target& target)
{
    return entry->type == target.type && (target.type != FGNvngxReplacement::Custom ||
                                          _stricmp(entry->customName.c_str(), target.customName.c_str()) == 0);
}

// Back to the provider in use. The config is the menu's, it takes the rollback on its own thread (TakeRollback).
void RollBack(ProviderEntry* to, ProviderEntry* failed, const char* reason)
{
    if (activeEntry.load() != to)
        SetActive(to);

    {
        std::scoped_lock lock(requestMutex);

        // A pick made since keeps its config and stays pending, the next base frame tries it
        if (requestedTarget.has_value() && IsTarget(failed, requestedTarget.value()))
        {
            requestedTarget.reset();
            rollback = Target { to->type, to->customName };

            // After the rollback is stored: the menu that sees no switch pending finds the rollback
            pendingTarget = nullptr;
            pendingUnprepared = false;
        }
    }

    LOG_WARN("Can't switch frame generation to {}, it {}. Staying on {}", failed->Name(), reason, to->Name());

    ImGui::InsertNotification(
        { ImGuiToastType::Warning, 20000,
          std::format("Can't switch to {}, it {}.\nStaying on {}.", failed->Name(), reason, to->Name()).c_str() });
}

// switchMutex held. Makes the requested provider the active one when it's prepared and usable, returns the active one.
ProviderEntry* UpdateActive(API api)
{
    auto active = activeEntry.load();

    if (active == nullptr)
        return nullptr;

    const auto target = ReadTarget();

    if (!target.has_value() || IsTarget(active, target.value()))
    {
        pendingTarget = nullptr;
        pendingUnprepared = false;
        return active;
    }

    auto entry = FindEntry(target->type, target->customName);

    if (entry == nullptr)
    {
        // Not prepared yet, it's tried again on the next base frame
        pendingUnprepared = true;
        return active;
    }

    pendingUnprepared = false;
    pendingTarget = entry;

    if (!Available(entry, api))
    {
        RollBack(active, entry, "is not available");
        return active;
    }

    // Stays pending until its retired features are released, no feature is made next to them
    if (HasRetiredFeatures(entry))
        return active;

    const auto state = EnsureInited(entry, api);

    if (state == InitState::Busy)
        return active;

    if (state == InitState::Failed)
    {
        RollBack(active, entry, "couldn't be inited");
        return active;
    }

    CaptureCallbacks(entry, api);

    LOG_INFO("Nvngx FG provider changes from {} to {}", active->Name(), entry->Name());

    SetActive(entry);
    pendingTarget = nullptr;

    return entry;
}

// switchMutex held. Shuts down the providers nothing used for RetireDelayBaseFrames base frames. Releasing a feature
// isn't enough: a provider can put off destroying it to its next evaluate, which doesn't come after a switch, and keep
// its device level objects until its shutdown. It's inited again when it's picked again.
void ShutdownUnused()
{
    std::vector<ProviderEntry*> entries;

    {
        std::scoped_lock lock(registryMutex);
        entries = Registry();
    }

    const uint64_t now = baseFrames.load();

    for (auto* entry : entries)
    {
        if (entry->IsNative())
            continue;

        void* devices[2];

        {
            std::scoped_lock lock(entry->initMutex);

            if (!entry->inited[0] && !entry->inited[1])
                continue;

            devices[0] = entry->initedDevice[0];
            devices[1] = entry->initedDevice[1];
        }

        // Of either API, a provider's shutdown can take what its features on the other one use
        bool used = entry == activeEntry.load() || entry == pendingTarget.load() || HasRetiredFeatures(entry);

        if (!used)
        {
            std::scoped_lock lock(handlesMutex);
            used = std::ranges::any_of(liveHandles, [&](const ProxyHandle* handle) { return handle->entry == entry; });
        }

        if (used)
        {
            entry->lastUsed = now;
            continue;
        }

        if (now - entry->lastUsed.load() < Nvngx_FG::RetireDelayBaseFrames)
            continue;

        for (const auto api : { API::DX12, API::Vulkan })
        {
            if (auto device = devices[ApiSlot(api)]; device != nullptr)
                ShutdownProvider(entry, api, false, device);
        }
    }
}

struct CommandContext
{
    API api;
    ID3D12GraphicsCommandList* cmdList = nullptr;
    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
};

NVSDK_NGX_Result CreateFromSnapshot(ProviderEntry* entry, const CommandContext& context, ProxyHandle* handle,
                                    NVSDK_NGX_Handle** OutHandle)
{
    auto parameters = handle->createParameters.get();

    if (entry->IsNative())
    {
        void* commandList = context.api == API::DX12 ? (void*) context.cmdList : (void*) context.cmdBuffer;
        return static_cast<Nvngx_Native*>(entry->provider)
            ->CreateFromParameters(context.api, commandList, handle->vkDevice, handle->featureId, parameters,
                                   OutHandle);
    }

    if (context.api == API::DX12)
        return entry->provider->D3D12_CreateFeature(context.cmdList, handle->featureId, parameters, OutHandle);

    if (handle->vkDevice != VK_NULL_HANDLE)
        return entry->provider->VULKAN_CreateFeature1(handle->vkDevice, context.cmdBuffer, handle->featureId,
                                                      parameters, OutHandle);

    return entry->provider->VULKAN_CreateFeature(context.cmdBuffer, handle->featureId, parameters, OutHandle);
}

// Moves the handle onto the active provider, its feature is made on the evaluate's command list. Returns whether it
// moved.
bool SwitchHandle(const CommandContext& context, ProxyHandle* handle, uint32_t frameCount)
{
    // A target the menu didn't prepare is loaded here, without a lock held. Not while another thread loads one.
    if (auto target = ReadTarget(); target.has_value() && FindEntry(target->type, target->customName) == nullptr)
        GetOrCreateEntry(target->type, target->customName, false);

    std::unique_lock switchLock(switchMutex, std::try_to_lock);

    if (!switchLock.owns_lock())
        return false;

    auto active = UpdateActive(context.api);

    if (active == nullptr)
        return false;

    ShutdownUnused();

    ProviderEntry* current;

    {
        std::scoped_lock lock(handlesMutex);
        current = handle->entry;
    }

    if (current == active)
        return false;

    // Streamline lowers the count first, the provider must never get more frames than it supports
    if ((int64_t) frameCount > (int64_t) MaxFakeFrames(active))
        return false;

    // Held while a retired feature of it waits for its release, the base frames drain it
    if (HasRetiredFeatures(active))
        return false;

    const auto state = EnsureInited(active, context.api);

    if (state == InitState::Busy)
        return false;

    if (state == InitState::Failed)
    {
        RollBack(current, active, "couldn't be inited");
        return false;
    }

    NVSDK_NGX_Handle* newNativeHandle = nullptr;
    const auto result = CreateFromSnapshot(active, context, handle, &newNativeHandle);

    if (result != NVSDK_NGX_Result_Success || newNativeHandle == nullptr)
    {
        LOG_ERROR("{} CreateFeature failed: {:X}", active->Name(), (UINT) result);
        RollBack(current, active, "couldn't create its feature");
        return false;
    }

    NVSDK_NGX_Handle* oldNativeHandle;

    {
        std::unique_lock handleLock(handle->handleMutex);
        std::scoped_lock lock(handlesMutex);

        oldNativeHandle = handle->nativeHandle;
        handle->entry = active;
        handle->nativeHandle = newNativeHandle;
    }

    Retire(current, oldNativeHandle, context.api, handle->vkDevice);
    generation++;

    LOG_INFO("Frame generation handle {} moved from {} to {}", handle->Id, current->Name(), active->Name());

    return true;
}

// Handle validation and the per base frame work of an evaluate. OutMoved: the handle moved to another provider in
// this evaluate, its feature has no history.
NVSDK_NGX_Result BeginEvaluate(const CommandContext& context, const NVSDK_NGX_Handle* InFeatureHandle,
                               NVSDK_NGX_Parameter* InParameters, ProxyHandle** OutHandle, uint32_t* OutFrameIndex,
                               bool* OutMoved)
{
    *OutMoved = false;

    if (InFeatureHandle == nullptr || InParameters == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InFeatureHandle->Id < NVNGX_PROVIDER_ID_OFFSET)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    auto handle = (ProxyHandle*) InFeatureHandle;

    if (!IsLive(handle))
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    uint32_t frameIndex = 1;
    InParameters->Get("DLSSG.MultiFrameIndex", &frameIndex);

    if (frameIndex == 1)
    {
        baseFrames++;
        DrainRetired(std::nullopt);

        // The set's inputs are laid out for the provider the handle runs on now, a move below doesn't change them
        if (context.api == API::Vulkan)
        {
            std::scoped_lock lock(handlesMutex);
            handle->setInputLayout = handle->entry->provider->vkInputLayout();
        }

        if (Nvngx_FG::Managed() && !IsProcessExiting())
        {
            uint32_t frameCount = 1;
            InParameters->Get("DLSSG.MultiFrameCount", &frameCount);

            *OutMoved = SwitchHandle(context, handle, frameCount);
        }
    }

    *OutHandle = handle;
    *OutFrameIndex = frameIndex;

    return NVSDK_NGX_Result_Success;
}

// Values a FrameGeneration create reads, from a table OptiScaler didn't make: Streamline's DLSSG create parameters
// (NGX_D3D12_CREATE_DLSSG / NGX_VK_CREATE_DLSSG), what Nvngx_FFX and the flip meter use
constexpr const char* CreateUintKeys[] = {
    "Width",
    "Height",
    "CreationNodeMask",
    "VisibilityNodeMask",
    "DLSSG.BackbufferFormat",
    "DLSSG.NativeBackbufferFormat",
    "DLSSG.RenderWidth",
    "DLSSG.RenderHeight",
    "DLSSG.DynamicResolution",
    "DLSSG.CreateFlags",
    "DLSSG.MVecsFormat",
    "DLSSG.DepthFormat",
    "DLSSG.HUDLessFormat",
    "DLSSG.UIFormat",
};

std::unique_ptr<NVNGX_Parameters> SnapshotCreateParameters(API api, NVSDK_NGX_Parameter* InParameters)
{
    auto snapshot = std::make_unique<NVNGX_Parameters>(api, false);

    if (InParameters == nullptr)
        return snapshot;

    uint32_t allocType = NGX_AllocTypes::Unknown;
    InParameters->Get(NGX_AllocTypes::AllocKey.data(), &allocType);

    // OptiScaler's own tables copy over with their types
    if (allocType == NGX_AllocTypes::InternDynamic || allocType == NGX_AllocTypes::InternPersistent)
    {
        static_cast<NVNGX_Parameters*>(InParameters)->CopyTo(snapshot.get());
        return snapshot;
    }

    for (auto key : CreateUintKeys)
    {
        unsigned int value = 0;

        if (InParameters->Get(key, &value) == NVSDK_NGX_Result_Success)
            snapshot->Set(key, value);
    }

    return snapshot;
}

NVSDK_NGX_Result CreateFeature(API api, ID3D12GraphicsCommandList* cmdList, VkCommandBuffer cmdBuffer,
                               VkDevice vkDevice, bool create1, NVSDK_NGX_Feature InFeatureID,
                               NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (!OutHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // A failed create leaves no handle, its callers can check it
    *OutHandle = nullptr;

    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    // A provider picked while there was no feature is used from the start, when it's prepared
    if (!IsProcessExiting())
    {
        std::unique_lock switchLock(switchMutex, std::try_to_lock);

        if (switchLock.owns_lock())
            entry = UpdateActive(api);
    }

    if (api == API::Vulkan && vkDevice == VK_NULL_HANDLE)
    {
        if (auto args = GetInitArgs(API::Vulkan); args != nullptr)
            vkDevice = (VkDevice) args->device;
    }

    auto handle = new ProxyHandle();
    handle->Id = lastIdCreated++ + NVNGX_PROVIDER_ID_OFFSET;
    handle->entry = entry;
    handle->api = api;
    handle->featureId = InFeatureID;
    handle->vkDevice = vkDevice;
    handle->createParameters = SnapshotCreateParameters(api, InParameters);
    handle->setInputLayout = entry->provider->vkInputLayout();

    NVSDK_NGX_Result result;

    {
        std::scoped_lock lock(handle->handleMutex);

        if (api == API::DX12)
            result = entry->provider->D3D12_CreateFeature(cmdList, InFeatureID, InParameters, &handle->nativeHandle);
        else if (create1)
            result = entry->provider->VULKAN_CreateFeature1(vkDevice, cmdBuffer, InFeatureID, InParameters,
                                                            &handle->nativeHandle);
        else
            result = entry->provider->VULKAN_CreateFeature(cmdBuffer, InFeatureID, InParameters, &handle->nativeHandle);
    }

    // The game gets no handle to release
    if (result != NVSDK_NGX_Result_Success)
    {
        delete handle;
        return result;
    }

    {
        std::scoped_lock lock(handlesMutex);
        liveHandles.insert(handle);
        managedState++;
    }

    *OutHandle = (NVSDK_NGX_Handle*) handle;

    // LOG_TRACE("Handle given to the game: {:X}", (uint64_t) *OutHandle);

    return result;
}

NVSDK_NGX_Result ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    if (!InHandle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InHandle->Id < NVNGX_PROVIDER_ID_OFFSET)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InHandle);

    // The provider's state may already be gone, leave the native feature to process teardown
    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    auto handle = (ProxyHandle*) InHandle;

    if (!IsLive(handle))
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;

    NVSDK_NGX_Result result;

    // Lock must end before the handle (and its mutex) is deleted. Features it replaced wait in the retire queue.
    {
        std::unique_lock handleLock(handle->handleMutex);
        auto entry = handle->entry;

        result = handle->api == API::DX12 ? entry->provider->D3D12_ReleaseFeature(handle->nativeHandle)
                                          : entry->provider->VULKAN_ReleaseFeature(handle->nativeHandle);

        // The next feature's frames have nothing to do with this one's
        if (handle->api == API::DX12)
        {
            NvngxReprojection_Dx12::FeatureReleased();
            FGOverlapCore_Dx12::FeatureReleased(handle);
        }

        if (result == NVSDK_NGX_Result_Success)
        {
            std::scoped_lock lock(handlesMutex);
            liveHandles.erase(handle);
            managedState--;
        }
    }

    if (result == NVSDK_NGX_Result_Success)
    {
        delete handle;
        generation++;
    }

    return result;
}

void PrepareHudCopyVk(VkDevice InDevice, VkPhysicalDevice InPD)
{
    if (InDevice == VK_NULL_HANDLE || InPD == VK_NULL_HANDLE)
        return;

    // The old device is still alive, VkDeviceDestroyed resets it otherwise
    if (!hudCopyVk || hudCopyVkDevice != InDevice)
    {
        hudCopyVk = std::make_unique<HudCopy_Vk>("HudCopy", InDevice, InPD);
        hudCopyVkDevice = InDevice;
    }
}

// The HUD copy only runs for replacements, it isn't made for NVIDIA's DLSSG
void PrepareHudCopyVkForActive(VkDevice InDevice, VkPhysicalDevice InPD)
{
    if (auto entry = ActiveEntry(); entry != nullptr && !entry->IsNative())
        PrepareHudCopyVk(InDevice, InPD);
}

// The active provider first, then a pending target and the providers handles still run on
std::vector<ProviderEntry*> ProvidersInUse()
{
    auto active = ActiveEntry();

    if (active == nullptr)
        return {};

    std::vector<ProviderEntry*> involved { active };

    if (auto target = pendingTarget.load(); target != nullptr && target != active)
        involved.push_back(target);

    std::scoped_lock lock(handlesMutex);

    for (auto handle : liveHandles)
    {
        if (std::find(involved.begin(), involved.end(), handle->entry) == involved.end())
            involved.push_back(handle->entry);
    }

    return involved;
}

NVSDK_NGX_Result InitActive(API api)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    if (EnsureInited(entry, api) != InitState::Ready)
        return NVSDK_NGX_Result_Fail;

    // Streamline may only get the runtime's table, the wrappers need the replacement's callbacks
    if (!entry->IsNative())
        CaptureCallbacks(entry, api);

    return NVSDK_NGX_Result_Success;
}

// DLSSG.Reset for the first evaluate of a feature a switch made, it has no history of the frames before. The table is
// the caller's, its value is put back afterwards.
class ScopedHistoryReset
{
    NVSDK_NGX_Parameter* _parameters = nullptr;
    unsigned int _previous = 0;

  public:
    ScopedHistoryReset(NVSDK_NGX_Parameter* parameters, bool reset)
    {
        if (!reset)
            return;

        _parameters = parameters;
        _parameters->Get("DLSSG.Reset", &_previous);
        _parameters->Set("DLSSG.Reset", 1u);
    }

    ~ScopedHistoryReset()
    {
        if (_parameters != nullptr)
            _parameters->Set("DLSSG.Reset", _previous);
    }
};

// Last resort when an evaluate of a set of count generated frames comes to a replacement that generates up to max:
// it sees sets of max, each of its indices once and in order, on the evaluates nearest to its frame's place in time.
// Index and count go back to the caller's afterwards. The other evaluates don't reach it, see ProviderIndex.
class ScopedFrameCountLimit
{
    NVSDK_NGX_Parameter* _parameters = nullptr;
    uint32_t _count = 0;
    uint32_t _index = 0;

  public:
    // The provider's index for evaluate index of a set of count, 0 when that evaluate isn't the nearest to any
    static uint32_t ProviderIndex(uint32_t count, uint32_t index, uint32_t max)
    {
        for (uint32_t k = 1; k <= max; k++)
        {
            // k / (max + 1) of the way between the frames, rounded half up to the nearest of count evaluates
            if ((2 * k * (count + 1) + (max + 1)) / (2 * (max + 1)) == index)
                return k;
        }

        return 0;
    }

    ScopedFrameCountLimit(NVSDK_NGX_Parameter* parameters, uint32_t count, uint32_t index, uint32_t max,
                          uint32_t providerIndex)
        : _parameters(parameters), _count(count), _index(index)
    {
        _parameters->Set("DLSSG.MultiFrameCount", max);
        _parameters->Set("DLSSG.MultiFrameIndex", providerIndex);
    }

    ~ScopedFrameCountLimit()
    {
        _parameters->Set("DLSSG.MultiFrameCount", _count);
        _parameters->Set("DLSSG.MultiFrameIndex", _index);
    }
};

void DropDisabledInputs(NVSDK_NGX_Parameter* InParameters)
{
    auto config = Config::Instance();

    if (config->FGDisableHudless.value_or_default())
        InParameters->Set("DLSSG.HUDLess", (void*) nullptr);

    if (config->FGDisableUI.value_or_default())
    {
        InParameters->Set("DLSSG.UI", (void*) nullptr);
        InParameters->Set("DLSSG.UIAlpha", (void*) nullptr);
    }
}

// Whether a replacement's evaluate goes ahead: Streamline limits the count it gets, an evaluate past the provider's
// maximum that slipped through gets ScopedFrameCountLimit, or doesn't reach the provider at all. A skipped one leaves
// its output as the caller had it and reports success, a failed generated frame can make Streamline stop.
bool LimitFrameCount(ProviderEntry* entry, NVSDK_NGX_Parameter* InParameters, uint32_t frameIndex,
                     std::optional<ScopedFrameCountLimit>& limit)
{
    uint32_t frameCount = 1;

    if (entry->IsNative() || InParameters->Get("DLSSG.MultiFrameCount", &frameCount) != NVSDK_NGX_Result_Success)
        return true;

    const int max = MaxFakeFrames(entry);

    if (max <= 0 || (int64_t) frameCount <= (int64_t) max)
        return true;

    static std::atomic_uint64_t overCount = 0;

    if (overCount++ % 600 == 0)
        LOG_WARN("{} got {} generated frames, it supports {}. Only some of them are generated.", entry->Name(),
                 frameCount, max);

    const uint32_t providerIndex = ScopedFrameCountLimit::ProviderIndex(frameCount, frameIndex, (uint32_t) max);

    if (providerIndex == 0)
        return false;

    limit.emplace(InParameters, frameCount, frameIndex, (uint32_t) max, providerIndex);
    return true;
}

// Vulkan: the input images of an evaluate that arrive in another layout than its provider reads them in
struct VkInputTransition
{
    VkImage image;
    VkImageSubresourceRange range;
    VkImageLayout arrival;
};

void VkLayoutBarrier(VkCommandBuffer cmdBuffer, VkImage image, const VkImageSubresourceRange& range,
                     VkImageLayout oldLayout, VkImageLayout newLayout)
{
    VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = range;

    vkCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &barrier);
}

// The frame set a handle moves in: callers laid DLSSG.Depth, MVecs, HUDLess and the distortion field out for the
// provider it ran on when the set began (ProxyHandle::setInputLayout), the one it moved to may read them in another
// layout. An input whose arrival layout is known to be that one goes to the provider's layout for its evaluate. The
// flip meter gives it in Nvngx_FG::InputLayoutParameter, DLSSG_Vk per image through Nvngx_FG::vkInputTagged. Others,
// like a game's own images tagged in its own layout, stay as they are.
std::vector<VkInputTransition> VkInputTransitions(NVSDK_NGX_Parameter* InParameters, VkImageLayout setLayout,
                                                  VkImageLayout providerLayout)
{
    std::vector<VkInputTransition> transitions;

    if (setLayout == providerLayout || setLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        return transitions;

    std::optional<VkImageLayout> callerLayout;

    if (unsigned int layout = 0; InParameters->Get(Nvngx_FG::InputLayoutParameter, &layout) == NVSDK_NGX_Result_Success)
        callerLayout = (VkImageLayout) layout;

    static constexpr const char* inputs[] = { "DLSSG.Depth", "DLSSG.MVecs", "DLSSG.HUDLess",
                                              "DLSSG.BidirectionalDistortionField" };

    for (auto name : inputs)
    {
        NVSDK_NGX_Resource_VK* resource = nullptr;

        if (InParameters->Get(name, (void**) &resource) != NVSDK_NGX_Result_Success || resource == nullptr ||
            resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW ||
            resource->Resource.ImageViewInfo.Image == VK_NULL_HANDLE)
        {
            continue;
        }

        const auto& view = resource->Resource.ImageViewInfo;
        auto arrival = callerLayout;

        if (!arrival.has_value())
        {
            std::scoped_lock lock(taggedLayoutsMutex);

            if (auto it = taggedLayouts.find(view.Image); it != taggedLayouts.end())
                arrival = it->second;
        }

        if (arrival != setLayout)
            continue;

        auto range = view.SubresourceRange;

        // A layout change of a depth/stencil image without separate depth and stencil layouts takes both aspects
        if (range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
        {
            switch (view.Format)
            {
            case VK_FORMAT_D16_UNORM_S8_UINT:
            case VK_FORMAT_D24_UNORM_S8_UINT:
            case VK_FORMAT_D32_SFLOAT_S8_UINT:
                range.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                break;

            default:
                break;
            }
        }

        transitions.push_back({ view.Image, range, setLayout });
    }

    return transitions;
}

// Into the provider's layout before its evaluate
void VkTransitionToProvider(VkCommandBuffer cmdBuffer, const std::vector<VkInputTransition>& transitions,
                            VkImageLayout providerLayout)
{
    for (const auto& transition : transitions)
        VkLayoutBarrier(cmdBuffer, transition.image, transition.range, transition.arrival, providerLayout);
}

// Back to the arrival layout after it, the caller's own barriers start from there. From the layout the provider's
// barriers left an image in when they were seen (NvngxVkLayouts), its input layout otherwise.
void VkTransitionBack(VkCommandBuffer cmdBuffer, const std::vector<VkInputTransition>& transitions,
                      VkImageLayout providerLayout)
{
    for (const auto& transition : transitions)
    {
        auto current = NvngxVkLayouts::Last(transition.image);

        if (current == VK_IMAGE_LAYOUT_UNDEFINED)
            current = providerLayout;

        if (current != transition.arrival)
            VkLayoutBarrier(cmdBuffer, transition.image, transition.range, current, transition.arrival);
    }
}

} // namespace

bool Nvngx_FG::Managed()
{
    const auto& state = State::Instance();

    if (state.activeFgInput == FGInput::NvngxFG || state.activeFgOutput == FGOutput::DLSSG ||
        state.activeFgOutput == FGOutput::FlipMeter)
    {
        wasManaged = true;
        return true;
    }

    // The flip meter output can drop to NoFG at runtime, the providers inited and features made until then still
    // need their NGX calls to come here, their shutdown above all
    return wasManaged.load() && managedState.load() > 0;
}

bool Nvngx_FG::Prepare(FGNvngxReplacement type, const std::string& customName, bool* OutDx12, bool* OutVulkan)
{
    if (OutDx12 != nullptr)
        *OutDx12 = false;

    if (OutVulkan != nullptr)
        *OutVulkan = false;

    auto entry = GetOrCreateEntry(type, type == FGNvngxReplacement::Custom ? customName : std::string(), true);

    if (entry == nullptr)
        return false;

    const bool dx12 = entry->provider->isDx12Available();
    const bool vulkan = entry->provider->isVulkanAvailable();

    if (OutDx12 != nullptr)
        *OutDx12 = dx12;

    if (OutVulkan != nullptr)
        *OutVulkan = vulkan;

    return dx12 || vulkan;
}

bool Nvngx_FG::RequestSwitch(FGNvngxReplacement type, const std::string& customName)
{
    if (!Managed())
        return false;

    const std::string name = type == FGNvngxReplacement::Custom ? customName : std::string();

    if ((uint32_t) type > (uint32_t) FGNvngxReplacement::Custom || (type == FGNvngxReplacement::Custom && name.empty()))
        return false;

    // The flip meter output evaluates the feature itself, NVIDIA's DLSSG only generates through Streamline's present
    if (type == FGNvngxReplacement::None && State::Instance().activeFgOutput == FGOutput::FlipMeter)
        return false;

    if (!Prepare(type, name))
        return false;

    auto entry = FindEntry(type, name);

    if (entry == nullptr)
        return false;

    // NVIDIA's maximum limits the count before the switch, read now when no table had it yet
    if (entry->IsNative())
    {
        for (const auto api : { API::DX12, API::Vulkan })
        {
            if (Available(entry, api))
                CaptureCallbacks(entry, api);
        }
    }

    std::scoped_lock lock(requestMutex);

    requestedTarget = Target { type, name };

    // The menu's config is this pick now, not what an earlier failed switch rolled back to
    rollback.reset();

    // Limits take the target into account before an evaluate sees it. Back to the active provider nothing is pending
    // anymore, an evaluate may not come to clear it while FG is off. Handles still on another provider keep the
    // switch pending until they're moved back.
    if (entry != activeEntry.load())
    {
        pendingTarget = entry;
    }
    else
    {
        pendingTarget = nullptr;
        pendingUnprepared = false;
    }

    return true;
}

bool Nvngx_FG::SwitchPending()
{
    auto active = activeEntry.load();

    if (!Managed() || active == nullptr)
        return false;

    if (pendingUnprepared)
        return true;

    if (auto target = pendingTarget.load(); target != nullptr && target != active)
        return true;

    std::scoped_lock lock(handlesMutex);

    for (auto handle : liveHandles)
    {
        if (handle->entry != active)
            return true;
    }

    return false;
}

bool Nvngx_FG::TakeRollback(FGNvngxReplacement* OutType, std::string* OutCustomName)
{
    std::optional<Target> taken;

    {
        std::scoped_lock lock(requestMutex);
        taken.swap(rollback);
    }

    if (!taken.has_value())
        return false;

    if (OutType != nullptr)
        *OutType = taken->type;

    if (OutCustomName != nullptr)
        *OutCustomName = taken->customName;

    return true;
}

uint32_t Nvngx_FG::Generation() { return generation.load(); }

FGNvngxReplacement Nvngx_FG::ActiveType()
{
    auto entry = ActiveEntry();
    return entry != nullptr ? entry->type : FGNvngxReplacement::None;
}

std::string Nvngx_FG::ActiveCustomName()
{
    if (ActiveEntry() == nullptr)
        return {};

    std::scoped_lock lock(activeNameMutex);
    return activeCustomName;
}

bool Nvngx_FG::RoutesFrameGeneration(API api)
{
    auto entry = ActiveEntry();
    return entry != nullptr && (entry->IsNative() || Available(entry, api));
}

void Nvngx_FG::CaptureNativeParameters(NVSDK_NGX_Parameter* InParameters, API api)
{
    if (InParameters == nullptr || !Managed())
        return;

    auto native = NativeEntry();

    int countMax = 0;
    if (InParameters->Get("DLSSG.MultiFrameCountMax", &countMax) == NVSDK_NGX_Result_Success)
        SetNativeMaxFakeFrames(countMax);

    WrapCallbacks(InParameters, native);
}

void Nvngx_FG::ReleaseRetired(API api) { DrainRetired(api); }

void Nvngx_FG::VkDeviceDestroyed(VkDevice device)
{
    if (device == hudCopyVkDevice)
    {
        hudCopyVk.reset();
        hudCopyVkDevice = VK_NULL_HANDLE;
    }

    // Called before the device is destroyed, the features replaced on it go first
    ReleaseRetiredIf([device](const RetiredFeature& retired)
                     { return retired.api == API::Vulkan && retired.vkDevice == device; });

    ForgetDevice(API::Vulkan, device);

    // Its images go with it, their handles can come back for other images
    std::scoped_lock lock(taggedLayoutsMutex);
    taggedLayouts.clear();
}

void Nvngx_FG::D3D12DeviceDestroyed(IUnknown* device)
{
    ForgetDevice(API::DX12, device);
    NvngxReprojection_Dx12::DeviceDestroyed(device);
    FGOverlapCore_Dx12::DeviceDestroyed(device);
    FGOverlapPacer::DeviceDestroyed(device);
}

void Nvngx_FG::vkInputTagged(VkImage image, VkImageLayout layout)
{
    if (image == VK_NULL_HANDLE)
        return;

    std::scoped_lock lock(taggedLayoutsMutex);

    // A few images per frame in flight, more means images were replaced
    if (taggedLayouts.size() >= 64 && !taggedLayouts.contains(image))
        taggedLayouts.clear();

    taggedLayouts[image] = layout;
}

int Nvngx_FG::getMaxFakeFramesCount()
{
    auto involved = ProvidersInUse();

    if (involved.empty())
        return 0;

    int count = MaxFakeFrames(involved.front());

    for (auto entry : involved)
        count = std::min(count, MaxFakeFrames(entry));

    return count;
}

int Nvngx_FG::activeMaxFakeFramesCount()
{
    auto active = ActiveEntry();
    return active != nullptr ? MaxFakeFrames(active) : 0;
}

// Streamline's DLSSG on Vulkan makes its swapchain with MultiFrameCountMax + 1 images and assumes the driver made
// exactly that many, it never asks. A driver or layer can make more (an RX 6900 XT with the GamePP layer made 3 for
// 2), its present crashes on an acquired image past Streamline's count. Its maximum of 6 images stays at or over the
// minimum counts they enforce, the provider's own max still limits the generated frames.
// D3D12 gets the same floor so a provider switched to later isn't capped by the first one's maximum.
int Nvngx_FG::streamlineMaxFakeFramesCount(API api)
{
    constexpr int streamlineMax = 5;

    auto active = ActiveEntry();

    if (active == nullptr || active->IsNative())
        return streamlineMax;

    const int providerMax = std::max(1, MaxFakeFrames(active));

    return std::max(providerMax, streamlineMax);
}

int Nvngx_FG::limitToProvider(int count)
{
    auto active = ActiveEntry();

    if (active == nullptr)
        return count;

    // Streamline's maximum came from NVIDIA's DLSSG when the session started on it, it limits itself then. A session
    // that started on a replacement reported Streamline a maximum NVIDIA's can be under.
    if (active->IsNative() && active == startupEntry.load() && !SwitchPending())
        return count;

    const int providerMax = getMaxFakeFramesCount();

    return providerMax > 0 ? std::min(count, providerMax) : count;
}

bool Nvngx_FG::isDx12Available()
{
    auto entry = ActiveEntry();
    return entry != nullptr && entry->provider->isDx12Available();
}

bool Nvngx_FG::isVulkanAvailable()
{
    auto entry = ActiveEntry();
    return entry != nullptr && entry->provider->isVulkanAvailable();
}

feature_version Nvngx_FG::version()
{
    auto entry = ActiveEntry();
    return entry != nullptr ? entry->provider->version() : feature_version {};
}

feature_version Nvngx_FG::extraVersion()
{
    auto entry = ActiveEntry();
    return entry != nullptr ? entry->provider->extraVersion() : feature_version {};
}

bool Nvngx_FG::supportsDispatchFlags()
{
    auto entry = ActiveEntry();
    return entry != nullptr && entry->provider->supportsDispatchFlags();
}

bool Nvngx_FG::supportsInterpolationTime()
{
    auto entry = ActiveEntry();
    return entry != nullptr && entry->provider->supportsInterpolationTime();
}

bool Nvngx_FG::supportsCaptureList()
{
    auto entry = ActiveEntry();
    return entry != nullptr && entry->provider->supportsCaptureList();
}

bool Nvngx_FG::dx12OutputsWrittenLater()
{
    auto entry = ActiveEntry();
    return entry != nullptr && entry->provider->dx12OutputsWrittenLater();
}

bool Nvngx_FG::supportsInterpolationTimeInUse()
{
    auto involved = ProvidersInUse();

    if (involved.empty())
        return false;

    return std::ranges::all_of(involved,
                               [](ProviderEntry* entry) { return entry->provider->supportsInterpolationTime(); });
}

VkImageLayout Nvngx_FG::vkInputLayout()
{
    auto entry = ActiveEntry();
    return entry != nullptr ? entry->provider->vkInputLayout() : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
}

VkImageLayout Nvngx_FG::vkHandlesInputLayout()
{
    auto active = ActiveEntry();

    if (active == nullptr)
        return vkInputLayout();

    ProviderEntry* previous = nullptr;

    {
        std::scoped_lock lock(handlesMutex);

        for (auto handle : liveHandles)
        {
            if (handle->api == API::Vulkan && handle->entry != active)
            {
                previous = handle->entry;
                break;
            }
        }
    }

    return previous != nullptr ? previous->provider->vkInputLayout() : active->provider->vkInputLayout();
}

VkImageLayout Nvngx_FG::vkInputLayout(const NVSDK_NGX_Handle* InHandle)
{
    if (InHandle != nullptr && InHandle->Id >= NVNGX_PROVIDER_ID_OFFSET)
    {
        ProviderEntry* entry = nullptr;

        {
            std::scoped_lock lock(handlesMutex);
            auto handle = (ProxyHandle*) InHandle;

            if (liveHandles.contains(handle))
                entry = handle->entry;
        }

        if (entry != nullptr)
            return entry->provider->vkInputLayout();
    }

    return vkInputLayout();
}

void Nvngx_FG::setDebugView(bool enabled)
{
    auto entry = ActiveEntry();

    if (entry != nullptr && entry->type == FGNvngxReplacement::Nukems)
        static_cast<Nvngx_Nukems*>(entry->provider)->setDebugView(enabled);
}

void Nvngx_FG::setInterpolatedOnly(bool enabled)
{
    auto entry = ActiveEntry();

    if (entry != nullptr && entry->type == FGNvngxReplacement::Nukems)
        static_cast<Nvngx_Nukems*>(entry->provider)->setInterpolatedOnly(enabled);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                      ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                      NVSDK_NGX_Version InSDKVersion)
{
    return D3D12_Init_Ext(InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                          ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                          const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    if (!Managed())
        return NVSDK_NGX_Result_Fail;

    RecordInitArgs(API::DX12, InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, InFeatureInfo);

    return InitActive(API::DX12);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Shutdown()
{
    if (!Managed())
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    DrainRetired(API::DX12);
    ShutdownProviders(API::DX12, true, nullptr);

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FG::D3D12_Shutdown1(ID3D12Device* InDevice)
{
    if (!Managed())
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    DrainRetired(API::DX12);
    ShutdownProviders(API::DX12, false, InDevice);

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FG::D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                      const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    return entry->provider->D3D12_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                               NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    return CreateFeature(API::DX12, InCmdList, VK_NULL_HANDLE, VK_NULL_HANDLE, false, InFeatureID, InParameters,
                         OutHandle);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle) { return ReleaseFeature(InHandle); }

NVSDK_NGX_Result Nvngx_FG::D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                        const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                        NVSDK_NGX_FeatureRequirement* OutSupported)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    return entry->provider->D3D12_GetFeatureRequirements(Adapter, FeatureDiscoveryInfo, OutSupported);
}

NVSDK_NGX_Result Nvngx_FG::D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                 const NVSDK_NGX_Handle* InFeatureHandle,
                                                 NVSDK_NGX_Parameter* InParameters,
                                                 PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    ProxyHandle* handle = nullptr;
    uint32_t frameIndex = 1;
    bool moved = false;

    if (auto result = BeginEvaluate({ .api = API::DX12, .cmdList = InCmdList }, InFeatureHandle, InParameters, &handle,
                                    &frameIndex, &moved);
        result != NVSDK_NGX_Result_Success)
    {
        return result;
    }

    std::shared_lock lock(handle->handleMutex);
    auto entry = handle->entry;

    uint32_t frameCount = 1;
    InParameters->Get("DLSSG.MultiFrameCount", &frameCount);
    const int maxFrames = MaxFakeFrames(entry);

    // The FG overlap's capture, see FGOverlapCore_Dx12. Does nothing with FGOverlap Off.
    FGOverlapCore_Dx12::Evaluate overlap(
        InCmdList, handle, InParameters, frameIndex,
        { .providerName = entry->Name(),
          .native = entry->IsNative(),
          .supportsCaptureList = entry->provider->supportsCaptureList(),
          .outputsWrittenLater = entry->provider->dx12OutputsWrittenLater(),
          .readsExtraInputs = entry->provider->readsExtraInputs(),
          .readsDistortionField = entry->provider->readsDistortionField(),
          .handleMoved = moved,
          .countLimited = !entry->IsNative() && maxFrames > 0 && (int64_t) frameCount > (int64_t) maxFrames,
          .reprojection = NvngxReprojection_Dx12::Enabled(),
          .exiting = IsProcessExiting() });

    // NVIDIA's DLSSG gets the parameters as they are
    if (!entry->IsNative())
    {
        bool applyHudCutoff = Config::Instance()->FGHudCutoff.value_or_default() > 0.0f ||
                              State::Instance().gameQuirks & GameQuirk::FSRFGHudlessMismatchFixup;

        // It changes HUDLess, before anything captures it: on the capture list when there is one
        auto inputsList = overlap.InputsList();

        if (applyHudCutoff && frameIndex == 1)
        {
            ID3D12Resource* presentWithHud = nullptr;
            InParameters->Get("DLSSG.Backbuffer", &presentWithHud);
            auto presentWithHudState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

            ID3D12Resource* hudlessResource = nullptr;
            InParameters->Get("DLSSG.HUDLess", &hudlessResource);
            auto hudlessState = D3D12_RESOURCE_STATE_COPY_DEST;

            // An image tagged as valid until present comes in the game's state
            if (hudlessResource != nullptr && inputsList != nullptr)
            {
                hudlessState = FGOverlap::CurrentHost()->SourceState("DLSSG.HUDLess", hudlessResource,
                                                                     inputsList->GetType(), inputsList != InCmdList);
            }

            // The copy runs on this list, its objects must be from the same device
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (inputsList != nullptr)
                inputsList->GetDevice(IID_PPV_ARGS(&device));

            if (presentWithHud && hudlessResource && device)
            {
                // Its objects keep the old device alive, so it can go here
                if (hudCopyDx12.get() == nullptr || hudCopyDx12Device != device.Get())
                {
                    hudCopyDx12 = std::make_unique<HudCopy_Dx12>("HudCopy", device.Get());
                    hudCopyDx12Device = device.Get();
                }

                if (auto hudCopy = hudCopyDx12.get(); hudCopy && hudCopy->IsInit())
                {
                    // In Cyberprank - DLSSG has noise issues, FSR FG has noise + vignetting
                    // In Death Stranding 2 - DLSSG has wrong colormapping it seems, FSR FG is fine
                    const bool isCyberpunk = State::Instance().gameQuirks[GameQuirk::CyberpunkHudlessState];
                    float hudDetectionThreshold = 0.03f;

                    if (isCyberpunk && State::Instance().activeFgInput != FGInput::FSRFG)
                        hudDetectionThreshold = 0.01f;

                    if (Config::Instance()->FGHudCutoff.value_or_default() > 0.0f)
                        hudDetectionThreshold = Config::Instance()->FGHudCutoff.value_or_default() / 10.0f;

                    hudCopy->Dispatch(inputsList, hudlessResource, presentWithHud, hudlessState, presentWithHudState,
                                      hudDetectionThreshold);
                }
            }
            else
            {
                LOG_WARN("Couldn't run hudless fixup");
            }
        }
    }

    // Takes HUDLess before it can be dropped below, the reprojection needs it whatever the provider gets
    NvngxReprojection_Dx12::Evaluate reprojection(InCmdList, InParameters, frameIndex, moved,
                                                  entry->provider->supportsInterpolationTime(),
                                                  entry->provider->dx12OutputsWrittenLater(), !IsProcessExiting());

    if (!entry->IsNative())
        DropDisabledInputs(InParameters);

    std::optional<ScopedFrameCountLimit> countLimit;

    // The overlap's Done first: its BeforeProvider changed the parameters after the reprojection did, it puts back what
    // the reprojection had set, the reprojection then the caller's
    if (!LimitFrameCount(entry, InParameters, frameIndex, countLimit))
    {
        overlap.Done(false, false);
        reprojection.Done(false, false);
        return NVSDK_NGX_Result_Success;
    }

    ScopedHistoryReset historyReset(InParameters, moved || overlap.WantsHistoryReset());
    overlap.BeforeProvider();

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InFeatureHandle);

    auto result = entry->provider->D3D12_EvaluateFeature(InCmdList, handle->nativeHandle, InParameters, InCallback);
    overlap.Done(true, NVSDK_NGX_SUCCEED(result));
    reprojection.Done(true, NVSDK_NGX_SUCCEED(result));

    return result;
}

NVSDK_NGX_Result Nvngx_FG::D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    // The runtime's own tables carry NVIDIA's callbacks, a table it filled may come through here
    if (entry->IsNative())
    {
        WrapCallbacks(InParameters, entry);
        return NVSDK_NGX_Result_Success;
    }

    auto result = entry->provider->D3D12_PopulateParameters_Impl(InParameters);
    WrapCallbacks(InParameters, entry);

    // Providers report their own max, Streamline's is kept high enough for any provider picked later
    InParameters->Set("DLSSG.MultiFrameCountMax", streamlineMaxFakeFramesCount(API::DX12));

    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                       VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                       PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                       const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo, NVSDK_NGX_Version InSDKVersion)
{
    return VULKAN_Init_Ext2(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, InGIPA, InGDPA,
                            InSDKVersion, InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                           VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                           NVSDK_NGX_Version InSDKVersion,
                                           const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    return VULKAN_Init_Ext2(InApplicationId, InApplicationDataPath, InInstance, InPD, InDevice, nullptr, nullptr,
                            InSDKVersion, InFeatureInfo);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Init_Ext2(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                            VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
                                            PFN_vkGetInstanceProcAddr InGIPA, PFN_vkGetDeviceProcAddr InGDPA,
                                            NVSDK_NGX_Version InSDKVersion,
                                            const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    if (!Managed())
        return NVSDK_NGX_Result_Fail;

    RecordInitArgs(API::Vulkan, InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, InFeatureInfo,
                   InInstance, InPD, InGIPA, InGDPA);

    PrepareHudCopyVkForActive(InDevice, InPD);

    return InitActive(API::Vulkan);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Shutdown()
{
    if (!Managed())
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    DrainRetired(API::Vulkan);
    ShutdownProviders(API::Vulkan, true, nullptr);

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_Shutdown1(VkDevice InDevice)
{
    if (!Managed())
        return NVSDK_NGX_Result_Fail;

    if (IsProcessExiting())
        return NVSDK_NGX_Result_Success;

    DrainRetired(API::Vulkan);
    ShutdownProviders(API::Vulkan, false, InDevice);

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                       const NVSDK_NGX_Parameter* InParameters, size_t* OutSizeInBytes)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    return entry->provider->VULKAN_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_CreateFeature(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Feature InFeatureID,
                                                NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    return CreateFeature(API::Vulkan, nullptr, InCmdBuffer, VK_NULL_HANDLE, false, InFeatureID, InParameters,
                         OutHandle);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_CreateFeature1(VkDevice InDevice, VkCommandBuffer InCmdList,
                                                 NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters,
                                                 NVSDK_NGX_Handle** OutHandle)
{
    return CreateFeature(API::Vulkan, nullptr, InCmdList, InDevice, true, InFeatureID, InParameters, OutHandle);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle) { return ReleaseFeature(InHandle); }

NVSDK_NGX_Result Nvngx_FG::VULKAN_GetFeatureRequirements(const VkInstance Instance,
                                                         const VkPhysicalDevice PhysicalDevice,
                                                         const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                         NVSDK_NGX_FeatureRequirement* OutSupported)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    return entry->provider->VULKAN_GetFeatureRequirements(Instance, PhysicalDevice, FeatureDiscoveryInfo, OutSupported);
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_EvaluateFeature(VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle,
                                                  NVSDK_NGX_Parameter* InParameters,
                                                  PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    ProxyHandle* handle = nullptr;
    uint32_t frameIndex = 1;
    bool moved = false;

    if (auto result = BeginEvaluate({ .api = API::Vulkan, .cmdBuffer = InCmdList }, InFeatureHandle, InParameters,
                                    &handle, &frameIndex, &moved);
        result != NVSDK_NGX_Result_Success)
    {
        return result;
    }

    std::shared_lock lock(handle->handleMutex);
    auto entry = handle->entry;
    const auto providerLayout = entry->provider->vkInputLayout();

    // NVIDIA's DLSSG gets the parameters as they are and does its own barriers, from the layout it's handed the
    // inputs in like any provider
    if (entry->IsNative())
    {
        ScopedHistoryReset historyReset(InParameters, moved);

        const auto transitions =
            VkInputTransitions(InParameters, (VkImageLayout) handle->setInputLayout.load(), providerLayout);
        VkTransitionToProvider(InCmdList, transitions, providerLayout);

        auto result =
            entry->provider->VULKAN_EvaluateFeature(InCmdList, handle->nativeHandle, InParameters, InCallback);

        VkTransitionBack(InCmdList, transitions, providerLayout);
        return result;
    }

    bool applyHudCutoff = Config::Instance()->FGHudCutoff.value_or_default() > 0.0f ||
                          State::Instance().gameQuirks & GameQuirk::FSRFGHudlessMismatchFixup;

    if (applyHudCutoff && frameIndex == 1)
    {
        NVSDK_NGX_Resource_VK* presentWithHud = nullptr;
        InParameters->Get("DLSSG.Backbuffer", (void**) &presentWithHud);
        VkImageLayout presentWithHudLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        NVSDK_NGX_Resource_VK* hudlessResource = nullptr;
        InParameters->Get("DLSSG.HUDLess", (void**) &hudlessResource);
        VkImageLayout hudlessLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

        if (unsigned int inputLayout = 0;
            InParameters->Get(InputLayoutParameter, &inputLayout) == NVSDK_NGX_Result_Success)
        {
            hudlessLayout = (VkImageLayout) inputLayout;
        }

        // A session that started on NVIDIA's DLSSG made none at init
        if (hudCopyVk == nullptr || hudCopyVkDevice != handle->vkDevice)
        {
            if (auto args = GetInitArgs(API::Vulkan); args != nullptr && args->device == handle->vkDevice)
                PrepareHudCopyVk(handle->vkDevice, args->physicalDevice);
        }

        if (presentWithHud && hudlessResource)
        {
            if (auto hudCopy = hudCopyVk.get(); hudCopy && hudCopy->IsInit())
            {
                float hudDetectionThreshold = 0.03f;

                if (Config::Instance()->FGHudCutoff.value_or_default() > 0.0f)
                    hudDetectionThreshold = Config::Instance()->FGHudCutoff.value_or_default() / 10.0f;

                VkImageInfo presentWithHudInfo = *(VkImageInfo*) &presentWithHud->Resource.ImageViewInfo;
                VkImageInfo hudlessResourceInfo = *(VkImageInfo*) &hudlessResource->Resource.ImageViewInfo;

                hudCopy->Dispatch(InCmdList, hudlessResourceInfo, hudlessLayout, presentWithHudInfo,
                                  presentWithHudLayout, hudDetectionThreshold);
            }
        }
        else
        {
            LOG_WARN("Couldn't run hudless fixup");
        }
    }

    DropDisabledInputs(InParameters);

    static constexpr const char* trackedImages[] = {
        "DLSSG.Backbuffer",
        "DLSSG.MVecs",
        "DLSSG.Depth",
        "DLSSG.HUDLess",
        "DLSSG.UI",
        "DLSSG.UIAlpha",
        "DLSSG.NoWarp",
        "DLSSG.BidirectionalDistortionField",
        "DLSSG.OutputInterpolated",
        "DLSSG.OutputReal",
        "DLSSG.OutputDisableInterpolation",
    };

    for (auto name : trackedImages)
    {
        NVSDK_NGX_Resource_VK* resource = nullptr;

        if (InParameters->Get(name, (void**) &resource) == NVSDK_NGX_Result_Success && resource != nullptr &&
            resource->Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW)
        {
            NvngxVkLayouts::Track(resource->Resource.ImageViewInfo.Image);
        }
    }

    std::optional<ScopedFrameCountLimit> countLimit;

    if (!LimitFrameCount(entry, InParameters, frameIndex, countLimit))
        return NVSDK_NGX_Result_Success;

    ScopedHistoryReset historyReset(InParameters, moved);

    // After Track, NvngxVkLayouts follows the images from these barriers on
    const auto transitions =
        VkInputTransitions(InParameters, (VkImageLayout) handle->setInputLayout.load(), providerLayout);
    VkTransitionToProvider(InCmdList, transitions, providerLayout);

    // LOG_TRACE("Handle received from the game: {:X}", (uint64_t) InFeatureHandle);

    NvngxVkLayouts::inEvaluate = true;
    auto result = entry->provider->VULKAN_EvaluateFeature(InCmdList, handle->nativeHandle, InParameters, InCallback);
    NvngxVkLayouts::inEvaluate = false;

    VkTransitionBack(InCmdList, transitions, providerLayout);
    return result;
}

NVSDK_NGX_Result Nvngx_FG::VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    auto entry = ActiveEntry();

    if (entry == nullptr)
        return NVSDK_NGX_Result_Fail;

    // The runtime's own tables carry NVIDIA's callbacks, a table it filled may come through here
    if (entry->IsNative())
    {
        WrapCallbacks(InParameters, entry);
        return NVSDK_NGX_Result_Success;
    }

    auto result = entry->provider->VULKAN_PopulateParameters_Impl(InParameters);
    WrapCallbacks(InParameters, entry);

    // Providers report their own max, Streamline sizes its swapchain with this one
    InParameters->Set("DLSSG.MultiFrameCountMax", streamlineMaxFakeFramesCount(API::Vulkan));

    return result;
}
