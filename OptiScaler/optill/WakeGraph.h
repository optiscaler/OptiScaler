#pragma once

#include <array>
#include <atomic>
#include <cstdint>

// Which thread wakes which: SetEvent and ReleaseSemaphore remember who signaled a handle, a signaled wait on it adds
// a waiter <- signaler edge. A thread feeds the frames when the Present thread's wakers lead back to it, e.g. Unreal's
// RHI thread is woken by the render thread, which is woken by the game thread. Only hooked waits are seen, a missing
// path proves nothing. Hooks write lock free, readers scan.
class WakeGraph
{
  public:
    static constexpr uint32_t MaxHops = 3;

    // Hooks, the current thread signaled or was woken by the handle
    static void OnSignal(void* handle)
    {
        auto value = uint64_t(uint32_t(uintptr_t(handle)));
        _signals[SignalSlot(handle)].store((value << 32) | GetCurrentThreadId(), std::memory_order_relaxed);
    }

    static void OnWake(void* handle)
    {
        auto entry = _signals[SignalSlot(handle)].load(std::memory_order_relaxed);

        if (entry >> 32 == uint32_t(uintptr_t(handle)))
            AddEdge(GetCurrentThreadId(), uint32_t(entry));
    }

    // Hops from a thread back through its wakers to another, MaxHops + 1 when there's no path
    static uint32_t Hops(uint32_t from, uint32_t to)
    {
        std::array<uint32_t, 32> frontier { from }, next {};
        uint32_t frontierCount = 1;

        for (uint32_t hops = 0; hops <= MaxHops && frontierCount != 0; ++hops)
        {
            uint32_t nextCount = 0;

            for (uint32_t i = 0; i < frontierCount; ++i)
            {
                if (frontier[i] == to)
                    return hops;

                Wakers(frontier[i], next, nextCount);
            }

            frontier = next;
            frontierCount = nextCount;
        }

        return MaxHops + 1;
    }

  private:
    struct Edge
    {
        std::atomic<uint64_t> key { 0 }; // waiter << 32 | signaler
        std::atomic<uint32_t> count { 0 };
    };

    inline static std::array<std::atomic<uint64_t>, 4096> _signals {}; // handle << 32 | signaler
    inline static std::array<Edge, 1024> _edges {};

    static size_t SignalSlot(void* handle) { return (uintptr_t(handle) >> 2) & (4096 - 1); }

    static void AddEdge(uint32_t waiter, uint32_t signaler)
    {
        if (waiter == signaler || signaler == 0)
            return;

        auto key = (uint64_t(waiter) << 32) | signaler;
        auto hash = key * 0x9e3779b97f4a7c15ull >> 54;

        // A full table drops new edges
        for (size_t n = 0; n < 16; ++n)
        {
            auto& edge = _edges[(hash + n) & (_edges.size() - 1)];
            auto current = edge.key.load(std::memory_order_relaxed);

            if (current == 0 && edge.key.compare_exchange_strong(current, key))
                current = key;

            if (current == key)
            {
                edge.count.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    // Threads behind at least a tenth of a thread's wakes
    static void Wakers(uint32_t waiter, std::array<uint32_t, 32>& out, uint32_t& count)
    {
        uint64_t total = 0;

        for (const auto& edge : _edges)
        {
            if (edge.key.load(std::memory_order_relaxed) >> 32 == waiter)
                total += edge.count.load(std::memory_order_relaxed);
        }

        for (const auto& edge : _edges)
        {
            auto key = edge.key.load(std::memory_order_relaxed);

            if (key >> 32 != waiter || uint64_t(edge.count.load(std::memory_order_relaxed)) * 10 < total ||
                count >= out.size())
            {
                continue;
            }

            auto signaler = uint32_t(key);
            auto known = false;

            for (uint32_t i = 0; i < count; ++i)
                known |= out[i] == signaler;

            if (!known)
                out[count++] = signaler;
        }
    }
};
