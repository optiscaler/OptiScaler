#include "pch.h"

#include "Util.h"
#include "Config.h"

#include <proxies/Ntdll_Proxy.h>
#include <proxies/KernelBase_Proxy.h>
#include <proxies/D3D12_Proxy.h>

#include <atomic>
#include <shlobj.h>
#include <cwctype>
#include <queue>

#include <hooks/Gdi32_Hooks.h>

typedef LONG(WINAPI* RtlGetVersionPtr)(PRTL_OSVERSIONINFOW);
typedef decltype(&GetFileVersionInfoSizeW) PFN_GetFileVersionInfoSizeW;
typedef decltype(&GetFileVersionInfoW) PFN_GetFileVersionInfoW;
typedef decltype(&VerQueryValueW) PFN_VerQueryValueW;

static IID streamlineRiid {};

/// <summary>
/// Returns caller module filename
/// Don't forget to add #pragma intrinsic(_ReturnAddress)
/// </summary>
/// <param name="returnAddress">Use _ReturnAddress() for this</param>
/// <returns>Caller module filename</returns>
std::string Util::WhoIsTheCaller(void* returnAddress)
{
    char callerPath[MAX_PATH] = { 0 };

    // Get the return address from the current function call.
    // void* returnAddress = _ReturnAddress();

    // Get the base address of the module containing the return address.
    if (HMODULE hModule = GetCallerModule(returnAddress); hModule != nullptr)
    {
        // Get the full path of the calling module.
        GetModuleFileNameA(hModule, callerPath, sizeof(callerPath));
        auto path = std::filesystem::path(callerPath);

        return wstring_to_string(path.filename().wstring());
    }

    return "";
}

std::filesystem::path Util::ModulePath(HMODULE module)
{
    wchar_t path[MAX_PATH] = { 0 };
    GetModuleFileNameW(module, path, MAX_PATH);
    return std::filesystem::path(path);
}

HMODULE Util::GetCallerModule(void* returnAddress)
{
    HMODULE hModule = NULL;

    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR) returnAddress, &hModule);

    return hModule;
}

std::wstring Util::GetWindowTitle(HWND hwnd)
{
    const int maxLength = 512;
    wchar_t buffer[maxLength] = { 0 };

    // First, check if the window is valid and visible
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd))
        return L"";

    // Try to get the text using SendMessageTimeout to avoid hanging
    LRESULT result = 0;
    if (SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM) maxLength, (LPARAM) buffer, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2,
                            (PDWORD_PTR) &result) != 0)
    {
        return std::wstring(buffer);
    }

    return L"";
}

bool Util::GetRealWindowsVersion(OSVERSIONINFOW& osInfo)
{
    HMODULE hMod = ::GetModuleHandleW(L"ntdll.dll");
    if (hMod)
    {
        RtlGetVersionPtr fxPtr = (RtlGetVersionPtr)::GetProcAddress(hMod, "RtlGetVersion");
        if (fxPtr != nullptr)
        {
            osInfo.dwOSVersionInfoSize = sizeof(osInfo);

            if (fxPtr(&osInfo) == 0) // STATUS_SUCCESS == 0
                return true;
        }
    }

    return false;
}

std::string Util::GetWindowsName(const OSVERSIONINFOW& os)
{
    DWORD major = os.dwMajorVersion;
    DWORD minor = os.dwMinorVersion;
    DWORD build = os.dwBuildNumber;

    if (major == 10 && build >= 22000)
        return "Windows 11";
    if (major == 10)
        return "Windows 10";
    if (major == 6 && minor == 3)
        return "Windows 8.1";
    if (major == 6 && minor == 2)
        return "Windows 8";
    if (major == 6 && minor == 1)
        return "Windows 7";
    if (major == 6 && minor == 0)
        return "Windows Vista";
    if (major == 5 && minor == 1)
        return "Windows XP";

    return "Unknown Windows Version";
}

std::wstring Util::ToLower(std::wstring value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

    return value;
}

static bool ContainsAny(const std::wstring& value, std::initializer_list<std::wstring_view> needles)
{
    for (auto needle : needles)
    {
        if (value.find(needle) != std::wstring::npos)
            return true;
    }

    return false;
}

static bool HasUnrealBinariesParentStructure(const std::filesystem::path& exePath)
{
    auto platformDir = exePath.parent_path();

    if (platformDir.empty())
        return false;

    auto binariesDir = platformDir.parent_path();

    if (binariesDir.empty())
        return false;

    std::wstring binariesName = Util::ToLower(binariesDir.filename().wstring());

    bool isBinariesFolder = binariesName == L"binaries";

    if (!isBinariesFolder)
        return false;

    std::wstring platformName = Util::ToLower(platformDir.filename().wstring());

    bool isWindowsPlatformFolder = platformName == L"win64" || platformName == L"win32" || platformName == L"wingdk" ||
                                   platformName == L"windows" || platformName.starts_with(L"win");

    return isBinariesFolder && isWindowsPlatformFolder;
}

void Util::GetExeInfo()
{
    // In case of working ag version.dll
    // Loading original dll from system

    auto exePath = Util::ExePath();
    auto exeDir = exePath.parent_path();
    auto exePathFilename = exePath.filename().string();
    auto exePathFilenameW = exePath.filename().wstring();
    State::Instance().gameExe = exePathFilename;

    wchar_t sysFolder[MAX_PATH];
    GetSystemDirectory(sysFolder, MAX_PATH);
    std::filesystem::path sysPath(sysFolder);

    auto dll = NtdllProxy::LoadLibraryExW_Ldr(L"version.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

    if (dll == nullptr)
        return;

    auto o_GetFileVersionInfoSizeW = (PFN_GetFileVersionInfoSizeW) GetProcAddress(dll, "GetFileVersionInfoSizeW");
    auto o_GetFileVersionInfoW = (PFN_GetFileVersionInfoW) GetProcAddress(dll, "GetFileVersionInfoW");
    auto o_VerQueryValueW = (PFN_VerQueryValueW) GetProcAddress(dll, "VerQueryValueW");

    if (o_GetFileVersionInfoSizeW == nullptr || o_GetFileVersionInfoW == nullptr || o_VerQueryValueW == nullptr)
        return;

    DWORD handle = 0;
    DWORD versionSize = o_GetFileVersionInfoSizeW(Util::ExePath().c_str(), &handle);
    if (versionSize == 0)
        return;

    std::vector<BYTE> versionData(versionSize);
    if (!o_GetFileVersionInfoW(Util::ExePath().c_str(), handle, versionSize, versionData.data()))
        return;

    struct LANGANDCODEPAGE
    {
        WORD wLanguage;
        WORD wCodePage;
    }* lpTranslate;

    UINT cbTranslate = 0;
    if (!o_VerQueryValueW(versionData.data(), L"\\VarFileInfo\\Translation", (LPVOID*) &lpTranslate, &cbTranslate))
        return;

    auto QueryVersionString = [&](const wchar_t* name) -> std::wstring
    {
        std::wstring query = L"\\StringFileInfo\\" +
                             std::format(L"{:04x}{:04x}", lpTranslate[0].wLanguage, lpTranslate[0].wCodePage) + L"\\" +
                             name;

        LPWSTR value = nullptr;
        UINT size = 0;

        if (o_VerQueryValueW(versionData.data(), query.c_str(), reinterpret_cast<LPVOID*>(&value), &size) && value &&
            size > 0)
        {
            return value;
        }

        return {};
    };

    std::wstring productName = QueryVersionString(L"ProductName");
    std::wstring productVersion = QueryVersionString(L"ProductVersion");
    std::wstring fileVersion = QueryVersionString(L"FileVersion");
    std::wstring legalCopyright = QueryVersionString(L"LegalCopyright");
    std::wstring companyName = QueryVersionString(L"CompanyName");
    std::wstring fileDescription = QueryVersionString(L"FileDescription");

    if (!productName.empty())
    {
        State::Instance().gameName = wstring_to_string(productName);
    }

    if (!productVersion.empty())
    {
        State::Instance().gameVersion = wstring_to_string(productVersion);
    }
    else if (!fileVersion.empty())
    {
        State::Instance().gameVersion = wstring_to_string(fileVersion);
    }

    std::wstring productLower = ToLower(productName);
    std::wstring copyrightLower = ToLower(legalCopyright);
    std::wstring companyLower = ToLower(companyName);
    std::wstring descriptionLower = ToLower(fileDescription);
    std::wstring exeLower = ToLower(exePathFilenameW);

    bool hasUnityFiles =
        std::filesystem::exists(exeDir / L"UnityPlayer.dll") || std::filesystem::exists(exeDir / L"GameAssembly.dll");

    bool isUnity = hasUnityFiles || ContainsAny(productLower, { L"unity" }) ||
                   ContainsAny(companyLower, { L"unity", L"unity technologies" }) ||
                   ContainsAny(copyrightLower, { L"unity", L"unity technologies" }) ||
                   ContainsAny(descriptionLower, { L"unity" });

    if (isUnity)
    {
        State::Instance().gameEngine = GameEngineType::Unity;
        return;
    }

    bool hasUnrealShippingExePattern =
        exeLower.ends_with(L"-win64-shipping.exe") || exeLower.ends_with(L"-wingdk-shipping.exe") ||
        exeLower.ends_with(L"-windows-shipping.exe") || exeLower.ends_with(L"-win64-test.exe") ||
        exeLower.ends_with(L"-win64-debug.exe") || exeLower.ends_with(L"-windows-test.exe") ||
        exeLower.ends_with(L"-windows-debug.exe");

    bool hasUnrealBinariesStructure = HasUnrealBinariesParentStructure(exePath);

    bool isUnreal = ContainsAny(productLower, { L"unreal", L"unreal engine" }) ||
                    ContainsAny(companyLower, { L"epic games", L"epic games, inc." }) ||
                    ContainsAny(copyrightLower, { L"epic games", L"unreal", L"unreal engine" }) ||
                    ContainsAny(descriptionLower, { L"unreal", L"unreal engine" }) || hasUnrealShippingExePattern ||
                    hasUnrealBinariesStructure;

    if (isUnreal)
    {
        State::Instance().gameEngine = GameEngineType::Unreal;
        return;
    }
}

std::filesystem::path Util::DllPath()
{
    static std::filesystem::path dll;

    if (dll.empty())
    {
        wchar_t dllPath[MAX_PATH];
        GetModuleFileNameW(dllModule, dllPath, MAX_PATH);
        dll = std::filesystem::path(dllPath);

        LOG_INFO("{0}", wstring_to_string(dll.wstring()));
    }

    return dll;
}

std::optional<std::filesystem::path> Util::NvngxPath()
{
    // Checking _nvngx.dll / nvngx.dll location from registry based on DLSSTweaks
    // https://github.com/emoose/DLSSTweaks/blob/7ebf418c79670daad60a079c0e7b84096c6a7037/src/ProxyNvngx.cpp#L303
    LOG_INFO("trying to load nvngx from registry path!");

    HKEY regNGXCore;
    LSTATUS ls;
    std::optional<std::filesystem::path> result;

    ls = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", 0, KEY_READ,
                       &regNGXCore);

    if (ls == ERROR_SUCCESS)
    {
        wchar_t regNGXCorePath[260] {};
        DWORD NGXCorePathSize = 260;

        ls = RegQueryValueExW(regNGXCore, L"NGXPath", nullptr, nullptr, (LPBYTE) regNGXCorePath, &NGXCorePathSize);

        if (ls == ERROR_SUCCESS)
        {
            auto path = std::filesystem::path(regNGXCorePath);
            LOG_INFO(L"nvngx registry path: {0}", path.wstring());
            return path;
        }
    }

    return result;
}

double Util::MillisecondsNow()
{
    static LARGE_INTEGER s_frequency;
    static BOOL s_use_qpc = QueryPerformanceFrequency(&s_frequency);
    double milliseconds = 0;

    if (s_use_qpc)
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        milliseconds = double(1000.0 * now.QuadPart) / s_frequency.QuadPart;
    }
    else
    {
        milliseconds = double(GetTickCount64());
    }

    return milliseconds;
}

std::filesystem::path Util::ExePath()
{
    static std::filesystem::path exe;

    if (exe.empty())
    {
        wchar_t exePath[MAX_PATH];
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        exe = std::filesystem::path(exePath);
    }

    return exe;
}

// ReShade checks for "d3d12" in its own name so also accept d3d12-ReShade64.dll
std::filesystem::path Util::ReShadePath()
{
    auto dir = ExePath().parent_path();
    auto rsFile = dir / L"ReShade64.dll";

    if (!std::filesystem::exists(rsFile) && std::filesystem::exists(dir / L"d3d12-ReShade64.dll"))
        rsFile = dir / L"d3d12-ReShade64.dll";

    return rsFile;
}

static BOOL CALLBACK EnumWindowsCallback(HWND handle, LPARAM lParam)
{
    const auto isMainWindow = [handle]()
    { return GetWindow(handle, GW_OWNER) == nullptr && IsWindowVisible(handle) && handle != GetConsoleWindow(); };

    DWORD pID = 0;
    GetWindowThreadProcessId(handle, &pID);

    if (pID != processId || !isMainWindow() || handle == GetConsoleWindow())
        return TRUE;

    *reinterpret_cast<HWND*>(lParam) = handle;

    return FALSE;
}

HWND Util::GetProcessWindow()
{
    HWND hwnd = nullptr;
    EnumWindows(EnumWindowsCallback, reinterpret_cast<LPARAM>(&hwnd));

    if (hwnd == nullptr)
    {
        LOG_DEBUG("EnumWindows returned null using GetForegroundWindow()");
        hwnd = GetForegroundWindow();
    }

    return hwnd;
}

// Overlays and hook libraries use small swapchains, 0 size means the window's client size
bool Util::IsOverlaySwapchain(HWND hwnd, UINT width, UINT height)
{
    RECT rect {};
    bool windowSize = false;
    if ((width == 0 || height == 0) && hwnd != nullptr && GetClientRect(hwnd, &rect))
    {
        windowSize = true;

        if (width == 0)
            width = static_cast<UINT>(rect.right - rect.left);

        if (height == 0)
            height = static_cast<UINT>(rect.bottom - rect.top);
    }

    const bool overlay = (width != 0 && width < 100) || (height != 0 && height < 100);

    // Shows games which create their swapchain on a small window and resize it later
    if (overlay && windowSize)
        LOG_INFO("0 sized swapchain uses window size {}x{}, treating it as overlay", width, height);

    return overlay;
}

static inline std::string LogLastError()
{
    DWORD errorCode = GetLastError();
    LPWSTR errorBuffer = nullptr;
    FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
                  errorCode, 0, (LPWSTR) &errorBuffer, 0, NULL);

    std::string result;

    if (errorBuffer)
    {
        std::wstring errMsg(errorBuffer);
        result =
            std::format("{} ({})", errorCode,
                        wstring_to_string(errMsg).erase(wstring_to_string(errMsg).find_last_not_of("\t\n\v\f\r ") + 1));
        LocalFree(errorBuffer);
    }
    else
    {
        result = std::format("Unknown error ({}).", errorCode);
    }

    return result;
}

bool Util::GetFileVersion(std::wstring dllPath, version_t* fileVersionOut, version_t* productVersionOut)
{
    // Step 1: Get the size of the version information
    DWORD handle = 0;
    DWORD versionSize = GetFileVersionInfoSizeW(dllPath.c_str(), &handle);

    if (versionSize == 0)
    {
        // LOG_ERROR("Failed to get version info size: {0:X}", LogLastError());
        return false;
    }

    // Step 2: Allocate buffer and get the version information
    std::vector<BYTE> versionInfo(versionSize);
    if (!GetFileVersionInfoW(dllPath.c_str(), handle, versionSize, versionInfo.data()))
    {
        // LOG_ERROR("Failed to get version info: {0:X}", LogLastError());
        return false;
    }

    // Step 3: Extract the version information
    VS_FIXEDFILEINFO* fileInfo = nullptr;
    UINT size = 0;
    if (!VerQueryValueW(versionInfo.data(), L"\\", reinterpret_cast<LPVOID*>(&fileInfo), &size))
    {
        // LOG_ERROR("Failed to query version value: {0:X}", LogLastError());
        return false;
    }

    if (fileInfo != nullptr && fileVersionOut != nullptr)
    {
        // Extract major, minor, build, and revision numbers from version information
        DWORD fileVersionMS = fileInfo->dwFileVersionMS;
        DWORD fileVersionLS = fileInfo->dwFileVersionLS;

        fileVersionOut->major = (fileVersionMS >> 16) & 0xffff;
        fileVersionOut->minor = (fileVersionMS >> 0) & 0xffff;
        fileVersionOut->patch = (fileVersionLS >> 16) & 0xffff;
        fileVersionOut->reserved = (fileVersionLS >> 0) & 0xffff;

        if (productVersionOut != nullptr)
        {
            DWORD productVersionMS = fileInfo->dwProductVersionMS;
            DWORD productVersionLS = fileInfo->dwProductVersionLS;

            productVersionOut->major = (productVersionMS >> 16) & 0xffff;
            productVersionOut->minor = (productVersionMS >> 0) & 0xffff;
            productVersionOut->patch = (productVersionLS >> 16) & 0xffff;
            productVersionOut->reserved = (productVersionLS >> 0) & 0xffff;
        }
    }
    else
    {
        LOG_ERROR("No version information found!");
        return false;
    }
    return true;
}

// ProductVersion string from the version resource, falling back to FileVersion
std::string Util::GetFileVersionString(std::wstring dllPath)
{
    DWORD handle = 0;
    DWORD versionSize = GetFileVersionInfoSizeW(dllPath.c_str(), &handle);
    if (versionSize == 0)
        return {};

    std::vector<BYTE> versionInfo(versionSize);
    if (!GetFileVersionInfoW(dllPath.c_str(), handle, versionSize, versionInfo.data()))
        return {};

    struct LANGANDCODEPAGE
    {
        WORD wLanguage;
        WORD wCodePage;
    }* lpTranslate = nullptr;

    UINT cbTranslate = 0;
    if (!VerQueryValueW(versionInfo.data(), L"\\VarFileInfo\\Translation", (LPVOID*) &lpTranslate, &cbTranslate) ||
        cbTranslate < sizeof(LANGANDCODEPAGE))
    {
        return {};
    }

    for (const wchar_t* name : { L"ProductVersion", L"FileVersion" })
    {
        std::wstring query = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\{}", lpTranslate[0].wLanguage,
                                         lpTranslate[0].wCodePage, name);

        LPWSTR value = nullptr;
        UINT size = 0;

        if (VerQueryValueW(versionInfo.data(), query.c_str(), reinterpret_cast<LPVOID*>(&value), &size) && value &&
            size > 1)
        {
            return wstring_to_string(value);
        }
    }

    return {};
}

bool Util::IsSubpath(const std::filesystem::path& path, const std::filesystem::path& base)
{
    auto lowerPath = path.lexically_normal().wstring();
    auto lowerBase = base.lexically_normal().wstring();
    to_lower_in_place(lowerPath);
    to_lower_in_place(lowerBase);

    auto rel = std::filesystem::path(lowerPath).lexically_relative(lowerBase);
    if (rel.empty())
        return false;

    auto first = *rel.begin();
    return first != "." && first != "..";
}

std::optional<std::filesystem::path> Util::FindFilePath(const std::filesystem::path& startDir,
                                                        const std::filesystem::path& fileName)
{
    std::filesystem::path optiPath(Config::Instance()->MainDllPath.value());
    auto normalizedStreamlinePath = (optiPath / L"streamline").lexically_normal();

    // Custom provider dlls use the standard names but are only loaded from their own folders
    auto normalizedCustomPath = (optiPath / L"custom").lexically_normal();

    const bool isDlssgOutput = State::Instance().activeFgOutput == FGOutput::DLSSG;

    // 1) Direct check in startDir
    std::filesystem::path candidate = startDir / fileName;
    if (std::filesystem::exists(candidate) && std::filesystem::is_regular_file(candidate))
    {
        LOG_INFO(L"{} found at {}", fileName.wstring(), candidate.parent_path().wstring());
        return candidate;
    }

    // Helper lambda to perform a Breadth-First Search (shallowest files first)
    auto SearchDirectoryBFS = [&](const std::filesystem::path& root) -> std::optional<std::filesystem::path>
    {
        std::queue<std::filesystem::path> directoriesToSearch;
        directoriesToSearch.push(root);

        while (!directoriesToSearch.empty())
        {
            std::filesystem::path currentDir = directoriesToSearch.front();
            directoriesToSearch.pop();

            std::error_code ec;
            auto dirIterator = std::filesystem::directory_iterator(
                currentDir, std::filesystem::directory_options::skip_permission_denied, ec);

            if (ec)
                continue;

            for (const auto& entry : dirIterator)
            {
                if (entry.is_directory())
                {
                    directoriesToSearch.push(entry.path());
                }
                else if (entry.path().filename() == fileName)
                {
                    auto normalizedPath = entry.path().lexically_normal();
                    if (!IsSubpath(normalizedPath, normalizedCustomPath) &&
                        (isDlssgOutput || !IsSubpath(normalizedPath, normalizedStreamlinePath)))
                    {
                        return entry.path();
                    }
                }
            }
        }
        return std::nullopt;
    };

    // 2) Breadth-First search under startDir
    if (auto foundPath = SearchDirectoryBFS(startDir))
    {
        LOG_INFO(L"{} found at {}", fileName.wstring(), foundPath.value().wstring());
        return foundPath;
    }

    // 3) Unreal-Engine/WinGDK fallback: check for Win64 or WinGDK in parent (and for other special games)
    std::filesystem::path parent = startDir.parent_path().parent_path();
    uint32_t cnt = 0;
    for (const char* folder : { "Win64", "WinGDK", "Win64MasterMasterSteamPGO" })
    {
        if (std::filesystem::exists(parent / folder) && std::filesystem::is_directory(parent / folder))
        {
            // Move up two more levels from 'parent' to reach UE project root, but one level for KCD2
            std::filesystem::path gameRoot;
            if (cnt < 2)
            {
                do
                {
                    // Check one below Win64, old UE games have binaries here
                    gameRoot = parent.parent_path();

                    if (std::filesystem::exists(gameRoot / "Binaries") &&
                        std::filesystem::is_directory(gameRoot / "Binaries"))
                    {
                        gameRoot = gameRoot.parent_path();
                        break;
                    }

                    // Check two below Win64, newer UE games have binaries here
                    gameRoot = gameRoot.parent_path();

                    if (std::filesystem::exists(gameRoot / "Binaries") &&
                        std::filesystem::is_directory(gameRoot / "Binaries"))
                    {
                        gameRoot = gameRoot.parent_path();
                        break;
                    }
                } while (false);
            }
            else
                gameRoot = parent.parent_path();

            // Run Breadth-First Search on the gameRoot fallback
            if (auto foundPath = SearchDirectoryBFS(gameRoot))
            {
                LOG_INFO(L"{} found at {}", fileName.wstring(), foundPath.value().wstring());
                return foundPath;
            }

            // If not found under this folder, break to avoid double-search
            break;
        }

        cnt++;
    }

    // 4) Optional extended search for special games. Search for Plugins and its subdirectories
    if (State::Instance().gameQuirks & GameQuirk::ExtendedSearch)

    {
        std::filesystem::path ancestor = startDir;
        for (uint32_t level = 0; level < 4 && !ancestor.empty(); ++level)
        {
            std::vector<std::filesystem::path> pluginRoots;
            std::error_code ec;
            if (std::filesystem::is_directory(ancestor, ec) && !ec)
            {
                std::filesystem::recursive_directory_iterator it(
                    ancestor, std::filesystem::directory_options::skip_permission_denied, ec);
                const std::filesystem::recursive_directory_iterator end;
                while (!ec && it != end)
                {
                    if (it.depth() >= 5)
                        it.disable_recursion_pending();
                    std::error_code entryEc;
                    if (it->is_directory(entryEc) && !entryEc && it->path().filename() == L"Plugins")
                    {
                        pluginRoots.push_back(it->path());
                        it.disable_recursion_pending();
                    }
                    it.increment(ec);
                }
            }
            for (const auto& pluginRoot : pluginRoots)
            {
                LOG_INFO(L"Extended search: searching at {}", pluginRoot.wstring());
                if (auto foundPath = SearchDirectoryBFS(pluginRoot))
                {
                    LOG_INFO(L"{} found by extended search at {}", fileName.wstring(), foundPath.value().wstring());
                    return foundPath;
                }
            }

            if (!pluginRoots.empty())
                break;
            const auto parentPath = ancestor.parent_path();
            if (parentPath == ancestor)
                break;
            ancestor = parentPath;
        }
    }

    // Not found anywhere
    return std::nullopt;
}

int Util::GetActiveRefreshRate(HWND hwnd)
{
    // Step 1: Get monitor handle
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!hMon)
        return 0;

    // Step 2: Get monitor device name
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);

    if (!GetMonitorInfoW(hMon, &mi))
        return 0;

    // Step 3: Query active display mode
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);

    // Use ENUM_CURRENT_SETTINGS to get ACTUAL active mode
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
        return 0;

    // Note: dmDisplayFrequency may contain 0 or 1 for "unspecified" in rare driver cases.
    return dm.dmDisplayFrequency;
}

Util::MonitorInfo Util::GetMonitorInfoForWindow(HWND hwnd)
{
    MonitorInfo out {};
    out.handle = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

    MONITORINFOEXW mi {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(out.handle, &mi))
    {
        out.x = mi.rcMonitor.left;
        out.y = mi.rcMonitor.top;
        out.width = mi.rcMonitor.right - mi.rcMonitor.left;
        out.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
        out.monitorRect = mi.rcMonitor;
        out.workRect = mi.rcWork;

        wchar_t bufName[32];
        std::wcsncpy(bufName, mi.szDevice, _countof(bufName) - 1);
        bufName[_countof(bufName) - 1] = L'\0';
        out.name = std::wstring(bufName);
    }
    return out;
}

Util::MonitorInfo Util::GetMonitorInfoForOutput(IDXGIOutput* pOutput)
{
    MonitorInfo out {};

    DXGI_OUTPUT_DESC desc {};
    pOutput->GetDesc(&desc);

    out.handle = desc.Monitor;

    MONITORINFOEXW mi {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(out.handle, &mi))
    {
        out.x = mi.rcMonitor.left;
        out.y = mi.rcMonitor.top;
        out.width = mi.rcMonitor.right - mi.rcMonitor.left;
        out.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
        out.monitorRect = mi.rcMonitor;
        out.workRect = mi.rcWork;

        wchar_t bufName[32];
        std::wcsncpy(bufName, mi.szDevice, _countof(bufName) - 1);
        bufName[_countof(bufName) - 1] = L'\0';
        out.name = std::wstring(bufName);
    }
    return out;
}

// ReShade's IID_UnwrappedObject (6.7+) and its D3D12CommandQueue proxy
static constexpr GUID ReShadeUnwrappedObject = {
    0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 }
};
static constexpr GUID ReShadeCommandQueue = {
    0x2c576d2a, 0x0c1c, 0x4d1d, { 0xad, 0x7c, 0xbc, 0x4f, 0xae, 0xc1, 0x5a, 0xbc }
};

// Special K's IWrapDXGISwapChain
static constexpr GUID SpecialKSwapChain = {
    0x24430a12, 0x6e3c, 0x4706, { 0xaf, 0xfa, 0xb3, 0xee, 0xf2, 0xdf, 0x41, 0x02 }
};

static bool HasInterface(IUnknown* pObject, const GUID& riid)
{
    IUnknown* result = nullptr;

    if (pObject->QueryInterface(riid, (void**) &result) != S_OK || result == nullptr)
        return false;

    result->Release();
    return true;
}

void Util::WarnIfProxy(std::string functionName, IUnknown* pObject)
{
    if (pObject == nullptr)
        return;

    if (HasInterface(pObject, ReShadeUnwrappedObject))
        LOG_WARN("{} ReShade proxy found", functionName);
    else if (HasInterface(pObject, ReShadeCommandQueue))
        LOG_WARN("{} ReShade proxy found, ReShade before 6.7 can't be unwrapped", functionName);
    else if (HasInterface(pObject, SpecialKSwapChain))
        LOG_WARN("{} Special K proxy found", functionName);
}

bool Util::IsReShadeQueue(IUnknown* pObject)
{
    return pObject != nullptr && HasInterface(pObject, ReShadeCommandQueue);
}

IUnknown* Util::GetReShadeOriginal(IUnknown* pObject)
{
    IUnknown* original = nullptr;

    if (pObject == nullptr || pObject->QueryInterface(ReShadeUnwrappedObject, (void**) &original) != S_OK)
        return nullptr;

    return original;
}

bool Util::CheckForRealObject(std::string functionName, IUnknown* pObject, IUnknown** ppRealObject)
{
    // Need to check if this is necessary

    if (streamlineRiid.Data1 == 0)
    {
        auto iidResult = IIDFromString(L"{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}", &streamlineRiid);

        if (iidResult != S_OK)
            return false;
    }

    auto qResult = pObject->QueryInterface(streamlineRiid, (void**) ppRealObject);

    if (qResult == S_OK && *ppRealObject != nullptr)
    {
        LOG_INFO("{} Streamline proxy found!", functionName);
        (*ppRealObject)->Release();
        return true;
    }

    return false;
}

void Util::GetDeviceRemovedReason(ID3D11Device* pDevice)
{
    auto reason = pDevice->GetDeviceRemovedReason();

    switch (reason)
    {
    case DXGI_ERROR_DEVICE_HUNG:
        LOG_ERROR("Device removed reason: DXGI_ERROR_DEVICE_HUNG");
        break;

    case DXGI_ERROR_DEVICE_RESET:
        LOG_ERROR("Device removed reason: DXGI_ERROR_DEVICE_RESET");
        break;

    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
        LOG_ERROR("Device removed reason: DXGI_ERROR_DRIVER_INTERNAL_ERROR");
        break;

    case DXGI_ERROR_INVALID_CALL:
        LOG_ERROR("Device removed reason: DXGI_ERROR_INVALID_CALL");
        break;

    case E_OUTOFMEMORY:
        LOG_ERROR("Device removed reason: E_OUTOFMEMORY");
        break;

    case E_FAIL:
        LOG_ERROR("Device removed reason: E_FAIL");
        break;

    default:
        LOG_ERROR("Device removed reason: Unknown ({:X})", reason);
    }
}

static bool DredRequested()
{
    static const bool enabledByEnvironment = []
    {
        wchar_t value[2] {};
        return GetEnvironmentVariableW(L"OPTISCALER_DRED", value, _countof(value)) == 1 && value[0] == L'1';
    }();
    return enabledByEnvironment || Config::Instance()->LogD3D12Dred.value_or_default();
}

void Util::EnableD3D12FaultDiagnostics()
{
    if (!DredRequested())
        return;

    static std::once_flag dredSettings;
    std::call_once(dredSettings,
                   []
                   {
                       auto getInterface = D3d12Proxy::D3D12GetDebugInterface_();
                       if (getInterface == nullptr)
                       {
                           LOG_WARN("DRED D3D12GetDebugInterface is unavailable");
                           return;
                       }

                       ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
                       const auto result = getInterface(IID_PPV_ARGS(&settings));
                       if (FAILED(result) || settings == nullptr)
                       {
                           LOG_WARN("DRED settings failed ({:X})", static_cast<UINT>(result));
                           return;
                       }
                       settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                       settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                       settings->Release();
                       LOG_INFO("DRED armed before D3D12 device creation");
                   });
}

template <class T> static bool ReadDred(const T* address, T& value)
{
    if (address == nullptr)
        return false;
    __try
    {
        value = *address;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static std::string DredName(const char* narrow, const wchar_t* wide)
{
    wchar_t name[97] {};
    for (size_t i = 0; i < std::size(name) - 1; ++i)
    {
        wchar_t character = 0;
        if (wide != nullptr)
        {
            if (!ReadDred(wide + i, character))
                break;
        }
        else
        {
            char byte = 0;
            if (narrow == nullptr || !ReadDred(narrow + i, byte))
                break;
            character = static_cast<unsigned char>(byte);
        }
        if (character == 0)
            break;
        name[i] = character < 32 ? L'?' : character;
    }
    return wstring_to_string(name);
}

static void LogDredAllocations(const char* kind, const D3D12_DRED_ALLOCATION_NODE1* head)
{
    D3D12_DRED_ALLOCATION_NODE1 node {};
    for (UINT i = 0; i < 16 && ReadDred(head, node); ++i, head = node.pNext)
        LOG_ERROR("DRED {} allocation index={} type={} name={}", kind, i, static_cast<UINT>(node.AllocationType),
                  DredName(node.ObjectNameA, node.ObjectNameW));
}

static void ReportD3D12Fault(ID3D12Device* device, HRESULT reason)
{
    if (!DredRequested() || SUCCEEDED(reason))
        return;

    static std::atomic<ID3D12Device*> lastDevice = nullptr;
    if (lastDevice.exchange(device) == device)
        return;

    LOG_ERROR("DRED device={:p} reason=0x{:X} rtssLoaded={} steamOverlayLoaded={}", static_cast<void*>(device),
              static_cast<UINT>(reason), GetModuleHandleW(L"RTSSHooks64.dll") != nullptr,
              GetModuleHandleW(L"gameoverlayrenderer64.dll") != nullptr);
    ID3D12DeviceRemovedExtendedData1* dred = nullptr;
    const auto result = device->QueryInterface(IID_PPV_ARGS(&dred));
    if (FAILED(result) || dred == nullptr)
    {
        LOG_ERROR("DRED device query failed ({:X})", static_cast<UINT>(result));
        return;
    }

    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs {};
    const auto breadcrumbResult = dred->GetAutoBreadcrumbsOutput1(&breadcrumbs);
    LOG_ERROR("DRED breadcrumbs result=0x{:X}", static_cast<UINT>(breadcrumbResult));
    if (SUCCEEDED(breadcrumbResult))
    {
        auto head = breadcrumbs.pHeadAutoBreadcrumbNode;
        D3D12_AUTO_BREADCRUMB_NODE1 node {};
        for (UINT i = 0; i < 64 && ReadDred(head, node); ++i, head = node.pNext)
        {
            UINT completed = 0;
            if (!ReadDred(node.pLastBreadcrumbValue, completed) || completed >= node.BreadcrumbCount)
                continue;
            LOG_ERROR("DRED pending index={} queue={:p} queueName={} list={:p} listName={} completed={} total={}", i,
                      static_cast<void*>(node.pCommandQueue),
                      DredName(node.pCommandQueueDebugNameA, node.pCommandQueueDebugNameW),
                      static_cast<void*>(node.pCommandList),
                      DredName(node.pCommandListDebugNameA, node.pCommandListDebugNameW), completed,
                      node.BreadcrumbCount);
            if (node.pCommandHistory != nullptr)
            {
                const auto start = completed > 3 ? completed - 3 : 0;
                const auto end = completed + std::min(node.BreadcrumbCount - completed, 4u);
                for (UINT op = start; op < end; ++op)
                {
                    D3D12_AUTO_BREADCRUMB_OP operation {};
                    if (!ReadDred(node.pCommandHistory + op, operation))
                        break;
                    LOG_ERROR("DRED command list={:p} index={} op={}", static_cast<void*>(node.pCommandList), op,
                              static_cast<UINT>(operation));
                }
            }
        }
    }

    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault {};
    const auto faultResult = dred->GetPageFaultAllocationOutput1(&fault);
    LOG_ERROR("DRED pageFault result=0x{:X} va=0x{:X}", static_cast<UINT>(faultResult), fault.PageFaultVA);
    if (SUCCEEDED(faultResult))
    {
        LogDredAllocations("live", fault.pHeadExistingAllocationNode);
        LogDredAllocations("recently freed", fault.pHeadRecentFreedAllocationNode);
    }
    dred->Release();
}

void Util::GetDeviceRemovedReason(ID3D12Device* pDevice)
{
    auto reason = pDevice->GetDeviceRemovedReason();
    ReportD3D12Fault(pDevice, reason);

    switch (reason)
    {
    case DXGI_ERROR_DEVICE_HUNG:
        LOG_ERROR("Device removed reason: DXGI_ERROR_DEVICE_HUNG");
        break;

    case DXGI_ERROR_DEVICE_RESET:
        LOG_ERROR("Device removed reason: DXGI_ERROR_DEVICE_RESET");
        break;

    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
        LOG_ERROR("Device removed reason: DXGI_ERROR_DRIVER_INTERNAL_ERROR");
        break;

    case DXGI_ERROR_INVALID_CALL:
        LOG_ERROR("Device removed reason: DXGI_ERROR_INVALID_CALL");
        break;

    case E_OUTOFMEMORY:
        LOG_ERROR("Device removed reason: E_OUTOFMEMORY");
        break;

    case E_FAIL:
        LOG_ERROR("Device removed reason: E_FAIL");
        break;

    default:
        LOG_ERROR("Device removed reason: Unknown ({:X})", (UINT) reason);
    }
}

bool Util::IsDeviceRemoved(ID3D12Device* pDevice)
{
    static std::atomic_bool logged = false;

    if (pDevice == nullptr)
        return false;

    if (SUCCEEDED(pDevice->GetDeviceRemovedReason()))
    {
        logged = false;
        return false;
    }

    if (!logged.exchange(true))
    {
        LOG_ERROR("The D3D12 device is removed, skipping OptiScaler's present work and evaluations on it");
        GetDeviceRemovedReason(pDevice);
    }

    return true;
}

void Util::LoadProxyLibrary(const std::wstring& name, const std::wstring& optiPath, const std::wstring& overridePath,
                            HMODULE* memoryModule, HMODULE* loadedModule)
{
    HMODULE result = nullptr;

    result = KernelBaseProxy::GetModuleHandleW_()(name.c_str());
    if (result != nullptr && result != dllModule)
    {
        LOG_INFO("{} already loaded at memory: {:X}", wstring_to_string(name), (size_t) result);
        *memoryModule = result;
    }
    result = nullptr;

    if (overridePath.size() > 0)
    {
        auto path = std::filesystem::path(overridePath);

        if (std::filesystem::exists(path))
        {
            if (std::filesystem::is_directory(path))
                path = path / name;

            result = NtdllProxy::LoadLibraryExW_Ldr(path.c_str(), NULL, NULL);

            if (result != nullptr && result != dllModule)
            {
                LOG_INFO("{} loaded from override path: {}", wstring_to_string(name), path.string());
                *loadedModule = result;
            }
        }
    }

    if (optiPath.size() > 0 && *loadedModule == nullptr)
    {
        auto path = std::filesystem::path(optiPath);

        if (std::filesystem::exists(path))
        {
            if (std::filesystem::is_directory(path))
                path = path / name;

            result = NtdllProxy::LoadLibraryExW_Ldr(path.c_str(), NULL, NULL);

            if (result != nullptr && result != dllModule)
            {
                LOG_INFO("{} loaded from Opti dll path: {}", wstring_to_string(name), path.string());
                *loadedModule = result;
            }
        }
    }

    if (*loadedModule == nullptr)
    {
        result = NtdllProxy::LoadLibraryExW_Ldr(name.c_str(), NULL, NULL);
        if (result != nullptr && result != dllModule)
        {
            LOG_INFO("{} loaded from system path", wstring_to_string(name));
            *loadedModule = result;
        }
    }

    if (*loadedModule == nullptr)
        LOG_WARN("Can't find {}, returning nullptr!", wstring_to_string(name));
}

std::map<Util::Luid, std::filesystem::path> Util::GetDriverStore()
{
    std::map<Util::Luid, std::filesystem::path> result;

    // Load D3DKMT functions dynamically
    bool libraryLoaded = false;
    HMODULE hGdi32 = KernelBaseProxy::GetModuleHandleW_()(L"Gdi32.dll");

    if (hGdi32 == nullptr)
    {
        hGdi32 = NtdllProxy::LoadLibraryExW_Ldr(L"Gdi32.dll", NULL, 0);
        libraryLoaded = hGdi32 != nullptr;
    }

    if (hGdi32 == nullptr)
    {
        LOG_ERROR("Failed to load Gdi32.dll");
        return result;
    }

    do
    {
        auto o_D3DKMTEnumAdapters =
            (PFN_D3DKMTEnumAdapters) KernelBaseProxy::GetProcAddress_()(hGdi32, "D3DKMTEnumAdapters");
        auto o_D3DKMTQueryAdapterInfo =
            (PFN_D3DKMTQueryAdapterInfo) KernelBaseProxy::GetProcAddress_()(hGdi32, "D3DKMTQueryAdapterInfo");
        auto o_D3DKMTCloseAdapter =
            (PFN_D3DKMTCloseAdapter) KernelBaseProxy::GetProcAddress_()(hGdi32, "D3DKMTCloseAdapter");

        if (o_D3DKMTEnumAdapters == nullptr || o_D3DKMTQueryAdapterInfo == nullptr || o_D3DKMTCloseAdapter == nullptr)
        {
            LOG_ERROR("Failed to resolve D3DKMT functions");
            break;
        }

        D3DKMT_UMDFILENAMEINFO umdFileInfo = {};
        D3DKMT_QUERYADAPTERINFO queryAdapterInfo = {};

        queryAdapterInfo.Type = KMTQAITYPE_UMDRIVERNAME;
        queryAdapterInfo.pPrivateDriverData = &umdFileInfo;
        queryAdapterInfo.PrivateDriverDataSize = sizeof(umdFileInfo);

        D3DKMT_ENUMADAPTERS enumAdapters = {};

        // Query the number of adapters first
        if (o_D3DKMTEnumAdapters(&enumAdapters) != 0)
        {
            LOG_ERROR("Failed to enumerate adapters.");
            break;
        }

        // If there are any adapters, the first one should be in the list
        if (enumAdapters.NumAdapters > 0)
        {
            for (size_t i = 0; i < enumAdapters.NumAdapters; i++)
            {
                D3DKMT_ADAPTERINFO adapter = enumAdapters.Adapters[i];
                queryAdapterInfo.hAdapter = adapter.hAdapter;

                auto hr = o_D3DKMTQueryAdapterInfo(&queryAdapterInfo);

                if (hr != 0)
                    LOG_WARN("Failed to query adapter info {:X}", hr);
                else
                {
                    Util::Luid luid(adapter.AdapterLuid.LowPart, adapter.AdapterLuid.HighPart);
                    result.emplace(std::move(luid), std::filesystem::path(umdFileInfo.UmdFileName).parent_path());
                }

                D3DKMT_CLOSEADAPTER closeAdapter = {};
                closeAdapter.hAdapter = adapter.hAdapter;
                auto closeResult = o_D3DKMTCloseAdapter(&closeAdapter);
                if (closeResult != 0)
                    LOG_ERROR("D3DKMTCloseAdapter error: {:X}", closeResult);
            }
        }
        else
        {
            LOG_ERROR("No adapters found.");
            break;
        }

    } while (false);

    if (libraryLoaded)
        NtdllProxy::FreeLibrary_Ldr(hGdi32);

    return result;
}

uint64_t Util::GetTimestamp()
{
    FILETIME fileTime;
    GetSystemTimePreciseAsFileTime(&fileTime);

    uint64_t time = (static_cast<uint64_t>(fileTime.dwHighDateTime) << 32) | fileTime.dwLowDateTime;

    return time * 100;
}

namespace
{
struct StackSwitch
{
    void (*fn)(void*);
    void* context;
    void* returnFiber;
    size_t remainingKB;
    std::exception_ptr exception;
};

void WINAPI StackSwitchProc(void* param)
{
    auto* call = static_cast<StackSwitch*>(param);

    try
    {
        spdlog::info("Util::RunWithStackHeadroom Only {} KB of stack left, continuing on a bigger one",
                     call->remainingKB);
        call->fn(call->context);
    }
    catch (...)
    {
        call->exception = std::current_exception();
    }

    // A fiber must not return, that would end the thread
    SwitchToFiber(call->returnFiber);
}
} // namespace

void Util::RunWithStackHeadroom(void (*fn)(void*), void* context)
{
    constexpr size_t headroom = 512 * 1024;
    constexpr size_t fiberCommit = 64 * 1024;
    constexpr size_t fiberStack = 2 * 1024 * 1024;

    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);

    const auto sp = reinterpret_cast<ULONG_PTR>(&low);

    // Outside of the registered stack something else is switching stacks, nothing to measure then
    if (sp < low || sp >= high)
    {
        fn(context);
        return;
    }

    ULONG guarantee = 0;
    if (!SetThreadStackGuarantee(&guarantee))
        guarantee = 0;

    // Account for bottom guard/unusable pages and any thread stack guarantee
    const size_t reservedBottom = std::max<size_t>(guarantee, 8 * 1024);
    const size_t remaining = (sp - low > reservedBottom) ? (sp - low - reservedBottom) : 0;

    if (remaining >= headroom)
    {
        fn(context);
        return;
    }

    const bool wasFiber = IsThreadAFiber() != FALSE;
    void* returnFiber = wasFiber ? GetCurrentFiber() : ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
    DWORD error = returnFiber == nullptr ? GetLastError() : ERROR_SUCCESS;

    StackSwitch call { fn, context, returnFiber, remaining / 1024, nullptr };
    void* fiber = returnFiber != nullptr
                      ? CreateFiberEx(fiberCommit, fiberStack, FIBER_FLAG_FLOAT_SWITCH, StackSwitchProc, &call)
                      : nullptr;

    if (fiber == nullptr)
    {
        if (returnFiber != nullptr)
        {
            error = GetLastError();
            if (!wasFiber)
                ConvertFiberToThread();
        }

        LOG_ERROR("Only {} KB of stack left and couldn't switch to a bigger one: {:X}", remaining / 1024, error);
        fn(context);
        return;
    }

    SwitchToFiber(fiber);
    DeleteFiber(fiber);

    if (!wasFiber)
        ConvertFiberToThread();

    if (call.exception)
        std::rethrow_exception(call.exception);
}

void Util::SetFlagEnvVar(const wchar_t* name, bool enabled)
{
    const wchar_t* crtValue = enabled ? L"1" : L"";
    _wputenv_s(name, crtValue);
    SetEnvironmentVariableW(name, enabled ? L"1" : nullptr);

    if (auto ucrt = GetModuleHandleW(L"ucrtbase.dll"))
    {
        if (auto ucrtPutenv = reinterpret_cast<decltype(&_wputenv_s)>(GetProcAddress(ucrt, "_wputenv_s")))
            ucrtPutenv(name, crtValue);
    }
}
