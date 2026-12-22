#include "loko2k_subsystems.h"

#ifdef LOKO2K_HAS_VULKAN
#include <vulkan/vulkan.h>
#endif

namespace loko2k {

std::string MetalVulkanBackend::probeVulkan() {
#ifdef LOKO2K_HAS_VULKAN
    uint32_t instanceVersion = VK_API_VERSION_1_0;
    auto enumerateVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion")
    );
    if (enumerateVer) {
        enumerateVer(&instanceVersion);
    }
    const uint32_t major = VK_VERSION_MAJOR(instanceVersion);
    const uint32_t minor = VK_VERSION_MINOR(instanceVersion);
    return "Vulkan Loader Present (" + std::to_string(major) + "." + std::to_string(minor) +
           "). Metal AIR -> SPIR-V shader translator not yet integrated.";
#else
    return "Built without Vulkan headers (LOKO2K_HAS_VULKAN undefined).";
#endif
}

EngineStatus MetalVulkanBackend::initialize(const std::string& resolutionScale, std::string& outReport) {
    (void)resolutionScale;
#ifndef LOKO2K_HAS_VULKAN
    outReport = "Vulkan library unavailable at native build time.";
    return EngineStatus::VulkanUnavailable;
#else
    initialized_ = false;
    outReport = "Vulkan probe OK, but Metal compatibility layer (MTLDevice, MTLCommandQueue, "
                "MTLRenderPipelineState, and Metal AIR -> SPIR-V translation) is not implemented yet.";
    return EngineStatus::MetalTranslationMissing;
#endif
}

void MetalVulkanBackend::shutdown() {
    initialized_ = false;
}

} // namespace loko2k
