#include "pch.h"
#include "ThreadNames.h"

// The MSVC debugger's thread naming exception, its THREADNAME_INFO type
static constexpr DWORD SetThreadNameException = 0x406D1388;
static constexpr ULONG_PTR ThreadNameInfoType = 0x1000;

// The name is the game's pointer, a bad one is skipped
static bool CopyName(char* target, size_t size, const char* source)
{
    __try
    {
        size_t i = 0;

        for (; i + 1 < size && source[i] != 0; ++i)
            target[i] = source[i];

        target[i] = 0;
        return i != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

long __stdcall ThreadNames::Handler(EXCEPTION_POINTERS* info)
{
    auto record = info->ExceptionRecord;

    if (record->ExceptionCode != SetThreadNameException || record->NumberParameters < 3 ||
        record->ExceptionInformation[0] != ThreadNameInfoType)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    auto tid = (uint32_t) record->ExceptionInformation[2];

    if (tid == UINT32_MAX)
        tid = GetCurrentThreadId();

    // Taken until the table is full, the last name of a thread wins
    for (size_t n = 0; n < 8; ++n)
    {
        auto& entry = _names[(tid / 4 + n) & (_names.size() - 1)];
        auto current = entry.tid.load();

        if (current != 0 && current != tid)
            continue;

        if (CopyName(entry.name, sizeof(entry.name), (const char*) record->ExceptionInformation[1]))
            entry.tid = tid;

        break;
    }

    // The game's own handler still gets it
    return EXCEPTION_CONTINUE_SEARCH;
}

void ThreadNames::Install()
{
    if (_handler == nullptr)
        _handler = AddVectoredExceptionHandler(1, Handler);
}

void ThreadNames::Uninstall()
{
    if (_handler != nullptr && RemoveVectoredExceptionHandler(_handler))
        _handler = nullptr;
}

std::string ThreadNames::Name(uint32_t tid)
{
    for (size_t n = 0; n < 8; ++n)
    {
        const auto& entry = _names[(tid / 4 + n) & (_names.size() - 1)];

        if (entry.tid == tid)
            return entry.name;
    }

    // Windows 10 1607 and later
    using PFN_GetThreadDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static auto getThreadDescription =
        (PFN_GetThreadDescription) GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetThreadDescription");

    if (getThreadDescription == nullptr)
        return {};

    auto thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);

    if (thread == nullptr)
        return {};

    std::string name;
    PWSTR description = nullptr;

    if (SUCCEEDED(getThreadDescription(thread, &description)) && description != nullptr)
    {
        name = wstring_to_string(description);
        LocalFree(description);
    }

    CloseHandle(thread);
    return name;
}

std::string ThreadNames::Label(uint32_t tid)
{
    auto name = Name(tid);
    return name.empty() ? std::to_string(tid) : std::to_string(tid) + " (" + name + ")";
}
