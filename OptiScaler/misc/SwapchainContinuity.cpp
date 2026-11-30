#include "pch.h"
#include "SwapchainContinuity.h"

#include <State.h>
#include <Util.h>

#include <wrl/client.h>

#include <map>
#include <memory>
#include <mutex>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace SwapchainContinuity
{
namespace
{
constexpr wchar_t kPropName[] = L"OptiScaler.RetainedSwapchain.1";

struct Entry
{
    HWND hwnd {};
    ComPtr<IDXGISwapChain4> chain;
    ComPtr<ID3D12CommandQueue> queue;
};

struct Registry
{
    std::mutex lock;
    std::map<HWND, std::shared_ptr<Entry>> entries;
};

Registry& Cache()
{
    // Intentionally leaked on process exit to avoid releasing COM objects under loader lock.
    static auto* inst = new Registry();
    return *inst;
}

void RemoveCookie(const std::shared_ptr<Entry>& entry)
{
    if (entry && GetPropW(entry->hwnd, kPropName) == entry.get())
        RemovePropW(entry->hwnd, kPropName);
}

void Put(std::shared_ptr<Entry> entry)
{
    if (!entry || !IsWindow(entry->hwnd))
        return;

    // Keep dropped entries alive until after releasing the mutex: COM Release()
    // may call back into overlays (RTSS/Steam) and cause lock inversion.
    std::vector<std::shared_ptr<Entry>> dropped;
    {
        auto& reg = Cache();
        std::lock_guard lk(reg.lock);

        if (auto it = reg.entries.find(entry->hwnd); it != reg.entries.end())
        {
            RemoveCookie(it->second);
            dropped.push_back(std::move(it->second));
            reg.entries.erase(it);
        }

        while (reg.entries.size() >= 2)
        {
            auto oldest = reg.entries.begin();
            RemoveCookie(oldest->second);
            dropped.push_back(std::move(oldest->second));
            reg.entries.erase(oldest);
        }

        if (SetPropW(entry->hwnd, kPropName, entry.get()))
            reg.entries.emplace(entry->hwnd, std::move(entry));
    }
}

ComPtr<ID3D12CommandQueue> UnwrapCommandQueue(IUnknown* queueOrDevice)
{
    if (queueOrDevice == nullptr)
        return {};

    IUnknown* candidate = queueOrDevice;
    IUnknown* slReal = nullptr;
    if (Util::CheckForRealObject("SwapchainContinuity", candidate, &slReal) && slReal != nullptr)
        candidate = slReal;

    ComPtr<IUnknown> rsOrig;
    rsOrig.Attach(Util::GetReShadeOriginal(candidate));
    if (rsOrig)
        candidate = rsOrig.Get();

    ComPtr<ID3D12CommandQueue> queue;
    if (SUCCEEDED(candidate->QueryInterface(IID_PPV_ARGS(&queue))))
        return queue;

    return {};
}

ComPtr<IUnknown> UnwrapDeviceIdentity(ID3D12CommandQueue* queue)
{
    if (queue == nullptr)
        return {};

    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !dev)
        return {};

    IUnknown* candidate = dev.Get();
    IUnknown* slReal = nullptr;
    if (Util::CheckForRealObject("SwapchainContinuity", candidate, &slReal) && slReal != nullptr)
        candidate = slReal;

    ComPtr<IUnknown> rsOrig;
    rsOrig.Attach(Util::GetReShadeOriginal(candidate));
    if (rsOrig)
        candidate = rsOrig.Get();

    ComPtr<IUnknown> identity;
    if (SUCCEEDED(candidate->QueryInterface(IID_PPV_ARGS(&identity))))
        return identity;

    return {};
}

bool CompatibleDesc(const DXGI_SWAP_CHAIN_DESC1& oldD, const DXGI_SWAP_CHAIN_DESC1& req)
{
    // An HWND swapchain reports IGNORE for an opaque UNSPECIFIED request.
    const bool alphaOk = (oldD.AlphaMode == req.AlphaMode) ||
                         (oldD.AlphaMode == DXGI_ALPHA_MODE_IGNORE && req.AlphaMode == DXGI_ALPHA_MODE_UNSPECIFIED);

    return oldD.SwapEffect == req.SwapEffect && oldD.Scaling == req.Scaling && alphaOk &&
           oldD.SampleDesc.Count == req.SampleDesc.Count && oldD.SampleDesc.Quality == req.SampleDesc.Quality &&
           oldD.Flags == req.Flags && oldD.BufferUsage == req.BufferUsage;
}
} // namespace

void Retain(HWND hwnd, IDXGISwapChain* realChain, IUnknown* queueOrDevice)
{
    if (State::Instance().isShuttingDown || hwnd == nullptr || realChain == nullptr || queueOrDevice == nullptr)
        return;

    DWORD pid = 0;
    if (!GetWindowThreadProcessId(hwnd, &pid) || pid != GetCurrentProcessId())
        return;

    ComPtr<IDXGISwapChain4> sc4;
    if (FAILED(realChain->QueryInterface(IID_PPV_ARGS(&sc4))) || !sc4)
        return;

    auto queue = UnwrapCommandQueue(queueOrDevice);
    if (!queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return;

    auto entry = std::make_shared<Entry>();
    entry->hwnd = hwnd;
    entry->chain = std::move(sc4);
    entry->queue = std::move(queue);
    Put(std::move(entry));

    LOG_INFO("Retained real swapchain on hwnd {:X} for ResizeBuffers1 continuity", (size_t) hwnd);
}

void DropIfSoleOwner(HWND hwnd)
{
    if (State::Instance().isShuttingDown)
        return;

    std::vector<std::shared_ptr<Entry>> candidates;
    std::vector<std::shared_ptr<Entry>> dead;
    {
        auto& reg = Cache();
        std::lock_guard lk(reg.lock);
        for (auto it = reg.entries.begin(); it != reg.entries.end();)
        {
            const bool alive = IsWindow(it->first) != FALSE && GetPropW(it->first, kPropName) == it->second.get();
            if (!alive)
            {
                RemoveCookie(it->second);
                dead.push_back(std::move(it->second));
                it = reg.entries.erase(it);
                continue;
            }
            if (hwnd == nullptr || it->first == hwnd)
            {
                RemoveCookie(it->second);
                candidates.push_back(std::move(it->second));
                it = reg.entries.erase(it);
                continue;
            }
            ++it;
        }
    }

    // Release dead-window entries and probe remaining refcount outside the mutex.
    dead.clear();
    for (auto& entry : candidates)
    {
        if (!entry || !entry->chain)
            continue;
        entry->chain->AddRef();
        const ULONG remaining = entry->chain->Release();
        if (remaining == 1)
        {
            LOG_INFO("Dropped sole-owner retained swapchain on hwnd {:X} before CreateSwapChain", (size_t) entry->hwnd);
            entry.reset();
        }
        else
        {
            Put(std::move(entry));
        }
    }
}

HRESULT TryReuseOnAccessDenied(IUnknown* pDevice, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc, IDXGISwapChain1** ppOut)
{
    if (State::Instance().isShuttingDown || pDevice == nullptr || hwnd == nullptr || pDesc == nullptr ||
        ppOut == nullptr)
        return DXGI_ERROR_NOT_FOUND;

    std::shared_ptr<Entry> entry;
    {
        auto& reg = Cache();
        std::lock_guard lk(reg.lock);
        auto it = reg.entries.find(hwnd);
        if (it == reg.entries.end())
            return DXGI_ERROR_NOT_FOUND;
        entry = std::move(it->second);
        reg.entries.erase(it);
    }

    if (GetPropW(hwnd, kPropName) != entry.get())
        return DXGI_ERROR_NOT_FOUND;
    RemoveCookie(entry);

    // Balanced refcount probe: if only our cache reference remains, drop it outside the lock
    // and let the caller retry a fresh CreateSwapChainForHwnd once.
    entry->chain->AddRef();
    const ULONG remaining = entry->chain->Release();
    if (remaining == 1)
    {
        LOG_INFO("Retained swapchain on hwnd {:X} no longer has external refs; retrying fresh create", (size_t) hwnd);
        entry.reset();
        return DXGI_STATUS_OCCLUDED;
    }

    // Require matching fullscreen state in both directions (windowed <-> exclusive fullscreen).
    const bool wantsFullscreen = (pFullscreenDesc != nullptr && !pFullscreenDesc->Windowed);
    BOOL wasFullscreen = FALSE;
    if (FAILED(entry->chain->GetFullscreenState(&wasFullscreen, nullptr)) ||
        (wasFullscreen != FALSE) != wantsFullscreen)
    {
        LOG_WARN("Retained swapchain on hwnd {:X} skipped: fullscreen state mismatch (was={}, requested={})",
                 (size_t) hwnd, wasFullscreen != FALSE, wantsFullscreen);
        Put(std::move(entry));
        return DXGI_ERROR_INVALID_CALL;
    }

    auto newQueue = UnwrapCommandQueue(pDevice);
    auto oldDevId = UnwrapDeviceIdentity(entry->queue.Get());
    auto newDevId = UnwrapDeviceIdentity(newQueue.Get());
    DXGI_SWAP_CHAIN_DESC1 oldDesc {};

    if (!newQueue || newQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !oldDevId || !newDevId ||
        oldDevId.Get() != newDevId.Get() || FAILED(entry->chain->GetDesc1(&oldDesc)) ||
        !CompatibleDesc(oldDesc, *pDesc))
    {
        LOG_WARN("Retained swapchain on hwnd {:X} incompatible for ResizeBuffers1 reuse (refs={})", (size_t) hwnd,
                 remaining);
        Put(std::move(entry));
        return DXGI_ERROR_INVALID_CALL;
    }

    const UINT count = pDesc->BufferCount ? pDesc->BufferCount : oldDesc.BufferCount;
    if (count < 2 || count > 16)
    {
        Put(std::move(entry));
        return DXGI_ERROR_INVALID_CALL;
    }

    const UINT nodeMask = newQueue->GetDesc().NodeMask ? newQueue->GetDesc().NodeMask : 1;
    std::vector<UINT> masks(count, nodeMask);
    std::vector<IUnknown*> queues(count, newQueue.Get());

    HRESULT hr = entry->chain->ResizeBuffers1(count, pDesc->Width, pDesc->Height, pDesc->Format, pDesc->Flags,
                                              masks.data(), queues.data());

    if (SUCCEEDED(hr))
        hr = entry->chain.CopyTo(ppOut);

    LOG_INFO("ResizeBuffers1 reuse on hwnd {:X}: hr={:X}, refs={}, {}x{}, fmt={}, buffers={}", (size_t) hwnd, (UINT) hr,
             remaining, pDesc->Width, pDesc->Height, (int) pDesc->Format, count);

    if (FAILED(hr))
        Put(std::move(entry));

    return hr;
}

void Clear(HWND hwnd)
{
    std::vector<std::shared_ptr<Entry>> dropped;
    {
        auto& reg = Cache();
        std::lock_guard lk(reg.lock);
        for (auto it = reg.entries.begin(); it != reg.entries.end();)
        {
            if (hwnd != nullptr && it->first != hwnd)
            {
                ++it;
                continue;
            }
            RemoveCookie(it->second);
            dropped.push_back(std::move(it->second));
            it = reg.entries.erase(it);
        }
    }
}
} // namespace SwapchainContinuity
