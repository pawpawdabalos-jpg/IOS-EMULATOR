#include "loko2k_subsystems.h"
#include <algorithm>
#include <sstream>
#include <vector>

#ifdef LOKO2K_HAS_VULKAN
#include <vulkan/vulkan.h>
#endif

namespace loko2k {

VulkanDeviceInfo MetalVulkanBackend::probeDeviceInfo() {
    static VulkanDeviceInfo cached{};
    static bool probed = false;
    if (probed) return cached;
    probed = true;

#ifdef LOKO2K_HAS_VULKAN
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LOKO2K";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "LOKO2K-Vulkan";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        return cached;
    }

    uint32_t devCount = 0;
    if (vkEnumeratePhysicalDevices(instance, &devCount, nullptr) == VK_SUCCESS && devCount > 0) {
        std::vector<VkPhysicalDevice> devs(devCount);
        if (vkEnumeratePhysicalDevices(instance, &devCount, devs.data()) == VK_SUCCESS && devCount > 0) {
            VkPhysicalDevice chosen = devs[0];
            VkPhysicalDeviceProperties chosenProps{};
            vkGetPhysicalDeviceProperties(chosen, &chosenProps);
            for (uint32_t i = 1; i < devCount; ++i) {
                VkPhysicalDeviceProperties p{};
                vkGetPhysicalDeviceProperties(devs[i], &p);
                if (chosenProps.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
                    p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                    chosen = devs[i];
                    chosenProps = p;
                }
            }

            VkPhysicalDeviceMemoryProperties memProps{};
            vkGetPhysicalDeviceMemoryProperties(chosen, &memProps);
            uint64_t localBytes = 0;
            for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
                if ((memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
                    localBytes = std::max<uint64_t>(localBytes, memProps.memoryHeaps[i].size);
                }
            }

            VkPhysicalDeviceFeatures feats{};
            vkGetPhysicalDeviceFeatures(chosen, &feats);

            uint32_t qCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qCount, nullptr);
            bool hasGfx = false;
            uint32_t gfxFamilyIdx = 0;
            if (qCount > 0) {
                std::vector<VkQueueFamilyProperties> qf(qCount);
                vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qCount, qf.data());
                for (uint32_t qi = 0; qi < qCount; ++qi) {
                    if ((qf[qi].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
                        hasGfx = true;
                        gfxFamilyIdx = qi;
                        break;
                    }
                }
            }

            cached.ok = true;
            cached.deviceName = chosenProps.deviceName;
            cached.vendorId = chosenProps.vendorID;
            cached.deviceId = chosenProps.deviceID;
            cached.apiMajor = VK_VERSION_MAJOR(chosenProps.apiVersion);
            cached.apiMinor = VK_VERSION_MINOR(chosenProps.apiVersion);
            cached.deviceLocalMemBytes = localBytes;
            cached.maxImageDimension2D = chosenProps.limits.maxImageDimension2D;
            cached.maxBoundDescriptorSets = chosenProps.limits.maxBoundDescriptorSets;
            cached.maxVertexInputAttributes = chosenProps.limits.maxVertexInputAttributes;
            cached.maxColorAttachments = chosenProps.limits.maxColorAttachments;
            cached.graphicsQueueFamilyIndex = gfxFamilyIdx;
            cached.hasGraphicsQueue = hasGfx;
            cached.samplerAnisotropy = (feats.samplerAnisotropy == VK_TRUE);
            cached.astcLdr = (feats.textureCompressionASTC_LDR == VK_TRUE);
            cached.logicOp = (feats.logicOp == VK_TRUE);

            if (hasGfx) {
                const float queuePriority = 1.0f;
                VkDeviceQueueCreateInfo qci{};
                qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
                qci.queueFamilyIndex = gfxFamilyIdx;
                qci.queueCount = 1;
                qci.pQueuePriorities = &queuePriority;

                VkDeviceCreateInfo dci{};
                dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
                dci.queueCreateInfoCount = 1;
                dci.pQueueCreateInfos = &qci;

                VkDevice logicalDevice = VK_NULL_HANDLE;
                const VkResult devRes = vkCreateDevice(chosen, &dci, nullptr, &logicalDevice);
                if (devRes == VK_SUCCESS && logicalDevice != VK_NULL_HANDLE) {
                    cached.logicalDeviceCreated = true;
                    VkQueue gfxQueue = VK_NULL_HANDLE;
                    vkGetDeviceQueue(logicalDevice, gfxFamilyIdx, 0, &gfxQueue);

                    VkCommandPoolCreateInfo pci{};
                    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                    pci.queueFamilyIndex = gfxFamilyIdx;
                    VkCommandPool cmdPool = VK_NULL_HANDLE;
                    if (vkCreateCommandPool(logicalDevice, &pci, nullptr, &cmdPool) == VK_SUCCESS &&
                        cmdPool != VK_NULL_HANDLE) {
                        cached.commandPoolCreated = true;
                        vkDestroyCommandPool(logicalDevice, cmdPool, nullptr);
                    } else {
                        cached.error = "vkCreateCommandPool failed";
                    }
                    vkDestroyDevice(logicalDevice, nullptr);
                } else {
                    cached.error = "vkCreateDevice failed (VkResult=" + std::to_string(static_cast<int>(devRes)) + ")";
                }
            }
        }
    }

    vkDestroyInstance(instance, nullptr);
#endif
    return cached;
}

std::string MetalVulkanBackend::probeVulkan() {
#ifdef LOKO2K_HAS_VULKAN
    const VulkanDeviceInfo info = probeDeviceInfo();
    if (info.ok) {
        std::ostringstream oss;
        oss << info.deviceName
            << " (Vulkan " << info.apiMajor << "." << info.apiMinor
            << ", VRAM " << (info.deviceLocalMemBytes / (1024ULL * 1024ULL)) << " MB"
            << ", maxTex " << info.maxImageDimension2D << "px"
            << ", VkDevice=" << (info.logicalDeviceCreated ? "OK" : "FAIL")
            << ", CmdPool=" << (info.commandPoolCreated ? "OK" : "FAIL")
            << ", ASTC=" << (info.astcLdr ? "YES" : "NO")
            << ", aniso=" << (info.samplerAnisotropy ? "YES" : "NO")
            << ", colorAtt=" << info.maxColorAttachments
            << ", vtxAttr=" << info.maxVertexInputAttributes
            << "). Metal AIR -> SPIR-V shader translator not yet integrated.";
        return oss.str();
    }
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
           ") but physical device probe failed. Metal AIR -> SPIR-V shader translator not yet integrated.";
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
    const VulkanDeviceInfo info = probeDeviceInfo();
    initialized_ = false;
    if (info.ok) {
        outReport = "Vulkan GPU probed OK (" + info.deviceName + " · Vulkan " +
                    std::to_string(info.apiMajor) + "." + std::to_string(info.apiMinor) +
                    " · VkDevice=" + (info.logicalDeviceCreated ? "OK" : "FAIL") +
                    " · CmdPool=" + (info.commandPoolCreated ? "OK" : "FAIL") +
                    " · ASTC=" + (info.astcLdr ? "YES" : "NO") +
                    "), but Metal AIR -> SPIR-V shader translation and Vulkan swapchain rendering are not implemented yet.";
    } else {
        outReport = "Vulkan probe OK, but Metal compatibility layer (MTLDevice, MTLCommandQueue, "
                    "MTLRenderPipelineState, and Metal AIR -> SPIR-V translation) is not implemented yet.";
    }
    return EngineStatus::MetalTranslationMissing;
#endif
}

void MetalVulkanBackend::shutdown() {
    initialized_ = false;
}

} // namespace loko2k
