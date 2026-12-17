#pragma once
#include "SysUtils.h"

#include <filesystem>

#include <dxgi1_6.h>
#include <d3d11.h>
#include <d3d12.h>

namespace Util
{
struct MonitorInfo
{
    HMONITOR handle;
    int x;
    int y;
    int width;
    int height;
    RECT monitorRect;  // full monitor bounds
    RECT workRect;     // work area (taskbar excluded)
    std::wstring name; // e.g., \\.\DISPLAY1
};

struct Luid
{
    DWORD LowPart;
    LONG HighPart;

    auto operator<=>(const Luid&) const = default;
};

std::filesystem::path ExePath();
std::filesystem::path DllPath();
std::optional<std::filesystem::path> NvngxPath();
std::filesystem::path ReShadePath();

double MillisecondsNow();
std::wstring ToLower(std::wstring value);

HWND GetProcessWindow();
bool IsOverlaySwapchain(HWND hwnd, UINT width, UINT height);
bool GetFileVersion(std::wstring dllPath, version_t* fileVersionOut, version_t* productVersionOut = nullptr);
std::string GetFileVersionString(std::wstring dllPath);
bool IsSubpath(const std::filesystem::path& path, const std::filesystem::path& base);
bool GetRealWindowsVersion(OSVERSIONINFOW& osInfo);
std::string GetWindowsName(const OSVERSIONINFOW& os);
void GetExeInfo();
std::wstring GetWindowTitle(HWND hwnd);
std::optional<std::filesystem::path> FindFilePath(const std::filesystem::path& startDir,
                                                  const std::filesystem::path& fileName);
std::string WhoIsTheCaller(void* returnAddress);
HMODULE GetCallerModule(void* returnAddress);
std::filesystem::path ModulePath(HMODULE module);
MonitorInfo GetMonitorInfoForWindow(HWND hwnd);
MonitorInfo GetMonitorInfoForOutput(IDXGIOutput* pOutput);
int GetActiveRefreshRate(HWND hwnd);
bool CheckForRealObject(std::string functionName, IUnknown* pObject, IUnknown** ppRealObject);

// Warns when the object is a ReShade or Special K proxy
void WarnIfProxy(std::string functionName, IUnknown* pObject);

// Original object behind a ReShade 6.7+ proxy with a reference, nullptr when it isn't one
IUnknown* GetReShadeOriginal(IUnknown* pObject);

// The object behind ReShade's proxy or the object itself, no reference is added, the proxy keeps it alive
template <typename T> T* WithoutReShade(T* pObject)
{
    auto original = GetReShadeOriginal(pObject);

    if (original == nullptr)
        return pObject;

    original->Release();
    return (T*) original;
}

void GetDeviceRemovedReason(ID3D11Device* pDevice);
void GetDeviceRemovedReason(ID3D12Device* pDevice);
void EnableD3D12FaultDiagnostics();
void LoadProxyLibrary(const std::wstring& name, const std::wstring& optiPath, const std::wstring& overridePath,
                      HMODULE* memoryModule, HMODULE* loadedModule);

std::map<Luid, std::filesystem::path> GetDriverStore();
uint64_t GetTimestamp();

void SetFlagEnvVar(const wchar_t* name, bool enabled);

// Calls fn on a stack that has at least 512 KB left. Some games make their render calls on threads with ~180 KB of
// stack (Naughty Dog's job threads) and NGX with everything hooked into it needs more than that. A short stack gets
// swapped for a temporary fiber on the same thread, so thread locals, owned mutexes and the thread id stay as they are.
void RunWithStackHeadroom(void (*fn)(void*), void* context);

template <typename F> void RunWithStackHeadroom(F&& fn)
{
    RunWithStackHeadroom([](void* context) { (*static_cast<std::remove_reference_t<F>*>(context))(); }, &fn);
}

template <typename T> void DelayedDestroy(std::unique_ptr<T> ptr)
{
    std::thread([p = std::move(ptr)]() mutable { std::this_thread::sleep_for(std::chrono::seconds(2)); }).detach();
}

}; // namespace Util

inline void ThrowIfFailed(HRESULT hr)
{
    if (FAILED(hr))
    {
        // Set a breakpoint on this line to catch DirectX API errors
        throw std::exception();
    }
}
