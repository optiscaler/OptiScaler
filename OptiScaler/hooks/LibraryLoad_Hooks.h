#pragma once
#include "SysUtils.h"

#include <atomic>

class LibraryLoadHooks
{
  private:
    static void CheckModulesInMemory();
    static bool StartsWithInsensitive(std::wstring_view str, std::wstring_view prefix);

  public:
    inline static std::atomic<uint32_t> macTypeRejections = 0;

    static HMODULE LoadLibraryCheckW(std::wstring libName, LPCWSTR lpLibFullPath);
    static std::optional<NTSTATUS> FreeLibrary(PVOID library);

    // Call after the original FreeLibrary / LdrUnloadDll returned
    static void AfterFreeLibrary(PVOID library);
    static void AfterLoadLibrary(HMODULE library, std::wstring_view requestedName);
    static void TrackStreamlineLoad(HMODULE library, std::wstring_view requestedName);
    static void ResumeDeferredStreamlineScan();

    static HMODULE LoadNvApi(LPCWSTR requestedName = L"nvapi64.dll");
    static HMODULE LoadNvngxDlss(std::wstring originalPath);

    static bool IsApiSetName(const std::wstring_view& n);
    static bool EndsWithInsensitive(std::wstring_view text, std::wstring_view suffix);
    static bool EndsWithInsensitive(const UNICODE_STRING& text, std::wstring_view suffix);
};
