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

#include <unordered_map>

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
struct VkFormatInfo {
    VkFormat vkFmt = VK_FORMAT_UNDEFINED;
    uint32_t blockW = 1u;
    uint32_t blockH = 1u;
    uint32_t bytesPerBlock = 4u;
    bool compressed = false;
    bool srgb = false;
};

VkFormatInfo mapMtlPixelFormat(uint32_t mtlFmt) {
    switch (mtlFmt) {
        case 70u:  return {VK_FORMAT_R8G8B8A8_UNORM, 1u, 1u, 4u, false, false};
        case 71u:  return {VK_FORMAT_R8G8B8A8_SRGB, 1u, 1u, 4u, false, true};
        case 80u:  return {VK_FORMAT_B8G8R8A8_UNORM, 1u, 1u, 4u, false, false};
        case 81u:  return {VK_FORMAT_B8G8R8A8_SRGB, 1u, 1u, 4u, false, true};
        case 186u: return {VK_FORMAT_ASTC_4x4_SRGB_BLOCK, 4u, 4u, 16u, true, true};
        case 192u: return {VK_FORMAT_ASTC_8x5_SRGB_BLOCK, 8u, 5u, 16u, true, true};
        case 193u: return {VK_FORMAT_ASTC_8x6_SRGB_BLOCK, 8u, 6u, 16u, true, true};
        case 194u: return {VK_FORMAT_ASTC_8x8_SRGB_BLOCK, 8u, 8u, 16u, true, true};
        case 195u: return {VK_FORMAT_ASTC_10x5_SRGB_BLOCK, 10u, 5u, 16u, true, true};
        case 204u: return {VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4u, 4u, 16u, true, false};
        case 210u: return {VK_FORMAT_ASTC_8x5_UNORM_BLOCK, 8u, 5u, 16u, true, false};
        case 211u: return {VK_FORMAT_ASTC_8x6_UNORM_BLOCK, 8u, 6u, 16u, true, false};
        case 212u: return {VK_FORMAT_ASTC_8x8_UNORM_BLOCK, 8u, 8u, 16u, true, false};
        case 213u: return {VK_FORMAT_ASTC_10x5_UNORM_BLOCK, 10u, 5u, 16u, true, false};
        default:   return {};
    }
}

bool isVkFormatSrgb(VkFormat fmt) {
    return fmt == VK_FORMAT_R8G8B8A8_SRGB ||
           fmt == VK_FORMAT_B8G8R8A8_SRGB ||
           fmt == VK_FORMAT_ASTC_4x4_SRGB_BLOCK ||
           fmt == VK_FORMAT_ASTC_8x5_SRGB_BLOCK ||
           fmt == VK_FORMAT_ASTC_8x6_SRGB_BLOCK ||
           fmt == VK_FORMAT_ASTC_8x8_SRGB_BLOCK ||
           fmt == VK_FORMAT_ASTC_10x5_SRGB_BLOCK;
}

VkFormat mapMtlVertexFormat(uint32_t mtlFmt) {
    switch (mtlFmt) {
        case 1u:  return VK_FORMAT_R8G8_UINT;            // UChar2
        case 3u:  return VK_FORMAT_R8G8B8A8_UINT;        // UChar4
        case 4u:  return VK_FORMAT_R8G8_SINT;            // Char2
        case 6u:  return VK_FORMAT_R8G8B8A8_SINT;        // Char4
        case 7u:  return VK_FORMAT_R8G8_UNORM;           // UChar2Normalized
        case 9u:  return VK_FORMAT_R8G8B8A8_UNORM;       // UChar4Normalized
        case 10u: return VK_FORMAT_R8G8_SNORM;           // Char2Normalized
        case 12u: return VK_FORMAT_R8G8B8A8_SNORM;       // Char4Normalized
        case 13u: return VK_FORMAT_R16G16_UINT;          // UShort2
        case 15u: return VK_FORMAT_R16G16B16A16_UINT;    // UShort4
        case 16u: return VK_FORMAT_R16G16_SINT;          // Short2
        case 18u: return VK_FORMAT_R16G16B16A16_SINT;    // Short4
        case 19u: return VK_FORMAT_R16G16_UNORM;         // UShort2Normalized
        case 21u: return VK_FORMAT_R16G16B16A16_UNORM;   // UShort4Normalized
        case 22u: return VK_FORMAT_R16G16_SNORM;         // Short2Normalized
        case 24u: return VK_FORMAT_R16G16B16A16_SNORM;   // Short4Normalized
        case 25u: return VK_FORMAT_R16G16_SFLOAT;        // Half2
        case 27u: return VK_FORMAT_R16G16B16A16_SFLOAT;  // Half4
        case 28u: return VK_FORMAT_R32_SFLOAT;           // Float
        case 29u: return VK_FORMAT_R32G32_SFLOAT;        // Float2
        case 30u: return VK_FORMAT_R32G32B32_SFLOAT;     // Float3
        case 31u: return VK_FORMAT_R32G32B32A32_SFLOAT;  // Float4
        case 42u: return VK_FORMAT_B8G8R8A8_UNORM;       // UChar4Normalized_BGRA
        default:  return VK_FORMAT_UNDEFINED;
    }
}

VkBlendFactor mapMtlBlendFactor(uint32_t f) {
    switch (f) {
        case 0u:  return VK_BLEND_FACTOR_ZERO;
        case 1u:  return VK_BLEND_FACTOR_ONE;
        case 2u:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 3u:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 4u:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 5u:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 6u:  return VK_BLEND_FACTOR_DST_COLOR;
        case 7u:  return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 8u:  return VK_BLEND_FACTOR_DST_ALPHA;
        case 9u:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 10u: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default:  return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp mapMtlBlendOp(uint32_t op) {
    switch (op) {
        case 0u: return VK_BLEND_OP_ADD;
        case 1u: return VK_BLEND_OP_SUBTRACT;
        case 2u: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 3u: return VK_BLEND_OP_MIN;
        case 4u: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

uint32_t findMemType(VkPhysicalDevice pd, uint32_t typeBits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0u && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

struct GpuTexture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat vkFormat = VK_FORMAT_UNDEFINED;
    uint32_t width = 0u;
    uint32_t height = 0u;
    bool ownsImage = true;
};

struct GpuPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t vtxStride = 24u;
};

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

    // Shared real graphics pipeline resources
    VkDescriptorSetLayout descLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkSampler defaultSampler = VK_NULL_HANDLE;
    GpuTexture fallbackWhiteTex{};

    VkBuffer vboRing = VK_NULL_HANDLE;
    VkDeviceMemory vboRingMem = VK_NULL_HANDLE;
    uint8_t* vboRingMap = nullptr;
    VkDeviceSize vboRingCap = 4u * 1024u * 1024u;

    VkBuffer uboRing = VK_NULL_HANDLE;
    VkDeviceMemory uboRingMem = VK_NULL_HANDLE;
    uint8_t* uboRingMap = nullptr;
    VkDeviceSize uboRingCap = 512u * 1024u;
    VkDeviceSize minUboAlign = 256u;

    std::unordered_map<uint64_t, GpuTexture> textures;
    std::unordered_map<uint64_t, GpuPipeline> pipelines;

    bool initRenderResources() {
        if (device == VK_NULL_HANDLE || cmdPool == VK_NULL_HANDLE) return false;
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(physDev, &props);
        minUboAlign = std::max<VkDeviceSize>(256u, props.limits.minUniformBufferOffsetAlignment);

        // Unified DescriptorSet 0 layout matching lowered AIR shaders
        VkDescriptorSetLayoutBinding bindings[8]{};
        auto setBind = [&](size_t i, uint32_t slot, VkDescriptorType ty) {
            bindings[i].binding = slot;
            bindings[i].descriptorType = ty;
            bindings[i].descriptorCount = 1u;
            bindings[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        };
        setBind(0u, 0u,  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        setBind(1u, 1u,  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        setBind(2u, 10u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        setBind(3u, 11u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        setBind(4u, 12u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        setBind(5u, 13u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        setBind(6u, 16u, VK_DESCRIPTOR_TYPE_SAMPLER);
        setBind(7u, 17u, VK_DESCRIPTOR_TYPE_SAMPLER);

        VkDescriptorSetLayoutCreateInfo dslCi{};
        dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslCi.bindingCount = 8u;
        dslCi.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(device, &dslCi, nullptr, &descLayout) != VK_SUCCESS) return false;

        VkPipelineLayoutCreateInfo plCi{};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1u;
        plCi.pSetLayouts = &descLayout;
        if (vkCreatePipelineLayout(device, &plCi, nullptr, &pipeLayout) != VK_SUCCESS) return false;

        VkDescriptorPoolSize pSizes[3]{};
        pSizes[0] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512u};
        pSizes[1] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1024u};
        pSizes[2] = {VK_DESCRIPTOR_TYPE_SAMPLER, 512u};
        VkDescriptorPoolCreateInfo dpCi{};
        dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpCi.maxSets = 256u;
        dpCi.poolSizeCount = 3u;
        dpCi.pPoolSizes = pSizes;
        if (vkCreateDescriptorPool(device, &dpCi, nullptr, &descPool) != VK_SUCCESS) return false;

        VkSamplerCreateInfo spCi{};
        spCi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        spCi.magFilter = VK_FILTER_LINEAR;
        spCi.minFilter = VK_FILTER_LINEAR;
        spCi.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        spCi.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        spCi.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        spCi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        spCi.maxLod = 1.0f;
        if (vkCreateSampler(device, &spCi, nullptr, &defaultSampler) != VK_SUCCESS) return false;

        // Allocate dynamic VBO ring
        auto makeRing = [&](VkDeviceSize sz, VkBufferUsageFlags usage, VkBuffer& buf, VkDeviceMemory& mem, uint8_t*& mapPtr) -> bool {
            VkBufferCreateInfo bci{};
            bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bci.size = sz;
            bci.usage = usage;
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if (vkCreateBuffer(device, &bci, nullptr, &buf) != VK_SUCCESS) return false;
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(device, buf, &mr);
            const uint32_t mt = findMemType(physDev, mr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (mt == UINT32_MAX) return false;
            VkMemoryAllocateInfo mai{};
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = mt;
            if (vkAllocateMemory(device, &mai, nullptr, &mem) != VK_SUCCESS) return false;
            if (vkBindBufferMemory(device, buf, mem, 0u) != VK_SUCCESS) return false;
            void* mapped = nullptr;
            if (vkMapMemory(device, mem, 0u, sz, 0u, &mapped) != VK_SUCCESS || !mapped) return false;
            mapPtr = static_cast<uint8_t*>(mapped);
            std::memset(mapPtr, 0, static_cast<size_t>(sz));
            return true;
        };

        if (!makeRing(vboRingCap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vboRing, vboRingMem, vboRingMap)) return false;
        if (!makeRing(uboRingCap, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, uboRing, uboRingMem, uboRingMap)) return false;

        // Upload 1x1 opaque white RGBA8 fallback texture
        const uint8_t white[4] = {255u, 255u, 255u, 255u};
        std::string ferr;
        return uploadTexInternal(fallbackWhiteTex, 1u, 1u, mapMtlPixelFormat(70u), white, 4u, 4u, ferr);
    }

    bool uploadTexInternal(
        GpuTexture& dst,
        uint32_t w,
        uint32_t h,
        const VkFormatInfo& fi,
        const uint8_t* pixels,
        size_t dataBytes,
        uint32_t bytesPerRow,
        std::string& outErr
    ) {
        if (device == VK_NULL_HANDLE || gfxQueue == VK_NULL_HANDLE || cmdPool == VK_NULL_HANDLE) {
            outErr = "device not ready";
            return false;
        }
        if (fi.vkFmt == VK_FORMAT_UNDEFINED || w == 0u || h == 0u || !pixels || dataBytes == 0u) {
            outErr = "invalid texture args";
            return false;
        }

        // Create transient staging buffer
        VkBuffer stBuf = VK_NULL_HANDLE;
        VkDeviceMemory stMem = VK_NULL_HANDLE;
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = dataBytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &bci, nullptr, &stBuf) != VK_SUCCESS) {
            outErr = "staging vkCreateBuffer failed";
            return false;
        }
        VkMemoryRequirements smr{};
        vkGetBufferMemoryRequirements(device, stBuf, &smr);
        const uint32_t smt = findMemType(physDev, smr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (smt == UINT32_MAX) {
            vkDestroyBuffer(device, stBuf, nullptr);
            outErr = "no host-visible staging memory";
            return false;
        }
        VkMemoryAllocateInfo smai{};
        smai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        smai.allocationSize = smr.size;
        smai.memoryTypeIndex = smt;
        if (vkAllocateMemory(device, &smai, nullptr, &stMem) != VK_SUCCESS) {
            vkDestroyBuffer(device, stBuf, nullptr);
            outErr = "staging vkAllocateMemory failed";
            return false;
        }
        vkBindBufferMemory(device, stBuf, stMem, 0u);
        void* mapped = nullptr;
        if (vkMapMemory(device, stMem, 0u, dataBytes, 0u, &mapped) != VK_SUCCESS || !mapped) {
            vkDestroyBuffer(device, stBuf, nullptr);
            vkFreeMemory(device, stMem, nullptr);
            outErr = "staging vkMapMemory failed";
            return false;
        }
        std::memcpy(mapped, pixels, dataBytes);
        vkUnmapMemory(device, stMem);

        if (dst.image == VK_NULL_HANDLE) {
            VkImageCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = fi.vkFmt;
            ici.extent = {w, h, 1u};
            ici.mipLevels = 1u;
            ici.arrayLayers = 1u;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkResult ir = vkCreateImage(device, &ici, nullptr, &dst.image);
            if (ir != VK_SUCCESS) {
                // Retry without MUTABLE_FORMAT_BIT on strict ASTC drivers
                ici.flags = 0u;
                ir = vkCreateImage(device, &ici, nullptr, &dst.image);
            }
            if (ir != VK_SUCCESS || dst.image == VK_NULL_HANDLE) {
                vkDestroyBuffer(device, stBuf, nullptr);
                vkFreeMemory(device, stMem, nullptr);
                outErr = "vkCreateImage failed (VkResult=" + std::to_string(static_cast<int>(ir)) + ")";
                return false;
            }
            VkMemoryRequirements imr{};
            vkGetImageMemoryRequirements(device, dst.image, &imr);
            uint32_t imt = findMemType(physDev, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (imt == UINT32_MAX) imt = findMemType(physDev, imr.memoryTypeBits, 0u);
            if (imt == UINT32_MAX) {
                vkDestroyImage(device, dst.image, nullptr);
                dst.image = VK_NULL_HANDLE;
                vkDestroyBuffer(device, stBuf, nullptr);
                vkFreeMemory(device, stMem, nullptr);
                outErr = "no image memory type";
                return false;
            }
            VkMemoryAllocateInfo imai{};
            imai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            imai.allocationSize = imr.size;
            imai.memoryTypeIndex = imt;
            if (vkAllocateMemory(device, &imai, nullptr, &dst.memory) != VK_SUCCESS) {
                vkDestroyImage(device, dst.image, nullptr);
                dst.image = VK_NULL_HANDLE;
                vkDestroyBuffer(device, stBuf, nullptr);
                vkFreeMemory(device, stMem, nullptr);
                outErr = "image vkAllocateMemory failed";
                return false;
            }
            vkBindImageMemory(device, dst.image, dst.memory, 0u);
            dst.vkFormat = fi.vkFmt;
            dst.width = w;
            dst.height = h;
            dst.ownsImage = true;

            VkImageViewCreateInfo ivci{};
            ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.image = dst.image;
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = fi.vkFmt;
            ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ivci.subresourceRange.levelCount = 1u;
            ivci.subresourceRange.layerCount = 1u;
            if (vkCreateImageView(device, &ivci, nullptr, &dst.view) != VK_SUCCESS) {
                outErr = "texture vkCreateImageView failed";
                vkDestroyBuffer(device, stBuf, nullptr);
                vkFreeMemory(device, stMem, nullptr);
                return false;
            }
        }

        // One-shot command buffer for layout transition + copy
        VkCommandBuffer tmpCmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        if (vkAllocateCommandBuffers(device, &cbai, &tmpCmd) != VK_SUCCESS) {
            vkDestroyBuffer(device, stBuf, nullptr);
            vkFreeMemory(device, stMem, nullptr);
            outErr = "vkAllocateCommandBuffers failed";
            return false;
        }
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(tmpCmd, &bi);

        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = dst.image;
        b1.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        b1.srcAccessMask = 0u;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(tmpCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &b1);

        VkBufferImageCopy reg{};
        reg.bufferOffset = 0u;
        if (!fi.compressed && bytesPerRow > 0u && bytesPerRow != w * fi.bytesPerBlock && (bytesPerRow % fi.bytesPerBlock) == 0u) {
            reg.bufferRowLength = bytesPerRow / fi.bytesPerBlock;
        } else {
            reg.bufferRowLength = 0u; // tightly packed
        }
        reg.bufferImageHeight = 0u;
        reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        reg.imageOffset = {0, 0, 0};
        reg.imageExtent = {w, h, 1u};
        vkCmdCopyBufferToImage(tmpCmd, stBuf, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &reg);

        VkImageMemoryBarrier b2{};
        b2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2.image = dst.image;
        b2.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(tmpCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &b2);

        vkEndCommandBuffer(tmpCmd);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &tmpCmd;
        const VkResult subRes = vkQueueSubmit(gfxQueue, 1u, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(gfxQueue);
        vkFreeCommandBuffers(device, cmdPool, 1u, &tmpCmd);
        vkDestroyBuffer(device, stBuf, nullptr);
        vkFreeMemory(device, stMem, nullptr);
        if (subRes != VK_SUCCESS) {
            outErr = "texture upload submit failed (" + std::to_string(static_cast<int>(subRes)) + ")";
            return false;
        }
        return true;
    }

    void destroyRenderResources() {
        if (device == VK_NULL_HANDLE) return;
        vkDeviceWaitIdle(device);
        for (auto& kv : pipelines) {
            if (kv.second.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, kv.second.pipeline, nullptr);
        }
        pipelines.clear();
        for (auto& kv : textures) {
            if (kv.second.view != VK_NULL_HANDLE) vkDestroyImageView(device, kv.second.view, nullptr);
            if (kv.second.ownsImage) {
                if (kv.second.image != VK_NULL_HANDLE) vkDestroyImage(device, kv.second.image, nullptr);
                if (kv.second.memory != VK_NULL_HANDLE) vkFreeMemory(device, kv.second.memory, nullptr);
            }
        }
        textures.clear();
        if (fallbackWhiteTex.view != VK_NULL_HANDLE) { vkDestroyImageView(device, fallbackWhiteTex.view, nullptr); fallbackWhiteTex.view = VK_NULL_HANDLE; }
        if (fallbackWhiteTex.image != VK_NULL_HANDLE) { vkDestroyImage(device, fallbackWhiteTex.image, nullptr); fallbackWhiteTex.image = VK_NULL_HANDLE; }
        if (fallbackWhiteTex.memory != VK_NULL_HANDLE) { vkFreeMemory(device, fallbackWhiteTex.memory, nullptr); fallbackWhiteTex.memory = VK_NULL_HANDLE; }
        if (vboRingMap != nullptr && vboRingMem != VK_NULL_HANDLE) { vkUnmapMemory(device, vboRingMem); vboRingMap = nullptr; }
        if (vboRing != VK_NULL_HANDLE) { vkDestroyBuffer(device, vboRing, nullptr); vboRing = VK_NULL_HANDLE; }
        if (vboRingMem != VK_NULL_HANDLE) { vkFreeMemory(device, vboRingMem, nullptr); vboRingMem = VK_NULL_HANDLE; }
        if (uboRingMap != nullptr && uboRingMem != VK_NULL_HANDLE) { vkUnmapMemory(device, uboRingMem); uboRingMap = nullptr; }
        if (uboRing != VK_NULL_HANDLE) { vkDestroyBuffer(device, uboRing, nullptr); uboRing = VK_NULL_HANDLE; }
        if (uboRingMem != VK_NULL_HANDLE) { vkFreeMemory(device, uboRingMem, nullptr); uboRingMem = VK_NULL_HANDLE; }
        if (defaultSampler != VK_NULL_HANDLE) { vkDestroySampler(device, defaultSampler, nullptr); defaultSampler = VK_NULL_HANDLE; }
        if (descPool != VK_NULL_HANDLE) { vkDestroyDescriptorPool(device, descPool, nullptr); descPool = VK_NULL_HANDLE; }
        if (pipeLayout != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device, pipeLayout, nullptr); pipeLayout = VK_NULL_HANDLE; }
        if (descLayout != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(device, descLayout, nullptr); descLayout = VK_NULL_HANDLE; }
    }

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
        destroyRenderResources();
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
            << "). UI/2D AIR -> SPIR-V draw pipeline active; full 3D lowering pending.";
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
           ") but physical device probe failed. Full Metal compatibility pending.";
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
        outReport = "Vulkan GPU ready (" + info.deviceName + " · Vulkan " +
                    std::to_string(info.apiMajor) + "." + std::to_string(info.apiMinor) +
                    " · VkDevice=" + (info.logicalDeviceCreated ? "OK" : "FAIL") +
                    " · CmdPool=" + (info.commandPoolCreated ? "OK" : "FAIL") +
                    " · ASTC=" + (info.astcLdr ? "YES" : "NO") +
                    "). Live swapchain & UI/2D AIR -> SPIR-V draw pipeline active; full 3D shaders and remaining iOS frameworks still in progress.";
    } else {
        outReport = "Vulkan probe failed; Metal compatibility layer and swapchain rendering are still in progress.";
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

    const uint32_t winW = static_cast<uint32_t>(std::max(1, ANativeWindow_getWidth(win)));
    const uint32_t winH = static_cast<uint32_t>(std::max(1, ANativeWindow_getHeight(win)));
    const bool identitySupported =
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0 ||
        caps.supportedTransforms == 0;
    const VkSurfaceTransformFlagBitsKHR desiredTransform =
        identitySupported
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : ((caps.currentTransform != 0) ? caps.currentTransform : VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);

    auto pickExtentFor = [&](VkSurfaceTransformFlagBitsKHR xform) -> VkExtent2D {
        const bool wantWinSpace = (xform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
        const bool curExtValid =
            (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0 && caps.currentExtent.height > 0);
        const bool sameOrient =
            curExtValid && ((caps.currentExtent.width >= caps.currentExtent.height) == (winW >= winH));
        if (curExtValid && (!wantWinSpace || sameOrient)) {
            return caps.currentExtent;
        }
        VkExtent2D e{};
        e.width = std::max(caps.minImageExtent.width, std::min(caps.maxImageExtent.width, winW));
        e.height = std::max(caps.minImageExtent.height, std::min(caps.maxImageExtent.height, winH));
        return e;
    };

    uint32_t desiredImages = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0 && desiredImages > caps.maxImageCount) {
        desiredImages = caps.maxImageCount;
    }
    VkCompositeAlphaFlagBitsKHR alphaMode = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0) {
        alphaMode = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    }

    VkSurfaceTransformFlagBitsKHR chosenTransform = desiredTransform;
    rt->extent = pickExtentFor(chosenTransform);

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
    swci.preTransform = chosenTransform;
    swci.compositeAlpha = alphaMode;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR; // Universal PowerVR/Mali stability
    swci.clipped = VK_TRUE;

    VkResult swRes = vkCreateSwapchainKHR(rt->device, &swci, nullptr, &rt->swapchain);
    if ((swRes != VK_SUCCESS || rt->swapchain == VK_NULL_HANDLE) &&
        chosenTransform != caps.currentTransform && caps.currentTransform != 0) {
        // Fallback if the driver rejects IDENTITY on a rotated surface.
        chosenTransform = caps.currentTransform;
        rt->extent = pickExtentFor(chosenTransform);
        swci.preTransform = chosenTransform;
        swci.imageExtent = rt->extent;
        swRes = vkCreateSwapchainKHR(rt->device, &swci, nullptr, &rt->swapchain);
    }
    if (swRes != VK_SUCCESS || rt->swapchain == VK_NULL_HANDLE) {
        rt->destroyAll();
        delete rt;
        outReport = "vkCreateSwapchainKHR failed (" + std::to_string(static_cast<int>(swRes)) + ")";
        swapState_.status = outReport;
        return false;
    }
    const uint32_t chosenPreTransformBits = static_cast<uint32_t>(chosenTransform);
    const uint32_t currentTransformBits = static_cast<uint32_t>(caps.currentTransform);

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

    const bool resReady = rt->initRenderResources();

    vkState_ = rt;
    swapState_.hasSwapchain = true;
    swapState_.width = rt->extent.width;
    swapState_.height = rt->extent.height;
    swapState_.vkFormat = static_cast<uint32_t>(rt->format);
    swapState_.imageCount = imgCount;
    std::ostringstream oss;
    oss << "VkSwapchainKHR READY " << rt->extent.width << "x" << rt->extent.height
        << " fmt=" << static_cast<uint32_t>(rt->format)
        << " images=" << imgCount << " present=FIFO"
        << " preT=" << chosenPreTransformBits << " curT=" << currentTransformBits
        << " gfxRes=" << (resReady ? "OK" : "FAIL");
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
    pendingDraws_.clear();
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

bool MetalVulkanBackend::uploadTexture2D(
    uint64_t texHandle,
    uint32_t width,
    uint32_t height,
    uint32_t mtlFormat,
    uint32_t mipLevel,
    const uint8_t* pixels,
    size_t dataBytes,
    uint32_t bytesPerRow,
    std::string& outError
) {
    outError.clear();
    if (mipLevel != 0u) return true; // Base level only for initial real render pass
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ == nullptr) {
        outError = "no live VkDevice";
        return false;
    }
    auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
    const VkFormatInfo fi = mapMtlPixelFormat(mtlFormat);
    if (fi.vkFmt == VK_FORMAT_UNDEFINED) {
        outError = "unsupported mtlFormat=" + std::to_string(mtlFormat);
        return false;
    }
    if (rt->textures.size() >= 64u && rt->textures.find(texHandle) == rt->textures.end()) {
        outError = "texture cache limit reached";
        return false;
    }
    GpuTexture& tex = rt->textures[texHandle];
    return rt->uploadTexInternal(tex, width, height, fi, pixels, dataBytes, bytesPerRow, outError);
#else
    (void)texHandle; (void)width; (void)height; (void)mtlFormat;
    (void)pixels; (void)dataBytes; (void)bytesPerRow;
    outError = "Vulkan unavailable";
    return false;
#endif
}

bool MetalVulkanBackend::createTextureView(
    uint64_t viewHandle,
    uint64_t parentHandle,
    uint32_t mtlFormat,
    std::string& outError
) {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ == nullptr) {
        outError = "no live VkDevice";
        return false;
    }
    auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
    auto it = rt->textures.find(parentHandle);
    if (it == rt->textures.end() || it->second.image == VK_NULL_HANDLE) {
        outError = "parent texture not uploaded";
        return false;
    }
    const GpuTexture& parent = it->second;
    const VkFormatInfo reqFi = mapMtlPixelFormat(mtlFormat);
    VkFormat targetFmt = (reqFi.vkFmt != VK_FORMAT_UNDEFINED) ? reqFi.vkFmt : parent.vkFormat;
    // On UNORM swapchain (fmt=37), keep UNORM view for sRGB-viewed ASTC/RGBA textures
    // so sRGB splash pixels display with accurate brightness without double gamma shift.
    if (!isVkFormatSrgb(rt->format) && isVkFormatSrgb(targetFmt) && !isVkFormatSrgb(parent.vkFormat)) {
        targetFmt = parent.vkFormat;
    }
    if (rt->textures.size() >= 128u && rt->textures.find(viewHandle) == rt->textures.end()) {
        outError = "texture view cache limit";
        return false;
    }
    auto oldIt = rt->textures.find(viewHandle);
    if (oldIt != rt->textures.end() && oldIt->second.view != VK_NULL_HANDLE) {
        vkDestroyImageView(rt->device, oldIt->second.view, nullptr);
        if (oldIt->second.ownsImage) {
            if (oldIt->second.image != VK_NULL_HANDLE) vkDestroyImage(rt->device, oldIt->second.image, nullptr);
            if (oldIt->second.memory != VK_NULL_HANDLE) vkFreeMemory(rt->device, oldIt->second.memory, nullptr);
        }
    }
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = parent.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = targetFmt;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = 1u;
    VkImageView newView = VK_NULL_HANDLE;
    if (vkCreateImageView(rt->device, &ivci, nullptr, &newView) != VK_SUCCESS || newView == VK_NULL_HANDLE) {
        // Fall back to parent format view on strict drivers
        ivci.format = parent.vkFormat;
        if (vkCreateImageView(rt->device, &ivci, nullptr, &newView) != VK_SUCCESS || newView == VK_NULL_HANDLE) {
            outError = "view vkCreateImageView failed";
            return false;
        }
        targetFmt = parent.vkFormat;
    }
    GpuTexture vTex{};
    vTex.image = parent.image;
    vTex.view = newView;
    vTex.vkFormat = targetFmt;
    vTex.width = parent.width;
    vTex.height = parent.height;
    vTex.ownsImage = false;
    rt->textures[viewHandle] = vTex;
    return true;
#else
    (void)viewHandle; (void)parentHandle; (void)mtlFormat;
    outError = "Vulkan unavailable";
    return false;
#endif
}

bool MetalVulkanBackend::createPipelineState(const MtlPipelineCreateDesc& desc, std::string& outError) {
    outError.clear();
    if (desc.vsSpirv.empty() || desc.fsSpirv.empty()) {
        outError = "empty shader SPIR-V";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ == nullptr) {
        outError = "no live VkDevice";
        return false;
    }
    auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
    if (rt->device == VK_NULL_HANDLE || rt->renderPass == VK_NULL_HANDLE || rt->pipeLayout == VK_NULL_HANDLE) {
        outError = "render resources not initialized";
        return false;
    }

    VkShaderModuleCreateInfo vsCi{};
    vsCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vsCi.codeSize = desc.vsSpirv.size() * sizeof(uint32_t);
    vsCi.pCode = desc.vsSpirv.data();
    VkShaderModule vsMod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(rt->device, &vsCi, nullptr, &vsMod) != VK_SUCCESS) {
        outError = "VS vkCreateShaderModule failed";
        return false;
    }

    VkShaderModuleCreateInfo fsCi{};
    fsCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fsCi.codeSize = desc.fsSpirv.size() * sizeof(uint32_t);
    fsCi.pCode = desc.fsSpirv.data();
    VkShaderModule fsMod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(rt->device, &fsCi, nullptr, &fsMod) != VK_SUCCESS) {
        vkDestroyShaderModule(rt->device, vsMod, nullptr);
        outError = "FS vkCreateShaderModule failed";
        return false;
    }

    std::vector<VkVertexInputBindingDescription> bindDescs;
    std::vector<VkVertexInputAttributeDescription> attrDescs;
    uint32_t primaryStride = 24u;
    for (const auto& lay : desc.layouts) {
        if (lay.stride > 0u) {
            VkVertexInputBindingDescription bd{};
            bd.binding = 0u; // Normalized single vertex buffer binding (vb20)
            bd.stride = lay.stride;
            bd.inputRate = (lay.stepFunction == 2u) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
            bindDescs.push_back(bd);
            primaryStride = lay.stride;
            break;
        }
    }
    if (bindDescs.empty()) {
        bindDescs.push_back({0u, 24u, VK_VERTEX_INPUT_RATE_VERTEX});
    }
    for (const auto& a : desc.attrs) {
        const VkFormat vf = mapMtlVertexFormat(a.mtlFormat);
        if (vf == VK_FORMAT_UNDEFINED) continue;
        VkVertexInputAttributeDescription ad{};
        ad.location = a.location;
        ad.binding = 0u;
        ad.format = vf;
        ad.offset = a.offset;
        attrDescs.push_back(ad);
    }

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
    vi.vertexBindingDescriptionCount = static_cast<uint32_t>(bindDescs.size());
    vi.pVertexBindingDescriptions = bindDescs.data();
    vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrDescs.size());
    vi.pVertexAttributeDescriptions = attrDescs.data();

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkViewport dummyVp{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    VkRect2D dummySc{{0, 0}, {1, 1}};
    VkPipelineViewportStateCreateInfo vpState{};
    vpState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vpState.viewportCount = 1u;
    vpState.pViewports = &dummyVp;
    vpState.scissorCount = 1u;
    vpState.pScissors = &dummySc;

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
    cba.blendEnable = desc.blendEnabled ? VK_TRUE : VK_FALSE;
    cba.srcColorBlendFactor = mapMtlBlendFactor(desc.srcRgb);
    cba.dstColorBlendFactor = mapMtlBlendFactor(desc.dstRgb);
    cba.colorBlendOp = mapMtlBlendOp(desc.opRgb);
    cba.srcAlphaBlendFactor = mapMtlBlendFactor(desc.srcA);
    cba.dstAlphaBlendFactor = mapMtlBlendFactor(desc.dstA);
    cba.alphaBlendOp = mapMtlBlendOp(desc.opA);
    cba.colorWriteMask = static_cast<VkColorComponentFlags>(desc.writeMask & 0xFu);
    if (cba.colorWriteMask == 0u) {
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1u;
    cb.pAttachments = &cba;

    VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2u;
    ds.pDynamicStates = dynStates;

    VkGraphicsPipelineCreateInfo gpCi{};
    gpCi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpCi.stageCount = 2u;
    gpCi.pStages = stages;
    gpCi.pVertexInputState = &vi;
    gpCi.pInputAssemblyState = &ia;
    gpCi.pViewportState = &vpState;
    gpCi.pRasterizationState = &rs;
    gpCi.pMultisampleState = &ms;
    gpCi.pColorBlendState = &cb;
    gpCi.pDynamicState = &ds;
    gpCi.layout = rt->pipeLayout;
    gpCi.renderPass = rt->renderPass;
    gpCi.subpass = 0u;

    VkPipeline pipe = VK_NULL_HANDLE;
    const VkResult res = vkCreateGraphicsPipelines(rt->device, VK_NULL_HANDLE, 1u, &gpCi, nullptr, &pipe);
    vkDestroyShaderModule(rt->device, vsMod, nullptr);
    vkDestroyShaderModule(rt->device, fsMod, nullptr);
    if (res != VK_SUCCESS || pipe == VK_NULL_HANDLE) {
        outError = "vkCreateGraphicsPipelines failed (VkResult=" + std::to_string(static_cast<int>(res)) + ")";
        return false;
    }

    auto oldIt = rt->pipelines.find(desc.psoHandle);
    if (oldIt != rt->pipelines.end() && oldIt->second.pipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(rt->device, oldIt->second.pipeline, nullptr);
    }
    rt->pipelines[desc.psoHandle] = {pipe, primaryStride};
    return true;
#else
    (void)desc;
    outError = "Vulkan unavailable";
    return false;
#endif
}

void MetalVulkanBackend::queueDrawCall(MtlDrawPacket&& pkt) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pendingDraws_.size() < 128u) {
        pendingDraws_.push_back(std::move(pkt));
        swapState_.queuedDrawCount++;
    }
}

bool MetalVulkanBackend::hasQueuedDraws() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !pendingDraws_.empty();
}

bool MetalVulkanBackend::presentFrameWithDraws(
    float clearR,
    float clearG,
    float clearB,
    float clearA,
    uint32_t& outDrawsExecuted,
    uint32_t& outDrawsFailed,
    std::string& outError,
    std::string* outDiag
) {
    outDrawsExecuted = 0u;
    outDrawsFailed = 0u;
    if (outDiag != nullptr) outDiag->clear();
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(LOKO2K_HAS_VULKAN) && defined(__ANDROID__)
    if (vkState_ == nullptr) {
        pendingDraws_.clear();
        outError = "No active VkSwapchainKHR";
        return false;
    }
    auto* rt = static_cast<VulkanRuntimeSwapchain*>(vkState_);
    if (rt->descPool == VK_NULL_HANDLE || rt->vboRingMap == nullptr || rt->uboRingMap == nullptr) {
        pendingDraws_.clear();
        outError = "Vulkan render resources unavailable";
        return false;
    }

    vkWaitForFences(rt->device, 1u, &rt->inFlight, VK_TRUE, UINT64_MAX);
    uint32_t imgIdx = 0u;
    const VkResult acqRes = vkAcquireNextImageKHR(
        rt->device, rt->swapchain, UINT64_MAX, rt->semImgAvail, VK_NULL_HANDLE, &imgIdx);
    if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR) {
        pendingDraws_.clear();
        outError = "vkAcquireNextImageKHR failed (" + std::to_string(static_cast<int>(acqRes)) + ")";
        return false;
    }

    vkResetFences(rt->device, 1u, &rt->inFlight);
    vkResetDescriptorPool(rt->device, rt->descPool, 0u);
    vkResetCommandBuffer(rt->cmdBuf, 0u);

    VkDeviceSize vboCursor = 0u;
    VkDeviceSize uboCursor = rt->minUboAlign; // offset 0 reserved as zeroed 256B fallback UBO

    auto pushUbo = [&](const std::vector<uint8_t>& src) -> VkDeviceSize {
        if (src.empty()) return 0u;
        if (uboCursor + rt->minUboAlign > rt->uboRingCap) return 0u;
        const VkDeviceSize off = uboCursor;
        std::memset(rt->uboRingMap + off, 0, 256u);
        const size_t copyN = std::min<size_t>(src.size(), 256u);
        std::memcpy(rt->uboRingMap + off, src.data(), copyN);
        uboCursor += rt->minUboAlign;
        return off;
    };

    auto lookupTexView = [&](uint64_t handle) -> VkImageView {
        if (handle != 0ULL) {
            auto it = rt->textures.find(handle);
            if (it != rt->textures.end() && it->second.view != VK_NULL_HANDLE) {
                return it->second.view;
            }
        }
        return rt->fallbackWhiteTex.view;
    };

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(rt->cmdBuf, &bi);

    VkClearValue clear{};
    clear.color = {{clearR, clearG, clearB, clearA}};
    VkRenderPassBeginInfo rpbi{};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = rt->renderPass;
    rpbi.framebuffer = rt->framebuffers[imgIdx];
    rpbi.renderArea = {{0, 0}, rt->extent};
    rpbi.clearValueCount = 1u;
    rpbi.pClearValues = &clear;
    vkCmdBeginRenderPass(rt->cmdBuf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    uint32_t fEmpty = 0u;
    uint32_t fNoPso = 0u;
    uint32_t fVbo = 0u;
    uint32_t fDesc = 0u;
    std::ostringstream diagStream;
    bool hasDiag = false;

    const float extW = static_cast<float>(rt->extent.width);
    const float extH = static_cast<float>(rt->extent.height);

    for (const auto& pkt : pendingDraws_) {
        if (pkt.vertexCount == 0u || pkt.vb20.empty()) {
            outDrawsFailed++;
            fEmpty++;
            continue;
        }
        auto pit = rt->pipelines.find(pkt.psoHandle);
        if (pit == rt->pipelines.end() || pit->second.pipeline == VK_NULL_HANDLE) {
            outDrawsFailed++;
            fNoPso++;
            continue;
        }
        const VkDeviceSize vAlign = (vboCursor + 15u) & ~VkDeviceSize(15u);
        if (vAlign + pkt.vb20.size() > rt->vboRingCap) {
            outDrawsFailed++;
            fVbo++;
            continue;
        }
        std::memcpy(rt->vboRingMap + vAlign, pkt.vb20.data(), pkt.vb20.size());
        vboCursor = vAlign + pkt.vb20.size();

        const VkDeviceSize off10 = pushUbo(pkt.vb10);
        const VkDeviceSize off11 = pushUbo(pkt.vb11);
        const std::vector<uint8_t>& matSrc = (pkt.vb12.size() >= 36u) ? pkt.vb12 : (pkt.fb12.empty() ? pkt.vb12 : pkt.fb12);
        const VkDeviceSize off12 = pushUbo(matSrc);
        const VkDeviceSize off13 = pushUbo(pkt.vb13);

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = rt->descPool;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &rt->descLayout;
        VkDescriptorSet ds = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(rt->device, &dsai, &ds) != VK_SUCCESS || ds == VK_NULL_HANDLE) {
            outDrawsFailed++;
            fDesc++;
            continue;
        }

        VkDescriptorImageInfo img0{VK_NULL_HANDLE, lookupTexView(pkt.tex0Handle), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo img1{VK_NULL_HANDLE, lookupTexView(pkt.tex1Handle), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo smp0{rt->defaultSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        VkDescriptorImageInfo smp1{rt->defaultSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        VkDescriptorBufferInfo bi10{rt->uboRing, off10, 256u};
        VkDescriptorBufferInfo bi11{rt->uboRing, off11, 256u};
        VkDescriptorBufferInfo bi12{rt->uboRing, off12, 256u};
        VkDescriptorBufferInfo bi13{rt->uboRing, off13, 256u};

        VkWriteDescriptorSet writes[8]{};
        auto setImg = [&](size_t i, uint32_t binding, VkDescriptorImageInfo* info) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = ds;
            writes[i].dstBinding = binding;
            writes[i].descriptorCount = 1u;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            writes[i].pImageInfo = info;
        };
        auto setBuf = [&](size_t i, uint32_t binding, VkDescriptorBufferInfo* info) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = ds;
            writes[i].dstBinding = binding;
            writes[i].descriptorCount = 1u;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = info;
        };
        auto setSmp = [&](size_t i, uint32_t binding, VkDescriptorImageInfo* info) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = ds;
            writes[i].dstBinding = binding;
            writes[i].descriptorCount = 1u;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            writes[i].pImageInfo = info;
        };
        setImg(0u, 0u, &img0);
        setImg(1u, 1u, &img1);
        setBuf(2u, 10u, &bi10);
        setBuf(3u, 11u, &bi11);
        setBuf(4u, 12u, &bi12);
        setBuf(5u, 13u, &bi13);
        setSmp(6u, 16u, &smp0);
        setSmp(7u, 17u, &smp1);
        vkUpdateDescriptorSets(rt->device, 8u, writes, 0u, nullptr);

        VkViewport vp{};
        if (pkt.hasViewport && pkt.vpW > 1.0f && pkt.vpH > 1.0f && pkt.logicalW > 1.0f && pkt.logicalH > 1.0f) {
            const float fit = std::min(extW / pkt.logicalW, extH / pkt.logicalH);
            const float offX = (extW - pkt.logicalW * fit) * 0.5f;
            const float offY = (extH - pkt.logicalH * fit) * 0.5f;
            vp.x = std::max(0.0f, offX + pkt.vpX * fit);
            vp.y = std::max(0.0f, offY + pkt.vpY * fit);
            vp.width = std::max(1.0f, std::min(extW - vp.x, pkt.vpW * fit));
            vp.height = std::max(1.0f, std::min(extH - vp.y, pkt.vpH * fit));
        } else {
            vp.x = 0.0f;
            vp.y = 0.0f;
            vp.width = extW;
            vp.height = extH;
        }
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        VkRect2D sc{{0, 0}, rt->extent};

        const bool stateChanged = (pkt.psoHandle != lastLoggedPso_ || pkt.tex0Handle != lastLoggedTex0_);
        const bool wantLateSnap = (drawPresentSeq_ == 350u && drawExecLogged_ < 14u);
        if (outDiag != nullptr &&
            (drawExecLogged_ < 3u || (stateChanged && drawExecLogged_ < 12u) || wantLateSnap)) {
            drawExecLogged_++;
            lastLoggedPso_ = pkt.psoHandle;
            lastLoggedTex0_ = pkt.tex0Handle;
            hasDiag = true;
            const uint32_t stride = pit->second.vtxStride > 0u ? pit->second.vtxStride : 24u;
            diagStream << "HLE [DrawExec#" << drawExecLogged_
                       << " f=" << drawPresentSeq_
                       << " pso=0x" << std::hex << pkt.psoHandle << std::dec
                       << " vStart=" << pkt.vertexStart
                       << " vCnt=" << pkt.vertexCount
                       << " vb=" << pkt.vb20.size()
                       << " stride=" << stride
                       << " t0=0x" << std::hex << pkt.tex0Handle
                       << " t1=0x" << pkt.tex1Handle << std::dec
                       << " ext=" << rt->extent.width << "x" << rt->extent.height
                       << " log=" << pkt.logicalW << "x" << pkt.logicalH
                       << " rawVp=(" << pkt.vpX << "," << pkt.vpY << "," << pkt.vpW << "," << pkt.vpH << ")"
                       << " mapVp=(" << vp.x << "," << vp.y << "," << vp.width << "," << vp.height << ")";
            for (uint32_t vi = 0u; vi < 3u; ++vi) {
                const size_t base = static_cast<size_t>(pkt.vertexStart + vi) * stride;
                if (base + 16u <= pkt.vb20.size()) {
                    float vx = 0.0f, vy = 0.0f, vu = 0.0f, vv = 0.0f;
                    std::memcpy(&vx, pkt.vb20.data() + base, 4u);
                    std::memcpy(&vy, pkt.vb20.data() + base + 4u, 4u);
                    std::memcpy(&vu, pkt.vb20.data() + base + 8u, 4u);
                    std::memcpy(&vv, pkt.vb20.data() + base + 12u, 4u);
                    diagStream << " v" << vi << "=(" << vx << "," << vy << "," << vu << "," << vv << ")";
                }
            }
            if (pkt.vb11.size() >= 32u) {
                diagStream << " vb11=[";
                for (uint32_t fi = 0u; fi < 8u; ++fi) {
                    float fv = 0.0f;
                    std::memcpy(&fv, pkt.vb11.data() + fi * 4u, 4u);
                    if (fi > 0u) diagStream << ",";
                    diagStream << fv;
                }
                diagStream << "]";
            }
            if (matSrc.size() >= 16u) {
                diagStream << " mat0=[";
                for (uint32_t fi = 0u; fi < 4u; ++fi) {
                    float fv = 0.0f;
                    std::memcpy(&fv, matSrc.data() + fi * 4u, 4u);
                    if (fi > 0u) diagStream << ",";
                    diagStream << fv;
                }
                diagStream << "]";
                if (matSrc.size() >= 40u) {
                    diagStream << " srgbB=0x" << std::hex << static_cast<uint32_t>(matSrc[36]) << std::dec;
                }
            }
            if (stride != 24u) {
                const size_t base0 = static_cast<size_t>(pkt.vertexStart) * stride;
                const uint32_t nWords = std::min<uint32_t>(stride / 4u, 6u);
                if (base0 + nWords * 4u <= pkt.vb20.size()) {
                    diagStream << " v0h=[";
                    for (uint32_t wi = 0u; wi < nWords; ++wi) {
                        uint32_t wv = 0u;
                        std::memcpy(&wv, pkt.vb20.data() + base0 + wi * 4u, 4u);
                        if (wi > 0u) diagStream << ",";
                        diagStream << "0x" << std::hex << wv << std::dec;
                    }
                    diagStream << "]";
                }
                if (matSrc.size() >= 112u) {
                    diagStream << " mat1=[";
                    for (uint32_t fi = 4u; fi < 8u; ++fi) {
                        float fv = 0.0f;
                        std::memcpy(&fv, matSrc.data() + fi * 4u, 4u);
                        if (fi > 4u) diagStream << ",";
                        diagStream << fv;
                    }
                    diagStream << "] mat2=[";
                    for (uint32_t fi = 8u; fi < 12u; ++fi) {
                        float fv = 0.0f;
                        std::memcpy(&fv, matSrc.data() + fi * 4u, 4u);
                        if (fi > 8u) diagStream << ",";
                        diagStream << fv;
                    }
                    diagStream << "] vpB=0x" << std::hex << static_cast<uint32_t>(matSrc[32]) << std::dec;
                    diagStream << " mat4=[";
                    for (uint32_t fi = 16u; fi < 20u; ++fi) {
                        float fv = 0.0f;
                        std::memcpy(&fv, matSrc.data() + fi * 4u, 4u);
                        if (fi > 16u) diagStream << ",";
                        diagStream << fv;
                    }
                    diagStream << "] mat5=[";
                    for (uint32_t fi = 20u; fi < 24u; ++fi) {
                        float fv = 0.0f;
                        std::memcpy(&fv, matSrc.data() + fi * 4u, 4u);
                        if (fi > 20u) diagStream << ",";
                        diagStream << fv;
                    }
                    diagStream << "] mat6=[";
                    for (uint32_t fi = 24u; fi < 28u; ++fi) {
                        float fv = 0.0f;
                        std::memcpy(&fv, matSrc.data() + fi * 4u, 4u);
                        if (fi > 24u) diagStream << ",";
                        diagStream << fv;
                    }
                    diagStream << "]";
                }
                if (pkt.vb10.size() >= 240u) {
                    auto dumpVb10 = [&](const char* lbl, uint32_t baseF) {
                        diagStream << " " << lbl << "=[";
                        for (uint32_t fi = baseF; fi < baseF + 4u; ++fi) {
                            float fv = 0.0f;
                            std::memcpy(&fv, pkt.vb10.data() + fi * 4u, 4u);
                            if (fi > baseF) diagStream << ",";
                            diagStream << fv;
                        }
                        diagStream << "]";
                    };
                    dumpVb10("m10", 40u);
                    dumpVb10("m12", 48u);
                    dumpVb10("m14", 56u);
                }
            }
            diagStream << "]\n";
        }

        vkCmdBindPipeline(rt->cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, pit->second.pipeline);
        vkCmdBindDescriptorSets(rt->cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, rt->pipeLayout, 0u, 1u, &ds, 0u, nullptr);
        vkCmdSetViewport(rt->cmdBuf, 0u, 1u, &vp);
        vkCmdSetScissor(rt->cmdBuf, 0u, 1u, &sc);
        const VkDeviceSize vboOff = vAlign;
        vkCmdBindVertexBuffers(rt->cmdBuf, 0u, 1u, &rt->vboRing, &vboOff);
        vkCmdDraw(rt->cmdBuf, pkt.vertexCount, 1u, pkt.vertexStart, 0u);
        outDrawsExecuted++;
    }

    if (outDrawsExecuted > 0u) {
        drawPresentSeq_++;
    }

    if (outDiag != nullptr && outDrawsFailed > 0u && drawFailLogged_ < 3u) {
        drawFailLogged_++;
        hasDiag = true;
        diagStream << "HLE [DrawFail#" << drawFailLogged_
                   << " ok=" << outDrawsExecuted
                   << " fail=" << outDrawsFailed
                   << " empty=" << fEmpty
                   << " noPso=" << fNoPso
                   << " vbo=" << fVbo
                   << " desc=" << fDesc
                   << " queued=" << pendingDraws_.size()
                   << "]\n";
    }
    if (outDiag != nullptr && hasDiag) {
        *outDiag = diagStream.str();
        while (!outDiag->empty() && outDiag->back() == '\n') outDiag->pop_back();
    }

    vkCmdEndRenderPass(rt->cmdBuf);
    vkEndCommandBuffer(rt->cmdBuf);
    pendingDraws_.clear();

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1u;
    si.pWaitSemaphores = &rt->semImgAvail;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &rt->cmdBuf;
    si.signalSemaphoreCount = 1u;
    si.pSignalSemaphores = &rt->semRenderDone;
    const VkResult subRes = vkQueueSubmit(rt->gfxQueue, 1u, &si, rt->inFlight);
    if (subRes != VK_SUCCESS) {
        outError = "vkQueueSubmit failed (" + std::to_string(static_cast<int>(subRes)) + ")";
        return false;
    }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1u;
    pi.pWaitSemaphores = &rt->semRenderDone;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &rt->swapchain;
    pi.pImageIndices = &imgIdx;
    const VkResult preRes = vkQueuePresentKHR(rt->gfxQueue, &pi);
    if (preRes != VK_SUCCESS && preRes != VK_SUBOPTIMAL_KHR) {
        outError = "vkQueuePresentKHR failed (" + std::to_string(static_cast<int>(preRes)) + ")";
        return false;
    }
    swapState_.presentCount++;
    if (outDrawsExecuted > 0u) swapState_.drawPresentCount++;
    return true;
#else
    (void)clearR; (void)clearG; (void)clearB; (void)clearA; (void)outDiag;
    pendingDraws_.clear();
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
