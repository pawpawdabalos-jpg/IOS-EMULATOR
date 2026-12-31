#include "loko2k_subsystems.h"
#include <algorithm>
#include <cstring>
#include <sstream>
#include <vector>

#ifdef LOKO2K_HAS_VULKAN
#include <vulkan/vulkan.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#include <vulkan/vulkan_android.h>
#endif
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

#ifdef __ANDROID__
struct VulkanRuntimeSwapchain {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue gfxQueue = VK_NULL_HANDLE;
    uint32_t gfxFamily = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{0, 0};
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
    VkSemaphore semImgAvail = VK_NULL_HANDLE;
    VkSemaphore semRenderDone = VK_NULL_HANDLE;
    VkFence inFlight = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers;
    ANativeWindow* window = nullptr;

    void destroySwapchainObjects() {
        if (device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
            for (auto fb : framebuffers) {
                if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(device, fb, nullptr);
            }
            framebuffers.clear();
            for (auto iv : views) {
                if (iv != VK_NULL_HANDLE) vkDestroyImageView(device, iv, nullptr);
            }
            views.clear();
            images.clear();
            if (renderPass != VK_NULL_HANDLE) {
                vkDestroyRenderPass(device, renderPass, nullptr);
                renderPass = VK_NULL_HANDLE;
            }
            if (swapchain != VK_NULL_HANDLE) {
                vkDestroySwapchainKHR(device, swapchain, nullptr);
                swapchain = VK_NULL_HANDLE;
            }
        }
    }

    void destroyAll() {
        destroySwapchainObjects();
        if (device != VK_NULL_HANDLE) {
            if (inFlight != VK_NULL_HANDLE) { vkDestroyFence(device, inFlight, nullptr); inFlight = VK_NULL_HANDLE; }
            if (semImgAvail != VK_NULL_HANDLE) { vkDestroySemaphore(device, semImgAvail, nullptr); semImgAvail = VK_NULL_HANDLE; }
            if (semRenderDone != VK_NULL_HANDLE) { vkDestroySemaphore(device, semRenderDone, nullptr); semRenderDone = VK_NULL_HANDLE; }
            if (cmdPool != VK_NULL_HANDLE) { vkDestroyCommandPool(device, cmdPool, nullptr); cmdPool = VK_NULL_HANDLE; }
            cmdBuf = VK_NULL_HANDLE;
            vkDestroyDevice(device, nullptr);
            device = VK_NULL_HANDLE;
        }
        if (instance != VK_NULL_HANDLE && surface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
        }
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
        physDev = VK_NULL_HANDLE;
        gfxQueue = VK_NULL_HANDLE;
        if (window != nullptr) {
            ANativeWindow_release(window);
            window = nullptr;
        }
    }
};
#endif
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

bool MetalVulkanBackend::attachNativeWindow(void* nativeWindow, std::string& outReport) {
    std::lock_guard<std::mutex> lock(mutex_);
    detachNativeWindowUnlocked();
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (nativeWindow == nullptr) {
        outReport = "ANativeWindow is null";
        swapState_.status = outReport;
        return false;
    }
    ANativeWindow* win = static_cast<ANativeWindow*>(nativeWindow);
    auto* rt = new VulkanRuntimeSwapchain();
    rt->window = win;
    ANativeWindow_acquire(win);

    const char* instExts[] = { VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_android_surface" };
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LOKO2K";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "LOKO2K-Vulkan";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
    if (vkCreateInstance(&ici, nullptr, &rt->instance) != VK_SUCCESS || rt->instance == VK_NULL_HANDLE) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateInstance failed for Android surface";
        swapState_.status = outReport;
        return false;
    }

    VkAndroidSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    sci.window = win;
    if (vkCreateAndroidSurfaceKHR(rt->instance, &sci, nullptr, &rt->surface) != VK_SUCCESS ||
        rt->surface == VK_NULL_HANDLE) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateAndroidSurfaceKHR failed";
        swapState_.status = outReport;
        return false;
    }
    swapState_.hasSurface = true;

    uint32_t devCount = 0;
    if (vkEnumeratePhysicalDevices(rt->instance, &devCount, nullptr) != VK_SUCCESS || devCount == 0) {
        rt->destroyAll();
        delete rt;
        outReport = "No Vulkan physical devices available";
        swapState_.status = outReport;
        return false;
    }
    std::vector<VkPhysicalDevice> devs(devCount);
    vkEnumeratePhysicalDevices(rt->instance, &devCount, devs.data());
    bool foundQueue = false;
    for (auto pd : devs) {
        uint32_t qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, nullptr);
        if (qCount == 0) continue;
        std::vector<VkQueueFamilyProperties> qfs(qCount);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, qfs.data());
        for (uint32_t qi = 0; qi < qCount; ++qi) {
            VkBool32 presentOk = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(pd, qi, rt->surface, &presentOk);
            if ((qfs[qi].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && presentOk == VK_TRUE) {
                rt->physDev = pd;
                rt->gfxFamily = qi;
                foundQueue = true;
                break;
            }
        }
        if (foundQueue) break;
    }
    if (!foundQueue) {
        rt->destroyAll();
        delete rt;
        outReport = "No unified graphics+present queue family found";
        swapState_.status = outReport;
        return false;
    }

    const float qPrio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = rt->gfxFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qPrio;

    const char* devExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = devExts;
    if (vkCreateDevice(rt->physDev, &dci, nullptr, &rt->device) != VK_SUCCESS || rt->device == VK_NULL_HANDLE) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateDevice with VK_KHR_swapchain failed";
        swapState_.status = outReport;
        return false;
    }
    vkGetDeviceQueue(rt->device, rt->gfxFamily, 0, &rt->gfxQueue);

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(rt->physDev, rt->surface, &caps);
    uint32_t fmtCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(rt->physDev, rt->surface, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
    if (fmtCount > 0) vkGetPhysicalDeviceSurfaceFormatsKHR(rt->physDev, rt->surface, &fmtCount, fmts.data());
    VkSurfaceFormatKHR chosenFmt{ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    for (const auto& f : fmts) {
        // Prefer BGRA8Unorm to match NBA 2K26's captured CAMetalLayer pixelFormat=80
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM) {
            chosenFmt = f;
            break;
        }
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM) {
            chosenFmt = f;
        }
    }
    if (fmtCount > 0 && fmts[0].format != VK_FORMAT_UNDEFINED && chosenFmt.format != VK_FORMAT_B8G8R8A8_UNORM) {
        chosenFmt = fmts[0];
    }
    rt->format = chosenFmt.format;

    if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0 && caps.currentExtent.height > 0) {
        rt->extent = caps.currentExtent;
    } else {
        const uint32_t w = static_cast<uint32_t>(std::max(1, ANativeWindow_getWidth(win)));
        const uint32_t h = static_cast<uint32_t>(std::max(1, ANativeWindow_getHeight(win)));
        rt->extent.width = std::max(caps.minImageExtent.width, std::min(caps.maxImageExtent.width, w));
        rt->extent.height = std::max(caps.minImageExtent.height, std::min(caps.maxImageExtent.height, h));
    }

    uint32_t desiredImages = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0 && desiredImages > caps.maxImageCount) {
        desiredImages = caps.maxImageCount;
    }
    VkCompositeAlphaFlagBitsKHR alphaMode = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0) {
        alphaMode = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    }

    VkSwapchainCreateInfoKHR swci{};
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = rt->surface;
    swci.minImageCount = desiredImages;
    swci.imageFormat = chosenFmt.format;
    swci.imageColorSpace = chosenFmt.colorSpace;
    swci.imageExtent = rt->extent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = (caps.currentTransform != 0) ? caps.currentTransform : VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    swci.compositeAlpha = alphaMode;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR; // Universal PowerVR/Mali stability
    swci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(rt->device, &swci, nullptr, &rt->swapchain) != VK_SUCCESS ||
        rt->swapchain == VK_NULL_HANDLE) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateSwapchainKHR failed";
        swapState_.status = outReport;
        return false;
    }

    uint32_t imgCount = 0;
    vkGetSwapchainImagesKHR(rt->device, rt->swapchain, &imgCount, nullptr);
    rt->images.resize(imgCount);
    vkGetSwapchainImagesKHR(rt->device, rt->swapchain, &imgCount, rt->images.data());

    VkAttachmentDescription colorAtt{};
    colorAtt.format = rt->format;
    colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAtt.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference colorRef{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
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
    if (vkCreateRenderPass(rt->device, &rpCi, nullptr, &rt->renderPass) != VK_SUCCESS) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateRenderPass for swapchain failed";
        swapState_.status = outReport;
        return false;
    }

    rt->views.resize(imgCount, VK_NULL_HANDLE);
    rt->framebuffers.resize(imgCount, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < imgCount; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = rt->images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = rt->format;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1;
        ivci.subresourceRange.layerCount = 1;
        if (vkCreateImageView(rt->device, &ivci, nullptr, &rt->views[i]) != VK_SUCCESS) {
            rt->destroyAll();
            delete rt;
            outReport = "vkCreateImageView for swapchain failed";
            swapState_.status = outReport;
            return false;
        }
        VkFramebufferCreateInfo fbci{};
        fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbci.renderPass = rt->renderPass;
        fbci.attachmentCount = 1;
        fbci.pAttachments = &rt->views[i];
        fbci.width = rt->extent.width;
        fbci.height = rt->extent.height;
        fbci.layers = 1;
        if (vkCreateFramebuffer(rt->device, &fbci, nullptr, &rt->framebuffers[i]) != VK_SUCCESS) {
            rt->destroyAll();
            delete rt;
            outReport = "vkCreateFramebuffer for swapchain failed";
            swapState_.status = outReport;
            return false;
        }
    }

    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = rt->gfxFamily;
    if (vkCreateCommandPool(rt->device, &pci, nullptr, &rt->cmdPool) != VK_SUCCESS) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateCommandPool failed";
        swapState_.status = outReport;
        return false;
    }
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = rt->cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(rt->device, &cbai, &rt->cmdBuf);

    VkSemaphoreCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(rt->device, &smci, nullptr, &rt->semImgAvail);
    vkCreateSemaphore(rt->device, &smci, nullptr, &rt->semRenderDone);
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(rt->device, &fci, nullptr, &rt->inFlight);

    vkState_ = rt;
    swapState_.hasSwapchain = true;
    swapState_.width = rt->extent.width;
    swapState_.height = rt->extent.height;
    swapState_.vkFormat = static_cast<uint32_t>(rt->format);
    swapState_.imageCount = imgCount;
    std::ostringstream oss;
    oss << "VkSwapchainKHR READY " << rt->extent.width << "x" << rt->extent.height
        << " fmt=" << static_cast<uint32_t>(rt->format)
        << " images=" << imgCount << " present=FIFO";
    swapState_.status = oss.str();
    outReport = swapState_.status;
    return true;
#else
    (void)nativeWindow;
    outReport = "Android Vulkan headers unavailable at build time";
    swapState_.status = outReport;
    return false;
#endif
}

void MetalVulkanBackend::detachNativeWindowUnlocked() {
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ != nullptr) {
        auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
        rt->destroyAll();
        delete rt;
        vkState_ = nullptr;
    }
#endif
    swapState_ = VulkanSwapchainState{};
}

void MetalVulkanBackend::detachNativeWindow() {
    std::lock_guard<std::mutex> lock(mutex_);
    detachNativeWindowUnlocked();
}

bool MetalVulkanBackend::presentClearFrame(float r, float g, float b, float a, std::string& outError) {
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ == nullptr) {
        outError = "No active VkSwapchainKHR";
        return false;
    }
    auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
    vkWaitForFences(rt->device, 1, &rt->inFlight, VK_TRUE, UINT64_MAX);

    uint32_t imgIdx = 0;
    const VkResult acqRes = vkAcquireNextImageKHR(
        rt->device, rt->swapchain, UINT64_MAX, rt->semImgAvail, VK_NULL_HANDLE, &imgIdx);
    if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR) {
        outError = "vkAcquireNextImageKHR failed (" + std::to_string(static_cast<int>(acqRes)) + ")";
        return false;
    }

    vkResetFences(rt->device, 1, &rt->inFlight);
    vkResetCommandBuffer(rt->cmdBuf, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(rt->cmdBuf, &bi);

    VkClearValue clear{};
    clear.color = {{r, g, b, a}};
    VkRenderPassBeginInfo rpbi{};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = rt->renderPass;
    rpbi.framebuffer = rt->framebuffers[imgIdx];
    rpbi.renderArea = {{0, 0}, rt->extent};
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear;
    vkCmdBeginRenderPass(rt->cmdBuf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(rt->cmdBuf);
    vkEndCommandBuffer(rt->cmdBuf);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &rt->semImgAvail;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &rt->cmdBuf;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rt->semRenderDone;
    const VkResult subRes = vkQueueSubmit(rt->gfxQueue, 1, &si, rt->inFlight);
    if (subRes != VK_SUCCESS) {
        outError = "vkQueueSubmit failed (" + std::to_string(static_cast<int>(subRes)) + ")";
        return false;
    }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rt->semRenderDone;
    pi.swapchainCount = 1;
    pi.pSwapchains = &rt->swapchain;
    pi.pImageIndices = &imgIdx;
    const VkResult preRes = vkQueuePresentKHR(rt->gfxQueue, &pi);
    if (preRes != VK_SUCCESS && preRes != VK_SUBOPTIMAL_KHR) {
        outError = "vkQueuePresentKHR failed (" + std::to_string(static_cast<int>(preRes)) + ")";
        return false;
    }
    swapState_.presentCount++;
    return true;
#else
    (void)r; (void)g; (void)b; (void)a;
    outError = "Vulkan Android swapchain unavailable";
    return false;
#endif
}

bool MetalVulkanBackend::validateSpirvModule(const std::vector<uint32_t>& words, std::string& outError) {
    outError.clear();
    if (words.size() < 5u || words[0] != 0x07230203u) {
        outError = "invalid SPIR-V header";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ == nullptr) {
        outError = "no live VkDevice (swapchain detached)";
        return false;
    }
    auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
    if (rt->device == VK_NULL_HANDLE) {
        outError = "VkDevice is null";
        return false;
    }
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = words.size() * sizeof(uint32_t);
    ci.pCode = words.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    const VkResult res = vkCreateShaderModule(rt->device, &ci, nullptr, &mod);
    if (res != VK_SUCCESS || mod == VK_NULL_HANDLE) {
        outError = "vkCreateShaderModule failed (VkResult=" + std::to_string(static_cast<int>(res)) + ")";
        return false;
    }
    vkDestroyShaderModule(rt->device, mod, nullptr);
    return true;
#else
    outError = "Vulkan unavailable at build time";
    return false;
#endif
}

VulkanSwapchainState MetalVulkanBackend::swapchainState() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return swapState_;
}

void MetalVulkanBackend::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    detachNativeWindowUnlocked();
    initialized_ = false;
}

} // namespace loko2k
