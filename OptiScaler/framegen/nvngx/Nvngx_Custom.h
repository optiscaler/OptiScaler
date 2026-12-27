#pragma once
#include <proxies/Nvngx_DllProxy.h>

#include <atomic>
#include <filesystem>

// nvngx_dlssg replacement from custom/<name>/dlssg or a plugin, it's loaded by Opti so it can't check for nvngx.dll as
// the caller
class Nvngx_Custom : public Nvngx_DllProxy
{
    std::string _name;
    std::filesystem::path _path; // empty for a plugin
    std::atomic<bool> _dx12OutputsWrittenLater = false;
    inline static std::atomic<bool> _ranFromFolder = false;

  protected:
    void LoadLibraries() override final;

  public:
    explicit Nvngx_Custom(std::string name) : _name(std::move(name)) { LoadLibraries(); }

    int getMaxFakeFramesCount() override { return reportedMaxFakeFrames > 0 ? reportedMaxFakeFrames : 1; }
    FGNvngxReplacement getType() override { return FGNvngxReplacement::Custom; }
    bool dx12OutputsWrittenLater() override { return _dx12OutputsWrittenLater; }

    // A provider from custom/ made a D3D12 feature in this session, plugins don't count
    static bool RanFromFolder() { return _ranFromFolder; }

    NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                         NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) override;
};
