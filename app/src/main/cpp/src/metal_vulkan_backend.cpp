#include "loko2k_subsystems.h"
#include <algorithm>
#include <cstring>
#include <sstream>
#include <vector>

#ifdef LOKO2K_HAS_VULKAN
#include <vulkan/vulkan.h>
#endif

namespace loko2k {

namespace {
#ifdef LOKO2K_HAS_VULKAN
bool hasExt(const std::vector<VkExtensionProperties>& exts, const char* target) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, target) == 0) return true;
    }
    return false;
}
#endif
} // namespace

VulkanDeviceInfo MetalVulkanBackend::probeDeviceInfo() {
    static VulkanDeviceInfo cached{};
    static bool probed = false;
    if (probed) return cached;
    probed = true;

#ifdef LOKO2K_HAS_VULKAN
    // Enumerate instance extensions for Android surface / swapchain readiness
    uint32_t instExtCount = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, nullptr) == VK_SUCCESS && instExtCount > 0) {
        std::vector<VkExtensionProperties> instExts(instExtCount);
        if (vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, instExts.data()) == VK_SUCCESS) {
            cached.hasSurfaceExt = hasExt(instExts, VK_KHR_SURFACE_EXTENSION_NAME);
            cached.hasAndroidSurfaceExt = hasExt(instExts, "VK_KHR_android_surface");
        }
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LOKO2K";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "LOKO2K-Vulkan";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_0;

    std::vector<const char*> enabledInstExts;
    if (cached.hasSurfaceExt && cached.hasAndroidSurfaceExt) {
        enabledInstExts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        enabledInstExts.push_back("VK_KHR_android_surface");
    }

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;
    ci.enabledExtensionCount = static_cast<uint32_t>(enabledInstExts.size());
    ci.ppEnabledExtensionNames = enabledInstExts.empty() ? nullptr : enabledInstExts.data();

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

            uint32_t devExtCount = 0;
            if (vkEnumerateDeviceExtensionProperties(chosen, nullptr, &devExtCount, nullptr) == VK_SUCCESS &&
                devExtCount > 0) {
                std::vector<VkExtensionProperties> devExts(devExtCount);
                if (vkEnumerateDeviceExtensionProperties(chosen, nullptr, &devExtCount, devExts.data()) == VK_SUCCESS) {
                    cached.hasSwapchainExt = hasExt(devExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
                }
            }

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
            cached.maxSampledImages = chosenProps.limits.maxPerStageDescriptorSampledImages;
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

                std::vector<const char*> enabledDevExts;
                if (cached.hasSwapchainExt) {
                    enabledDevExts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
                }

                VkDeviceCreateInfo dci{};
                dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
                dci.queueCreateInfoCount = 1;
                dci.pQueueCreateInfos = &qci;
                dci.enabledExtensionCount = static_cast<uint32_t>(enabledDevExts.size());
                dci.ppEnabledExtensionNames = enabledDevExts.empty() ? nullptr : enabledDevExts.data();

                VkDevice logicalDevice = VK_NULL_HANDLE;
                const VkResult devRes = vkCreateDevice(chosen, &dci, nullptr, &logicalDevice);
                if (devRes == VK_SUCCESS && logicalDevice != VK_NULL_HANDLE) {
                    cached.logicalDeviceCreated = true;
                    cached.swapchainDeviceEnabled = cached.hasSwapchainExt;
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

                    // Validate real SPIR-V 1.0 shader module compilation on driver
                    const auto vsWords = buildSpirvPassThroughVertexModule();
                    VkShaderModule vsMod = VK_NULL_HANDLE;
                    if (!vsWords.empty()) {
                        VkShaderModuleCreateInfo vsCi{};
                        vsCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                        vsCi.codeSize = vsWords.size() * sizeof(uint32_t);
                        vsCi.pCode = vsWords.data();
                        if (vkCreateShaderModule(logicalDevice, &vsCi, nullptr, &vsMod) == VK_SUCCESS &&
                            vsMod != VK_NULL_HANDLE) {
                            cached.spirvVertexModuleOk = true;
                        }
                    }

                    const auto fsWords = buildSpirvSolidColorFragmentModule();
                    VkShaderModule fsMod = VK_NULL_HANDLE;
                    if (!fsWords.empty()) {
                        VkShaderModuleCreateInfo fsCi{};
                        fsCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                        fsCi.codeSize = fsWords.size() * sizeof(uint32_t);
                        fsCi.pCode = fsWords.data();
                        if (vkCreateShaderModule(logicalDevice, &fsCi, nullptr, &fsMod) == VK_SUCCESS &&
                            fsMod != VK_NULL_HANDLE) {
                            cached.spirvFragmentModuleOk = true;
                        }
                    }

                    // Validate real offscreen Vulkan RenderPass + GraphicsPipeline creation
                    if (cached.spirvVertexModuleOk && cached.spirvFragmentModuleOk &&
                        vsMod != VK_NULL_HANDLE && fsMod != VK_NULL_HANDLE) {
                        VkAttachmentDescription colorAtt{};
                        colorAtt.format = VK_FORMAT_R8G8B8A8_UNORM;
                        colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
                        colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                        colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        colorAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                        colorAtt.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                        VkAttachmentReference colorRef{};
                        colorRef.attachment = 0;
                        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                        VkSubpassDescription subpass{};
                        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                        subpass.colorAttachmentCount = 1;
                        subpass.pColorAttachments = &colorRef;

                        VkRenderPassCreateInfo rpCi{};
                        rpCi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
                        rpCi.attachmentCount = 1;
                        rpCi.pAttachments = &colorAtt;
                        rpCi.subpassCount = 1;
                        rpCi.pSubpasses = &subpass;

                        VkRenderPass rp = VK_NULL_HANDLE;
                        const VkResult rpRes = vkCreateRenderPass(logicalDevice, &rpCi, nullptr, &rp);
                        if (rpRes == VK_SUCCESS && rp != VK_NULL_HANDLE) {
                            cached.renderPassOk = true;

                            VkPipelineLayoutCreateInfo plCi{};
                            plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                            VkPipelineLayout layout = VK_NULL_HANDLE;
                            const VkResult plRes = vkCreatePipelineLayout(logicalDevice, &plCi, nullptr, &layout);
                            if (plRes == VK_SUCCESS && layout != VK_NULL_HANDLE) {
                                VkPipelineShaderStageCreateInfo stages[2]{};
                                stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                                stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
                                stages[0].module = vsMod;
                                stages[0].pName = "main";
                                stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                                stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                                stages[1].module = fsMod;
                                stages[1].pName = "main";

                                VkPipelineVertexInputStateCreateInfo vi{};
                                vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

                                VkPipelineInputAssemblyStateCreateInfo ia{};
                                ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

                                VkViewport vp{0.0f, 0.0f, 1280.0f, 720.0f, 0.0f, 1.0f};
                                VkRect2D scissor{{0, 0}, {1280, 720}};
                                VkPipelineViewportStateCreateInfo vpState{};
                                vpState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                                vpState.viewportCount = 1;
                                vpState.pViewports = &vp;
                                vpState.scissorCount = 1;
                                vpState.pScissors = &scissor;

                                VkPipelineRasterizationStateCreateInfo rs{};
                                rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                                rs.polygonMode = VK_POLYGON_MODE_FILL;
                                rs.cullMode = VK_CULL_MODE_NONE;
                                rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
                                rs.lineWidth = 1.0f;

                                VkPipelineMultisampleStateCreateInfo ms{};
                                ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

                                VkPipelineColorBlendAttachmentState cba{};
                                cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                                VkPipelineColorBlendStateCreateInfo cb{};
                                cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                                cb.attachmentCount = 1;
                                cb.pAttachments = &cba;

                                VkGraphicsPipelineCreateInfo gpCi{};
                                gpCi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                                gpCi.stageCount = 2;
                                gpCi.pStages = stages;
                                gpCi.pVertexInputState = &vi;
                                gpCi.pInputAssemblyState = &ia;
                                gpCi.pViewportState = &vpState;
                                gpCi.pRasterizationState = &rs;
                                gpCi.pMultisampleState = &ms;
                                gpCi.pColorBlendState = &cb;
                                gpCi.layout = layout;
                                gpCi.renderPass = rp;
                                gpCi.subpass = 0;

                                VkPipeline pipeline = VK_NULL_HANDLE;
                                const VkResult gpRes = vkCreateGraphicsPipelines(
                                    logicalDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &pipeline);
                                if (gpRes == VK_SUCCESS && pipeline != VK_NULL_HANDLE) {
                                    cached.gfxPipelineOk = true;
                                    vkDestroyPipeline(logicalDevice, pipeline, nullptr);
                                } else if (cached.error.empty()) {
                                    cached.error = "vkCreateGraphicsPipelines failed (VkResult=" +
                                                   std::to_string(static_cast<int>(gpRes)) + ")";
                                }
                                vkDestroyPipelineLayout(logicalDevice, layout, nullptr);
                            } else if (cached.error.empty()) {
                                cached.error = "vkCreatePipelineLayout failed (VkResult=" +
                                               std::to_string(static_cast<int>(plRes)) + ")";
                            }
                            vkDestroyRenderPass(logicalDevice, rp, nullptr);
                        } else if (cached.error.empty()) {
                            cached.error = "vkCreateRenderPass failed (VkResult=" +
                                           std::to_string(static_cast<int>(rpRes)) + ")";
                        }
                    }

                    if (vsMod != VK_NULL_HANDLE) {
                        vkDestroyShaderModule(logicalDevice, vsMod, nullptr);
                        vsMod = VK_NULL_HANDLE;
                    }
                    if (fsMod != VK_NULL_HANDLE) {
                        vkDestroyShaderModule(logicalDevice, fsMod, nullptr);
                        fsMod = VK_NULL_HANDLE;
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
