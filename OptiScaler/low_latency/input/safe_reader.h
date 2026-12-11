#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <vector>

// Reads of the game's memory that never fault: only memory that VirtualQuery reports as committed and readable is
// copied, and the copy itself is SEH guarded for memory that is freed between the check and the copy. The regions
// are cached per reader (one per thread) and forgotten every RegionLifetimeMs, after a fault, and when too many have
// piled up.
class SafeReader
{
    struct Region
    {
        uintptr_t begin;
        uintptr_t end;
        bool readable;
    };

    static constexpr size_t MaxRegions = 4096;
    static constexpr ULONGLONG RegionLifetimeMs = 250;

    std::vector<Region> regions; // sorted, without overlaps
    size_t last = SIZE_MAX;      // the region of the previous read
    ULONGLONG flushedAt = 0;
    const std::atomic<bool>* stop;

    void Flush();
    const Region* Query(uintptr_t address);
    const Region* Find(uintptr_t address);

  public:
    // A guard page would lose its guard (a thread stack could no longer grow), the others are not readable or device
    // memory
    static constexpr DWORD ReadableProtection = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    static constexpr DWORD AvoidedProtection = PAGE_GUARD | PAGE_NOACCESS | PAGE_NOCACHE | PAGE_WRITECOMBINE;

    // Every read fails once stop is set, so a long walk ends right away
    explicit SafeReader(const std::atomic<bool>* stopFlag) : stop(stopFlag) {}

    bool Read(uintptr_t address, void* out, size_t size);

    // For uecam::Mem
    static bool ReadFn(void* context, uint64_t address, void* out, size_t size)
    {
        return static_cast<SafeReader*>(context)->Read(static_cast<uintptr_t>(address), out, size);
    }
};
