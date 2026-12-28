#pragma once

// Shared with NativeScaler (src/layer/vulkan_requirements.hpp), so both read the same files. Changes go to both.
//
// What a custom provider needs from the game's Vulkan device, as text, so it is known without loading the dll:
//
//   ; custom/<name>/<kind>/vulkan_requirements.ini
//   [Base]
//   ApiVersion=1.3
//   DeviceExtensions=VK_EXT_descriptor_buffer
//   Features=VkPhysicalDeviceSynchronization2Features::synchronization2
//   Features=VkPhysicalDeviceDescriptorBufferFeaturesEXT::descriptorBuffer
//
//   [FP8 model]
//   ...
//
// A section is a set: a device gets all of it or nothing. Lists are separated by commas, and a key can be there several
// times. Uses nothing else of OptiScaler and doesn't log.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <vulkan/vulkan.h>

namespace VulkanFeatures
{
// A struct for the pNext chain of VkDeviceCreateInfo. All of them have only VkBool32 after sType and pNext
struct VulkanFeatureStruct
{
    const char* name;
    int32_t type; // VkStructureType, may be newer than the headers
    uint32_t first_member, member_count;

    size_t size() const;
    static size_t offset(uint32_t index) { return sizeof(VkBaseOutStructure) + index * sizeof(VkBool32); }
};

struct VulkanFeature
{
    // VkPhysicalDeviceFeatures is the one inside of VkPhysicalDeviceFeatures2, with the sType and offsets of that. A
    // combined struct (VkPhysicalDeviceVulkan12Features...) is only here for the few features that have no other.
    const VulkanFeatureStruct* structure = nullptr;
    uint32_t index = 0;
    // The combined struct that has it too. Only one of the two may be in a chain
    const VulkanFeatureStruct* combined = nullptr;
    uint32_t combined_index = 0;

    std::string name() const; // Struct::member
    bool operator==(const VulkanFeature&) const = default;
};

// By Struct::member. Old names of a struct (...KHR) and the combined ones give the same feature as the current one
std::optional<VulkanFeature> find_vulkan_feature(std::string_view name);
void for_each_vulkan_feature(const std::function<void(const VulkanFeature&)>& each);

struct VulkanRequirements
{
    std::string name; // the section, empty for what is in front of the first one
    uint32_t api_version = VK_API_VERSION_1_0;
    std::vector<std::string> instance_extensions, device_extensions;
    std::vector<VulkanFeature> features;
    // Why this set can't be used: a mistake, or something newer than this version. Nothing of it may be enabled then,
    // the upscaler would take the rest for enabled as well.
    std::string error;
};

// In the order of the text. Names of sections and keys ignore the case, a section that is there twice is one set.
std::vector<VulkanRequirements> parse_vulkan_requirements(std::string_view text);
} // namespace VulkanFeatures
