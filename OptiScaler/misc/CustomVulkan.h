#pragma once

#include "SysUtils.h"

#include "CustomProviders.h"
#include "VulkanRequirements.h"

#include <memory>

// Custom providers that run on the game's Vulkan device can have a vulkan_requirements.ini next to their dll. The game
// creates its device long before they are loaded, so what they need is added to it from there.
// The format is described in plugin_sdk/README.md.
namespace CustomVulkan
{
// The set a provider can't run without. When it can't be enabled, none of the others are
inline constexpr const char* BaseSet = "Base";

struct Provider
{
    std::string name;
    CustomProviders::Kind kind;
    bool selected = false; // In the config
    std::vector<VulkanFeatures::VulkanRequirements> sets;
};

// The ones with a vulkan_requirements.ini, the selected ones first. Doesn't load their dlls, the files are read once.
std::vector<Provider> Providers();

// INSTANCE
// The highest version a set needs
uint32_t ApiVersion(const std::vector<Provider>& providers);

// Extensions the sets need that createInfo doesn't have, only available ones
std::vector<std::string> InstanceExtensions(const std::vector<Provider>& providers,
                                            const VkInstanceCreateInfo& createInfo,
                                            const std::vector<VkExtensionProperties>& available);

// What an instance was created with
struct Instance
{
    uint32_t apiVersion = VK_API_VERSION_1_0;
    std::vector<std::string> extensions;
};

// DEVICE
struct SetState
{
    std::string provider;
    CustomProviders::Kind kind;
    std::string set;
    std::string missing;  // Why it's off, empty when the device has all of it
    bool changes = false; // The device didn't have all of it already
};

// A copy of a VkDeviceCreateInfo with the extensions and features of the sets added. Each set is enabled as a whole or
// not at all, the first ones go before others they exclude. The structs of the original aren't written to: the chain is
// copied up to the first struct with an unknown size, a set that needs a change behind it is off.
class DeviceCreateInfo
{
  public:
    DeviceCreateInfo(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo& original, const Instance& instance,
                     PFN_vkGetPhysicalDeviceFeatures2 getFeatures2, const std::vector<Provider>& providers);
    ~DeviceCreateInfo();

    DeviceCreateInfo(const DeviceCreateInfo&) = delete;
    DeviceCreateInfo& operator=(const DeviceCreateInfo&) = delete;

    const VkDeviceCreateInfo& Info() const;
    const std::vector<SetState>& Sets() const;

    // false when it would be the same device as with the original
    bool Changes() const;

    // The sets, with the ones that aren't already in the original off because the driver refused the device with them
    std::vector<SetState> RefusedSets() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

// The states of all providers on a device of the game, logs them
void DeviceCreated(VkDevice device, std::vector<SetState> sets);
void DeviceDestroyed(VkDevice device);

// What the game's newest device lacks to run the provider, empty when it can or the provider doesn't say what it needs
std::string Missing(const std::string& name, CustomProviders::Kind kind);
} // namespace CustomVulkan
