#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>

#include <vulkan/vulkan_core.h>

// Vulkan queues are externally synchronized and the game's own lock isn't reachable from here. Its submits and
// OptiScaler's to the same queue, which can come from different threads, are serialized by this one instead.
class VkQueueLock
{
  public:
    explicit VkQueueLock(VkQueue queue) : _lock(Get(queue)) {}

  private:
    static std::recursive_mutex& Get(VkQueue queue)
    {
        static std::mutex mapMutex;
        static std::unordered_map<VkQueue, std::unique_ptr<std::recursive_mutex>> mutexes;

        std::lock_guard lock(mapMutex);
        auto& mutex = mutexes[queue];

        if (mutex == nullptr)
            mutex = std::make_unique<std::recursive_mutex>();

        return *mutex;
    }

    std::unique_lock<std::recursive_mutex> _lock;
};
