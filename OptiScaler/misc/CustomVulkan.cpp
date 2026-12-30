#include "pch.h"
#include "CustomVulkan.h"

#include "IdentifyGpu.h"

#include <detours/detours.h>
#include <hooks/Hook_Utils.h>

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <set>
#include <span>

using namespace VulkanFeatures;

namespace CustomVulkan
{
namespace
{
constexpr auto RequirementsFile = L"vulkan_requirements.ini";
constexpr auto PluginRequirementsFile = L".vulkan_requirements.ini"; // After the plugin's name

// Features that are only in a combined struct, and the extension that is the same as enabling them. When both are
// there, the feature has to be on.
struct PromotedExtension
{
    const char* extension;
    const char* feature;
};

constexpr PromotedExtension promotedExtensions[] = {
    { VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME,
      "VkPhysicalDeviceVulkan12Features::samplerMirrorClampToEdge" },
    { VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME, "VkPhysicalDeviceVulkan12Features::drawIndirectCount" },
    { VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, "VkPhysicalDeviceVulkan12Features::descriptorIndexing" },
    { VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME, "VkPhysicalDeviceVulkan12Features::samplerFilterMinmax" },
    { VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME,
      "VkPhysicalDeviceVulkan12Features::shaderOutputViewportIndex" },
    { VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME, "VkPhysicalDeviceVulkan12Features::shaderOutputLayer" },
    { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, "VkPhysicalDeviceVulkan14Features::pushDescriptor" },
};

const VulkanFeature& KnownFeature(const char* name)
{
    static std::mutex mutex;
    static std::map<std::string, VulkanFeature> features;

    std::scoped_lock lock(mutex);

    if (const auto it = features.find(name); it != features.end())
        return it->second;

    return features.emplace(name, find_vulkan_feature(name).value()).first->second;
}

// Structs of a device's chain that can be copied, 0 for the others
size_t ChainStructSize(int32_t sType)
{
    static const auto featureStructs = []
    {
        std::map<int32_t, size_t> sizes;

        for_each_vulkan_feature(
            [&sizes](const VulkanFeature& feature)
            {
                sizes[feature.structure->type] = feature.structure->size();

                if (feature.combined != nullptr)
                    sizes[feature.combined->type] = feature.combined->size();
            });

        return sizes;
    }();

    if (const auto it = featureStructs.find(sType); it != featureStructs.end())
        return it->second;

    switch (sType)
    {
    case VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO:
        return sizeof(VkDeviceGroupDeviceCreateInfo);
    case VK_STRUCTURE_TYPE_DEVICE_PRIVATE_DATA_CREATE_INFO:
        return sizeof(VkDevicePrivateDataCreateInfo);
    case VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV:
        return sizeof(VkDeviceDiagnosticsConfigCreateInfoNV);
    case VK_STRUCTURE_TYPE_DEVICE_MEMORY_OVERALLOCATION_CREATE_INFO_AMD:
        return sizeof(VkDeviceMemoryOverallocationCreateInfoAMD);
    case VK_STRUCTURE_TYPE_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO_EXT:
        return sizeof(VkDeviceDeviceMemoryReportCreateInfoEXT);
    default:
        return 0;
    }
}

const VkBaseInStructure* FindStruct(const void* next, int32_t sType)
{
    for (auto* s = static_cast<const VkBaseInStructure*>(next); s != nullptr; s = s->pNext)
    {
        if ((int32_t) s->sType == sType)
            return s;
    }

    return nullptr;
}

bool ReadFeature(const void* structure, uint32_t index)
{
    VkBool32 value;
    std::memcpy(&value, static_cast<const std::byte*>(structure) + VulkanFeatureStruct::offset(index), sizeof(value));
    return value != VK_FALSE;
}

void EnableFeature(void* structure, uint32_t index)
{
    constexpr VkBool32 value = VK_TRUE;
    std::memcpy(static_cast<std::byte*>(structure) + VulkanFeatureStruct::offset(index), &value, sizeof(value));
}

// Memory for a struct of the chain, zeroed
class OwnStruct
{
  public:
    explicit OwnStruct(size_t size)
        : _data(new std::max_align_t[(size + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t)] {})
    {
    }

    explicit OwnStruct(const VulkanFeatureStruct& structure) : OwnStruct(structure.size())
    {
        Get()->sType = (VkStructureType) structure.type;
    }

    VkBaseOutStructure* Get() const { return reinterpret_cast<VkBaseOutStructure*>(_data.get()); }

  private:
    std::unique_ptr<std::max_align_t[]> _data;
};

bool Contains(const std::vector<std::string>& list, std::string_view name)
{
    return std::ranges::find(list, name) != list.end();
}

bool Contains(const std::vector<VkExtensionProperties>& list, std::string_view name)
{
    return std::ranges::any_of(list, [name](const VkExtensionProperties& ext) { return name == ext.extensionName; });
}

bool Contains(const std::vector<VulkanFeature>& list, const VulkanFeature& feature)
{
    return std::ranges::find(list, feature) != list.end();
}

void AddName(std::vector<std::string>& list, const std::string& name)
{
    if (!Contains(list, name))
        list.push_back(name);
}

bool IsBase(const std::string& set) { return _stricmp(set.c_str(), BaseSet) == 0; }

std::string Label(const Owner& owner)
{
    if (!owner.kind.has_value())
        return "Plugin " + owner.name;

    return "Custom " + owner.name + " (" + wstring_to_string(CustomProviders::Info(*owner.kind).folder) + ")";
}

bool RunsOn(const std::string& name, CustomProviders::Kind kind, API api)
{
    return api == API::Vulkan ? CustomProviders::RunsOnVulkan(name, kind) : CustomProviders::RunsOnD3D12(name, kind);
}

bool IsSelected(const std::string& name, CustomProviders::Kind kind, API api)
{
    const auto same = [&name](const std::string& other) { return _stricmp(name.c_str(), other.c_str()) == 0; };
    auto& state = State::Instance();

    switch (kind)
    {
    case CustomProviders::Kind::Ffx:
    case CustomProviders::Kind::FfxVk:
    case CustomProviders::Kind::Dlss:
        if (same(Config::Instance()->CustomUpscalerVk.value_or("")))
            return true;

        // DX11 and Vulkan games run D3D12 upscalers through interop
        return api == API::DX12 && (same(Config::Instance()->CustomUpscaler.value_or("")) ||
                                    same(Config::Instance()->CustomUpscalerDx11.value_or("")));
    case CustomProviders::Kind::FfxFg:
    case CustomProviders::Kind::FfxFgVk:
        return same(state.activeFsrFgProvider);
    case CustomProviders::Kind::Dlssg:
        return same(state.activeFgNvngxCustom);
    case CustomProviders::Kind::Dlssd:
        return same(Config::Instance()->CustomRRUpscaler.value_or(""));
    default:
        return false;
    }
}

bool IsPluginSelected(const std::string& plugin, API api)
{
    std::vector<CustomProviders::PluginProvider> registered;
    {
        std::scoped_lock lock(CustomProviders::pluginMutex);
        registered = CustomProviders::pluginProviders;
    }

    return std::ranges::any_of(registered,
                               [&](const auto& provider)
                               {
                                   return _stricmp(provider.plugin.c_str(), plugin.c_str()) == 0 &&
                                          IsSelected(provider.name, provider.kind, api);
                               });
}

// The ASI plugins that are or will be loaded, with their files
std::vector<std::pair<std::string, std::filesystem::path>> FindPluginFiles()
{
    if (!Config::Instance()->LoadAsiPlugins.value_or_default())
        return {};

    const std::filesystem::path folder(Config::Instance()->PluginPath.value_or(L"plugins"));
    std::vector<std::pair<std::string, std::filesystem::path>> plugins;
    std::error_code error;

    for (const auto& entry : std::filesystem::directory_iterator(folder, error))
    {
        if (_wcsicmp(entry.path().extension().c_str(), L".asi") != 0)
            continue;

        const auto name = PluginApi::AsiName(entry.path());
        const auto file = folder / (string_to_wstring(name) + PluginRequirementsFile);
        const auto sameName = [&name](const auto& other) { return _stricmp(other.first.c_str(), name.c_str()) == 0; };

        if (std::filesystem::exists(file, error) && !std::ranges::any_of(plugins, sameName))
            plugins.emplace_back(name, file);
    }

    return plugins;
}

// Empty when there's no file or the owner can't use it
std::vector<VulkanRequirements> ReadRequirements(const Owner& owner, const std::filesystem::path& path)
{
    constexpr std::uintmax_t maxSize = 65536;
    std::error_code error;

    if (!std::filesystem::exists(path, error))
        return {};

    const auto label = Label(owner);

    if (owner.kind.has_value() && !RunsOn(owner.name, *owner.kind, API::Vulkan) &&
        !RunsOn(owner.name, *owner.kind, API::DX12))
    {
        LOG_WARN("Ignoring the Vulkan requirements of {}, it has no Vulkan support", label);
        return {};
    }

    std::vector<VulkanRequirements> sets;
    std::ifstream in(path, std::ios::binary);

    if (const auto size = std::filesystem::file_size(path, error); error || size > maxSize || !in)
        sets.push_back({ .name = BaseSet, .error = "can't read " + wstring_to_string(path.wstring()) });
    else
        sets = parse_vulkan_requirements(std::string { std::istreambuf_iterator<char>(in), {} });

    LOG_INFO("{} has {} sets of Vulkan requirements", label, sets.size());

    for (const auto& set : sets)
    {
        if (!set.error.empty())
            LOG_WARN("{} [{}] can't be used: {}", label, set.name, set.error);
    }

    return sets;
}

std::mutex devicesMutex;
std::vector<std::pair<VkDevice, std::vector<SetState>>> devices; // The newest last

struct InteropDevice
{
    std::vector<SetState> sets;
    std::shared_ptr<const DeviceCreateInfo> createInfo; // Null when nothing was added
};

std::map<VkDevice, InteropDevice> interopDevices; // Those of vkd3d-proton

void LogSets(const std::vector<SetState>& sets)
{
    for (const auto& set : sets)
    {
        const auto label = Label(set.owner);

        if (set.missing.empty())
            LOG_INFO("{} [{}] is on", label, set.set);
        else if (IsBase(set.set))
            LOG_WARN("{} [{}] is off, missing: {}", label, set.set, set.missing);
        else
            LOG_INFO("{} [{}] is off, missing: {}", label, set.set, set.missing);
    }
}

// INTEROP -----------------------------
using PFN_InteropGetDeviceExtensions = HRESULT(STDMETHODCALLTYPE*)(ID3D12DXVKInteropDevice*, UINT*, const char**);
using PFN_InteropGetDeviceFeatures = HRESULT(STDMETHODCALLTYPE*)(ID3D12DXVKInteropDevice*,
                                                                 const VkPhysicalDeviceFeatures2**);

PFN_InteropGetDeviceExtensions o_InteropGetDeviceExtensions = nullptr;
PFN_InteropGetDeviceFeatures o_InteropGetDeviceFeatures = nullptr;

std::shared_ptr<const DeviceCreateInfo> FindInteropDevice(ID3D12DXVKInteropDevice* interop)
{
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;

    if (FAILED(interop->GetVulkanHandles(&instance, &physicalDevice, &device)))
        return nullptr;

    std::scoped_lock lock(devicesMutex);
    const auto it = interopDevices.find(device);
    return it != interopDevices.end() ? it->second.createInfo : nullptr;
}

// vkd3d-proton's names are literals, callers may keep the pointers
const char* PermanentName(const std::string& name)
{
    static std::mutex mutex;
    static std::set<std::string> names;

    std::scoped_lock lock(mutex);
    return names.insert(name).first->c_str();
}

VALIDATE_HOOK(hkInteropGetDeviceExtensions, PFN_InteropGetDeviceExtensions)
HRESULT STDMETHODCALLTYPE hkInteropGetDeviceExtensions(ID3D12DXVKInteropDevice* This, UINT* pExtensionCount,
                                                       const char** ppExtensions)
{
    const auto added = pExtensionCount != nullptr ? FindInteropDevice(This) : nullptr;

    if (added == nullptr || added->AddedExtensions().empty())
        return o_InteropGetDeviceExtensions(This, pExtensionCount, ppExtensions);

    UINT ownCount = 0;

    if (const auto result = o_InteropGetDeviceExtensions(This, &ownCount, nullptr); FAILED(result))
        return result;

    const auto& names = added->AddedExtensions();
    const UINT count = ownCount + (UINT) names.size();

    if (ppExtensions != nullptr)
    {
        // Same as vkd3d-proton, which doesn't fill in a part
        if (*pExtensionCount < count)
            return E_INVALIDARG;

        if (const auto result = o_InteropGetDeviceExtensions(This, &ownCount, ppExtensions); FAILED(result))
            return result;

        std::ranges::transform(names, ppExtensions + ownCount, PermanentName);
    }

    *pExtensionCount = count;
    return S_OK;
}

VALIDATE_HOOK(hkInteropGetDeviceFeatures, PFN_InteropGetDeviceFeatures)
HRESULT STDMETHODCALLTYPE hkInteropGetDeviceFeatures(ID3D12DXVKInteropDevice* This,
                                                     const VkPhysicalDeviceFeatures2** ppFeatures)
{
    // Stays valid as long as the device, like vkd3d-proton's own
    if (const auto added = ppFeatures != nullptr ? FindInteropDevice(This) : nullptr;
        added != nullptr && added->Features() != nullptr)
    {
        *ppFeatures = added->Features();
        return S_OK;
    }

    return o_InteropGetDeviceFeatures(This, ppFeatures);
}
} // namespace

std::vector<Provider> Providers(API api)
{
    static std::mutex mutex;
    static std::map<std::filesystem::path, std::vector<VulkanRequirements>> files;

    std::scoped_lock lock(mutex);
    static const auto pluginFiles = FindPluginFiles();
    std::vector<Provider> providers;

    const auto requirements = [](const Owner& owner, const std::filesystem::path& path) -> const auto&
    {
        auto it = files.find(path);

        if (it == files.end())
            it = files.emplace(path, ReadRequirements(owner, path)).first;

        return it->second;
    };

    for (uint32_t k = 0; k < (uint32_t) CustomProviders::Kind::Count; k++)
    {
        const auto kind = (CustomProviders::Kind) k;

        for (const auto& name : CustomProviders::List(kind))
        {
            // A plugin's goes before the folder's
            if (CustomProviders::FindPlugin(name, kind).has_value())
                continue;

            const auto path = CustomProviders::Folder(name) / CustomProviders::Info(kind).folder / RequirementsFile;
            const auto& sets = requirements({ name, kind }, path);

            if (!sets.empty() && RunsOn(name, kind, api))
                providers.push_back({ { name, kind }, IsSelected(name, kind, api), sets });
        }
    }

    for (const auto& [name, path] : pluginFiles)
    {
        const auto& sets = requirements({ name }, path);

        if (!sets.empty())
            providers.push_back({ { name }, IsPluginSelected(name, api), sets });
    }

    std::ranges::stable_partition(providers, &Provider::selected);
    return providers;
}

// INSTANCE -----------------------------
uint32_t ApiVersion(const std::vector<Provider>& providers)
{
    uint32_t version = VK_API_VERSION_1_0;

    for (const auto& provider : providers)
    {
        for (const auto& set : provider.sets)
        {
            if (set.error.empty())
                version = std::max(version, set.api_version);
        }
    }

    return version;
}

std::vector<std::string> InstanceExtensions(const std::vector<Provider>& providers,
                                            const VkInstanceCreateInfo& createInfo,
                                            const std::vector<VkExtensionProperties>& available)
{
    const std::vector<std::string> enabled(createInfo.ppEnabledExtensionNames,
                                           createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount);
    std::vector<std::string> needed;

    for (const auto& provider : providers)
    {
        for (const auto& set : provider.sets)
        {
            if (!set.error.empty())
                continue;

            for (const auto& name : set.instance_extensions)
            {
                if (Contains(enabled, name))
                    continue;

                if (Contains(available, name))
                    AddName(needed, name);
                else
                    LOG_WARN("There is no {}, which {} asks for", name, Label(provider.owner));
            }
        }
    }

    return needed;
}

// DEVICE -----------------------------
struct DeviceCreateInfo::Impl
{
    VkPhysicalDevice physicalDevice;
    Instance instance;
    PFN_vkGetPhysicalDeviceFeatures2 getFeatures2;

    VkDeviceCreateInfo info;
    uint32_t apiVersion = VK_API_VERSION_1_0;
    std::vector<VkExtensionProperties> available;
    std::vector<std::string> extensions; // The original's, and what is added
    std::vector<std::string> addedExtensions;
    std::vector<const char*> extensionNames;
    std::vector<VulkanFeature> added;
    std::vector<SetState> sets;
    bool changes = false;

    std::map<int32_t, OwnStruct> supported; // By sType
    std::vector<OwnStruct> chain;           // Copies of the original's structs and new ones, can be written to
    VkPhysicalDeviceFeatures coreFeatures {};
    VkPhysicalDeviceFeatures2 allFeatures { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };

    Impl(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo& original, const Instance& instance,
         PFN_vkGetPhysicalDeviceFeatures2 getFeatures2)
        : physicalDevice(physicalDevice), instance(instance), getFeatures2(getFeatures2), info(original)
    {
        extensions.assign(original.ppEnabledExtensionNames,
                          original.ppEnabledExtensionNames + original.enabledExtensionCount);

        // The driver's, not the spoofed ones
        ScopedSkipSpoofingThread skipSpoofingThread {};
        uint32_t count = 0;

        if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr) == VK_SUCCESS)
        {
            available.resize(count);

            if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, available.data()) != VK_SUCCESS)
                count = 0;

            available.resize(count);
        }

        VkPhysicalDeviceProperties properties {};
        vkGetPhysicalDeviceProperties(physicalDevice, &properties);
        apiVersion = std::min(instance.apiVersion, properties.apiVersion);

        CopyChain();
    }

    void CopyChain()
    {
        VkBaseOutStructure* last = nullptr;

        for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next != nullptr; next = next->pNext)
        {
            const auto size = ChainStructSize(next->sType);

            if (size == 0)
            {
                LOG_DEBUG("Can't copy the pNext chain from struct {} on", (int) next->sType);
                break;
            }

            auto* copy = chain.emplace_back(size).Get();
            std::memcpy(copy, next, size); // Its pNext is still the original's, for the rest of the chain

            if (last == nullptr)
                info.pNext = copy;
            else
                last->pNext = copy;

            last = copy;
        }
    }

    // CHECKING -----------------------------
    // The struct in the chain when it's one of ours
    VkBaseOutStructure* Writable(int32_t sType) const
    {
        const auto it = std::ranges::find_if(chain, [sType](const OwnStruct& s) { return s.Get()->sType == sType; });
        return it != chain.end() ? it->Get() : nullptr;
    }

    bool IsSupported(const VulkanFeature& feature)
    {
        if (getFeatures2 == nullptr)
            return false;

        const auto& structure = *feature.structure;
        auto it = supported.find(structure.type);

        if (it == supported.end())
        {
            it = supported.emplace(structure.type, OwnStruct(structure)).first;

            VkPhysicalDeviceFeatures2 query { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, it->second.Get() };
            const bool isCore = structure.type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

            getFeatures2(physicalDevice,
                         isCore ? reinterpret_cast<VkPhysicalDeviceFeatures2*>(it->second.Get()) : &query);
        }

        return ReadFeature(it->second.Get(), feature.index);
    }

    // As the device will be created with, by the original or by us
    bool IsEnabled(const VulkanFeature& feature) const
    {
        if (Contains(added, feature))
            return true;

        if (const auto* combined =
                feature.combined != nullptr ? FindStruct(info.pNext, feature.combined->type) : nullptr)
        {
            return ReadFeature(combined, feature.combined_index);
        }

        if (const auto* structure = FindStruct(info.pNext, feature.structure->type))
            return ReadFeature(structure, feature.index);

        if (feature.structure->type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 && info.pEnabledFeatures != nullptr)
        {
            VkPhysicalDeviceFeatures2 features { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
            features.features = *info.pEnabledFeatures;
            return ReadFeature(&features, feature.index);
        }

        return false;
    }

    // false when the feature is in a struct of the original that couldn't be copied
    bool CanEnable(const VulkanFeature& feature) const
    {
        for (const auto* structure : { feature.combined, feature.structure })
        {
            if (structure != nullptr && FindStruct(info.pNext, structure->type) != nullptr)
                return Writable(structure->type) != nullptr;
        }

        return true;
    }

    // What rules out what: the validation rules of VkDeviceCreateInfo. The other side may be the original's
    std::string Conflict(const std::vector<std::string>& newExtensions,
                         const std::vector<VulkanFeature>& newFeatures) const
    {
        const auto extension = [&](const char* name)
        { return Contains(extensions, name) || Contains(newExtensions, name); };
        const auto feature = [&](const char* name)
        { return Contains(newFeatures, KnownFeature(name)) || IsEnabled(KnownFeature(name)); };

        if (extension(VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) &&
            (extension(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) ||
             feature("VkPhysicalDeviceBufferDeviceAddressFeatures::bufferDeviceAddress")))
        {
            return "a device without VK_EXT_buffer_device_address";
        }

        if (extension(VK_AMD_SHADER_FRAGMENT_MASK_EXTENSION_NAME) &&
            feature("VkPhysicalDeviceDescriptorBufferFeaturesEXT::descriptorBuffer"))
        {
            return "a device without VK_AMD_shader_fragment_mask";
        }

        return {};
    }

    // ADDING -----------------------------
    // Enables the set, or returns what is missing
    std::string AddSet(const VulkanRequirements& set, bool& setChanges)
    {
        std::string missing = set.error;

        const auto require = [&missing](bool ok, const std::string& what)
        {
            if (!ok)
                missing += (missing.empty() ? "" : ", ") + what;
        };

        require(set.api_version <= apiVersion, std::format("Vulkan {}.{}", VK_API_VERSION_MAJOR(set.api_version),
                                                           VK_API_VERSION_MINOR(set.api_version)));

        for (const auto& name : set.instance_extensions)
            require(Contains(instance.extensions, name), name);

        std::vector<std::string> newExtensions;

        // Also when an earlier set added it
        bool needsChanges = false;

        const auto addExtension = [&](const std::string& name)
        {
            needsChanges |= Contains(addedExtensions, name);

            if (Contains(extensions, name))
                return;

            require(Contains(available, name), name);
            AddName(newExtensions, name);
        };

        for (const auto& name : set.device_extensions)
            addExtension(name);

        std::vector<VulkanFeature> newFeatures;

        const auto addFeature = [&](const VulkanFeature& feature)
        {
            needsChanges |= Contains(added, feature);

            if (IsEnabled(feature))
                return;

            require(IsSupported(feature), feature.name());
            require(CanEnable(feature), feature.name() + " in a chain that can't be copied");
            newFeatures.push_back(feature);
        };

        for (const auto& feature : set.features)
        {
            const bool onlyCombined = feature.structure->type != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 &&
                                      feature.combined == nullptr &&
                                      std::string_view(feature.structure->name).starts_with("VkPhysicalDeviceVulkan1");

            if (!onlyCombined || FindStruct(info.pNext, feature.structure->type) != nullptr)
            {
                addFeature(feature);
                continue;
            }

            // The original may have structs this one can't be combined with
            const auto promoted = std::ranges::find_if(promotedExtensions, [&feature](const PromotedExtension& p)
                                                       { return KnownFeature(p.feature) == feature; });

            if (promoted != std::end(promotedExtensions))
                addExtension(promoted->extension);
            else
                require(false, feature.name());
        }

        // Extensions a struct of the original has a feature for
        for (const auto& [extension, name] : promotedExtensions)
        {
            const auto& feature = KnownFeature(name);

            if (Contains(newExtensions, extension) && FindStruct(info.pNext, feature.structure->type) != nullptr &&
                IsSupported(feature))
            {
                addFeature(feature);
            }
        }

        if (const auto what = Conflict(newExtensions, newFeatures); !what.empty())
            require(false, what);

        if (!missing.empty())
            return missing;

        for (const auto& name : newExtensions)
        {
            extensions.push_back(name);
            addedExtensions.push_back(name);
        }

        for (const auto& feature : newFeatures)
        {
            if (!Contains(added, feature))
                added.push_back(feature);
        }

        setChanges = needsChanges || !newExtensions.empty() || !newFeatures.empty();
        changes |= setChanges;
        return {};
    }

    void AddProvider(const Provider& provider)
    {
        std::string baseMissing;

        const auto add = [&](const VulkanRequirements& set)
        {
            SetState state { provider.owner, set.name };
            state.missing = baseMissing.empty() ? AddSet(set, state.changes) : "[" + std::string(BaseSet) + "]";

            if (IsBase(set.name))
                baseMissing = state.missing;

            sets.push_back(std::move(state));
        };

        for (const bool base : { true, false })
        {
            for (const auto& set : provider.sets)
            {
                if (IsBase(set.name) == base)
                    add(set);
            }
        }
    }

    // NGX's list of required extensions has it, so games with DLSS enable it without having a use for it. Without its
    // feature it does nothing, and it can't be combined with the one of Vulkan 1.2.
    void DropIdleAddressExtension()
    {
        if (!Contains(extensions, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) ||
            IsEnabled(KnownFeature("VkPhysicalDeviceBufferDeviceAddressFeaturesEXT::bufferDeviceAddress")) ||
            !IsSupported(KnownFeature("VkPhysicalDeviceBufferDeviceAddressFeatures::bufferDeviceAddress")))
        {
            return;
        }

        LOG_DEBUG("Removing unused {}", VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
        std::erase(extensions, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    }

    // FINISHING -----------------------------
    // In the original's struct, or in its VkPhysicalDeviceVulkan1xFeatures, which must not be combined with ours, or in
    // our own
    void Enable(const VulkanFeature& feature)
    {
        if (feature.combined != nullptr)
        {
            if (auto* combined = Writable(feature.combined->type))
                return EnableFeature(combined, feature.combined_index);
        }

        auto* target = Writable(feature.structure->type);

        if (target == nullptr && feature.structure->type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
        {
            VkPhysicalDeviceFeatures2 features { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };

            if (info.pEnabledFeatures != nullptr)
                features.features = *info.pEnabledFeatures;

            EnableFeature(&features, feature.index);
            coreFeatures = features.features;
            info.pEnabledFeatures = &coreFeatures;
            return;
        }

        if (target == nullptr)
        {
            target = chain.emplace_back(*feature.structure).Get();
            target->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(info.pNext));
            info.pNext = target;
        }

        EnableFeature(target, feature.index);
    }

    void Finish()
    {
        for (const auto& feature : added)
            Enable(feature);

        for (const auto& name : extensions)
            extensionNames.push_back(name.c_str());

        info.enabledExtensionCount = (uint32_t) extensionNames.size();
        info.ppEnabledExtensionNames = extensionNames.data();

        allFeatures.pNext = const_cast<void*>(info.pNext);

        if (info.pEnabledFeatures != nullptr)
            allFeatures.features = *info.pEnabledFeatures;
    }
};

DeviceCreateInfo::DeviceCreateInfo(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo& original,
                                   const Instance& instance, PFN_vkGetPhysicalDeviceFeatures2 getFeatures2,
                                   const std::vector<Provider>& providers)
    : _impl(std::make_unique<Impl>(physicalDevice, original, instance, getFeatures2))
{
    const auto needsAddress = [](const VulkanRequirements& set)
    {
        return Contains(set.features,
                        KnownFeature("VkPhysicalDeviceBufferDeviceAddressFeatures::bufferDeviceAddress")) ||
               Contains(set.device_extensions, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    };

    if (std::ranges::any_of(providers,
                            [&](const Provider& provider) { return std::ranges::any_of(provider.sets, needsAddress); }))
    {
        _impl->DropIdleAddressExtension();
    }

    for (const auto& provider : providers)
        _impl->AddProvider(provider);

    _impl->Finish();
}

DeviceCreateInfo::~DeviceCreateInfo() = default;

const VkDeviceCreateInfo& DeviceCreateInfo::Info() const { return _impl->info; }
const std::vector<SetState>& DeviceCreateInfo::Sets() const { return _impl->sets; }
bool DeviceCreateInfo::Changes() const { return _impl->changes; }
const std::vector<std::string>& DeviceCreateInfo::AddedExtensions() const { return _impl->addedExtensions; }

const VkPhysicalDeviceFeatures2* DeviceCreateInfo::Features() const
{
    return _impl->added.empty() ? nullptr : &_impl->allFeatures;
}

std::vector<SetState> DeviceCreateInfo::RefusedSets() const
{
    auto sets = _impl->sets;

    for (auto& set : sets)
    {
        if (set.missing.empty() && set.changes)
            set.missing = "the driver refused the device with it";
    }

    for (auto& set : sets)
    {
        const auto isMissingBase = [&set](const SetState& other)
        { return other.owner == set.owner && IsBase(other.set) && !other.missing.empty(); };

        if (set.missing.empty() && std::ranges::any_of(sets, isMissingBase))
            set.missing = "[" + std::string(BaseSet) + "]";
    }

    return sets;
}

void DeviceCreated(VkDevice device, std::vector<SetState> sets)
{
    LogSets(sets);

    std::scoped_lock lock(devicesMutex);
    std::erase_if(devices, [device](const auto& entry) { return entry.first == device; });
    devices.emplace_back(device, std::move(sets));
}

void DeviceDestroyed(VkDevice device)
{
    std::scoped_lock lock(devicesMutex);
    interopDevices.erase(device);
    std::erase_if(devices, [device](const auto& entry) { return entry.first == device; });
}

void InteropDeviceCreated(VkDevice device, std::vector<SetState> sets,
                          std::shared_ptr<const DeviceCreateInfo> createInfo)
{
    LogSets(sets);

    if (createInfo != nullptr)
    {
        for (const auto& name : createInfo->AddedExtensions())
            LOG_INFO("Added {} to vkd3d-proton's device", name);
    }

    std::scoped_lock lock(devicesMutex);
    interopDevices.insert_or_assign(device, InteropDevice { std::move(sets), std::move(createInfo) });
}

void HookInterop(ID3D12DXVKInteropDevice* device)
{
    static std::mutex mutex;
    std::scoped_lock lock(mutex);

    if (device == nullptr || o_InteropGetDeviceExtensions != nullptr)
        return;

    PVOID* vtable = *(PVOID**) device;
    o_InteropGetDeviceExtensions = (PFN_InteropGetDeviceExtensions) vtable[5];
    o_InteropGetDeviceFeatures = (PFN_InteropGetDeviceFeatures) vtable[6];

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_InteropGetDeviceExtensions, hkInteropGetDeviceExtensions);
    DetourAttach(&(PVOID&) o_InteropGetDeviceFeatures, hkInteropGetDeviceFeatures);

    if (const auto result = DetourTransactionCommit(); result != NO_ERROR)
    {
        LOG_ERROR("Failed to detour vkd3d-proton's interop device: {:X}", result);
        o_InteropGetDeviceExtensions = nullptr;
        o_InteropGetDeviceFeatures = nullptr;
    }
}

std::string Missing(const std::string& name, CustomProviders::Kind kind)
{
    Owner owner { name, kind };

    if (const auto registered = CustomProviders::FindPlugin(name, kind))
    {
        if (registered->plugin.empty())
            return {};

        owner = { registered->plugin };
    }

    std::scoped_lock lock(devicesMutex);

    if (devices.empty())
        return {};

    for (const auto& set : devices.back().second)
    {
        if (set.owner == owner && IsBase(set.set))
            return set.missing;
    }

    return {};
}

bool IsSetEnabled(VkDevice device, const Owner& owner, const std::string& set)
{
    const auto isOn = [&](const SetState& state)
    { return state.owner == owner && state.missing.empty() && _stricmp(state.set.c_str(), set.c_str()) == 0; };

    std::scoped_lock lock(devicesMutex);

    if (const auto it = interopDevices.find(device); it != interopDevices.end())
        return std::ranges::any_of(it->second.sets, isOn);

    const auto it = std::ranges::find(devices, device, &decltype(devices)::value_type::first);
    return it != devices.end() && std::ranges::any_of(it->second, isOn);
}
} // namespace CustomVulkan
