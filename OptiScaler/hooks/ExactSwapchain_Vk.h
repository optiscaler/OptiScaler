#pragma once
#include "SysUtils.h"

#include <vulkan/vulkan.h>

#include <functional>
#include <optional>
#include <vector>

// For games that break when the swapchain has more images than they asked for (GameQuirk::ExactSwapchainImageCount).
// minImageCount is only a minimum: RADV's Mailbox has 4 images, Path of Exile 2 asks for 3 and indexes fixed arrays
// with the image index.
//
// The game gets images of its own then, as many as it asked for, and a present copies the presented one into the
// swapchain's. Each acquire of the game is one of the swapchain, which keeps the pacing and the results the same.
// Swapchains with the right image count are left alone.
//
// The functions return nullopt for swapchains that aren't handled here.
// ponytail: no vkReleaseSwapchainImagesKHR and no images the game binds to the swapchain's memory, a game with the
// quirk that uses them needs both translated here
namespace ExactSwapchain_Vk
{
// Acquires an image of the swapchain itself with the game's parameters, its index goes to the game's pImageIndex
using AcquireFunction = std::function<VkResult()>;

// Call for every new swapchain of the game with the images it has. createInfo is the one it was created from, it needs
// VK_IMAGE_USAGE_TRANSFER_DST_BIT.
void Created(VkDevice device, const VkSwapchainCreateInfoKHR& createInfo, VkSwapchainKHR swapchain,
             const std::vector<VkImage>& swapchainImages);
void Destroyed(VkDevice device, VkSwapchainKHR swapchain);

// Before the device's deferred objects are released
void ReleaseDevice(VkDevice device);

std::optional<VkResult> GetImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pCount, VkImage* pImages);
std::optional<VkResult> Acquire(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, uint32_t* pImageIndex,
                                const AcquireFunction& acquire);

struct Status
{
    uint32_t gameImages = 0; // What the game asked for and got
    uint32_t swapchainImages = 0;
};

// Set while a swapchain of the game is presented through copies, for the menu
std::optional<Status> GetStatus();

// Copies the presented image, the present info then presents the swapchain's one after the copy. Anything but
// VK_SUCCESS is the result of the present, which must not be made.
VkResult Present(VkQueue queue, VkPresentInfoKHR& presentInfo);
} // namespace ExactSwapchain_Vk
