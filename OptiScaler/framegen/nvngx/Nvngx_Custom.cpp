#include "pch.h"
#include "Nvngx_Custom.h"

#include <misc/CustomProviders.h>

// ANR FG's own copy of the Vulkan loader, made beside its dll or in %TEMP%. Without vkd3d-proton it generates on a
// Vulkan device of its own: its ExecuteCommandLists hook runs the caller's list, then the Vulkan passes, then a list
// that copies into the outputs. On vkd3d-proton it records into the caller's list and doesn't load this
constexpr auto AnrVulkanLoader = L"anr-vkloader.dll";

void Nvngx_Custom::LoadLibraries()
{
    auto exports = CustomProviders::Load(_name, CustomProviders::Kind::Dlssg);

    if (!exports)
        return;

    _path = exports.path;
    ngx.SetSource(exports);
    ngx.LoadExports();

    // Max fake frames are reported like DLSSG does, which only reports them once inited
    QueryReportedParameters();

    // A provider that reports FrameGeneration.Available 0 can't run here: fall back instead of creating features
    // that fail. The dll stays loaded, without its exports isDx12Available and isVulkanAvailable are false.
    if (reportedAvailable == 0)
    {
        LOG_WARN("Custom DLSSG {} reports no frame generation (max fake frames {}), not using it", _name,
                 reportedMaxFakeFrames);

        auto dll = ngx.dll;
        ngx = {};
        ngx.dll = dll;
        return;
    }

    if (!Nvngx_DllProxy::supportsDispatchFlags())
        LOG_INFO("Custom DLSSG {} initialized, max fake frames: {}", _name, getMaxFakeFramesCount());
    else
        LOG_INFO("Custom DLSSG {} initialized, max fake frames: {}, antighosting version: {}.{}", _name,
                 getMaxFakeFramesCount(), antighostingVersion.major, antighostingVersion.minor);
}

NVSDK_NGX_Result Nvngx_Custom::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                   NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    const auto isLoaded = [](const std::filesystem::path& dll)
    { return KernelBaseProxy::GetModuleHandleW_()(dll.c_str()) != nullptr; };

    if (!_path.empty())
        _ranFromFolder = true;

    const bool loadedBefore = isLoaded(AnrVulkanLoader);
    const auto result = Nvngx_DllProxy::D3D12_CreateFeature(InCmdList, InFeatureID, InParameters, OutHandle);

    // The loader stays in the process whatever provider is in use, so it being there says nothing about this one: it
    // has to come in with this provider's feature or lie beside its dll
    if (!_dx12OutputsWrittenLater && isLoaded(AnrVulkanLoader) &&
        (!loadedBefore || (!_path.empty() && isLoaded(_path.parent_path() / AnrVulkanLoader))))
    {
        LOG_INFO("Custom DLSSG {} generates on its own Vulkan device, its outputs are written after the command list "
                 "of the evaluate",
                 _name);
        _dx12OutputsWrittenLater = true;
    }

    return result;
}
