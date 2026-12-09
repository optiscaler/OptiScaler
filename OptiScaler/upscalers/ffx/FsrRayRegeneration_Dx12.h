#pragma once

#include <shaders/fsrd_preprocess/FSRDPreprocessor_Dx12.h>

struct NVSDK_NGX_Parameter;
struct ffxDispatchDescUpscale;

class FsrRayRegenerationDx12
{
  private:
    void* _context = nullptr;
    std::unique_ptr<FSRDPreprocessor_Dx12> _converter;
    DirectX::XMFLOAT4X4 _previousView {};
    DirectX::XMFLOAT3 _previousCamera {};
    uint32_t _maxWidth = 0;
    uint32_t _maxHeight = 0;
    uint32_t _frameIndex = 0;

  public:
    ~FsrRayRegenerationDx12();
    bool Init(ID3D12Device* device, uint32_t maxWidth, uint32_t maxHeight);
    ID3D12Resource* Denoise(ID3D12GraphicsCommandList* commandList, const NVSDK_NGX_Parameter& parameters,
                            const ffxDispatchDescUpscale& upscale, bool depthInverted);
};
