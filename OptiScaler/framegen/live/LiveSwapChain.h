#pragma once
#include "SysUtils.h"
#include <State.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <vector>

// The swapchain a D3D12 game (or the D3D11 interop) holds while FG can be switched live, see LiveSwitch.
//
// It renders into back buffers of ours, every present copies the frame into the current buffer of the swapchain behind
// it. That one belongs to the FG output, or is a plain one, and nobody but us holds it or its buffers.
class DECLSPEC_UUID("c3a5d0d4-7c0e-4f0b-9a57-2f1d8f6b41e7") LiveSwapChain final : public IDXGISwapChain4
{
  public:
    struct Setup
    {
        IDXGIFactory* factory = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        HWND hwnd = nullptr;
        DXGI_SWAP_CHAIN_DESC1 desc {};
        std::optional<DXGI_SWAP_CHAIN_FULLSCREEN_DESC> fullscreen;
        bool dx11 = false;
    };

    // State's FG output is the one to create. nullptr when neither its swapchain nor our buffers could be made.
    static LiveSwapChain* Create(const Setup& setup);

    HWND Window() const { return _hwnd; }
    bool Dx11() const { return _dx11; }
    bool Kept() const { return _refcount == 0; }
    bool Lost() const { return _inner == nullptr; }
    bool ExclusiveFullscreen();
    bool SameDevice(ID3D12CommandQueue* queue) const;

    // Hands a kept swapchain to the game again, resized to what it asks for. False: it can't, destroy it.
    bool Reuse(const Setup& setup);

    // Between presents, on the presenting thread: the swapchain behind is released, then State's FG output makes one.
    bool ReleaseInner();
    bool CreateInner();

    // The swapchain behind it goes for good. The game can still hold this object, its calls fail from then on.
    void Destroy();
    void DeleteThis() { delete this; }

    // Everything that reaches the swapchain behind it takes this lock. Held by one thread, it can call back into us.
    class Lock
    {
      public:
        explicit Lock(LiveSwapChain& owner);
        ~Lock();

        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;

        // False: another thread didn't let go of it in time
        bool Held() const { return _held; }

      private:
        LiveSwapChain& _owner;
        bool _locked = false;
        bool _held = false;
    };

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override;

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override;

    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                            UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override;

    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override;
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags,
                                       const DXGI_PRESENT_PARAMETERS* pPresentParameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported(void) override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override;

    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject(void) override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override;

    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex(void) override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                     UINT* pColorSpaceSupport) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                             UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                             IUnknown* const* ppPresentQueue) override;

    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override;

  private:
    explicit LiveSwapChain(const Setup& setup);
    ~LiveSwapChain();

    struct Slot
    {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        UINT64 fenceValue = 0;
    };

    bool CreateObjects();
    bool CreateBuffers(const DXGI_SWAP_CHAIN_DESC1& desc);
    bool MatchBuffers(); // Our buffers get the size, format and count of the swapchain behind them
    bool TakeInnerBuffers();
    bool CopyFrame();
    bool WaitForCopies();
    void ReapplyState();
    void StartWaitable();
    void StopWaitable();
    bool Plain() const { return State::Instance().activeFgOutput == FGOutput::NoFG; }

    HRESULT PresentFrame(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* params);
    HRESULT Resize(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* nodeMask,
                   IUnknown* const* queues);

    template <typename F> HRESULT WithInner(F&& call);

    LONG _refcount = 1;
    HWND _hwnd = nullptr;
    bool _dx11 = false;

    Microsoft::WRL::ComPtr<IDXGIFactory> _factory;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
    Microsoft::WRL::ComPtr<ID3D12Device> _device;

    // What the next swapchain behind us is made with, follows the game's resizes
    DXGI_SWAP_CHAIN_DESC1 _desc {};
    std::optional<DXGI_SWAP_CHAIN_FULLSCREEN_DESC> _fullscreen;

    std::shared_timed_mutex _innerMutex;
    std::atomic<DWORD> _innerOwner { 0 };
    IDXGISwapChain4* _inner = nullptr; // The only reference to it outside of the FG library
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> _innerBuffers;

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> _buffers;
    DXGI_SWAP_CHAIN_DESC1 _bufferDesc {};
    std::atomic<UINT> _index { 0 };

    std::array<Slot, 4> _slots {};
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> _commandList;
    Microsoft::WRL::ComPtr<ID3D12Fence> _fence;
    HANDLE _fenceEvent = nullptr;
    UINT64 _fenceValue = 0;
    UINT64 _copies = 0;
    bool _copyErrorLogged = false;

    // Given to every swapchain behind us
    std::optional<DXGI_COLOR_SPACE_TYPE> _colorSpace;
    std::optional<UINT> _maxLatency;
    DXGI_HDR_METADATA_TYPE _hdrType = DXGI_HDR_METADATA_TYPE_NONE;
    std::vector<BYTE> _hdrMetadata;

    // The game waits on our semaphore, a thread passes on the swapchain's own waitable object
    HANDLE _waitable = nullptr;
    HANDLE _waitableStop = nullptr;
    HANDLE _innerWaitable = nullptr;
    std::thread _waitableThread;
};
