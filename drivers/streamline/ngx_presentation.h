#pragma once

#ifdef STREAMLINE_NGX
#include "core/variant/dictionary.h"
#include "drivers/vulkan/godot_vulkan.h"

namespace NGXPresentation {
Dictionary get_stats();
bool set_mode(const String &p_mode);
bool requested();
bool wants_generation();
void marker(int p_event);
void attach(VkDevice p_device, const VkSwapchainCreateInfoKHR &p_info, VkSwapchainKHR p_chain, bool p_metering);
void detach(VkSwapchainKHR p_chain);
uint64_t submit_id();
VkResult present(VkQueue p_queue, uint32_t p_family, VkPresentInfoKHR &p_info, const VkImage *p_images, unsigned p_count, PFN_vkQueuePresentKHR p_present);
}
#endif

// The vendored Vulkan headers guard the enum entries as beta while the two
// structures are public. Keep their published registry values local here.
#if defined(STREAMLINE_NGX) && !defined(VK_ENABLE_BETA_EXTENSIONS)
constexpr VkStructureType VK_STRUCTURE_TYPE_SET_PRESENT_CONFIG_NV = static_cast<VkStructureType>(1000613000);
constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_METERING_FEATURES_NV = static_cast<VkStructureType>(1000613001);
#endif
