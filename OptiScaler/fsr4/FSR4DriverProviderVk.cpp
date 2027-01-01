#include "pch.h"
#include "FSR4DriverProviderVk.h"

#include "FSR4PipelineLayouts.h"

#include <misc/IdentifyGpu.h>
#include <proxies/D3D12_Proxy.h>
#include <proxies/FfxApi_Proxy.h>

#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#define SPV_ENABLE_UTILITY_CODE
#include "../../external/FidelityFX-SDK/sdk/tools/ffx_shader_compiler/libs/SPIRV-Reflect/include/spirv/unified1/spirv.h"
#undef SPV_ENABLE_UTILITY_CODE

// What the providers receive in IsSupported, same as ffxCreateBackendVKDesc without the header
struct ProviderBackendVk
{
    VkDevice device;
    VkPhysicalDevice physicalDevice;
    PFN_vkGetDeviceProcAddr gdpa;
};

// Shader modules created by the driver provider, and by the FG of FFX SDK dlls (same shaders), get rewritten before
// reaching the driver. AMD's FSR 4 shaders use images that only AMD's own driver accepts:
// - images declared with a 16 bit float sampled type, rewritten to 32 bit float images
// - an R64_UINT image read as a sampled image (FG), read as a 32 bit one on RADV, see NormalizeInt64Textures
namespace
{
struct DriverDeviceFunctions
{
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
    PFN_vkCreateShaderModule createShaderModule;
    bool readInt64TexturesAs32Bit;
};

std::mutex driverDevicesMutex;
std::unordered_map<VkDevice, DriverDeviceFunctions> driverDevices;
PfnFfxCreateContext driverCreateContext = nullptr;
PfnFfxCreateContext driverCreateFgContext = nullptr;

DriverDeviceFunctions GetDriverDeviceFunctions(VkDevice device)
{
    std::lock_guard lock(driverDevicesMutex);
    const auto entry = driverDevices.find(device);
    return entry != driverDevices.end() ? entry->second : DriverDeviceFunctions {};
}

template <typename Word> std::vector<std::span<Word>> ParseSpirvInstructions(std::span<Word> code)
{
    if (code.size() < 5 || code[0] != SpvMagicNumber)
        return {};

    std::vector<std::span<Word>> instructions;
    for (size_t offset = 5; offset < code.size();)
    {
        const size_t count = code[offset] >> 16;
        if (count == 0 || count > code.size() - offset)
            return {};
        instructions.push_back(code.subspan(offset, count));
        offset += count;
    }
    return instructions;
}

void Emit(std::vector<uint32_t>& output, SpvOp opcode, std::initializer_list<uint32_t> operands)
{
    output.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | opcode);
    output.insert(output.end(), operands.begin(), operands.end());
}

// An image type that got a new sampled type can be the same as another declaration now, which SPIR-V doesn't allow.
// Later duplicates, and the sampled image and pointer types made from them, become aliases of the first: their uses
// get pointed at it and the caller drops the aliased declarations
std::unordered_map<uint32_t, uint32_t> MergeDuplicateImageTypes(const std::vector<std::span<uint32_t>>& instructions)
{
    std::unordered_map<uint32_t, uint32_t> aliases;
    std::vector<std::span<uint32_t>> canonicalTypes;
    auto resolveType = [&](uint32_t& type)
    {
        if (const auto alias = aliases.find(type); alias != aliases.end())
            type = alias->second;
    };
    for (auto instruction : instructions)
    {
        const auto opcode = static_cast<SpvOp>(instruction[0] & 0xffff);
        if (opcode == SpvOpTypeSampledImage && instruction.size() == 3)
            resolveType(instruction[2]);
        else if (opcode == SpvOpTypePointer && instruction.size() == 4)
            resolveType(instruction[3]);
        else if (opcode != SpvOpTypeImage || instruction.size() < 9)
            continue;

        const auto existing =
            std::find_if(canonicalTypes.begin(), canonicalTypes.end(),
                         [&](auto candidate)
                         {
                             return candidate[0] == instruction[0] &&
                                    std::equal(candidate.begin() + 2, candidate.end(), instruction.begin() + 2);
                         });
        if (existing != canonicalTypes.end())
            aliases[instruction[1]] = (*existing)[1];
        else
            canonicalTypes.push_back(instruction);
    }
    for (auto instruction : instructions)
    {
        const auto opcode = static_cast<SpvOp>(instruction[0] & 0xffff);
        bool hasResult = false, hasType = false;
        SpvHasResultAndType(opcode, &hasResult, &hasType);
        if (hasResult && hasType && instruction.size() >= 3)
            resolveType(instruction[1]);
        if ((opcode == SpvOpName || opcode == SpvOpDecorate) && instruction.size() >= 3)
            resolveType(instruction[1]);
        if ((opcode == SpvOpTypeArray || opcode == SpvOpTypeRuntimeArray) && instruction.size() >= 3)
            resolveType(instruction[2]);
        if (opcode == SpvOpTypeFunction)
            for (size_t i = 2; i < instruction.size(); ++i)
                resolveType(instruction[i]);
    }
    return aliases;
}

bool IsAliasedType(std::span<const uint32_t> instruction, const std::unordered_map<uint32_t, uint32_t>& aliases)
{
    const auto opcode = static_cast<SpvOp>(instruction[0] & 0xffff);
    return (opcode == SpvOpTypeImage || opcode == SpvOpTypeSampledImage || opcode == SpvOpTypePointer) &&
           instruction.size() >= 2 && aliases.contains(instruction[1]);
}

static std::vector<uint32_t> NormalizeHalfImageIO(std::span<const uint32_t> code)
{
    const auto originalInstructions = ParseSpirvInstructions(code);
    if (originalInstructions.empty())
        return {};

    std::unordered_set<uint32_t> halfTypes;
    uint32_t floatType = 0;
    for (auto instruction : originalInstructions)
    {
        if ((instruction[0] & 0xffff) != SpvOpTypeFloat || instruction.size() != 3)
            continue;
        if (instruction[2] == 16)
            halfTypes.insert(instruction[1]);
        else if (instruction[2] == 32)
            floatType = instruction[1];
    }

    const bool hasHalfImages = std::any_of(originalInstructions.begin(), originalInstructions.end(),
                                           [&](auto instruction)
                                           {
                                               return (instruction[0] & 0xffff) == SpvOpTypeImage &&
                                                      instruction.size() >= 9 && halfTypes.contains(instruction[2]);
                                           });
    if (!hasHalfImages || floatType == 0)
        return {};

    std::vector<uint32_t> normalized(code.begin(), code.end());
    const auto instructions = ParseSpirvInstructions(std::span<uint32_t>(normalized));
    auto nextId = code[3];
    std::vector<uint32_t> declarations;

    std::unordered_map<uint32_t, uint32_t> promotedTypes;
    for (auto type : halfTypes)
        promotedTypes[type] = floatType;

    std::unordered_map<uint32_t, uint32_t> floatVectorTypes;
    for (auto instruction : instructions)
    {
        if ((instruction[0] & 0xffff) == SpvOpTypeVector && instruction.size() == 4 && instruction[2] == floatType)
            floatVectorTypes.try_emplace(instruction[3], instruction[1]);
    }
    for (auto instruction : instructions)
    {
        if ((instruction[0] & 0xffff) != SpvOpTypeVector || instruction.size() != 4 ||
            !halfTypes.contains(instruction[2]))
            continue;

        const auto existing = floatVectorTypes.find(instruction[3]);
        const auto promoted = existing != floatVectorTypes.end() ? existing->second : nextId++;
        promotedTypes[instruction[1]] = promoted;
        if (existing == floatVectorTypes.end())
            Emit(declarations, SpvOpTypeVector, { promoted, floatType, instruction[3] });
    }

    std::unordered_map<uint32_t, uint32_t> halfValueTypes;
    for (auto instruction : instructions)
    {
        bool hasResult = false, hasType = false;
        SpvHasResultAndType(static_cast<SpvOp>(instruction[0] & 0xffff), &hasResult, &hasType);
        if (hasResult && hasType && instruction.size() >= 3 && promotedTypes.contains(instruction[1]))
            halfValueTypes[instruction[2]] = instruction[1];
    }

    for (auto instruction : instructions)
    {
        if ((instruction[0] & 0xffff) == SpvOpTypeImage && instruction.size() >= 9 &&
            halfTypes.contains(instruction[2]))
            instruction[2] = floatType;
    }
    const auto aliases = MergeDuplicateImageTypes(instructions);

    std::vector<uint32_t> result(code.begin(), code.begin() + 5);
    result.reserve(code.size() + declarations.size());
    bool declarationsAdded = false;
    for (auto instruction : instructions)
    {
        const auto opcode = static_cast<SpvOp>(instruction[0] & 0xffff);
        if (IsAliasedType(instruction, aliases))
            continue;
        if (opcode == SpvOpFunction && !declarationsAdded)
        {
            result.insert(result.end(), declarations.begin(), declarations.end());
            declarationsAdded = true;
        }
        const auto offset = result.size();
        if (opcode >= SpvOpImageSampleImplicitLod && opcode <= SpvOpImageRead && instruction.size() >= 4)
        {
            const auto promoted = promotedTypes.find(instruction[1]);
            if (promoted != promotedTypes.end())
            {
                const auto temporary = nextId++;
                result.insert(result.end(), instruction.begin(), instruction.end());
                result[offset + 1] = promoted->second;
                result[offset + 2] = temporary;
                Emit(result, SpvOpFConvert, { instruction[1], instruction[2], temporary });
                continue;
            }
        }
        if (opcode == SpvOpImageWrite && instruction.size() >= 4)
        {
            const auto type = halfValueTypes.find(instruction[3]);
            if (type != halfValueTypes.end())
            {
                const auto temporary = nextId++;
                Emit(result, SpvOpFConvert, { promotedTypes.at(type->second), temporary, instruction[3] });
                const auto writeOffset = result.size();
                result.insert(result.end(), instruction.begin(), instruction.end());
                result[writeOffset + 3] = temporary;
                continue;
            }
        }
        result.insert(result.end(), instruction.begin(), instruction.end());
    }
    result[3] = nextId;
    return result;
}

// RADV can't sample 64 bit images (no SAMPLED_IMAGE support for R64 formats, no such texture type in its compiler),
// but the forward motion vector pass of FSR 4 FG reads its packed splats through a sampled R64_UINT image. Declared
// with a 32 bit sampled type, a fetch from that view returns the low and high halves in x and y, they get put back
// together into the 64 bit value. Only fetches can read integer images, x is the only channel of R64 formats
static std::vector<uint32_t> NormalizeInt64Textures(std::span<const uint32_t> code)
{
    const auto originalInstructions = ParseSpirvInstructions(code);
    if (originalInstructions.empty())
        return {};

    struct IntType
    {
        uint32_t width;
        uint32_t signedness;
        size_t index;
    };
    std::unordered_map<uint32_t, IntType> intTypes;
    size_t firstWideImage = SIZE_MAX;
    for (size_t i = 0; i < originalInstructions.size(); ++i)
    {
        const auto instruction = originalInstructions[i];
        const auto opcode = instruction[0] & 0xffff;
        if (opcode == SpvOpTypeInt && instruction.size() == 4)
            intTypes[instruction[1]] = { instruction[2], instruction[3], i };
        else if (opcode == SpvOpTypeImage && instruction.size() >= 9 && instruction[7] == 1 &&
                 firstWideImage == SIZE_MAX)
        {
            const auto sampled = intTypes.find(instruction[2]);
            if (sampled != intTypes.end() && sampled->second.width == 64)
                firstWideImage = i;
        }
    }
    if (firstWideImage == SIZE_MAX)
        return {};

    std::vector<uint32_t> normalized(code.begin(), code.end());
    const auto instructions = ParseSpirvInstructions(std::span<uint32_t>(normalized));
    auto nextId = code[3];
    std::vector<uint32_t> declarations;

    // 32 bit scalar, vec2 and vec4 of the same signedness, per 64 bit scalar type
    struct NarrowTypes
    {
        uint32_t scalar;
        uint32_t vec2;
        uint32_t vec4;
    };
    std::unordered_map<uint32_t, NarrowTypes> narrowTypes;
    std::unordered_set<uint32_t> wideImageTypes;
    for (size_t i = firstWideImage; i < instructions.size(); ++i)
    {
        auto instruction = instructions[i];
        if ((instruction[0] & 0xffff) != SpvOpTypeImage || instruction.size() < 9 || instruction[7] != 1)
            continue;
        const auto sampled = intTypes.find(instruction[2]);
        if (sampled == intTypes.end() || sampled->second.width != 64)
            continue;

        if (!narrowTypes.contains(instruction[2]))
        {
            NarrowTypes narrow {};
            for (const auto& [id, type] : intTypes)
            {
                if (type.width != 32 || type.signedness != sampled->second.signedness)
                    continue;
                // The image type gets the scalar as an operand, a declaration after it would be a forward reference
                if (type.index > i)
                    return {};
                narrow.scalar = id;
            }
            if (narrow.scalar == 0)
            {
                narrow.scalar = nextId++;
                Emit(declarations, SpvOpTypeInt, { narrow.scalar, 32, sampled->second.signedness });
            }
            for (auto candidate : instructions)
            {
                if ((candidate[0] & 0xffff) != SpvOpTypeVector || candidate.size() != 4 ||
                    candidate[2] != narrow.scalar)
                    continue;
                if (candidate[3] == 2)
                    narrow.vec2 = candidate[1];
                else if (candidate[3] == 4)
                    narrow.vec4 = candidate[1];
            }
            for (auto [vector, count] : { std::pair { &narrow.vec2, 2u }, std::pair { &narrow.vec4, 4u } })
            {
                if (*vector != 0)
                    continue;
                *vector = nextId++;
                Emit(declarations, SpvOpTypeVector, { *vector, narrow.scalar, count });
            }
            narrowTypes[instruction[2]] = narrow;
        }

        instruction[2] = narrowTypes[instruction[2]].scalar;
        wideImageTypes.insert(instruction[1]);
    }

    // Type ids of the narrowed images as they are after merging, and the values of those types
    const auto aliases = MergeDuplicateImageTypes(instructions);
    for (auto [alias, canonical] : aliases)
    {
        if (wideImageTypes.contains(alias))
            wideImageTypes.insert(canonical);
    }

    std::unordered_map<uint32_t, std::span<uint32_t>> vectorTypes;
    std::unordered_set<uint32_t> wideImageValues;
    for (auto instruction : instructions)
    {
        const auto opcode = static_cast<SpvOp>(instruction[0] & 0xffff);
        if (opcode == SpvOpTypeVector && instruction.size() == 4)
            vectorTypes[instruction[1]] = instruction;

        bool hasResult = false, hasType = false;
        SpvHasResultAndType(opcode, &hasResult, &hasType);
        if (hasResult && hasType && instruction.size() >= 3 && wideImageTypes.contains(instruction[1]))
            wideImageValues.insert(instruction[2]);
    }

    std::vector<uint32_t> result(code.begin(), code.begin() + 5);
    result.reserve(code.size() + declarations.size());
    for (size_t i = 0; i < instructions.size(); ++i)
    {
        auto instruction = instructions[i];
        const auto opcode = static_cast<SpvOp>(instruction[0] & 0xffff);
        if (i == firstWideImage)
            result.insert(result.end(), declarations.begin(), declarations.end());
        if (IsAliasedType(instruction, aliases))
            continue;

        if (opcode >= SpvOpImageSampleImplicitLod && opcode <= SpvOpImageRead && instruction.size() >= 4 &&
            wideImageValues.contains(instruction[3]))
        {
            const auto resultType = vectorTypes.find(instruction[1]);
            const auto narrow =
                resultType != vectorTypes.end() ? narrowTypes.find(resultType->second[2]) : narrowTypes.end();
            if (narrow != narrowTypes.end())
            {
                const auto fetched = nextId++;
                const auto halves = nextId++;
                const auto value = nextId++;
                const auto offset = result.size();
                result.insert(result.end(), instruction.begin(), instruction.end());
                result[offset + 1] = narrow->second.vec4;
                result[offset + 2] = fetched;
                Emit(result, SpvOpVectorShuffle, { narrow->second.vec2, halves, fetched, fetched, 0, 1 });
                Emit(result, SpvOpBitcast, { narrow->first, value, halves });

                std::vector<uint32_t> construct { instruction[1], instruction[2] };
                construct.insert(construct.end(), resultType->second[3], value);
                result.push_back((static_cast<uint32_t>(construct.size() + 1) << 16) | SpvOpCompositeConstruct);
                result.insert(result.end(), construct.begin(), construct.end());
                continue;
            }
        }
        result.insert(result.end(), instruction.begin(), instruction.end());
    }
    result[3] = nextId;
    return result;
}

// The rewrites the device needs, an empty result when the shader needs none
std::vector<uint32_t> RewriteDriverShader(std::span<const uint32_t> original, bool readInt64TexturesAs32Bit)
{
    auto code = NormalizeHalfImageIO(original);
    if (!readInt64TexturesAs32Bit)
        return code;

    auto int64 = NormalizeInt64Textures(code.empty() ? original : std::span<const uint32_t>(code));
    return int64.empty() ? code : int64;
}

// Reading an R64 view through a 32 bit image isn't valid Vulkan, it relies on RADV describing R64 views as 32_32 to
// the hardware. Only done where R64 can't be sampled at all, which is RADV
bool NeedsInt64TextureRewrite(VkPhysicalDevice physicalDevice)
{
    if (physicalDevice == VK_NULL_HANDLE)
        return false;

    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};

    VkPhysicalDeviceDriverProperties driverProperties { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceProperties2 properties { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driverProperties };
    vkGetPhysicalDeviceProperties2(physicalDevice, &properties);

    VkFormatProperties formatProperties {};
    vkGetPhysicalDeviceFormatProperties(physicalDevice, VK_FORMAT_R64_UINT, &formatProperties);

    const bool radv = driverProperties.driverID == VK_DRIVER_ID_MESA_RADV;
    const bool sampled = (formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    LOG_INFO("Driver {}, R64_UINT sampled: {}, FSR 4 FG 64 bit textures {}", (UINT) driverProperties.driverID, sampled,
             radv && !sampled ? "read as 32 bit" : "left alone");

    return radv && !sampled;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDriverShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info,
                                                        const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
    const auto functions = GetDriverDeviceFunctions(device);
    if (functions.createShaderModule == nullptr)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (info == nullptr || info->pCode == nullptr || info->codeSize % sizeof(uint32_t) != 0)
        return functions.createShaderModule(device, info, allocator, module);

    const std::span<const uint32_t> original { info->pCode, info->codeSize / sizeof(uint32_t) };
    const auto code = RewriteDriverShader(original, functions.readInt64TexturesAs32Bit);
    if (code.empty())
        return functions.createShaderModule(device, info, allocator, module);

    auto compatibleInfo = *info;
    compatibleInfo.pCode = code.data();
    compatibleInfo.codeSize = code.size() * sizeof(uint32_t);
    LOG_DEBUG("rewrote driver shader ({} -> {} bytes)", info->codeSize, compatibleInfo.codeSize);
    return functions.createShaderModule(device, &compatibleInfo, allocator, module);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDriverDeviceProcAddr(VkDevice device, const char* name)
{
    const auto functions = GetDriverDeviceFunctions(device);
    if (name != nullptr && strcmp(name, "vkCreateShaderModule") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateDriverShaderModule);
    return functions.getDeviceProcAddr != nullptr ? functions.getDeviceProcAddr(device, name) : nullptr;
}

ffxReturnCode_t CreateWithDriverShaders(PfnFfxCreateContext original, ffxContext* context,
                                        ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* allocator)
{
    for (auto header = desc; header != nullptr; header = header->pNext)
    {
        if (header->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_V2 &&
            header->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK)
            continue;

        auto backend = reinterpret_cast<ffxCreateBackendVKDesc*>(header);
        const auto gdpa = backend->vkDeviceProcAddr;
        // Already rewriting, the stored functions would point back at the rewrite
        if (gdpa == nullptr || gdpa == &GetDriverDeviceProcAddr)
            break;
        const auto createShader =
            reinterpret_cast<PFN_vkCreateShaderModule>(gdpa(backend->vkDevice, "vkCreateShaderModule"));
        if (createShader == nullptr)
            break;
        std::optional<bool> readInt64TexturesAs32Bit;
        {
            std::lock_guard lock(driverDevicesMutex);
            if (const auto existing = driverDevices.find(backend->vkDevice); existing != driverDevices.end())
                readInt64TexturesAs32Bit = existing->second.readInt64TexturesAs32Bit;
        }
        if (!readInt64TexturesAs32Bit.has_value())
            readInt64TexturesAs32Bit = NeedsInt64TextureRewrite(backend->vkPhysicalDevice);
        {
            std::lock_guard lock(driverDevicesMutex);
            driverDevices[backend->vkDevice] = { gdpa, createShader, *readInt64TexturesAs32Bit };
        }
        backend->vkDeviceProcAddr = &GetDriverDeviceProcAddr;
        const auto result = original(context, desc, allocator);
        backend->vkDeviceProcAddr = gdpa;
        return result;
    }
    return original(context, desc, allocator);
}

ffxReturnCode_t CreateDriverContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                                    const ffxAllocationCallbacks* allocator)
{
    return CreateWithDriverShaders(driverCreateContext, context, desc, allocator);
}

ffxReturnCode_t CreateDriverFgContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                                      const ffxAllocationCallbacks* allocator)
{
    return CreateWithDriverShaders(driverCreateFgContext, context, desc, allocator);
}

PfnFfxCreateContext sdkCreateFgContext = nullptr;

ffxReturnCode_t CreateSdkFgContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                                   const ffxAllocationCallbacks* allocator)
{
    return CreateWithDriverShaders(sdkCreateFgContext, context, desc, allocator);
}
} // namespace

// amdvkffx64 only gives out providers when it sees a signed FFX SDK dll loaded in the process.
static FSR4DriverDll amdvkffx64 { L"amdvkffx64.dll",
                                  { L"amd_fidelityfx_loader_vk.dll", L"amd_fidelityfx_upscaler_vk.dll",
                                    L"amd_fidelityfx_framegeneration_vk.dll" } };

static std::optional<DriverProvider> GetProvider(uint64_t descType)
{
    if (amdvkffx64.Load() == nullptr)
        return std::nullopt;

    FSR4PipelineLayouts::Hook(amdvkffx64.Module());

    // Frame generation and its swapchain are only given out when enabled through the options
    ProviderOption swapchain { .effect = ProviderEffect::FrameGenerationSwapchain };
    ProviderOption frameGeneration { .effect = ProviderEffect::FrameGeneration, .next = &swapchain };
    ProviderOption upscale { .effect = ProviderEffect::Upscale, .next = &frameGeneration };

    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
    auto provider = amdvkffx64.QueryProvider(descType, { 3u }, &upscale);

    if (!provider.has_value())
        LOG_ERROR("amdvkffx64 has no provider for {:X}", descType);

    return provider;
}

static void FillModule(FfxModule& module, const DriverProvider& provider)
{
    module.dll = amdvkffx64.Module();
    module.CreateContext = provider.functions.createContext;
    module.DestroyContext = provider.functions.destroyContext;
    module.Configure = provider.functions.configure;
    module.Query = provider.functions.query;
    module.Dispatch = provider.functions.dispatch;
    module.version.parse_version(provider.versionName.c_str());
    module.vkBackendV2 = true;
}

static bool CallIsSupported(const DriverProvider& provider, VkDevice device, VkPhysicalDevice physicalDevice,
                            PFN_vkGetDeviceProcAddr gdpa)
{
    if (provider.isSupported == nullptr)
        return true;

    ProviderBackendVk backend { device, physicalDevice, gdpa };

    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
    return provider.isSupported(&backend);
}

bool FSR4DriverProviderVk::Init()
{
    static bool initTried = false;

    if (initTried)
        return IsAvailable();

    initTried = true;

    IdentifyGpu::ensureFsr4Support();

    auto upscaler = GetProvider(FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE);
    if (!upscaler.has_value())
        return false;

    _upscaler = std::move(*upscaler);

    FillModule(_module, _upscaler);
    driverCreateContext = _upscaler.functions.createContext;
    _module.CreateContext = &CreateDriverContext;

    return true;
}

bool FSR4DriverProviderVk::IsSupported(VkDevice device, VkPhysicalDevice physicalDevice, PFN_vkGetDeviceProcAddr gdpa)
{
    return IsAvailable() && CallIsSupported(_upscaler, device, physicalDevice, gdpa);
}

void FSR4DriverProviderVk::AddToVersionList(std::vector<uint64_t>& ids, std::vector<const char*>& names,
                                            DriverListing listing, const void* backend)
{
    if (!Init())
        return;

    if (backend != nullptr)
    {
        auto& [device, physicalDevice, gdpa] = *static_cast<const ProviderBackendVk*>(backend);

        if (!IsSupported(device, physicalDevice, gdpa))
        {
            LOG_WARN("Not listing driver provider {}, it doesn't support this device", VersionName());
            return;
        }
    }

    AddDriverToVersionList(ids, names, VersionId(), VersionName(), listing);
}

bool FSR4DriverProviderVk::InitFg()
{
    static bool initTried = false;

    if (initTried)
        return IsFgAvailable();

    initTried = true;

    // The game's Vulkan device can be created before anything ran the checks for real FP8 support
    IdentifyGpu::ensureFsr4Support();

    if (IdentifyGpu::getPrimaryGpu().realFsr4Support != FSR4Support::FP8)
    {
        LOG_INFO("GPU doesn't support FP8, not using the driver FG");
        return false;
    }

    auto fg = GetProvider(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION);
    if (!fg.has_value())
        return false;

    auto swapchain = GetProvider(FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK);
    if (!swapchain.has_value())
        return false;

    _fg = std::move(*fg);

    // FG shaders are FP8 too, they get the same rewrites as the upscaler ones
    FillModule(_fgModule, _fg);
    driverCreateFgContext = _fg.functions.createContext;
    _fgModule.CreateContext = &CreateDriverFgContext;

    FillModule(_fgSwapchainModule, *swapchain);

    return true;
}

void FSR4DriverProviderVk::HookSdkFg(FfxModule& module)
{
    if (module.CreateContext == nullptr || module.CreateContext == &CreateSdkFgContext)
        return;

    sdkCreateFgContext = module.CreateContext;
    module.CreateContext = &CreateSdkFgContext;
}

bool FSR4DriverProviderVk::IsFgSupported(VkDevice device, VkPhysicalDevice physicalDevice, PFN_vkGetDeviceProcAddr gdpa)
{
    return IsFgAvailable() && CallIsSupported(_fg, device, physicalDevice, gdpa);
}

void FSR4DriverProviderVk::AddFgToVersionList(std::vector<uint64_t>& ids, std::vector<const char*>& names)
{
    // FFX SDK modules can get the driver FG on their own
    if (!InitFg() || std::ranges::find(ids, FgVersionId()) != ids.end())
        return;

    ids.push_back(FgVersionId());
    names.push_back(FgVersionName());
}
