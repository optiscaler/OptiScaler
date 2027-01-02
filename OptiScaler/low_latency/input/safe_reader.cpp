#include "pch.h"
#include "safe_reader.h"

#include <algorithm>
#include <cstring>

namespace
{

int CopyFilter(DWORD code)
{
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_GUARD_PAGE || code == EXCEPTION_IN_PAGE_ERROR)
        return EXCEPTION_EXECUTE_HANDLER;

    return EXCEPTION_CONTINUE_SEARCH;
}

// Only plain types in here, __try can't be used in a function that unwinds C++ objects. The regions are checked before,
// this only catches memory that the game frees between the check and the copy.
__declspec(noinline) bool GuardedCopy(void* out, const void* source, size_t size)
{
    __try
    {
        std::memcpy(out, source, size);
        return true;
    }
    __except (CopyFilter(GetExceptionCode()))
    {
        return false;
    }
}

} // namespace

void SafeReader::Flush()
{
    regions.clear();
    last = SIZE_MAX;
}

const SafeReader::Region* SafeReader::Query(uintptr_t address)
{
    MEMORY_BASIC_INFORMATION info {};

    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) != sizeof(info))
        return nullptr;

    Region region;
    region.begin = reinterpret_cast<uintptr_t>(info.BaseAddress);
    region.end = region.begin + info.RegionSize;

    if (address < region.begin || address >= region.end)
        return nullptr;

    region.readable =
        info.State == MEM_COMMIT && (info.Protect & ReadableProtection) != 0 && (info.Protect & AvoidedProtection) == 0;

    if (regions.size() >= MaxRegions)
        Flush();

    // Older entries that overlap it describe memory that has changed since
    auto it = std::upper_bound(regions.begin(), regions.end(), region.begin,
                               [](uintptr_t value, const Region& r) { return value < r.begin; });

    if (it != regions.begin() && std::prev(it)->end > region.begin)
        --it;

    auto overlapEnd = it;
    while (overlapEnd != regions.end() && overlapEnd->begin < region.end)
        ++overlapEnd;

    it = regions.erase(it, overlapEnd);
    it = regions.insert(it, region);
    last = static_cast<size_t>(it - regions.begin());

    return &regions[last];
}

const SafeReader::Region* SafeReader::Find(uintptr_t address)
{
    if (last < regions.size() && address >= regions[last].begin && address < regions[last].end)
        return &regions[last];

    auto it = std::upper_bound(regions.begin(), regions.end(), address,
                               [](uintptr_t value, const Region& r) { return value < r.begin; });

    if (it != regions.begin() && address < std::prev(it)->end)
    {
        last = static_cast<size_t>(std::prev(it) - regions.begin());
        return &regions[last];
    }

    return Query(address);
}

bool SafeReader::Read(uintptr_t address, void* out, size_t size)
{
    if (stop != nullptr && stop->load(std::memory_order_relaxed))
        return false;

    if (size == 0)
        return true;

    if (address + size < address)
        return false;

    const ULONGLONG now = GetTickCount64();

    if (now - flushedAt > RegionLifetimeMs)
    {
        Flush();
        flushedAt = now;
    }

    auto target = static_cast<uint8_t*>(out);

    while (size > 0)
    {
        const Region* region = Find(address);

        if (region == nullptr || !region->readable)
            return false;

        const size_t chunk = std::min<size_t>(size, region->end - address);

        if (!GuardedCopy(target, reinterpret_cast<const void*>(address), chunk))
        {
            Flush();
            return false;
        }

        address += chunk;
        target += chunk;
        size -= chunk;
    }

    return true;
}
