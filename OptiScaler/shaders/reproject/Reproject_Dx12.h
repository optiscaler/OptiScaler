#pragma once

#include "SysUtils.h"

#include <d3d12.h>
#include <d3dx/d3dx12.h>
#include <dxgi1_6.h>
#include <shaders/Shader_Dx12Utils.h>
#include <shaders/Shader_Dx12.h>
#include "Reproject.h"

// Descriptor heaps and constants, one per pass: frame generation records a pass for the rendered frame and one for each
// generated frame before any of them executes, see PrepareSet
#define Reproject_NUM_OF_HEAPS 32
#define Reproject_NUM_OF_BUFFERS 3

class Reproject_Dx12 : public Shader_Dx12, public Reproject
{
  private:
    FrameDescriptorHeap _frameHeaps[Reproject_NUM_OF_HEAPS];

    // Late latching
    ID3D12PipelineState* _latchPipeline = nullptr;
    // Upload heap, persistently mapped, written by the input thread and by CameraLatch
    ID3D12Resource* _liveInput = nullptr;
    void* _liveInputMapped = nullptr;
    ID3D12Resource* _latchedOutput = nullptr; // warp transform + debugging, written by the latch pass

    // Depth warp, see reproject_splat.hlsl, R32_UINT of the depth size
    // Kept in D3D12_RESOURCE_STATE_UNORDERED_ACCESS, only created once the depth warp is used
    ID3D12PipelineState* _clearPipeline = nullptr;
    ID3D12PipelineState* _splatPipeline = nullptr;
    ID3D12Resource* _warpDepth = nullptr;

    ID3D12Resource* _buffer[Reproject_NUM_OF_BUFFERS] = {};
    ID3D12Resource* _constantBuffers[Reproject_NUM_OF_HEAPS] = {};
    uint32_t _heapIndex = 0;

    // Frame generation sets, see PrepareSet. Rows 0..6 the transform the warp uses, 7..13 and 14..20 the latched ones
    // of the last two rendered frames, 21..23 the rotation from a generated frame's new view to the rendered frame.
    // Every warp of a set writes _setBuffer, kept in COPY_SOURCE between passes
    static constexpr uint32_t SetInfillRow = 3 * LatchedCount;
    static constexpr uint32_t SetLatchedCount = SetInfillRow + 3;
    ID3D12Resource* _setLatched = nullptr;
    ID3D12Resource* _setBuffer = nullptr;
    uint32_t _setCurrent = 2; // slot of the rendered frame of the current set, 1 or 2
    uint32_t _setPrevious = 1;

    // Camera axes (right, up, forward) of the rendered frames in both slots, for the turn between them
    DirectX::XMFLOAT4 _setAxes[3][3] = {};

    // Depth cutout mask prepass, separable dilation by CutoffExpandPx
    // Both are kept in D3D12_RESOURCE_STATE_UNORDERED_ACCESS between dispatches
    ID3D12PipelineState* _maskPipelineH = nullptr;
    ID3D12PipelineState* _maskPipelineV = nullptr;
    ID3D12Resource* _depthMaskTemp = nullptr;
    ID3D12Resource* _depthMask = nullptr;

    // Motion vector statistics, see reproject_stats.hlsl
    ID3D12PipelineState* _statsPipeline = nullptr;
    ID3D12Resource* _statsOutput = nullptr; // kept in D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    ID3D12Resource* _statsReadback[StatsLatency] = {};

    // Direction cache, ping-ponged cubemaps, color + (distance, confidence)
    // Kept in D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE between dispatches
    ID3D12PipelineState* _cachePipeline = nullptr;
    ID3D12Resource* _cacheColor[2] = {};
    ID3D12Resource* _cacheGeo[2] = {};

    DXGI_FORMAT _loggedPresentFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT _loggedHudlessFormat = DXGI_FORMAT_UNKNOWN;

    uint32_t InNumThreadsX = 16;
    uint32_t InNumThreadsY = 16;

    bool CreateMaskResource(ID3D12Resource** resource, uint32_t width, uint32_t height, const wchar_t* name,
                            DXGI_FORMAT format = DXGI_FORMAT_R8_UNORM);
    bool CreateCacheResources(uint32_t size, DXGI_FORMAT colorFormat);
    bool CreateStatsResources();
    void ReleaseCacheResources();

    static void ResourceBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                                D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState);

    // What one call records
    struct PassDesc
    {
        ID3D12Resource* present = nullptr; // the image with the UI
        D3D12_RESOURCE_STATES presentState = D3D12_RESOURCE_STATE_COMMON;
        ID3D12Resource* fake = nullptr; // FakePresent, read when params.FakeFrame is set
        D3D12_RESOURCE_STATES fakeState = D3D12_RESOURCE_STATE_COMMON;
        ID3D12Resource* hudless = nullptr;
        D3D12_RESOURCE_STATES hudlessState = D3D12_RESOURCE_STATE_COMMON;
        ID3D12Resource* depth = nullptr;
        D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_COMMON;
        ID3D12Resource* velocity = nullptr;
        D3D12_RESOURCE_STATES velocityState = D3D12_RESOURCE_STATE_COMMON;

        bool prepare = true;      // depth mask, motion vector statistics and direction cache update
        bool latch = true;        // latch pass into the latched rows
        bool warp = true;         // splat and reprojection into output
        bool copyPresent = true;  // output starts out as a copy of present
        bool syncLatched = false; // the latched rows were written or read by an earlier call on the list

        ID3D12Resource* latched = nullptr; // u3, from latchedFirst for latchedCount rows
        uint32_t latchedFirst = 0;
        uint32_t latchedCount = 0;
        ID3D12Resource** output = nullptr; // u0, created like present, left in COPY_SOURCE
    };

    bool Record(ID3D12GraphicsCommandList* cmdList, ReprojectionParams& params, const PassDesc& pass);
    PassDesc SetPass(ID3D12Resource* present, D3D12_RESOURCE_STATES presentState, ID3D12Resource* hudless,
                     D3D12_RESOURCE_STATES hudlessState, ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState);

  public:
    // Leaves present unmodified, new image available via GetCurrentBuffer
    bool Dispatch(ID3D12GraphicsCommandList* cmdList, ReprojectionParams& params, ID3D12Resource* realPresent,
                  D3D12_RESOURCE_STATES realPresentState, ID3D12Resource* fakePresent,
                  D3D12_RESOURCE_STATES fakePresentState, ID3D12Resource* hudless, D3D12_RESOURCE_STATES hudlessState,
                  ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState, ID3D12Resource* velocity = nullptr,
                  D3D12_RESOURCE_STATES velocityState = D3D12_RESOURCE_STATE_COMMON);

    bool Dispatch(IDXGISwapChain3* sc, ID3D12GraphicsCommandList* cmdList, ReprojectionParams& params,
                  ID3D12Resource* hudless, D3D12_RESOURCE_STATES state, ID3D12Resource* depth,
                  D3D12_RESOURCE_STATES depthState, ID3D12Resource* velocity = nullptr,
                  D3D12_RESOURCE_STATES velocityState = D3D12_RESOURCE_STATE_COMMON);

    // Can be called only after Dispatch
    // Expected to be in D3D12_RESOURCE_STATE_COPY_SOURCE
    ID3D12Resource* GetCurrentBuffer();

    // Frame generation that shows a rendered frame after the frames generated in front of it, see
    // NvngxReprojection_Dx12. The rendered frame's transform is latched once per set, a generated frame gets the blend
    // of the previous rendered frame's transform and this one's. Every warp writes GetSetBuffer, its copy has to be
    // recorded before the next warp. present is the rendered frame with its UI, hudless the one without

    // Depth mask, statistics, cache update and the latch of the rendered frame, nothing is written for the screen.
    // params come from FilloutStruct for the rendered frame and are adjusted to what can be done
    bool PrepareSet(ID3D12GraphicsCommandList* cmdList, ReprojectionParams& params, ID3D12Resource* present,
                    D3D12_RESOURCE_STATES presentState, ID3D12Resource* hudless, D3D12_RESOURCE_STATES hudlessState,
                    ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState, ID3D12Resource* velocity,
                    D3D12_RESOURCE_STATES velocityState);

    // A generated frame without UI, t of the way from the previous rendered frame to this set's. The UI of present
    // goes over it. previousValid: the previous rendered frame was shown with its latched transform, otherwise it
    // counts as not moved
    bool WarpGenerated(ID3D12GraphicsCommandList* cmdList, const ReprojectionParams& params, float t,
                       bool previousValid, ID3D12Resource* generated, D3D12_RESOURCE_STATES generatedState,
                       ID3D12Resource* present, D3D12_RESOURCE_STATES presentState, ID3D12Resource* hudless,
                       D3D12_RESOURCE_STATES hudlessState, ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState);

    // Latches the rendered frame's transform again, the later frames of a set are recorded a good while after
    // PrepareSet and the mouse or the game camera have moved on by then
    bool LatchSet(ID3D12GraphicsCommandList* cmdList, const ReprojectionParams& params, ID3D12Resource* present,
                  D3D12_RESOURCE_STATES presentState, ID3D12Resource* hudless, D3D12_RESOURCE_STATES hudlessState,
                  ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState);

    // The rendered frame with the transform PrepareSet or LatchSet latched
    bool WarpReal(ID3D12GraphicsCommandList* cmdList, const ReprojectionParams& params, ID3D12Resource* present,
                  D3D12_RESOURCE_STATES presentState, ID3D12Resource* hudless, D3D12_RESOURCE_STATES hudlessState,
                  ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState);

    // Result of the last WarpGenerated or WarpReal, in D3D12_RESOURCE_STATE_COPY_SOURCE
    ID3D12Resource* GetSetBuffer() { return _setBuffer; }

    // CopyResource works between the two formats
    static bool CopyCompatible(DXGI_FORMAT a, DXGI_FORMAT b);

    Reproject_Dx12(std::string InName, ID3D12Device* InDevice);

    ~Reproject_Dx12();
};
