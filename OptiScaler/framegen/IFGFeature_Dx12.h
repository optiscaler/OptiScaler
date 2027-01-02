#pragma once
#include "SysUtils.h"
#include "IFGFeature.h"

#include <upscalers/IFeature.h>

#include <shaders/resource_flip/RF_Dx12.h>
#include <shaders/hudless_compare/HC_Dx12.h>
#include <shaders/render_ui/RUI_Dx12.h>
#include <shaders/region_convert/RegionConvert_Dx12.h>
#include <shaders/reproject/Reproject_Dx12.h>
#include <framegen/ffx/FfxInputs.h>

#include <dxgi1_6.h>
#include <d3d12.h>

struct Dx12Resource
{
    FG_ResourceType type;
    ID3D12Resource* resource = nullptr;
    UINT top = 0;
    UINT left = 0;
    UINT64 width = 0;
    UINT height = 0;
    ID3D12GraphicsCommandList* cmdList = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    FG_ResourceValidity validity = FG_ResourceValidity::ValidNow;
    bool flip = false; // The game asks for a flipped hudless
    std::optional<FG_DistortionFormat> distortion;

    // TODO: make private?
    ID3D12Resource* copy = nullptr;
    int frameIndex = -1;
    bool waitingExecution = false;

    ID3D12Resource* GetResource() const { return (copy == nullptr) ? resource : copy; }
};

struct LockedDx12Resource
{
    Dx12Resource* resource = nullptr;
    std::shared_lock<std::shared_mutex> lock;

    Dx12Resource* operator->() { return resource; }
    Dx12Resource& operator*() { return *resource; }

    explicit operator bool() const { return resource != nullptr; }
};

class IFGFeature_Dx12 : public virtual IFGFeature
{
  private:
    bool WaitForUIAllocator(UINT index);
    bool SubmitUICommandList(UINT index);

  protected:
    ID3D12Device* _device = nullptr;
    IDXGISwapChain* _swapChain = nullptr;
    ID3D12CommandQueue* _gameCommandQueue = nullptr;

    HWND _hwnd = NULL;

    UINT64 _fgFramePresentId = 0;
    UINT64 _lastFGFramePresentId = 0;

    ID3D12GraphicsCommandList* _scCommandList[BUFFER_COUNT] {};
    ID3D12CommandAllocator* _scCommandAllocator[BUFFER_COUNT] {};
    bool _scCommandListResetted[BUFFER_COUNT] { false, false, false, false };
    UINT64 _scAllocatorFenceValues[BUFFER_COUNT] {};

    // Signaled after our submits on the game queue, an allocator waits for its last submit before reset
    ID3D12Fence* _scFence = nullptr;
    HANDLE _scFenceEvent = nullptr;
    UINT64 _scFenceValue = 0;
    std::mutex _scFenceMutex; // FG dispatch and present signal it from different threads

    ID3D12GraphicsCommandList* _uiCommandList[BUFFER_COUNT] {};
    ID3D12CommandAllocator* _uiCommandAllocator[BUFFER_COUNT] {};
    bool _uiCommandListResetted[BUFFER_COUNT] { false, false, false, false };
    UINT64 _uiAllocatorFenceValues[BUFFER_COUNT] {};
    UINT64 _uiFenceValue = 0;
    ID3D12Fence* _uiFence = nullptr;
    HANDLE _uiFenceEvent = nullptr;

    std::unordered_map<FG_ResourceType, Dx12Resource> _frameResources[BUFFER_COUNT] {};
    std::unordered_map<FG_ResourceType, ID3D12Resource*> _resourceCopy[BUFFER_COUNT] {};
    std::shared_mutex _resourceMutex[BUFFER_COUNT];

    std::unique_ptr<RF_Dx12> _mvFlip;
    std::unique_ptr<RF_Dx12> _depthFlip;
    std::unique_ptr<RF_Dx12> _hudlessFlip;
    std::unique_ptr<HC_Dx12> _hudlessCompare;
    std::unique_ptr<RUI_Dx12> _renderUI;
    std::unique_ptr<Reproject_Dx12> _reproject;

    // Inputs converted for the output, made when first needed
    struct InputConverts
    {
        std::unique_ptr<RegionConvert_Dx12> depth;
        std::unique_ptr<RegionConvert_Dx12> velocity;
        std::unique_ptr<RegionConvert_Dx12> hudless;
        std::unique_ptr<RegionConvert_Dx12> distortion;
    };
    InputConverts _inputConverts[BUFFER_COUNT];
    std::mutex _inputConvertMutex; // ReleaseResourceCopies can run on the game's render thread

    bool CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState,
                              ID3D12Resource** OutResource, bool UAV = false, bool depth = false,
                              DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);
    bool CreateBufferResourceWithSize(ID3D12Device* device, ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                                      ID3D12Resource** target, UINT width, UINT height, bool UAV, bool depth);
    void ResourceBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                         D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState);
    bool CopyResource(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* source, ID3D12Resource** target,
                      D3D12_RESOURCE_STATES sourceState);

    // Copy of the frame's resource, when it's ready
    std::optional<Dx12Resource> ReadyResource(FG_ResourceType type, int index);

    // The part of the texture the game uses
    static InputRect UsedRect(const Dx12Resource& resource);
    static DistortionInput GetDistortionInput(const Dx12Resource& field);

    // Result is in NON_PIXEL_SHADER_RESOURCE, nullptr when it failed. The inputs go back to their states
    ID3D12Resource* ConvertInput(std::unique_ptr<RegionConvert_Dx12>& convert, const char* name,
                                 ID3D12GraphicsCommandList* cmdList, const Dx12Resource& input,
                                 const Dx12Resource* distortion, const RegionConvertParams& params,
                                 FfxApiDimensions2D size, DXGI_FORMAT format);

    // Applies subrects and the distortion field (can be nullptr) to depth and motion vectors, they and velocityScale
    // are only changed when it worked. displaySize is for display resolution motion vectors, see GetPrepareInputs.
    // depthLikeVelocity gives both the same size
    bool ConvertDepthVelocity(InputConverts& converts, ID3D12GraphicsCommandList* cmdList, Dx12Resource& depth,
                              Dx12Resource& velocity, const Dx12Resource* distortion,
                              const std::optional<FfxApiDimensions2D>& displaySize, bool depthLikeVelocity,
                              float (&velocityScale)[2]);

    void NewFrame() override final;
    bool WillFlip(const Dx12Resource* resource) const;
    void FlipResource(Dx12Resource* resource, int fIndex);

    // Frees per frame copies and helper buffers, they get recreated on demand
    virtual void ReleaseResourceCopies();

    // After releasing the swapchain, the next one can be on another device (DX12 -> Vulkan -> DX12). CreateContext has
    // to run again
    void ForgetDevice();

    virtual bool CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue,
                                         DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain) = 0;
    virtual bool CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                          DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                          IDXGISwapChain1** swapChain) = 0;

  protected:
    virtual void ReleaseObjects() = 0;
    void ReleaseFences();
    bool WaitForFenceValue(ID3D12Fence* fence, HANDLE event, UINT64 value);
    UINT64 SignalSCFence();
    void SubmitSCCommandList(UINT index);
    virtual void CreateObjects(ID3D12Device* InDevice) = 0;

  public:
    virtual void* FrameGenerationContext() = 0;
    virtual void* SwapchainContext() = 0;
    virtual HWND Hwnd() = 0;

    // Streamline frees its swapchain on the last Release, the others free it with their swapchain context
    virtual bool SwapchainFreedOnLastRelease() { return false; }
    // The game got the preserved FG swapchain back from a swapchain creation
    virtual void SwapchainReused() {}

    // Our last reference to the FG swapchain is gone
    void ForgetSwapchain(IUnknown* swapchain)
    {
        if (_swapChain == swapchain)
            _swapChain = nullptr;
    }

    bool CreateSwapchain(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                         IDXGISwapChain** swapChain, bool readyToRelease);
    bool CreateSwapchain1(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc,
                          DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc, IDXGISwapChain1** swapChain,
                          bool readyToRelease);

    virtual void CreateContext(ID3D12Device* device, FG_Constants& fgConstants) = 0;
    virtual void EvaluateState(ID3D12Device* device, FG_Constants& fgConstants) = 0;

    virtual bool SetResource(Dx12Resource* inputResource) = 0;
    virtual void SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) = 0;

    ID3D12GraphicsCommandList* GetUICommandList(int index = -1);
    ID3D12GraphicsCommandList* GetSCCommandList(int index = -1);

    LockedDx12Resource GetResource(FG_ResourceType type, int index = -1);
    ID3D12CommandQueue* GetCommandQueue();

    bool HasResource(FG_ResourceType type, int index = -1) override final;

    const Reproject* GetReproject() const override { return _reproject.get(); };

    IFGFeature_Dx12() = default;
    virtual ~IFGFeature_Dx12() = default;
};
