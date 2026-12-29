#pragma once

#include "SysUtils.h"
#include "RegionConvert_Common.h"

#include <d3d12.h>
#include <d3dx/d3dx12.h>
#include <shaders/Shader_Dx12Utils.h>
#include <shaders/Shader_Dx12.h>

// Copies a region of a texture into its own texture of another size or format
class RegionConvert_Dx12 : public Shader_Dx12
{
  private:
    static constexpr int NumOfHeaps = 6;

    struct alignas(256) InternalParams
    {
        RegionConvertParams params;
    };

    FrameDescriptorHeap _frameHeaps[NumOfHeaps];

    ID3D12Resource* _buffer = nullptr;
    D3D12_RESOURCE_STATES _bufferState = D3D12_RESOURCE_STATE_COMMON;

    uint32_t InNumThreadsX = 16;
    uint32_t InNumThreadsY = 16;

    bool EnsureBuffer(uint32_t width, uint32_t height, DXGI_FORMAT format);

  public:
    // InResource and InField (nullptr when the mode doesn't need it) are read in NON_PIXEL_SHADER_RESOURCE, the result
    // comes in it too. nullptr when it failed.
    ID3D12Resource* Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InField,
                             const RegionConvertParams& InParams, uint32_t InWidth, uint32_t InHeight,
                             DXGI_FORMAT InFormat);

    RegionConvert_Dx12(std::string InName, ID3D12Device* InDevice);

    ~RegionConvert_Dx12();
};
