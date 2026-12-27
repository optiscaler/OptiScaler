#pragma once
#include "SysUtils.h"

#include <atomic>

// FG libraries present on threads of their own. Those presents read State's current upscaler, for the menu and the GPU
// times, while the game can release it on another thread. Held for as long as one reads it.
class FeatureInUse
{
  public:
    FeatureInUse()
    {
        users++;
        Own()++;
    }

    ~FeatureInUse()
    {
        Own()--;
        users--;
    }

    FeatureInUse(const FeatureInUse&) = delete;
    FeatureInUse& operator=(const FeatureInUse&) = delete;

    // Between taking the upscaler out of State and destroying it. Presents that start meanwhile don't find it anymore.
    static void WaitUntilUnused()
    {
        // Only for a present that waits for the releasing thread itself
        constexpr ULONGLONG MaxWaitMs = 200;
        const auto start = GetTickCount64();

        std::atomic_thread_fence(std::memory_order_seq_cst);

        while (users > Own())
        {
            if (GetTickCount64() - start > MaxWaitMs)
            {
                LOG_WARN("A present still uses the released upscaler");
                return;
            }

            SwitchToThread();
        }
    }

  private:
    inline static std::atomic<int> users = 0;

    static int& Own()
    {
        static thread_local int own = 0;
        return own;
    }
};
