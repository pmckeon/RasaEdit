// GpuVulkan.cpp - Gpu.h on Vulkan 1.1 (volk loads the API, VMA allocates memory).
//
// Design (simple and conservative first; faster paths can come later):
// - One queue (graphics + compute + present). Every render, compute, copy and blit is fenced off from the work around it by a
//   full memory dependency (render pass external dependencies, pipeline barriers), so passes never race - which is also why the
//   callers' "cycle" flags can be ignored for GPU resources. Transfer buffers (CPU-mapped) do cycle: a map with cycle while the GPU
//   may still read the buffer moves to another backing.
// - Every texture rests in one "default" layout between passes (sampled textures SHADER_READ_ONLY_OPTIMAL, render targets their
//   attachment layout, swapchain images PRESENT_SRC_KHR). Passes move it in and back out, so recording never depends on the order
//   command buffers are submitted in (the renderer records the world on its own thread). A new texture is moved into its default
//   layout by the device's init command buffer, which is submitted before the next command buffer.
// - Render passes are classic VkRenderPass objects (cached by their attachment description) - no dynamic rendering, which drivers
//   for Windows 7 lack.
// - The viewport is flipped (negative height, Vulkan 1.1): the shaders are written for Direct3D's clip space, as SDL GPU ran them.
// - Uniforms: each command buffer has a mapped ring buffer; a push writes the data and the next draw binds it as a dynamic uniform
//   buffer (range 4096 bytes, as SDL GPU's Vulkan backend).
#include "Gpu.h"
#include "DevEnv.h"
#include "GpuPipeline.h"

#define VK_NO_PROTOTYPES
#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace gpu {

namespace {

thread_local std::string lastError;

void setError(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    lastError = text;
    std::fprintf(stderr, "[gpu] %s\n", text);
}

constexpr uint32_t kMaxSamplers = 32;          // per stage (the ray lighting pass uses 17; Vulkan devices with ray queries allow far more)
constexpr uint32_t kMaxStorageBuffers = 8;     // per stage
constexpr uint32_t kMaxUniformBuffers = 4;     // per stage
constexpr uint32_t kUniformRange = 4096;       // bytes a uniform binding covers (SDL GPU's Vulkan backend: MAX_UBO_SECTION_SIZE)
constexpr VkDeviceSize kUniformChunk = 1u << 20;   // uniform ring chunks, shared by the device (recycle)
constexpr uint32_t kFramesInFlight = 2;

VkFormat vkFormat(TextureFormat f) {
    switch (f) {
    case TEXTUREFORMAT_A8_UNORM: return VK_FORMAT_R8_UNORM;
    case TEXTUREFORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
    case TEXTUREFORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
    case TEXTUREFORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case TEXTUREFORMAT_R16_UNORM: return VK_FORMAT_R16_UNORM;
    case TEXTUREFORMAT_R16G16_UNORM: return VK_FORMAT_R16G16_UNORM;
    case TEXTUREFORMAT_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case TEXTUREFORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case TEXTUREFORMAT_B5G6R5_UNORM: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case TEXTUREFORMAT_B5G5R5A1_UNORM: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case TEXTUREFORMAT_B4G4R4A4_UNORM: return VK_FORMAT_B4G4R4A4_UNORM_PACK16;
    case TEXTUREFORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case TEXTUREFORMAT_BC1_RGBA_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case TEXTUREFORMAT_BC2_RGBA_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
    case TEXTUREFORMAT_BC3_RGBA_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
    case TEXTUREFORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case TEXTUREFORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
    case TEXTUREFORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case TEXTUREFORMAT_D16_UNORM: return VK_FORMAT_D16_UNORM;
    case TEXTUREFORMAT_D24_UNORM: return VK_FORMAT_X8_D24_UNORM_PACK32;
    case TEXTUREFORMAT_D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
    case TEXTUREFORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
    case TEXTUREFORMAT_D32_FLOAT_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

bool isDepthFormat(TextureFormat f) { return f >= TEXTUREFORMAT_D16_UNORM && f <= TEXTUREFORMAT_D32_FLOAT_S8_UINT; }
bool hasStencil(TextureFormat f) { return f == TEXTUREFORMAT_D24_UNORM_S8_UINT || f == TEXTUREFORMAT_D32_FLOAT_S8_UINT; }

VkImageAspectFlags aspectOf(TextureFormat f) {
    if (!isDepthFormat(f)) return VK_IMAGE_ASPECT_COLOR_BIT;
    return hasStencil(f) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
}

VkSampleCountFlagBits vkSamples(SampleCount s) {
    switch (s) {
    case SAMPLECOUNT_2: return VK_SAMPLE_COUNT_2_BIT;
    case SAMPLECOUNT_4: return VK_SAMPLE_COUNT_4_BIT;
    case SAMPLECOUNT_8: return VK_SAMPLE_COUNT_8_BIT;
    default: return VK_SAMPLE_COUNT_1_BIT;
    }
}

VkCompareOp vkCompare(CompareOp op) {
    switch (op) {
    case COMPAREOP_NEVER: return VK_COMPARE_OP_NEVER;
    case COMPAREOP_LESS: return VK_COMPARE_OP_LESS;
    case COMPAREOP_EQUAL: return VK_COMPARE_OP_EQUAL;
    case COMPAREOP_LESS_OR_EQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case COMPAREOP_GREATER: return VK_COMPARE_OP_GREATER;
    case COMPAREOP_NOT_EQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case COMPAREOP_GREATER_OR_EQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case COMPAREOP_ALWAYS: return VK_COMPARE_OP_ALWAYS;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkStencilOp vkStencil(StencilOp op) {
    switch (op) {
    case STENCILOP_ZERO: return VK_STENCIL_OP_ZERO;
    case STENCILOP_REPLACE: return VK_STENCIL_OP_REPLACE;
    case STENCILOP_INCREMENT_AND_CLAMP: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case STENCILOP_DECREMENT_AND_CLAMP: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case STENCILOP_INVERT: return VK_STENCIL_OP_INVERT;
    case STENCILOP_INCREMENT_AND_WRAP: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case STENCILOP_DECREMENT_AND_WRAP: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

VkBlendFactor vkBlend(BlendFactor f) {
    switch (f) {
    case BLENDFACTOR_ZERO: return VK_BLEND_FACTOR_ZERO;
    case BLENDFACTOR_ONE: return VK_BLEND_FACTOR_ONE;
    case BLENDFACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
    case BLENDFACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case BLENDFACTOR_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
    case BLENDFACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case BLENDFACTOR_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
    case BLENDFACTOR_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case BLENDFACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
    case BLENDFACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case BLENDFACTOR_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case BLENDFACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp vkBlendOp(BlendOp op) {
    switch (op) {
    case BLENDOP_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
    case BLENDOP_REVERSE_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case BLENDOP_MIN: return VK_BLEND_OP_MIN;
    case BLENDOP_MAX: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

VkFormat vkVertexFormat(VertexElementFormat f) {
    switch (f) {
    case VERTEXELEMENTFORMAT_INT: return VK_FORMAT_R32_SINT;
    case VERTEXELEMENTFORMAT_INT2: return VK_FORMAT_R32G32_SINT;
    case VERTEXELEMENTFORMAT_INT3: return VK_FORMAT_R32G32B32_SINT;
    case VERTEXELEMENTFORMAT_INT4: return VK_FORMAT_R32G32B32A32_SINT;
    case VERTEXELEMENTFORMAT_UINT: return VK_FORMAT_R32_UINT;
    case VERTEXELEMENTFORMAT_UINT2: return VK_FORMAT_R32G32_UINT;
    case VERTEXELEMENTFORMAT_UINT3: return VK_FORMAT_R32G32B32_UINT;
    case VERTEXELEMENTFORMAT_UINT4: return VK_FORMAT_R32G32B32A32_UINT;
    case VERTEXELEMENTFORMAT_FLOAT: return VK_FORMAT_R32_SFLOAT;
    case VERTEXELEMENTFORMAT_FLOAT2: return VK_FORMAT_R32G32_SFLOAT;
    case VERTEXELEMENTFORMAT_FLOAT3: return VK_FORMAT_R32G32B32_SFLOAT;
    case VERTEXELEMENTFORMAT_FLOAT4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case VERTEXELEMENTFORMAT_BYTE2: return VK_FORMAT_R8G8_SINT;
    case VERTEXELEMENTFORMAT_BYTE4: return VK_FORMAT_R8G8B8A8_SINT;
    case VERTEXELEMENTFORMAT_UBYTE2: return VK_FORMAT_R8G8_UINT;
    case VERTEXELEMENTFORMAT_UBYTE4: return VK_FORMAT_R8G8B8A8_UINT;
    case VERTEXELEMENTFORMAT_BYTE2_NORM: return VK_FORMAT_R8G8_SNORM;
    case VERTEXELEMENTFORMAT_BYTE4_NORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VERTEXELEMENTFORMAT_UBYTE2_NORM: return VK_FORMAT_R8G8_UNORM;
    case VERTEXELEMENTFORMAT_UBYTE4_NORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VERTEXELEMENTFORMAT_SHORT2: return VK_FORMAT_R16G16_SINT;
    case VERTEXELEMENTFORMAT_SHORT4: return VK_FORMAT_R16G16B16A16_SINT;
    case VERTEXELEMENTFORMAT_USHORT2: return VK_FORMAT_R16G16_UINT;
    case VERTEXELEMENTFORMAT_USHORT4: return VK_FORMAT_R16G16B16A16_UINT;
    case VERTEXELEMENTFORMAT_SHORT2_NORM: return VK_FORMAT_R16G16_SNORM;
    case VERTEXELEMENTFORMAT_SHORT4_NORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VERTEXELEMENTFORMAT_USHORT2_NORM: return VK_FORMAT_R16G16_UNORM;
    case VERTEXELEMENTFORMAT_USHORT4_NORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VERTEXELEMENTFORMAT_HALF2: return VK_FORMAT_R16G16_SFLOAT;
    case VERTEXELEMENTFORMAT_HALF4: return VK_FORMAT_R16G16B16A16_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkSamplerAddressMode vkAddress(SamplerAddressMode m) {
    switch (m) {
    case SAMPLERADDRESSMODE_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case SAMPLERADDRESSMODE_CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

// A global memory dependency: everything before finishes (and its writes are visible) before anything after starts.
void fullBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
}

}  // namespace

// ------------------------------------------------------------------------------------------
// Objects
// ------------------------------------------------------------------------------------------

struct Swapchain;

struct Texture {
    Device* device = nullptr;
    TextureCreateInfo info{};
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = 0;
    VkImageView sampledView = VK_NULL_HANDLE;
    uint32_t layers = 1;                 // array layers of the image (6 per cube)
    uint32_t depth = 1;                  // 3D depth
    VkImageLayout defaultLayout = VK_IMAGE_LAYOUT_GENERAL;
    std::mutex viewMutex;
    std::map<uint64_t, VkImageView> targetViews;   // (mip << 32 | layer) -> a one-layer view for attachments
    // Swapchain images: the image's layout may be UNDEFINED right after acquiring (fresh).
    Swapchain* swapchain = nullptr;
    bool fresh = false;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    uint32_t size = 0;
    uint64_t address = 0;   // device address when addressable (the lost-device report's tracking)
};

// An acceleration structure: its own device buffer; a bottom-level one keeps its geometry until it is built.
struct AccelerationStructure {
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkDeviceSize bytes = 0;
    VkDeviceAddress address = 0;
    bool topLevel = false;
    bool built = false;
    // Bottom level, until built:
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    VkDeviceSize scratchBytes = 0;
    bool dynamic = false;                      // CreateDynamicBottomLevel: allow-update, geometry kept for refits
    VkDeviceSize updateScratchBytes = 0;
    // Top level: instances the current structure was sized for, and buffers kept from frame to frame (making them anew every
    // frame cost ~1 ms of CPU): instance lists the host writes, each reused once the command buffer that read it is done (serial),
    // and one scratch buffer (builds on the one queue are separated by full barriers, so they never overlap).
    uint32_t capacity = 0;
    struct KeptBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = nullptr;
        VkDeviceSize bytes = 0;
        VkDeviceAddress address = 0;
        void* mapped = nullptr;
        uint64_t serial = 0;
    };
    std::vector<KeptBuffer> instanceBuffers;
    KeptBuffer scratch;
};

struct TransferBacking {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    uint8_t* mapped = nullptr;
    std::atomic<int> pending{0};         // command buffers that use it and have not completed
};

struct TransferBuffer {
    TransferBufferCreateInfo info{};
    std::vector<std::unique_ptr<TransferBacking>> backings;
    size_t current = 0;
};

struct Sampler {
    VkSampler sampler = VK_NULL_HANDLE;
};

struct Shader {
    VkShaderModule module = VK_NULL_HANDLE;
    std::string entry;
    ShaderStage stage = SHADERSTAGE_VERTEX;
    uint32_t samplers = 0, storageTextures = 0, storageBuffers = 0, uniforms = 0, accelerationStructures = 0;
    uint32_t textureTable = 0;
};

struct StageLayout {
    uint32_t samplers = 0, storageTextures = 0, storageBuffers = 0, uniforms = 0, accelerationStructures = 0;
};

struct GraphicsPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout sets[4]{};
    StageLayout vertex, fragment;
    VkDescriptorSetLayout tableLayout = VK_NULL_HANDLE;   // set 4: the fragment shader's texture table (none: VK_NULL_HANDLE)
    uint32_t tableSize = 0;
};

struct ComputePipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout sets[3]{};
    uint32_t samplers = 0, roTextures = 0, roBuffers = 0, rwTextures = 0, rwBuffers = 0, uniforms = 0;
};

struct Fence {
    CommandBuffer* commands = nullptr;
    uint64_t serial = 0;
};

struct UniformChunk {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    uint8_t* mapped = nullptr;
};

// Uniform slots of one stage: the latest data pushed (kept to re-push into a new ring chunk) and its offset in the current chunk.
struct UniformStage {
    std::array<std::vector<uint8_t>, kMaxUniformBuffers> data;
    std::array<uint32_t, kMaxUniformBuffers> offset{};
    bool dirty = true;
};

struct RenderPass {
    CommandBuffer* commands = nullptr;
    GraphicsPipeline* pipeline = nullptr;
    std::array<TextureSamplerBinding, kMaxSamplers> vertexSamplers{}, fragmentSamplers{};
    std::array<Buffer*, kMaxStorageBuffers> vertexStorage{}, fragmentStorage{};
    AccelerationStructure* fragmentAcceleration = nullptr;
    std::vector<Texture*> tableTextures;
    Sampler* tableSampler = nullptr;
    bool tableDirty = true;
    bool vertexDirty = true, fragmentDirty = true;
    uint32_t width = 0, height = 0;
    struct Finish {
        Texture* texture;
        bool swapchainTouched;
    };
    std::vector<Texture*> swapchainTargets;
};

struct ComputePass {
    CommandBuffer* commands = nullptr;
    ComputePipeline* pipeline = nullptr;
    std::array<TextureSamplerBinding, kMaxSamplers> samplers{};
    std::array<Buffer*, kMaxStorageBuffers> readOnly{};
    std::vector<Buffer*> readWrite;
    bool dirty = true;
};

struct CopyPass {
    CommandBuffer* commands = nullptr;
};

struct CommandBuffer {
    Device* device = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    uint64_t serial = 0;
    bool submitted = false;
    bool fenceHeld = false;              // a Fence handed out points at this command buffer: not recycled until released
    std::vector<VkDescriptorPool> descriptorPools;
    std::vector<VkDescriptorPool> tablePools;   // one per texture table bound (variable-size sets), destroyed when the buffer is done
    size_t descriptorPool = 0;
    std::vector<UniformChunk> chunks;
    size_t chunk = 0;
    VkDeviceSize chunkUsed = 0;
    UniformStage vertexUniforms, fragmentUniforms, computeUniforms;
    std::map<std::pair<VkDescriptorSetLayout, VkBuffer>, VkDescriptorSet> uniformSets;
    std::map<std::vector<uint64_t>, VkDescriptorSet> resourceSets;   // bindResources: by (layout, views, samplers, buffers)
    std::vector<uint64_t> resourceKey;
    std::vector<TransferBacking*> backings;
    // The swapchain image acquired into this command buffer (presented after it is submitted).
    Swapchain* swapchain = nullptr;
    uint32_t imageIndex = 0;
    uint32_t frameSlot = 0;
    RenderPass renderPass;
    ComputePass computePass;
    CopyPass copyPass;
    // OPENRASA_GPUFRAME (dev builds): a timestamp at the buffer's start and end, read when it completes (frameTiming*).
    VkQueryPool timing = VK_NULL_HANDLE;
    bool timed = false;
};

struct Swapchain {
    SDL_Window* window = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR colourSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D extent{0, 0};
    PresentMode mode = PRESENTMODE_VSYNC;
    std::vector<std::unique_ptr<Texture>> images;
    std::vector<VkSemaphore> renderDone;              // per image
    std::array<VkSemaphore, kFramesInFlight> acquired{};
    std::array<VkFence, kFramesInFlight> slotFence{};   // the fence of the command buffer that last used the slot (borrowed)
    std::array<CommandBuffer*, kFramesInFlight> slotCommands{};
    std::array<uint64_t, kFramesInFlight> slotSerial{};
    uint32_t slot = 0;
    bool outOfDate = true;
};

struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    bool sdlVulkanLoaded = false;       // CreateDevice's SDL_Vulkan_LoadLibrary, undone by DestroyDevice
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = 0;
    uint32_t timestampBits = 0;                // the queue family's timestampValidBits (0: no timestamps)
    VkQueue queue = VK_NULL_HANDLE;
    // OPENRASA_GPUFRAME (dev builds): every command buffer's GPU start / end (ns) and whether it presented, gathered for 2 s reports.
    struct BufferTime { uint64_t start, end; bool presents; };
    std::vector<BufferTime> bufferTimes;
    uint64_t frameTimingReportAt = 0;
    double fenceWaitNs = 0, imageWaitNs = 0;   // WaitAndAcquireSwapchainTexture's waits since the last report
    int presentModeUsed = -1, imageCountUsed = 0;
    VmaAllocator allocator = nullptr;
    VkBuffer dummyBuffer = VK_NULL_HANDLE;     // stands in for storage buffers a draw leaves unbound (Vulkan needs every slot valid)
    VmaAllocation dummyAllocation = nullptr;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceFeatures features{};       // the enabled ones
    bool rayQuery = false;                     // VK_KHR_ray_query + acceleration structures + buffer device addresses enabled
    bool deviceFault = false;                  // VK_EXT_device_fault enabled (with ray queries): a lost device says what faulted
    bool deviceLostReported = false;
    // Every device-addressable buffer's range (ray tracing): kind, the command buffer serial when made / released / destroyed, for the
    // lost-device report (which buffer a faulting address was in, and whether it was already gone). Under addressMutex.
    struct AddressRange {
        uint64_t address = 0, bytes = 0;
        const char* kind = "";
        uint64_t made = 0, released = 0, destroyed = 0;
    };
    std::mutex addressMutex;
    std::vector<AddressRange> addressRanges;
    VkDeviceSize scratchAlignment = 256;       // minAccelerationStructureScratchOffsetAlignment
    std::string name;
    std::mutex queueMutex;                     // queue submission and presentation
    std::mutex mutex;                          // everything below
    uint64_t nextSerial = 1;
    std::set<uint64_t> liveSerials;            // acquired command buffers not yet completed
    std::vector<CommandBuffer*> inFlight;
    std::vector<CommandBuffer*> freeCommands;
    std::vector<VkDescriptorPool> freePools;
    std::vector<UniformChunk> freeChunks;
    std::vector<std::pair<uint64_t, std::function<void()>>> deferred;   // run once every command buffer older than the serial is done
    std::map<std::vector<uint64_t>, VkRenderPass> renderPasses;
    std::map<std::vector<uint64_t>, VkFramebuffer> framebuffers;
    std::map<std::vector<uint32_t>, VkDescriptorSetLayout> setLayouts;
    std::map<std::vector<VkDescriptorSetLayout>, VkPipelineLayout> pipelineLayouts;
    std::map<uint32_t, VkDescriptorSetLayout> tableLayouts;   // texture tables by size
    VkDescriptorSetLayout emptyLayout = VK_NULL_HANDLE;
    CommandBuffer* init = nullptr;             // layout transitions of new textures, submitted before the next command buffer
    std::mutex initMutex;
    std::map<SDL_Window*, std::unique_ptr<Swapchain>> swapchains;
};

namespace {

// ------------------------------------------------------------------------------------------
// Completion and deferred destruction
// ------------------------------------------------------------------------------------------

void recycle(Device* d, CommandBuffer* c);

bool frameTimingWanted() {
    static const bool wanted = devEnv("OPENRASA_GPUFRAME") != nullptr;
    return wanted;
}

// At the start of a command buffer: resets its two timing queries and writes the start one.
void frameTimingBegin(Device* d, CommandBuffer* c) {
    c->timed = false;
    if (!frameTimingWanted() || d->timestampBits == 0) return;
    if (!c->timing) {
        VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        ci.queryCount = 2;
        if (vkCreateQueryPool(d->device, &ci, nullptr, &c->timing) != VK_SUCCESS) return;
    }
    vkCmdResetQueryPool(c->cb, c->timing, 0, 2);
    vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, c->timing, 0);
    c->timed = true;
}

// Before vkEndCommandBuffer: the end query.
void frameTimingEnd(CommandBuffer* c) {
    if (c->timed) vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c->timing, 1);
}

// Prints the gathered buffers every 2 s: per presented frame the GPU's busy time (the union of every buffer's span), the time
// between presenting buffers' ends (the GPU frame interval) and the idle time between, and the presenting / other buffers' own spans.
void frameTimingReport(Device* d) {
    const uint64_t now = SDL_GetTicksNS();
    if (d->frameTimingReportAt == 0) d->frameTimingReportAt = now + 2000000000ull;
    if (now < d->frameTimingReportAt) return;
    d->frameTimingReportAt = now + 2000000000ull;
    std::vector<Device::BufferTime> t;
    t.swap(d->bufferTimes);
    std::sort(t.begin(), t.end(), [](const Device::BufferTime& a, const Device::BufferTime& b) { return a.start < b.start; });
    std::vector<uint64_t> presentEnds;
    double busy = 0, presentSpan = 0, otherSpan = 0;
    uint64_t runStart = 0, runEnd = 0;
    size_t others = 0;
    for (const Device::BufferTime& b : t) {
        if (b.end < b.start) continue;
        (b.presents ? presentSpan : otherSpan) += double(b.end - b.start);
        if (!b.presents) ++others;
        if (b.presents) presentEnds.push_back(b.end);
        if (runEnd == 0 || b.start > runEnd) {
            busy += double(runEnd - runStart);
            runStart = b.start;
            runEnd = b.end;
        } else {
            runEnd = std::max(runEnd, b.end);
        }
    }
    busy += double(runEnd - runStart);
    if (presentEnds.size() < 2) return;
    std::sort(presentEnds.begin(), presentEnds.end());
    std::vector<double> gaps;
    for (size_t i = 1; i < presentEnds.size(); ++i) gaps.push_back(double(presentEnds[i] - presentEnds[i - 1]) / 1e6);
    const double span = double(presentEnds.back() - presentEnds.front()) / 1e6;
    std::vector<double> sorted = gaps;
    std::sort(sorted.begin(), sorted.end());
    const double frames = double(presentEnds.size());
    std::printf("[gpuframe] %zu frames, GPU frame interval median %.2f ms, p95 %.2f, mean %.2f | per frame: busy %.2f ms, idle %.2f | "
                "presenting buffer %.2f ms, other buffers %.2f ms (%.1f a frame)\n",
                presentEnds.size(), sorted[sorted.size() / 2], sorted[std::min(sorted.size() - 1, size_t(double(sorted.size()) * 0.95))],
                span / double(gaps.size()), busy / 1e6 / frames, span / double(gaps.size()) - busy / 1e6 / frames,
                presentSpan / 1e6 / frames, otherSpan / 1e6 / frames, double(others) / frames);
    std::printf("[gpuframe] CPU waits per frame: frame slot fence %.2f ms, swapchain image %.2f ms (present mode %d, %d images)\n",
                d->fenceWaitNs / 1e6 / frames, d->imageWaitNs / 1e6 / frames, d->presentModeUsed, d->imageCountUsed);
    d->fenceWaitNs = d->imageWaitNs = 0;
    std::fflush(stdout);
}

// When a timed buffer has completed: its two queries into d->bufferTimes.
void frameTimingCollect(Device* d, CommandBuffer* c) {
    if (!c->timed) return;
    c->timed = false;
    uint64_t v[4] = {0, 0, 0, 0};
    if (vkGetQueryPoolResults(d->device, c->timing, 0, 2, sizeof(v), v, 2 * sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != VK_SUCCESS || !v[1] || !v[3])
        return;
    const uint64_t mask = d->timestampBits >= 64 ? ~0ull : (1ull << d->timestampBits) - 1;
    const double period = d->properties.limits.timestampPeriod;
    d->bufferTimes.push_back({uint64_t(double(v[0] & mask) * period), uint64_t(double(v[2] & mask) * period), c->swapchain != nullptr});
    frameTimingReport(d);
}

// Under d->mutex: retires completed command buffers and runs deferred destruction that no live command buffer can still need.
void pollLocked(Device* d) {
    for (size_t i = 0; i < d->inFlight.size();) {
        CommandBuffer* c = d->inFlight[i];
        if (vkGetFenceStatus(d->device, c->fence) == VK_SUCCESS) {
            d->inFlight.erase(d->inFlight.begin() + std::ptrdiff_t(i));
            d->liveSerials.erase(c->serial);
            for (TransferBacking* b : c->backings) b->pending.fetch_sub(1);
            c->backings.clear();
            frameTimingCollect(d, c);
            c->submitted = false;
            if (!c->fenceHeld) recycle(d, c);
        } else {
            ++i;
        }
    }
    const uint64_t oldestLive = d->liveSerials.empty() ? UINT64_MAX : *d->liveSerials.begin();
    for (size_t i = 0; i < d->deferred.size();) {
        if (d->deferred[i].first <= oldestLive) {
            auto f = std::move(d->deferred[i].second);
            d->deferred.erase(d->deferred.begin() + std::ptrdiff_t(i));
            f();
        } else {
            ++i;
        }
    }
}

void trackAddress(Device* d, uint64_t address, uint64_t bytes, const char* kind) {
    if (!address) return;
    std::lock_guard<std::mutex> lock(d->addressMutex);
    if (d->addressRanges.size() > 200000) {   // forget the oldest destroyed ones
        std::vector<Device::AddressRange> kept;
        for (const Device::AddressRange& r : d->addressRanges)
            if (!r.destroyed) kept.push_back(r);
        d->addressRanges.swap(kept);
    }
    d->addressRanges.push_back({address, bytes, kind, d->nextSerial, 0, 0});
}

// The latest range starting at `address` that is not released yet: marked released (destroyed = false) or destroyed.
void untrackAddress(Device* d, uint64_t address, bool destroyed) {
    if (!address) return;
    std::lock_guard<std::mutex> lock(d->addressMutex);
    for (size_t i = d->addressRanges.size(); i-- > 0;) {
        Device::AddressRange& r = d->addressRanges[i];
        if (r.address != address || (destroyed ? r.destroyed : r.released)) continue;
        if (destroyed) {
            r.destroyed = d->nextSerial;
            if (!r.released) r.released = d->nextSerial;
        } else {
            r.released = d->nextSerial;
        }
        return;
    }
}

// After VK_ERROR_DEVICE_LOST (once): what the driver says faulted (VK_EXT_device_fault) - its description, the faulting addresses
// with their kind (read / write / execute, instruction pointer) and precision - to the log.
void reportDeviceLost(Device* d) {
    if (d->deviceLostReported) return;
    d->deviceLostReported = true;
    std::printf("[gpu] device lost\n");
    if (d->deviceFault && vkGetDeviceFaultInfoEXT) {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        vkGetDeviceFaultInfoEXT(d->device, &counts, nullptr);   // the counts (its result is VK_INCOMPLETE or success either way)
        {
            std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
            counts.vendorBinarySize = 0;
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
            info.pVendorInfos = vendor.empty() ? nullptr : vendor.data();
            const VkResult r = vkGetDeviceFaultInfoEXT(d->device, &counts, &info);
            std::printf("[gpu] device fault (%d): %s\n", int(r), info.description);
            static const char* kinds[] = {"none", "read invalid", "write invalid", "execute invalid", "instruction pointer unknown",
                                          "instruction pointer invalid", "instruction pointer fault"};
            for (const VkDeviceFaultAddressInfoEXT& a : addresses) {
                std::printf("[gpu]   address 0x%llx (+- 0x%llx): %s\n", (unsigned long long)a.reportedAddress,
                            (unsigned long long)a.addressPrecision, int(a.addressType) < 7 ? kinds[a.addressType] : "?");
                // Which tracked buffers the faulting range touches (and whether they were already released / destroyed).
                const uint64_t precision = std::max<uint64_t>(a.addressPrecision, 1);
                const uint64_t lo = a.reportedAddress & ~(precision - 1), hi = lo + precision;
                std::lock_guard<std::mutex> lock(d->addressMutex);
                int shown = 0;
                for (const Device::AddressRange& r : d->addressRanges)
                    if (r.address < hi && r.address + r.bytes > lo && shown++ < 12)
                        std::printf("[gpu]     %s 0x%llx + %llu: made at serial %llu, released %llu, destroyed %llu (now %llu)\n", r.kind,
                                    (unsigned long long)r.address, (unsigned long long)r.bytes, (unsigned long long)r.made,
                                    (unsigned long long)r.released, (unsigned long long)r.destroyed, (unsigned long long)d->nextSerial);
                if (!shown) {
                    // None: the nearest ranges below and above.
                    const Device::AddressRange* below = nullptr;
                    const Device::AddressRange* above = nullptr;
                    for (const Device::AddressRange& r : d->addressRanges) {
                        if (r.address + r.bytes <= lo && (!below || r.address + r.bytes > below->address + below->bytes)) below = &r;
                        if (r.address >= hi && (!above || r.address < above->address)) above = &r;
                    }
                    for (const Device::AddressRange* r : {below, above})
                        if (r)
                            std::printf("[gpu]     nearest %s 0x%llx + %llu: made %llu, released %llu, destroyed %llu\n", r->kind,
                                        (unsigned long long)r->address, (unsigned long long)r->bytes, (unsigned long long)r->made,
                                        (unsigned long long)r->released, (unsigned long long)r->destroyed);
                }
            }
            for (const VkDeviceFaultVendorInfoEXT& v : vendor)
                std::printf("[gpu]   vendor: %s (code 0x%llx, data 0x%llx)\n", v.description, (unsigned long long)v.vendorFaultCode,
                            (unsigned long long)v.vendorFaultData);
        }
    } else {
        std::printf("[gpu] (no VK_EXT_device_fault: no fault details)\n");
    }
    std::fflush(stdout);
}

void defer(Device* d, std::function<void()> f) {
    std::lock_guard<std::mutex> lock(d->mutex);
    d->deferred.push_back({d->nextSerial, std::move(f)});
}

// Under d->mutex. A command buffer's descriptor pools and uniform chunks go back to the device's free lists (shared by every
// command buffer: memory follows what is in flight at once, not how many command buffers were ever made).
void recycle(Device* d, CommandBuffer* c) {
    vkResetCommandPool(d->device, c->pool, 0);
    for (VkDescriptorPool p : c->descriptorPools) {
        vkResetDescriptorPool(d->device, p, 0);
        d->freePools.push_back(p);
    }
    c->descriptorPools.clear();
    c->descriptorPool = 0;
    for (VkDescriptorPool p : c->tablePools) vkDestroyDescriptorPool(d->device, p, nullptr);
    c->tablePools.clear();
    for (UniformChunk& u : c->chunks) d->freeChunks.push_back(u);
    c->chunks.clear();
    c->chunk = 0;
    c->chunkUsed = 0;
    c->uniformSets.clear();
    c->resourceSets.clear();
    c->swapchain = nullptr;
    d->freeCommands.push_back(c);
}

VkDescriptorPool newDescriptorPool(Device* d) {
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        if (!d->freePools.empty()) {
            const VkDescriptorPool p = d->freePools.back();
            d->freePools.pop_back();
            return p;
        }
    }
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512},
                                    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1024},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32},
                                    {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 64}};
    VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    info.maxSets = 1024;
    info.poolSizeCount = d->rayQuery ? 5 : 4;   // the last type exists only with VK_KHR_acceleration_structure
    info.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    vkCreateDescriptorPool(d->device, &info, nullptr, &pool);
    static std::atomic<int> made{0};
    if (devEnv("OPENRASA_GPUSTATS")) std::fprintf(stderr, "[gpu] descriptor pool %d\n", ++made);
    return pool;
}

VkDescriptorSet allocateSet(CommandBuffer* c, VkDescriptorSetLayout layout) {
    Device* d = c->device;
    for (;;) {
        if (c->descriptorPool >= c->descriptorPools.size()) c->descriptorPools.push_back(newDescriptorPool(d));
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = c->descriptorPools[c->descriptorPool];
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        const VkResult r = vkAllocateDescriptorSets(d->device, &info, &set);
        if (r == VK_SUCCESS) return set;
        ++c->descriptorPool;     // full: the next pool
    }
}

// ------------------------------------------------------------------------------------------
// Layouts, render passes, framebuffers
// ------------------------------------------------------------------------------------------

// Under d->mutex. A set layout of `combined` combined image samplers, then `storageImages` storage images, then `storageBuffers` storage
// buffers, then `uniforms` dynamic uniform buffers, binding numbers in that order; `stages` the shader stages that see it.
VkDescriptorSetLayout setLayoutLocked(Device* d, uint32_t combined, uint32_t storageImages, uint32_t storageBuffers, uint32_t uniforms,
                                      VkShaderStageFlags stages, uint32_t accelerationStructures = 0) {
    const std::vector<uint32_t> key{combined, storageImages, storageBuffers, uniforms, stages, accelerationStructures};
    auto it = d->setLayouts.find(key);
    if (it != d->setLayouts.end()) return it->second;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    uint32_t n = 0;
    auto add = [&](VkDescriptorType type, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            VkDescriptorSetLayoutBinding b{};
            b.binding = n++;
            b.descriptorType = type;
            b.descriptorCount = 1;
            b.stageFlags = stages;
            bindings.push_back(b);
        }
    };
    add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, combined);
    add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, storageImages);
    add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storageBuffers);
    add(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, accelerationStructures);   // after the storage buffers
    add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, uniforms);
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.bindingCount = uint32_t(bindings.size());
    info.pBindings = bindings.data();
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(d->device, &info, nullptr, &layout);
    d->setLayouts[key] = layout;
    return layout;
}

VkPipelineLayout pipelineLayoutLocked(Device* d, const std::vector<VkDescriptorSetLayout>& sets) {
    auto it = d->pipelineLayouts.find(sets);
    if (it != d->pipelineLayouts.end()) return it->second;
    VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    info.setLayoutCount = uint32_t(sets.size());
    info.pSetLayouts = sets.data();
    VkPipelineLayout layout = VK_NULL_HANDLE;
    vkCreatePipelineLayout(d->device, &info, nullptr, &layout);
    d->pipelineLayouts[sets] = layout;
    return layout;
}

// Under d->mutex. A texture table's set layout: binding 0 one sampler, binding 1 up to `size` sampled images (partly bound, the count
// chosen when the set is allocated).
VkDescriptorSetLayout tableLayoutLocked(Device* d, uint32_t size) {
    auto it = d->tableLayouts.find(size);
    if (it != d->tableLayouts.end()) return it->second;
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[1].descriptorCount = size;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorBindingFlagsEXT flags[2] = {0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT_EXT |
                                                         VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT_EXT};
    VkDescriptorSetLayoutBindingFlagsCreateInfoEXT bindingFlags{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO_EXT};
    bindingFlags.bindingCount = 2;
    bindingFlags.pBindingFlags = flags;
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.pNext = &bindingFlags;
    info.bindingCount = 2;
    info.pBindings = bindings;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(d->device, &info, nullptr, &layout);
    d->tableLayouts[size] = layout;
    return layout;
}

// One attachment of a render pass.
struct AttachmentDesc {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE;
    VkAttachmentLoadOp stencilLoad = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkAttachmentStoreOp stencilStore = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkImageLayout initial = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout final = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
};

// Under d->mutex: colours (each with an optional resolve: resolves[i].format != UNDEFINED) and an optional depth attachment.
VkRenderPass renderPassLocked(Device* d, const std::vector<AttachmentDesc>& colours, const std::vector<AttachmentDesc>& resolves,
                              const AttachmentDesc* depth) {
    std::vector<uint64_t> key;
    auto keyOf = [&](const AttachmentDesc& a) {
        key.push_back(uint64_t(a.format) | uint64_t(a.samples) << 32);
        key.push_back(uint64_t(a.load) | uint64_t(a.store) << 8 | uint64_t(a.stencilLoad) << 16 | uint64_t(a.stencilStore) << 24 |
                      uint64_t(a.initial) << 32);
        key.push_back(uint64_t(a.final));
    };
    key.push_back(colours.size());
    for (const AttachmentDesc& a : colours) keyOf(a);
    for (const AttachmentDesc& a : resolves) keyOf(a);
    key.push_back(depth ? 1 : 0);
    if (depth) keyOf(*depth);
    auto it = d->renderPasses.find(key);
    if (it != d->renderPasses.end()) return it->second;

    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkAttachmentReference> colourRefs, resolveRefs;
    VkAttachmentReference depthRef{};
    auto describe = [&](const AttachmentDesc& a) {
        VkAttachmentDescription x{};
        x.format = a.format;
        x.samples = a.samples;
        x.loadOp = a.load;
        x.storeOp = a.store;
        x.stencilLoadOp = a.stencilLoad;
        x.stencilStoreOp = a.stencilStore;
        x.initialLayout = a.initial;
        x.finalLayout = a.final;
        attachments.push_back(x);
        return uint32_t(attachments.size() - 1);
    };
    bool anyResolve = false;
    for (size_t i = 0; i < colours.size(); ++i) {
        colourRefs.push_back({describe(colours[i]), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    }
    for (size_t i = 0; i < colours.size(); ++i) {
        if (i < resolves.size() && resolves[i].format != VK_FORMAT_UNDEFINED) {
            resolveRefs.push_back({describe(resolves[i]), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
            anyResolve = true;
        } else {
            resolveRefs.push_back({VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED});
        }
    }
    if (depth) depthRef = {describe(*depth), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = uint32_t(colourRefs.size());
    subpass.pColorAttachments = colourRefs.data();
    subpass.pResolveAttachments = anyResolve ? resolveRefs.data() : nullptr;
    subpass.pDepthStencilAttachment = depth ? &depthRef : nullptr;
    // Full dependencies on the work before and after the pass (and the layout transitions with them).
    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = uint32_t(attachments.size());
    info.pAttachments = attachments.data();
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 2;
    info.pDependencies = deps;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(d->device, &info, nullptr, &pass) != VK_SUCCESS) setError("vkCreateRenderPass failed");
    d->renderPasses[key] = pass;
    return pass;
}

VkImageView targetView(Texture* t, uint32_t mip, uint32_t layer) {
    std::lock_guard<std::mutex> lock(t->viewMutex);
    const uint64_t key = uint64_t(mip) << 32 | layer;
    auto it = t->targetViews.find(key);
    if (it != t->targetViews.end()) return it->second;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = t->image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = t->format;
    info.subresourceRange = {t->aspect, mip, 1, layer, 1};
    VkImageView view = VK_NULL_HANDLE;
    vkCreateImageView(t->device->device, &info, nullptr, &view);
    t->targetViews[key] = view;
    return view;
}

// An image's layout change, ordered after everything before and before everything after.
void transition(VkCommandBuffer cb, Texture* t, VkImageLayout from, VkImageLayout to, uint32_t mip = 0, uint32_t mips = VK_REMAINING_MIP_LEVELS,
                uint32_t layer = 0, uint32_t layers = VK_REMAINING_ARRAY_LAYERS) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->image;
    b.subresourceRange = {t->aspect, mip, mips, layer, layers};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The layout a texture is in at the start of an operation (a fresh swapchain image: undefined, its contents are discarded).
VkImageLayout currentLayout(Texture* t) { return t->fresh ? VK_IMAGE_LAYOUT_UNDEFINED : t->defaultLayout; }

void touched(Texture* t) { t->fresh = false; }

CommandBuffer* acquireLocked(Device* d) {
    pollLocked(d);
    CommandBuffer* c = nullptr;
    if (!d->freeCommands.empty()) {
        c = d->freeCommands.back();
        d->freeCommands.pop_back();
    } else {
        c = new CommandBuffer;
        c->device = d;
        static int made = 0;
        if (devEnv("OPENRASA_GPUSTATS")) std::fprintf(stderr, "[gpu] command buffer %d\n", ++made);
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool.queueFamilyIndex = d->family;
        vkCreateCommandPool(d->device, &pool, nullptr, &c->pool);
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = c->pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        vkAllocateCommandBuffers(d->device, &alloc, &c->cb);
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(d->device, &fence, nullptr, &c->fence);
    }
    c->serial = d->nextSerial++;
    d->liveSerials.insert(c->serial);
    c->submitted = false;
    c->fenceHeld = false;
    c->vertexUniforms = UniformStage{};
    c->fragmentUniforms = UniformStage{};
    c->computeUniforms = UniformStage{};
    vkResetFences(d->device, 1, &c->fence);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(c->cb, &begin);
    frameTimingBegin(d, c);
    return c;
}

// Under d->queueMutex: submits the init command buffer (new textures' layouts) when it holds anything.
void flushInit(Device* d) {
    CommandBuffer* init = nullptr;
    {
        std::lock_guard<std::mutex> lock(d->initMutex);
        init = d->init;
        d->init = nullptr;
    }
    if (!init) return;
    frameTimingEnd(init);
    vkEndCommandBuffer(init->cb);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &init->cb;
    vkQueueSubmit(d->queue, 1, &submit, init->fence);
    std::lock_guard<std::mutex> lock(d->mutex);
    init->submitted = true;
    d->inFlight.push_back(init);
}

// Records into the init command buffer (made on demand).
template <class F> void recordInit(Device* d, F&& f) {
    std::lock_guard<std::mutex> lock(d->initMutex);
    if (!d->init) {
        std::lock_guard<std::mutex> lock2(d->mutex);
        d->init = acquireLocked(d);
    }
    f(d->init->cb);
}

// ------------------------------------------------------------------------------------------
// Uniforms and descriptor sets
// ------------------------------------------------------------------------------------------

VkDeviceSize alignUp(VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) / a * a; }

// Room for `length` bytes in the command buffer's uniform ring (a new chunk when the current one is full); the offset.
uint32_t uniformSpace(CommandBuffer* c, uint32_t length, bool& newChunk) {
    Device* d = c->device;
    const VkDeviceSize align = std::max<VkDeviceSize>(d->properties.limits.minUniformBufferOffsetAlignment, 16);
    newChunk = false;
    VkDeviceSize offset = alignUp(c->chunkUsed, align);
    if (c->chunks.empty() || offset + std::max<VkDeviceSize>(length, kUniformRange) > kUniformChunk) {
        if (!c->chunks.empty()) ++c->chunk;
        if (c->chunk >= c->chunks.size()) {
            UniformChunk chunk;
            {
                std::lock_guard<std::mutex> lock(d->mutex);
                if (!d->freeChunks.empty()) {
                    chunk = d->freeChunks.back();
                    d->freeChunks.pop_back();
                }
            }
            if (!chunk.buffer) {
                VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                info.size = kUniformChunk;
                info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
                VmaAllocationCreateInfo alloc{};
                alloc.usage = VMA_MEMORY_USAGE_AUTO;
                alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
                VmaAllocationInfo out{};
                vmaCreateBuffer(d->allocator, &info, &alloc, &chunk.buffer, &chunk.allocation, &out);
                chunk.mapped = static_cast<uint8_t*>(out.pMappedData);
                static std::atomic<int> made{0};
                if (devEnv("OPENRASA_GPUSTATS")) std::fprintf(stderr, "[gpu] uniform chunk %d\n", ++made);
            }
            c->chunks.push_back(chunk);
        }
        offset = 0;
        newChunk = true;
    }
    c->chunkUsed = offset + length;
    return uint32_t(offset);
}

void pushUniform(CommandBuffer* c, UniformStage& stage, uint32_t slot, const void* data, uint32_t length) {
    if (slot >= kMaxUniformBuffers) return;
    stage.data[slot].assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + length);
    bool newChunk = false;
    const uint32_t offset = uniformSpace(c, length, newChunk);
    std::memcpy(c->chunks[c->chunk].mapped + offset, data, length);
    stage.offset[slot] = offset;
    stage.dirty = true;
    if (newChunk) {
        // The other stages' (and this stage's other) slots must live in the same buffer as the binding: push them again.
        for (UniformStage* s : {&c->vertexUniforms, &c->fragmentUniforms, &c->computeUniforms})
            for (uint32_t k = 0; k < kMaxUniformBuffers; ++k) {
                if ((s == &stage && k == slot) || s->data[k].empty()) continue;
                bool again = false;
                const uint32_t o = uniformSpace(c, uint32_t(s->data[k].size()), again);
                std::memcpy(c->chunks[c->chunk].mapped + o, s->data[k].data(), s->data[k].size());
                s->offset[k] = o;
                s->dirty = true;
            }
    }
}

// Binds a stage's uniform set (dynamic uniform buffers in the current ring chunk) at `setIndex`.
void bindUniforms(CommandBuffer* c, VkPipelineBindPoint point, VkPipelineLayout layout, VkDescriptorSetLayout setLayout, uint32_t setIndex,
                  UniformStage& stage, uint32_t count) {
    if (count == 0) return;
    if (c->chunks.empty()) {
        static const uint8_t zero[16] = {};
        bool unused = false;
        uniformSpace(c, 16, unused);
        std::memcpy(c->chunks[c->chunk].mapped, zero, 16);
    }
    const VkBuffer buffer = c->chunks[c->chunk].buffer;
    VkDescriptorSet set = VK_NULL_HANDLE;
    auto it = c->uniformSets.find({setLayout, buffer});
    if (it != c->uniformSets.end()) {
        set = it->second;
    } else {
        set = allocateSet(c, setLayout);
        std::vector<VkDescriptorBufferInfo> infos(count, VkDescriptorBufferInfo{buffer, 0, kUniformRange});
        std::vector<VkWriteDescriptorSet> writes(count);
        for (uint32_t i = 0; i < count; ++i) {
            writes[i] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(c->device->device, count, writes.data(), 0, nullptr);
        c->uniformSets[{setLayout, buffer}] = set;
    }
    std::array<uint32_t, kMaxUniformBuffers> offsets{};
    for (uint32_t i = 0; i < count && i < kMaxUniformBuffers; ++i) offsets[i] = stage.offset[i];
    vkCmdBindDescriptorSets(c->cb, point, layout, setIndex, 1, &set, count, offsets.data());
    stage.dirty = false;
}

// A resource set: combined samplers, then storage buffers.
void bindResources(CommandBuffer* c, VkPipelineBindPoint point, VkPipelineLayout layout, VkDescriptorSetLayout setLayout, uint32_t setIndex,
                   const TextureSamplerBinding* samplers, uint32_t numSamplers, Buffer* const* buffers, uint32_t numBuffers,
                   uint32_t numStorageImages = 0, uint32_t numAccelerations = 0, AccelerationStructure* acceleration = nullptr) {
    if (numSamplers + numBuffers + numAccelerations == 0) return;
    // The same bindings again within this command buffer reuse their set (most draws repeat a few texture combinations).
    std::vector<uint64_t>& key = c->resourceKey;
    key.clear();
    key.push_back(uint64_t(setLayout));
    for (uint32_t i = 0; i < numSamplers; ++i) {
        key.push_back(samplers[i].texture ? uint64_t(samplers[i].texture->sampledView) : 0);
        key.push_back(samplers[i].sampler ? uint64_t(samplers[i].sampler->sampler) : 0);
    }
    for (uint32_t i = 0; i < numBuffers; ++i) key.push_back(buffers[i] ? uint64_t(buffers[i]->buffer) : 0);
    if (numAccelerations) key.push_back(acceleration ? uint64_t(acceleration->handle) : 0);
    auto cached = c->resourceSets.find(key);
    if (cached != c->resourceSets.end()) {
        vkCmdBindDescriptorSets(c->cb, point, layout, setIndex, 1, &cached->second, 0, nullptr);
        return;
    }
    VkDescriptorSet set = allocateSet(c, setLayout);
    c->resourceSets.emplace(key, set);
    std::vector<VkDescriptorImageInfo> images(numSamplers);
    std::vector<VkDescriptorBufferInfo> infos(numBuffers);
    std::vector<VkWriteDescriptorSet> writes;
    for (uint32_t i = 0; i < numSamplers; ++i) {
        const TextureSamplerBinding& b = samplers[i];
        if (!b.texture || !b.sampler) continue;
        images[i] = {b.sampler->sampler, b.texture->sampledView, b.texture->defaultLayout};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = i;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &images[i];
        writes.push_back(w);
    }
    for (uint32_t i = 0; i < numBuffers; ++i) {
        const VkBuffer buffer = buffers[i] ? buffers[i]->buffer : c->device->dummyBuffer;
        if (!buffer) continue;
        infos[i] = {buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = numSamplers + numStorageImages + i;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &infos[i];
        writes.push_back(w);
    }
    VkWriteDescriptorSetAccelerationStructureKHR accelerationWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    if (numAccelerations && acceleration && acceleration->handle) {
        accelerationWrite.accelerationStructureCount = 1;
        accelerationWrite.pAccelerationStructures = &acceleration->handle;
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.pNext = &accelerationWrite;
        w.dstSet = set;
        w.dstBinding = numSamplers + numStorageImages + numBuffers;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        writes.push_back(w);
    }
    if (!writes.empty()) vkUpdateDescriptorSets(c->device->device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    vkCmdBindDescriptorSets(c->cb, point, layout, setIndex, 1, &set, 0, nullptr);
}

void flushGraphics(RenderPass* p) {
    CommandBuffer* c = p->commands;
    GraphicsPipeline* g = p->pipeline;
    if (!g) return;
    if (p->vertexDirty && g->vertex.samplers + g->vertex.storageBuffers > 0)
        bindResources(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, g->sets[0], 0, p->vertexSamplers.data(), g->vertex.samplers,
                      p->vertexStorage.data(), g->vertex.storageBuffers, g->vertex.storageTextures);
    p->vertexDirty = false;
    if (p->fragmentDirty && g->fragment.samplers + g->fragment.storageBuffers + g->fragment.accelerationStructures > 0)
        bindResources(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, g->sets[2], 2, p->fragmentSamplers.data(), g->fragment.samplers,
                      p->fragmentStorage.data(), g->fragment.storageBuffers, g->fragment.storageTextures, g->fragment.accelerationStructures,
                      p->fragmentAcceleration);
    p->fragmentDirty = false;
    if (c->vertexUniforms.dirty) bindUniforms(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, g->sets[1], 1, c->vertexUniforms, g->vertex.uniforms);
    if (c->fragmentUniforms.dirty)
        bindUniforms(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, g->sets[3], 3, c->fragmentUniforms, g->fragment.uniforms);
    if (g->tableLayout && p->tableDirty) {
        // A pool of its own sized for this table (a variable-count set), freed when the command buffer is recycled.
        Device* d = c->device;
        const uint32_t count = std::max<uint32_t>(1, std::min<uint32_t>(uint32_t(p->tableTextures.size()), g->tableSize));
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, count}};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        vkCreateDescriptorPool(d->device, &poolInfo, nullptr, &pool);
        c->tablePools.push_back(pool);
        VkDescriptorSetVariableDescriptorCountAllocateInfoEXT variable{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO_EXT};
        variable.descriptorSetCount = 1;
        variable.pDescriptorCounts = &count;
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.pNext = &variable;
        allocate.descriptorPool = pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &g->tableLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(d->device, &allocate, &set) == VK_SUCCESS) {
            std::vector<VkDescriptorImageInfo> images;
            images.reserve(count);
            for (uint32_t i = 0; i < count && i < p->tableTextures.size(); ++i) {
                Texture* t = p->tableTextures[i];
                if (t) images.push_back({VK_NULL_HANDLE, t->sampledView, t->defaultLayout});
            }
            VkDescriptorImageInfo samplerInfo{p->tableSampler ? p->tableSampler->sampler : VK_NULL_HANDLE, VK_NULL_HANDLE,
                                              VK_IMAGE_LAYOUT_UNDEFINED};
            VkWriteDescriptorSet writes[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            uint32_t n = 0;
            if (samplerInfo.sampler) {
                writes[n].dstSet = set;
                writes[n].dstBinding = 0;
                writes[n].descriptorCount = 1;
                writes[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
                writes[n].pImageInfo = &samplerInfo;
                ++n;
            }
            if (!images.empty()) {
                // The renderer passes no null entries, so the array is written in one go from element 0.
                writes[n].dstSet = set;
                writes[n].dstBinding = 1;
                writes[n].descriptorCount = uint32_t(images.size());
                writes[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                writes[n].pImageInfo = images.data();
                ++n;
            }
            if (n) vkUpdateDescriptorSets(d->device, n, writes, 0, nullptr);
            vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, 4, 1, &set, 0, nullptr);
        }
        p->tableDirty = false;
    }
}

// ------------------------------------------------------------------------------------------
// Swapchain
// ------------------------------------------------------------------------------------------

void destroySwapchainImages(Device* d, Swapchain* s) {
    for (auto& t : s->images)
        for (auto& v : t->targetViews) vkDestroyImageView(d->device, v.second, nullptr);
    s->images.clear();
    for (VkSemaphore sem : s->renderDone) vkDestroySemaphore(d->device, sem, nullptr);
    s->renderDone.clear();
}

bool createSwapchain(Device* d, Swapchain* s) {
    {
        std::lock_guard<std::mutex> lock(d->queueMutex);    // vkDeviceWaitIdle needs every queue left alone
        vkDeviceWaitIdle(d->device);
    }
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        pollLocked(d);
        // Framebuffers of the old images go with them.
        for (auto it = d->framebuffers.begin(); it != d->framebuffers.end();) {
            bool uses = false;
            for (auto& t : s->images)
                for (auto& v : t->targetViews)
                    if (std::find(it->first.begin(), it->first.end(), uint64_t(v.second)) != it->first.end()) uses = true;
            if (uses) {
                vkDestroyFramebuffer(d->device, it->second, nullptr);
                it = d->framebuffers.erase(it);
            } else {
                ++it;
            }
        }
    }
    destroySwapchainImages(d, s);
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d->physical, s->surface, &caps);
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(s->window, &pw, &ph);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) extent = {uint32_t(pw), uint32_t(ph)};
    extent.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
    extent.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    if (extent.width == 0 || extent.height == 0) return false;   // minimised
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(d->physical, s->surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(d->physical, s->surface, &count, formats.data());
    s->format = formats.empty() ? VK_FORMAT_B8G8R8A8_UNORM : formats[0].format;
    s->colourSpace = formats.empty() ? VK_COLOR_SPACE_SRGB_NONLINEAR_KHR : formats[0].colorSpace;
    for (const VkSurfaceFormatKHR& f : formats)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            s->format = f.format;
            s->colourSpace = f.colorSpace;
        }
    vkGetPhysicalDeviceSurfacePresentModesKHR(d->physical, s->surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(d->physical, s->surface, &count, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    const VkPresentModeKHR wanted = s->mode == PRESENTMODE_IMMEDIATE ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                    : s->mode == PRESENTMODE_MAILBOX ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    if (std::find(modes.begin(), modes.end(), wanted) != modes.end()) mode = wanted;
    d->presentModeUsed = int(mode);
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = s->surface;
    info.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
    info.imageFormat = s->format;
    info.imageColorSpace = s->colourSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = mode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = s->swapchain;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(d->device, &info, nullptr, &swapchain) != VK_SUCCESS) {
        setError("vkCreateSwapchainKHR failed");
        return false;
    }
    if (s->swapchain) vkDestroySwapchainKHR(d->device, s->swapchain, nullptr);
    s->swapchain = swapchain;
    s->extent = extent;
    vkGetSwapchainImagesKHR(d->device, swapchain, &count, nullptr);
    std::vector<VkImage> images(count);
    vkGetSwapchainImagesKHR(d->device, swapchain, &count, images.data());
    d->imageCountUsed = int(count);
    for (VkImage image : images) {
        auto t = std::make_unique<Texture>();
        t->device = d;
        t->image = image;
        t->format = s->format;
        t->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        t->info.type = TEXTURETYPE_2D;
        t->info.format = s->format == VK_FORMAT_R8G8B8A8_UNORM ? TEXTUREFORMAT_R8G8B8A8_UNORM : TEXTUREFORMAT_B8G8R8A8_UNORM;
        t->info.usage = TEXTUREUSAGE_COLOR_TARGET;
        t->info.width = extent.width;
        t->info.height = extent.height;
        t->info.layer_count_or_depth = 1;
        t->info.num_levels = 1;
        t->defaultLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        t->swapchain = s;
        t->fresh = true;
        s->images.push_back(std::move(t));
        VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore done = VK_NULL_HANDLE;
        vkCreateSemaphore(d->device, &sem, nullptr, &done);
        s->renderDone.push_back(done);
    }
    s->outOfDate = false;
    return true;
}

}  // namespace

// ------------------------------------------------------------------------------------------
// Device
// ------------------------------------------------------------------------------------------

const char* GetError() { return lastError.c_str(); }

static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                                    const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) std::fprintf(stderr, "[vulkan] %s\n", data->pMessage);
    return VK_FALSE;
}

SDL_WindowFlags RequiredWindowFlags() { return SDL_WINDOW_VULKAN; }

Device* CreateDevice(ShaderFormat formats, bool debug, const char* name, bool rayQueries) {
    if (!(formats & SHADERFORMAT_SPIRV)) {
        setError("only SPIR-V shaders are supported");
        return nullptr;
    }
    if (name && std::strcmp(name, "vulkan") != 0) {
        setError("unknown GPU driver %s", name);
        return nullptr;
    }
    if (volkInitialize() != VK_SUCCESS) {
        setError("Vulkan is not available (no vulkan-1 library: install a current graphics driver)");
        return nullptr;
    }
    if (const char* e = devEnv("OPENRASA_VULKAN_DEBUG")) debug = debug || (e[0] && e[0] != '0');
    // SDL's Vulkan functions (surface extensions, presentation support) need its Vulkan library, which SDL loads when a window with
    // SDL_WINDOW_VULKAN is made - not yet in headless programs (RasaEdit's tests). Loading it is reference-counted.
    if (!SDL_Vulkan_LoadLibrary(nullptr)) {
        setError("SDL_Vulkan_LoadLibrary failed: %s", SDL_GetError());
        return nullptr;
    }
    auto d = std::make_unique<Device>();
    d->sdlVulkanLoaded = true;

    // Instance: SDL's surface extensions (+ debug utils), Vulkan 1.1.
    Uint32 count = 0;
    const char* const* sdlExtensions = SDL_Vulkan_GetInstanceExtensions(&count);
    std::vector<const char*> extensions(sdlExtensions, sdlExtensions + count);
    std::vector<const char*> layers;
    if (debug) {
        uint32_t n = 0;
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> available(n);
        vkEnumerateInstanceLayerProperties(&n, available.data());
        for (const VkLayerProperties& l : available)
            if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) layers.push_back("VK_LAYER_KHRONOS_validation");
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        if (layers.empty()) std::fprintf(stderr, "[gpu] validation layer not installed\n");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "OpenRasa";
    app.pEngineName = "OpenRasa";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(extensions.size());
    ici.ppEnabledExtensionNames = extensions.data();
    ici.enabledLayerCount = uint32_t(layers.size());
    ici.ppEnabledLayerNames = layers.data();
    if (vkCreateInstance(&ici, nullptr, &d->instance) != VK_SUCCESS) {
        setError("vkCreateInstance failed (Vulkan 1.1 is required)");
        return nullptr;
    }
    volkLoadInstance(d->instance);
    if (debug) {
        VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        m.pfnUserCallback = debugCallback;
        if (vkCreateDebugUtilsMessengerEXT) vkCreateDebugUtilsMessengerEXT(d->instance, &m, nullptr, &d->messenger);
    }

    // Physical device: a Vulkan 1.1 device with a graphics + compute queue that can present; discrete GPUs first.
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(d->instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n);
    vkEnumeratePhysicalDevices(d->instance, &n, devices.data());
    int best = -1;
    for (VkPhysicalDevice p : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(p, &props);
        if (props.apiVersion < VK_API_VERSION_1_1) continue;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(p, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> queues(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(p, &qn, queues.data());
        for (uint32_t q = 0; q < qn; ++q) {
            const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((queues[q].queueFlags & need) != need || !SDL_Vulkan_GetPresentationSupport(d->instance, p, q)) continue;
            const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
                              : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (score > best) {
                best = score;
                d->physical = p;
                d->family = q;
                d->properties = props;
                d->timestampBits = queues[q].timestampValidBits;
            }
            break;
        }
    }
    if (!d->physical) {
        setError("no Vulkan 1.1 device that can draw to a window");
        vkDestroyInstance(d->instance, nullptr);
        return nullptr;
    }
    d->name = d->properties.deviceName;

    // Device: the swapchain extension and the optional features the renderer can use.
    VkPhysicalDeviceFeatures available{};
    vkGetPhysicalDeviceFeatures(d->physical, &available);
    d->features.samplerAnisotropy = available.samplerAnisotropy;
    d->features.depthClamp = available.depthClamp;
    d->features.depthBiasClamp = available.depthBiasClamp;
    d->features.fillModeNonSolid = available.fillModeNonSolid;
    d->features.imageCubeArray = available.imageCubeArray;
    d->features.textureCompressionBC = available.textureCompressionBC;
    d->features.independentBlend = available.independentBlend;
    d->features.shaderStorageImageWriteWithoutFormat = available.shaderStorageImageWriteWithoutFormat;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = d->family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    std::vector<const char*> deviceExtensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};

    // Ray queries (optional): the extensions VK_KHR_ray_query needs on a Vulkan 1.1 device (on 1.2+ drivers several are core but
    // still advertised), and the three features. Features are passed through VkPhysicalDeviceFeatures2 (core 1.1) when enabled.
    const char* rayExtensions[] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
                                   VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
                                   VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, VK_KHR_SPIRV_1_4_EXTENSION_NAME,
                                   VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME};
    VkPhysicalDeviceBufferDeviceAddressFeaturesKHR addressFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR structureFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT indexingFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT faultFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    {
        const char* off = std::getenv("OPENRASA_NORAYTRACING");
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(d->physical, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> have(en);
        vkEnumerateDeviceExtensionProperties(d->physical, nullptr, &en, have.data());
        std::string missing;
        for (const char* e : rayExtensions) {
            bool found = false;
            for (const VkExtensionProperties& h : have) found = found || std::strcmp(h.extensionName, e) == 0;
            if (!found) missing += std::string(missing.empty() ? "" : ", ") + e;
        }
        if (missing.empty() && vkGetPhysicalDeviceFeatures2) {
            addressFeatures.pNext = &structureFeatures;
            structureFeatures.pNext = &rayQueryFeatures;
            rayQueryFeatures.pNext = &indexingFeatures;
            features2.pNext = &addressFeatures;
            vkGetPhysicalDeviceFeatures2(d->physical, &features2);
            if (!addressFeatures.bufferDeviceAddress) missing = "bufferDeviceAddress";
            else if (!structureFeatures.accelerationStructure) missing = "accelerationStructure";
            else if (!rayQueryFeatures.rayQuery) missing = "rayQuery";
            // Ray shaders read vertices through 64-bit buffer addresses and alpha-test against a texture table.
            else if (!available.shaderInt64) missing = "shaderInt64";
            else if (!indexingFeatures.runtimeDescriptorArray || !indexingFeatures.descriptorBindingPartiallyBound ||
                     !indexingFeatures.descriptorBindingVariableDescriptorCount ||
                     !indexingFeatures.shaderSampledImageArrayNonUniformIndexing)
                missing = "descriptor indexing features";
        } else if (missing.empty()) {
            missing = "vkGetPhysicalDeviceFeatures2";
        }
        const bool turnedOff = !rayQueries || (off && off[0] && off[0] != '0');
        if (missing.empty() && !turnedOff) {
            d->rayQuery = true;
            // Only what is used: no capture / replay, no indirect builds, no multi-device addresses.
            addressFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR};
            addressFeatures.bufferDeviceAddress = VK_TRUE;
            structureFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            structureFeatures.accelerationStructure = VK_TRUE;
            rayQueryFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
            rayQueryFeatures.rayQuery = VK_TRUE;
            indexingFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
            indexingFeatures.runtimeDescriptorArray = VK_TRUE;
            indexingFeatures.descriptorBindingPartiallyBound = VK_TRUE;
            indexingFeatures.descriptorBindingVariableDescriptorCount = VK_TRUE;
            indexingFeatures.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            addressFeatures.pNext = &structureFeatures;
            structureFeatures.pNext = &rayQueryFeatures;
            rayQueryFeatures.pNext = &indexingFeatures;
            features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features2.pNext = &addressFeatures;
            features2.features = d->features;
            features2.features.shaderInt64 = VK_TRUE;
            deviceExtensions.insert(deviceExtensions.end(), std::begin(rayExtensions), std::end(rayExtensions));
            // VK_EXT_device_fault when the driver has it: after a lost device, what faulted (address, kind) is logged.
            bool haveFault = false;
            for (const VkExtensionProperties& h : have) haveFault = haveFault || std::strcmp(h.extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME) == 0;
            if (haveFault) {
                VkPhysicalDeviceFaultFeaturesEXT query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
                VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                q2.pNext = &query;
                vkGetPhysicalDeviceFeatures2(d->physical, &q2);
                if (query.deviceFault) {
                    faultFeatures.deviceFault = VK_TRUE;
                    indexingFeatures.pNext = &faultFeatures;
                    deviceExtensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
                    d->deviceFault = true;
                }
            }
            std::printf("[gpu] ray queries: enabled%s\n", d->deviceFault ? " (device fault reports on)" : "");
        } else {
            std::printf("[gpu] ray queries: %s%s\n", missing.empty() ? (rayQueries ? "turned off (OPENRASA_NORAYTRACING)" : "not asked for") : "not available - no ",
                        missing.c_str());
        }
        std::fflush(stdout);
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(deviceExtensions.size());
    dci.ppEnabledExtensionNames = deviceExtensions.data();
    if (d->rayQuery) dci.pNext = &features2;
    else dci.pEnabledFeatures = &d->features;
    VkResult created = vkCreateDevice(d->physical, &dci, nullptr, &d->device);
    if (created != VK_SUCCESS && d->rayQuery) {
        // A driver that advertises the ray extensions but refuses them: run without (the renderer does not need them).
        std::printf("[gpu] ray queries: vkCreateDevice refused them (%d), creating the device without\n", int(created));
        std::fflush(stdout);
        d->rayQuery = false;
        d->deviceFault = false;
        deviceExtensions.resize(1);
        dci.pNext = nullptr;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = deviceExtensions.data();
        dci.pEnabledFeatures = &d->features;
        created = vkCreateDevice(d->physical, &dci, nullptr, &d->device);
    }
    if (created != VK_SUCCESS) {
        setError("vkCreateDevice failed");
        vkDestroyInstance(d->instance, nullptr);
        return nullptr;
    }
    volkLoadDevice(d->device);
    vkGetDeviceQueue(d->device, d->family, 0, &d->queue);
    if (d->rayQuery) {
        VkPhysicalDeviceAccelerationStructurePropertiesKHR structureProperties{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &structureProperties;
        vkGetPhysicalDeviceProperties2(d->physical, &properties2);
        d->scratchAlignment = std::max<VkDeviceSize>(structureProperties.minAccelerationStructureScratchOffsetAlignment, 1);
    }

    VmaVulkanFunctions functions{};
    functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo aci{};
    aci.vulkanApiVersion = VK_API_VERSION_1_1;
    aci.physicalDevice = d->physical;
    aci.device = d->device;
    aci.instance = d->instance;
    aci.pVulkanFunctions = &functions;
    if (d->rayQuery) aci.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;   // acceleration structure storage and scratch
    if (vmaCreateAllocator(&aci, &d->allocator) != VK_SUCCESS) {
        setError("vmaCreateAllocator failed");
        vkDestroyDevice(d->device, nullptr);
        vkDestroyInstance(d->instance, nullptr);
        return nullptr;
    }
    {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = 256;
        ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        vmaCreateBuffer(d->allocator, &ci, &alloc, &d->dummyBuffer, &d->dummyAllocation, nullptr);
    }
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->emptyLayout = setLayoutLocked(d.get(), 0, 0, 0, 0, VK_SHADER_STAGE_ALL);
    }
    return d.release();
}

void DestroyDevice(Device* d) {
    if (!d) return;
    vkDeviceWaitIdle(d->device);
    {
        std::lock_guard<std::mutex> lock(d->queueMutex);
        flushInit(d);
    }
    vkDeviceWaitIdle(d->device);
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        pollLocked(d);
        for (auto& f : d->deferred) f.second();
        d->deferred.clear();
    }
    for (auto& s : d->swapchains) {
        destroySwapchainImages(d, s.second.get());
        for (VkSemaphore sem : s.second->acquired) vkDestroySemaphore(d->device, sem, nullptr);
        if (s.second->swapchain) vkDestroySwapchainKHR(d->device, s.second->swapchain, nullptr);
        if (s.second->surface) SDL_Vulkan_DestroySurface(d->instance, s.second->surface, nullptr);
    }
    for (VkDescriptorPool p : d->freePools) vkDestroyDescriptorPool(d->device, p, nullptr);
    for (UniformChunk& u : d->freeChunks) vmaDestroyBuffer(d->allocator, u.buffer, u.allocation);
    for (CommandBuffer* c : d->freeCommands) {
        vkDestroyFence(d->device, c->fence, nullptr);
        if (c->timing) vkDestroyQueryPool(d->device, c->timing, nullptr);
        vkDestroyCommandPool(d->device, c->pool, nullptr);
        delete c;
    }
    for (auto& f : d->framebuffers) vkDestroyFramebuffer(d->device, f.second, nullptr);
    for (auto& r : d->renderPasses) vkDestroyRenderPass(d->device, r.second, nullptr);
    for (auto& p : d->pipelineLayouts) vkDestroyPipelineLayout(d->device, p.second, nullptr);
    for (auto& s : d->setLayouts) vkDestroyDescriptorSetLayout(d->device, s.second, nullptr);
    for (auto& t : d->tableLayouts) vkDestroyDescriptorSetLayout(d->device, t.second, nullptr);
    if (d->dummyBuffer) vmaDestroyBuffer(d->allocator, d->dummyBuffer, d->dummyAllocation);
    vmaDestroyAllocator(d->allocator);
    vkDestroyDevice(d->device, nullptr);
    if (d->messenger) vkDestroyDebugUtilsMessengerEXT(d->instance, d->messenger, nullptr);
    vkDestroyInstance(d->instance, nullptr);
    const bool unload = d->sdlVulkanLoaded;
    delete d;
    if (unload) SDL_Vulkan_UnloadLibrary();
}

const char* GetDeviceDriver(Device*) { return "vulkan"; }
const char* GetDeviceName(Device* d) { return d->name.c_str(); }
bool DeviceSupportsRayQueries(Device* d) { return d && d->rayQuery; }
ShaderFormat GetShaderFormats(Device*) { return SHADERFORMAT_SPIRV; }

// ------------------------------------------------------------------------------------------
// Resources
// ------------------------------------------------------------------------------------------

Shader* CreateShader(Device* d, const ShaderCreateInfo* info) {
    if (info->format != SHADERFORMAT_SPIRV) {
        setError("CreateShader: SPIR-V only");
        return nullptr;
    }
    auto s = std::make_unique<Shader>();
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = info->code_size;
    ci.pCode = reinterpret_cast<const uint32_t*>(info->code);
    if (vkCreateShaderModule(d->device, &ci, nullptr, &s->module) != VK_SUCCESS) {
        setError("vkCreateShaderModule failed");
        return nullptr;
    }
    s->entry = info->entrypoint ? info->entrypoint : "main";
    s->stage = info->stage;
    s->samplers = info->num_samplers;
    s->storageTextures = info->num_storage_textures;
    s->storageBuffers = info->num_storage_buffers;
    s->uniforms = info->num_uniform_buffers;
    s->accelerationStructures = info->num_acceleration_structures;
    s->textureTable = info->num_texture_table;
    if ((s->accelerationStructures || s->textureTable) && !d->rayQuery) {
        vkDestroyShaderModule(d->device, s->module, nullptr);
        setError("CreateShader: acceleration structures need ray queries");
        return nullptr;
    }
    return s.release();
}

void ReleaseShader(Device* d, Shader* s) {
    if (!s) return;
    // A shader module may be destroyed once its pipelines are made.
    vkDestroyShaderModule(d->device, s->module, nullptr);
    delete s;
}

GraphicsPipeline* CreateGraphicsPipeline(Device* d, const GraphicsPipelineCreateInfo* info) {
    Shader* vs = info->vertex_shader;
    Shader* fs = info->fragment_shader;
    if (!vs || !fs) {
        setError("CreateGraphicsPipeline: a vertex and a fragment shader are required");
        return nullptr;
    }
    auto g = std::make_unique<GraphicsPipeline>();
    g->vertex = {vs->samplers, vs->storageTextures, vs->storageBuffers, vs->uniforms, 0};
    g->fragment = {fs->samplers, fs->storageTextures, fs->storageBuffers, fs->uniforms, fs->accelerationStructures};
    VkRenderPass compatible = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        const VkShaderStageFlags v = VK_SHADER_STAGE_VERTEX_BIT, f = VK_SHADER_STAGE_FRAGMENT_BIT;
        g->sets[0] = setLayoutLocked(d, vs->samplers, vs->storageTextures, vs->storageBuffers, 0, v);
        g->sets[1] = setLayoutLocked(d, 0, 0, 0, vs->uniforms, v);
        g->sets[2] = setLayoutLocked(d, fs->samplers, fs->storageTextures, fs->storageBuffers, 0, f, fs->accelerationStructures);
        g->sets[3] = setLayoutLocked(d, 0, 0, 0, fs->uniforms, f);
        if (fs->textureTable) {
            g->tableSize = fs->textureTable;
            g->tableLayout = tableLayoutLocked(d, fs->textureTable);
            g->layout = pipelineLayoutLocked(d, {g->sets[0], g->sets[1], g->sets[2], g->sets[3], g->tableLayout});
        } else {
            g->layout = pipelineLayoutLocked(d, {g->sets[0], g->sets[1], g->sets[2], g->sets[3]});
        }
        std::vector<AttachmentDesc> colours, resolves;
        const VkSampleCountFlagBits samples = vkSamples(info->multisample_state.sample_count);
        for (uint32_t i = 0; i < info->target_info.num_color_targets; ++i) {
            AttachmentDesc a;
            a.format = vkFormat(info->target_info.color_target_descriptions[i].format);
            a.samples = samples;
            colours.push_back(a);
        }
        AttachmentDesc depth;
        if (info->target_info.has_depth_stencil_target) {
            depth.format = vkFormat(info->target_info.depth_stencil_format);
            depth.samples = samples;
            depth.final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        }
        compatible = renderPassLocked(d, colours, resolves, info->target_info.has_depth_stencil_target ? &depth : nullptr);
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs->module, vs->entry.c_str()};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs->module, fs->entry.c_str()};

    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (uint32_t i = 0; i < info->vertex_input_state.num_vertex_buffers; ++i) {
        const VertexBufferDescription& b = info->vertex_input_state.vertex_buffer_descriptions[i];
        bindings.push_back({b.slot, b.pitch, b.input_rate == VERTEXINPUTRATE_INSTANCE ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    for (uint32_t i = 0; i < info->vertex_input_state.num_vertex_attributes; ++i) {
        const VertexAttribute& a = info->vertex_input_state.vertex_attributes[i];
        attributes.push_back({a.location, a.buffer_slot, vkVertexFormat(a.format), a.offset});
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = uint32_t(bindings.size());
    vi.pVertexBindingDescriptions = bindings.data();
    vi.vertexAttributeDescriptionCount = uint32_t(attributes.size());
    vi.pVertexAttributeDescriptions = attributes.data();

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    switch (info->primitive_type) {
    case PRIMITIVETYPE_TRIANGLESTRIP: ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case PRIMITIVETYPE_LINELIST: ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case PRIMITIVETYPE_LINESTRIP: ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case PRIMITIVETYPE_POINTLIST: ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    default: ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    }

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    const RasterizerState& r = info->rasterizer_state;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.depthClampEnable = !r.enable_depth_clip && d->features.depthClamp;   // SDL GPU: depth clip off = clamp
    rs.polygonMode = r.fill_mode == FILLMODE_LINE && d->features.fillModeNonSolid ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.cullMode = r.cull_mode == CULLMODE_BACK ? VK_CULL_MODE_BACK_BIT : r.cull_mode == CULLMODE_FRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    rs.frontFace = r.front_face == FRONTFACE_CLOCKWISE ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.depthBiasEnable = r.enable_depth_bias;
    rs.depthBiasConstantFactor = r.depth_bias_constant_factor;
    rs.depthBiasClamp = d->features.depthBiasClamp ? r.depth_bias_clamp : 0.0f;
    rs.depthBiasSlopeFactor = r.depth_bias_slope_factor;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = vkSamples(info->multisample_state.sample_count);
    const VkSampleMask mask = info->multisample_state.enable_mask ? info->multisample_state.sample_mask : 0xFFFFFFFFu;
    ms.pSampleMask = &mask;
    ms.alphaToCoverageEnable = info->multisample_state.enable_alpha_to_coverage;

    const DepthStencilState& z = info->depth_stencil_state;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = z.enable_depth_test;
    ds.depthWriteEnable = z.enable_depth_write;
    ds.depthCompareOp = vkCompare(z.compare_op);
    ds.stencilTestEnable = z.enable_stencil_test;
    auto stencil = [&](const StencilOpState& s) {
        VkStencilOpState o{};
        o.failOp = vkStencil(s.fail_op);
        o.passOp = vkStencil(s.pass_op);
        o.depthFailOp = vkStencil(s.depth_fail_op);
        o.compareOp = vkCompare(s.compare_op);
        o.compareMask = z.compare_mask;
        o.writeMask = z.write_mask;
        return o;
    };
    ds.front = stencil(z.front_stencil_state);
    ds.back = stencil(z.back_stencil_state);

    std::vector<VkPipelineColorBlendAttachmentState> blends;
    for (uint32_t i = 0; i < info->target_info.num_color_targets; ++i) {
        const ColorTargetBlendState& b = info->target_info.color_target_descriptions[i].blend_state;
        VkPipelineColorBlendAttachmentState a{};
        a.blendEnable = b.enable_blend;
        a.srcColorBlendFactor = vkBlend(b.src_color_blendfactor);
        a.dstColorBlendFactor = vkBlend(b.dst_color_blendfactor);
        a.colorBlendOp = vkBlendOp(b.color_blend_op);
        a.srcAlphaBlendFactor = vkBlend(b.src_alpha_blendfactor);
        a.dstAlphaBlendFactor = vkBlend(b.dst_alpha_blendfactor);
        a.alphaBlendOp = vkBlendOp(b.alpha_blend_op);
        a.colorWriteMask = b.enable_color_write_mask ? VkColorComponentFlags(b.color_write_mask) : VkColorComponentFlags(0xF);
        blends.push_back(a);
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = uint32_t(blends.size());
    cb.pAttachments = blends.data();

    const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                       VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 4;
    dy.pDynamicStates = dynamics;

    VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pci.stageCount = 2;
    pci.pStages = stages;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &dy;
    pci.layout = g->layout;
    pci.renderPass = compatible;
    if (vkCreateGraphicsPipelines(d->device, VK_NULL_HANDLE, 1, &pci, nullptr, &g->pipeline) != VK_SUCCESS) {
        setError("vkCreateGraphicsPipelines failed");
        return nullptr;
    }
    return g.release();
}

void ReleaseGraphicsPipeline(Device* d, GraphicsPipeline* g) {
    if (!g) return;
    const VkPipeline p = g->pipeline;
    delete g;
    defer(d, [d, p] { vkDestroyPipeline(d->device, p, nullptr); });
}

ComputePipeline* CreateComputePipeline(Device* d, const ComputePipelineCreateInfo* info) {
    if (info->format != SHADERFORMAT_SPIRV) {
        setError("CreateComputePipeline: SPIR-V only");
        return nullptr;
    }
    auto c = std::make_unique<ComputePipeline>();
    c->samplers = info->num_samplers;
    c->roTextures = info->num_readonly_storage_textures;
    c->roBuffers = info->num_readonly_storage_buffers;
    c->rwTextures = info->num_readwrite_storage_textures;
    c->rwBuffers = info->num_readwrite_storage_buffers;
    c->uniforms = info->num_uniform_buffers;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        const VkShaderStageFlags s = VK_SHADER_STAGE_COMPUTE_BIT;
        c->sets[0] = setLayoutLocked(d, c->samplers, c->roTextures, c->roBuffers, 0, s);
        c->sets[1] = setLayoutLocked(d, 0, c->rwTextures, c->rwBuffers, 0, s);
        c->sets[2] = setLayoutLocked(d, 0, 0, 0, c->uniforms, s);
        c->layout = pipelineLayoutLocked(d, {c->sets[0], c->sets[1], c->sets[2]});
    }
    VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mci.codeSize = info->code_size;
    mci.pCode = reinterpret_cast<const uint32_t*>(info->code);
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(d->device, &mci, nullptr, &module) != VK_SUCCESS) {
        setError("vkCreateShaderModule failed");
        return nullptr;
    }
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module,
                 info->entrypoint ? info->entrypoint : "main"};
    pci.layout = c->layout;
    const VkResult r = vkCreateComputePipelines(d->device, VK_NULL_HANDLE, 1, &pci, nullptr, &c->pipeline);
    vkDestroyShaderModule(d->device, module, nullptr);
    if (r != VK_SUCCESS) {
        setError("vkCreateComputePipelines failed");
        return nullptr;
    }
    return c.release();
}

void ReleaseComputePipeline(Device* d, ComputePipeline* c) {
    if (!c) return;
    const VkPipeline p = c->pipeline;
    delete c;
    defer(d, [d, p] { vkDestroyPipeline(d->device, p, nullptr); });
}

Sampler* CreateSampler(Device* d, const SamplerCreateInfo* info) {
    auto s = std::make_unique<Sampler>();
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = info->mag_filter == FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = info->min_filter == FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = info->mipmap_mode == SAMPLERMIPMAPMODE_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = vkAddress(info->address_mode_u);
    ci.addressModeV = vkAddress(info->address_mode_v);
    ci.addressModeW = vkAddress(info->address_mode_w);
    ci.mipLodBias = info->mip_lod_bias;
    ci.anisotropyEnable = info->enable_anisotropy && d->features.samplerAnisotropy;
    ci.maxAnisotropy = std::min(info->max_anisotropy, d->properties.limits.maxSamplerAnisotropy);
    ci.compareEnable = info->enable_compare;
    ci.compareOp = vkCompare(info->compare_op);
    ci.minLod = info->min_lod;
    ci.maxLod = info->max_lod;
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (vkCreateSampler(d->device, &ci, nullptr, &s->sampler) != VK_SUCCESS) {
        setError("vkCreateSampler failed");
        return nullptr;
    }
    return s.release();
}

void ReleaseSampler(Device* d, Sampler* s) {
    if (!s) return;
    const VkSampler v = s->sampler;
    delete s;
    defer(d, [d, v] { vkDestroySampler(d->device, v, nullptr); });
}

Texture* CreateTexture(Device* d, const TextureCreateInfo* info) {
    auto t = std::make_unique<Texture>();
    t->device = d;
    t->info = *info;
    t->format = vkFormat(info->format);
    if (info->format == TEXTUREFORMAT_D24_UNORM && !TextureSupportsFormat(d, info->format, info->type, info->usage))
        t->format = VK_FORMAT_D32_SFLOAT;     // as SDL GPU: D24 is missing on some hardware
    if (t->format == VK_FORMAT_UNDEFINED) {
        setError("CreateTexture: unsupported format %d", int(info->format));
        return nullptr;
    }
    t->aspect = aspectOf(info->format);
    const uint32_t mips = std::max(info->num_levels, 1u);
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = info->type == TEXTURETYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = t->format;
    ci.extent = {info->width, info->height, 1};
    ci.mipLevels = mips;
    ci.arrayLayers = 1;
    switch (info->type) {
    case TEXTURETYPE_2D_ARRAY: ci.arrayLayers = std::max(info->layer_count_or_depth, 1u); break;
    case TEXTURETYPE_3D: ci.extent.depth = std::max(info->layer_count_or_depth, 1u); break;
    case TEXTURETYPE_CUBE: ci.arrayLayers = 6; ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT; break;
    case TEXTURETYPE_CUBE_ARRAY:
        ci.arrayLayers = std::max(info->layer_count_or_depth, 6u);
        ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        break;
    default: break;
    }
    t->layers = ci.arrayLayers;
    t->depth = ci.extent.depth;
    ci.samples = vkSamples(info->sample_count);
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (info->usage & TEXTUREUSAGE_SAMPLER) ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (info->usage & TEXTUREUSAGE_COLOR_TARGET) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (info->usage & TEXTUREUSAGE_DEPTH_STENCIL_TARGET) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (info->usage & (TEXTUREUSAGE_GRAPHICS_STORAGE_READ | TEXTUREUSAGE_COMPUTE_STORAGE_READ | TEXTUREUSAGE_COMPUTE_STORAGE_WRITE))
        ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(d->allocator, &ci, &alloc, &t->image, &t->allocation, nullptr) != VK_SUCCESS) {
        setError("CreateTexture: vmaCreateImage failed (%ux%u, format %d)", info->width, info->height, int(info->format));
        return nullptr;
    }
    if (info->usage & TEXTUREUSAGE_SAMPLER) t->defaultLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    else if (info->usage & TEXTUREUSAGE_COLOR_TARGET) t->defaultLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    else if (info->usage & TEXTUREUSAGE_DEPTH_STENCIL_TARGET) t->defaultLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    else t->defaultLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (info->usage & (TEXTUREUSAGE_SAMPLER | TEXTUREUSAGE_GRAPHICS_STORAGE_READ | TEXTUREUSAGE_COMPUTE_STORAGE_READ)) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t->image;
        switch (info->type) {
        case TEXTURETYPE_2D_ARRAY: vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case TEXTURETYPE_3D: vi.viewType = VK_IMAGE_VIEW_TYPE_3D; break;
        case TEXTURETYPE_CUBE: vi.viewType = VK_IMAGE_VIEW_TYPE_CUBE; break;
        case TEXTURETYPE_CUBE_ARRAY: vi.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; break;
        default: vi.viewType = VK_IMAGE_VIEW_TYPE_2D; break;
        }
        vi.format = t->format;
        if (info->format == TEXTUREFORMAT_A8_UNORM)
            vi.components = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
        // Sampled depth reads the depth aspect only.
        vi.subresourceRange = {isDepthFormat(info->format) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : t->aspect, 0, mips, 0, t->layers};
        if (vkCreateImageView(d->device, &vi, nullptr, &t->sampledView) != VK_SUCCESS) {
            setError("CreateTexture: vkCreateImageView failed");
            vmaDestroyImage(d->allocator, t->image, t->allocation);
            return nullptr;
        }
    }
    Texture* raw = t.get();
    recordInit(d, [&](VkCommandBuffer cb) { transition(cb, raw, VK_IMAGE_LAYOUT_UNDEFINED, raw->defaultLayout); });
    return t.release();
}

void ReleaseTexture(Device* d, Texture* t) {
    if (!t || t->swapchain) return;
    defer(d, [d, t] {
        // Framebuffers that use its views go too (under d->mutex: deferred actions run inside pollLocked).
        for (auto it = d->framebuffers.begin(); it != d->framebuffers.end();) {
            bool uses = false;
            for (auto& v : t->targetViews)
                if (std::find(it->first.begin(), it->first.end(), uint64_t(v.second)) != it->first.end()) uses = true;
            if (uses) {
                vkDestroyFramebuffer(d->device, it->second, nullptr);
                it = d->framebuffers.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& v : t->targetViews) vkDestroyImageView(d->device, v.second, nullptr);
        if (t->sampledView) vkDestroyImageView(d->device, t->sampledView, nullptr);
        vmaDestroyImage(d->allocator, t->image, t->allocation);
        delete t;
    });
}

namespace {
VkDeviceAddress bufferAddress(Device* d, VkBuffer buffer);
}

Buffer* CreateBuffer(Device* d, const BufferCreateInfo* info) {
    auto b = std::make_unique<Buffer>();
    b->size = info->size;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = std::max<uint32_t>(info->size, 4);
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (info->usage & BUFFERUSAGE_VERTEX) ci.usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (info->usage & BUFFERUSAGE_INDEX) ci.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (info->usage & BUFFERUSAGE_INDIRECT) ci.usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (info->usage & (BUFFERUSAGE_GRAPHICS_STORAGE_READ | BUFFERUSAGE_COMPUTE_STORAGE_READ | BUFFERUSAGE_COMPUTE_STORAGE_WRITE))
        ci.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if ((info->usage & BUFFERUSAGE_ACCELERATION_INPUT) && d->rayQuery)
        ci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateBuffer(d->allocator, &ci, &alloc, &b->buffer, &b->allocation, nullptr) != VK_SUCCESS) {
        setError("CreateBuffer: vmaCreateBuffer failed (%u bytes)", info->size);
        return nullptr;
    }
    if (ci.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        b->address = bufferAddress(d, b->buffer);
        trackAddress(d, b->address, ci.size, "buffer");
    }
    return b.release();
}

void ReleaseBuffer(Device* d, Buffer* b) {
    if (!b) return;
    untrackAddress(d, b->address, false);
    defer(d, [d, b] {
        untrackAddress(d, b->address, true);
        vmaDestroyBuffer(d->allocator, b->buffer, b->allocation);
        delete b;
    });
}

namespace {

TransferBacking* newBacking(Device* d, const TransferBufferCreateInfo& info) {
    auto b = std::make_unique<TransferBacking>();
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = std::max<uint32_t>(info.size, 4);
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO;
    alloc.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (info.usage == TRANSFERBUFFERUSAGE_DOWNLOAD ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                                                                  : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    VmaAllocationInfo out{};
    if (vmaCreateBuffer(d->allocator, &ci, &alloc, &b->buffer, &b->allocation, &out) != VK_SUCCESS) {
        setError("CreateTransferBuffer: vmaCreateBuffer failed (%u bytes)", info.size);
        return nullptr;
    }
    b->mapped = static_cast<uint8_t*>(out.pMappedData);
    return b.release();
}

TransferBacking* currentBacking(TransferBuffer* t) { return t->backings[t->current].get(); }

}  // namespace

TransferBuffer* CreateTransferBuffer(Device* d, const TransferBufferCreateInfo* info) {
    auto t = std::make_unique<TransferBuffer>();
    t->info = *info;
    TransferBacking* b = newBacking(d, *info);
    if (!b) return nullptr;
    t->backings.emplace_back(b);
    return t.release();
}

void ReleaseTransferBuffer(Device* d, TransferBuffer* t) {
    if (!t) return;
    defer(d, [d, t] {
        for (auto& b : t->backings) vmaDestroyBuffer(d->allocator, b->buffer, b->allocation);
        delete t;
    });
}

void* MapTransferBuffer(Device* d, TransferBuffer* t, bool cycle) {
    if (cycle && currentBacking(t)->pending.load() > 0) {
        size_t found = t->backings.size();
        for (size_t i = 0; i < t->backings.size(); ++i)
            if (t->backings[i]->pending.load() == 0) {
                found = i;
                break;
            }
        if (found == t->backings.size()) {
            TransferBacking* b = newBacking(d, t->info);
            if (!b) return nullptr;
            t->backings.emplace_back(b);
        }
        t->current = found;
    }
    TransferBacking* b = currentBacking(t);
    if (t->info.usage == TRANSFERBUFFERUSAGE_DOWNLOAD) vmaInvalidateAllocation(d->allocator, b->allocation, 0, VK_WHOLE_SIZE);
    return b->mapped;
}

void UnmapTransferBuffer(Device* d, TransferBuffer* t) {
    if (t->info.usage == TRANSFERBUFFERUSAGE_UPLOAD) vmaFlushAllocation(d->allocator, currentBacking(t)->allocation, 0, VK_WHOLE_SIZE);
}

// ------------------------------------------------------------------------------------------
// Command buffers
// ------------------------------------------------------------------------------------------

CommandBuffer* AcquireCommandBuffer(Device* d) {
    std::lock_guard<std::mutex> lock(d->mutex);
    return acquireLocked(d);
}

void PushVertexUniformData(CommandBuffer* c, uint32_t slot, const void* data, uint32_t length) {
    pushUniform(c, c->vertexUniforms, slot, data, length);
}
void PushFragmentUniformData(CommandBuffer* c, uint32_t slot, const void* data, uint32_t length) {
    pushUniform(c, c->fragmentUniforms, slot, data, length);
}
void PushComputeUniformData(CommandBuffer* c, uint32_t slot, const void* data, uint32_t length) {
    pushUniform(c, c->computeUniforms, slot, data, length);
}

namespace {

bool submit(CommandBuffer* c, bool holdFence) {
    Device* d = c->device;
    // A swapchain image acquired but never drawn into still has to reach the present layout.
    if (c->swapchain) {
        Texture* image = c->swapchain->images[c->imageIndex].get();
        if (image->fresh) {
            transition(c->cb, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            image->fresh = false;
        }
    }
    frameTimingEnd(c);
    if (vkEndCommandBuffer(c->cb) != VK_SUCCESS) {
        setError("vkEndCommandBuffer failed");
        return false;
    }
    c->fenceHeld = holdFence;
    std::lock_guard<std::mutex> lock(d->queueMutex);
    flushInit(d);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &c->cb;
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    Swapchain* s = c->swapchain;
    if (s) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &s->acquired[c->frameSlot];
        submit.pWaitDstStageMask = &waitStage;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &s->renderDone[c->imageIndex];
    }
    const VkResult r = vkQueueSubmit(d->queue, 1, &submit, c->fence);
    {
        std::lock_guard<std::mutex> lock2(d->mutex);
        c->submitted = true;
        d->inFlight.push_back(c);
    }
    if (r != VK_SUCCESS) {
        setError("vkQueueSubmit failed (%d)", int(r));
        if (r == VK_ERROR_DEVICE_LOST) reportDeviceLost(d);
        return false;
    }
    if (s) {
        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &s->renderDone[c->imageIndex];
        present.swapchainCount = 1;
        present.pSwapchains = &s->swapchain;
        present.pImageIndices = &c->imageIndex;
        const VkResult p = vkQueuePresentKHR(d->queue, &present);
        if (p == VK_ERROR_OUT_OF_DATE_KHR || p == VK_SUBOPTIMAL_KHR) s->outOfDate = true;
    }
    return true;
}

}  // namespace

bool SubmitCommandBuffer(CommandBuffer* c) { return submit(c, false); }

Fence* SubmitCommandBufferAndAcquireFence(CommandBuffer* c) {
    if (!submit(c, true)) return nullptr;
    return new Fence{c, c->serial};
}

bool WaitForIdle(Device* d) {
    {
        std::lock_guard<std::mutex> lock(d->queueMutex);
        vkDeviceWaitIdle(d->device);
    }
    std::lock_guard<std::mutex> lock(d->mutex);
    pollLocked(d);
    return true;
}

bool WaitForFences(Device* d, bool waitAll, Fence* const* fences, uint32_t count) {
    std::vector<VkFence> handles;
    for (uint32_t i = 0; i < count; ++i) handles.push_back(fences[i]->commands->fence);
    vkWaitForFences(d->device, uint32_t(handles.size()), handles.data(), waitAll, UINT64_MAX);
    std::lock_guard<std::mutex> lock(d->mutex);
    pollLocked(d);
    return true;
}

void ReleaseFence(Device* d, Fence* f) {
    if (!f) return;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        CommandBuffer* c = f->commands;
        c->fenceHeld = false;
        if (!c->submitted) recycle(d, c);     // already retired by pollLocked: recycle it now
    }
    delete f;
}

// ------------------------------------------------------------------------------------------
// Render passes
// ------------------------------------------------------------------------------------------

RenderPass* BeginRenderPass(CommandBuffer* c, const ColorTargetInfo* colours, uint32_t numColours, const DepthStencilTargetInfo* depth) {
    Device* d = c->device;
    RenderPass* p = &c->renderPass;
    *p = RenderPass{};
    p->commands = c;
    auto loadOp = [](LoadOp op) {
        return op == LOADOP_LOAD ? VK_ATTACHMENT_LOAD_OP_LOAD : op == LOADOP_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    };
    auto storeOp = [](StoreOp op) {
        return op == STOREOP_STORE || op == STOREOP_RESOLVE_AND_STORE ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    };
    std::vector<AttachmentDesc> cd, rd;
    std::vector<VkImageView> views;
    std::vector<VkClearValue> clears;
    std::vector<VkImageView> resolveViews;
    uint32_t width = 0, height = 0;
    for (uint32_t i = 0; i < numColours; ++i) {
        const ColorTargetInfo& t = colours[i];
        Texture* tex = t.texture;
        AttachmentDesc a;
        a.format = tex->format;
        a.samples = vkSamples(tex->info.sample_count);
        a.load = loadOp(t.load_op);
        a.store = storeOp(t.store_op);
        a.initial = t.load_op == LOADOP_LOAD ? currentLayout(tex) : VK_IMAGE_LAYOUT_UNDEFINED;
        a.final = tex->defaultLayout;
        cd.push_back(a);
        views.push_back(targetView(tex, t.mip_level, t.layer_or_depth_plane));
        VkClearValue v{};
        v.color = {{t.clear_color.r, t.clear_color.g, t.clear_color.b, t.clear_color.a}};
        clears.push_back(v);
        if (i == 0) {
            width = std::max(tex->info.width >> t.mip_level, 1u);
            height = std::max(tex->info.height >> t.mip_level, 1u);
        }
        AttachmentDesc r;
        if ((t.store_op == STOREOP_RESOLVE || t.store_op == STOREOP_RESOLVE_AND_STORE) && t.resolve_texture) {
            Texture* rt = t.resolve_texture;
            r.format = rt->format;
            r.samples = VK_SAMPLE_COUNT_1_BIT;
            r.load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            r.store = VK_ATTACHMENT_STORE_OP_STORE;
            r.initial = VK_IMAGE_LAYOUT_UNDEFINED;
            r.final = rt->defaultLayout;
            resolveViews.push_back(targetView(rt, t.resolve_mip_level, t.resolve_layer));
            p->swapchainTargets.push_back(rt);
        }
        rd.push_back(r);
        p->swapchainTargets.push_back(tex);
    }
    AttachmentDesc dd;
    if (depth && depth->texture) {
        Texture* tex = depth->texture;
        dd.format = tex->format;
        dd.samples = vkSamples(tex->info.sample_count);
        dd.load = loadOp(depth->load_op);
        dd.store = storeOp(depth->store_op);
        dd.stencilLoad = hasStencil(tex->info.format) ? loadOp(depth->stencil_load_op) : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        dd.stencilStore = hasStencil(tex->info.format) ? storeOp(depth->stencil_store_op) : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        dd.initial = depth->load_op == LOADOP_LOAD || dd.stencilLoad == VK_ATTACHMENT_LOAD_OP_LOAD ? currentLayout(tex) : VK_IMAGE_LAYOUT_UNDEFINED;
        dd.final = tex->defaultLayout;
        if (numColours == 0) {
            width = std::max(tex->info.width >> depth->mip_level, 1u);
            height = std::max(tex->info.height >> depth->mip_level, 1u);
        }
    }
    const bool hasDepth = depth && depth->texture;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    std::vector<VkImageView> all = views;
    for (VkImageView v : resolveViews) all.push_back(v);
    if (hasDepth) all.push_back(targetView(depth->texture, depth->mip_level, depth->layer));
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        pass = renderPassLocked(d, cd, rd, hasDepth ? &dd : nullptr);
        std::vector<uint64_t> key{uint64_t(pass), width, height};
        for (VkImageView v : all) key.push_back(uint64_t(v));
        auto it = d->framebuffers.find(key);
        if (it != d->framebuffers.end()) {
            framebuffer = it->second;
        } else {
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fi.renderPass = pass;
            fi.attachmentCount = uint32_t(all.size());
            fi.pAttachments = all.data();
            fi.width = width;
            fi.height = height;
            fi.layers = 1;
            vkCreateFramebuffer(d->device, &fi, nullptr, &framebuffer);
            d->framebuffers[key] = framebuffer;
        }
    }
    // Clear values follow the attachment order: colours, resolves, depth.
    for (size_t i = 0; i < resolveViews.size(); ++i) clears.push_back(VkClearValue{});
    if (hasDepth) {
        VkClearValue v{};
        v.depthStencil = {depth->clear_depth, depth->clear_stencil};
        clears.push_back(v);
    }
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = pass;
    bi.framebuffer = framebuffer;
    bi.renderArea = {{0, 0}, {width, height}};
    bi.clearValueCount = uint32_t(clears.size());
    bi.pClearValues = clears.data();
    vkCmdBeginRenderPass(c->cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    p->width = width;
    p->height = height;
    // The whole target as viewport (flipped: Direct3D clip space) and scissor.
    VkViewport vp{0, float(height), float(width), -float(height), 0.0f, 1.0f};
    vkCmdSetViewport(c->cb, 0, 1, &vp);
    VkRect2D sc{{0, 0}, {width, height}};
    vkCmdSetScissor(c->cb, 0, 1, &sc);
    const float constants[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(c->cb, constants);
    vkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    if (hasDepth) p->swapchainTargets.push_back(depth->texture);
    return p;
}

void BindGraphicsPipeline(RenderPass* p, GraphicsPipeline* g) {
    if (!g) return;
    vkCmdBindPipeline(p->commands->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g->pipeline);
    p->pipeline = g;
    p->vertexDirty = p->fragmentDirty = p->tableDirty = true;
    p->commands->vertexUniforms.dirty = p->commands->fragmentUniforms.dirty = true;
}

void SetViewport(RenderPass* p, const Viewport* v) {
    VkViewport vp{v->x, v->y + v->h, v->w, -v->h, v->min_depth, v->max_depth};
    vkCmdSetViewport(p->commands->cb, 0, 1, &vp);
}

void SetScissor(RenderPass* p, const SDL_Rect* r) {
    VkRect2D sc{{std::max(r->x, 0), std::max(r->y, 0)}, {uint32_t(std::max(r->w, 0)), uint32_t(std::max(r->h, 0))}};
    vkCmdSetScissor(p->commands->cb, 0, 1, &sc);
}

void SetBlendConstants(RenderPass* p, SDL_FColor c) {
    const float constants[4] = {c.r, c.g, c.b, c.a};
    vkCmdSetBlendConstants(p->commands->cb, constants);
}

void SetStencilReference(RenderPass* p, uint8_t reference) { vkCmdSetStencilReference(p->commands->cb, VK_STENCIL_FACE_FRONT_AND_BACK, reference); }

void BindVertexBuffers(RenderPass* p, uint32_t firstSlot, const BufferBinding* bindings, uint32_t count) {
    std::array<VkBuffer, 16> buffers{};
    std::array<VkDeviceSize, 16> offsets{};
    count = std::min(count, 16u);
    for (uint32_t i = 0; i < count; ++i) {
        buffers[i] = bindings[i].buffer->buffer;
        offsets[i] = bindings[i].offset;
    }
    vkCmdBindVertexBuffers(p->commands->cb, firstSlot, count, buffers.data(), offsets.data());
}

void BindIndexBuffer(RenderPass* p, const BufferBinding* binding, IndexElementSize size) {
    vkCmdBindIndexBuffer(p->commands->cb, binding->buffer->buffer, binding->offset,
                         size == INDEXELEMENTSIZE_16BIT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
}

void BindVertexSamplers(RenderPass* p, uint32_t firstSlot, const TextureSamplerBinding* bindings, uint32_t count) {
    for (uint32_t i = 0; i < count && firstSlot + i < kMaxSamplers; ++i) p->vertexSamplers[firstSlot + i] = bindings[i];
    p->vertexDirty = true;
}

void BindVertexStorageBuffers(RenderPass* p, uint32_t firstSlot, Buffer* const* buffers, uint32_t count) {
    for (uint32_t i = 0; i < count && firstSlot + i < kMaxStorageBuffers; ++i) p->vertexStorage[firstSlot + i] = buffers[i];
    p->vertexDirty = true;
}

void BindFragmentSamplers(RenderPass* p, uint32_t firstSlot, const TextureSamplerBinding* bindings, uint32_t count) {
    for (uint32_t i = 0; i < count && firstSlot + i < kMaxSamplers; ++i) p->fragmentSamplers[firstSlot + i] = bindings[i];
    p->fragmentDirty = true;
}

void BindFragmentAccelerationStructure(RenderPass* p, AccelerationStructure* structure) {
    p->fragmentAcceleration = structure;
    p->fragmentDirty = true;
}

void BindFragmentTextureTable(RenderPass* p, Texture* const* textures, uint32_t count, Sampler* sampler) {
    p->tableTextures.assign(textures, textures + count);
    p->tableSampler = sampler;
    p->tableDirty = true;
}

void BindFragmentStorageBuffers(RenderPass* p, uint32_t firstSlot, Buffer* const* buffers, uint32_t count) {
    for (uint32_t i = 0; i < count && firstSlot + i < kMaxStorageBuffers; ++i) p->fragmentStorage[firstSlot + i] = buffers[i];
    p->fragmentDirty = true;
}

void DrawIndexedPrimitives(RenderPass* p, uint32_t numIndices, uint32_t numInstances, uint32_t firstIndex, int32_t vertexOffset,
                           uint32_t firstInstance) {
    flushGraphics(p);
    vkCmdDrawIndexed(p->commands->cb, numIndices, numInstances, firstIndex, vertexOffset, firstInstance);
}

void DrawPrimitives(RenderPass* p, uint32_t numVertices, uint32_t numInstances, uint32_t firstVertex, uint32_t firstInstance) {
    flushGraphics(p);
    vkCmdDraw(p->commands->cb, numVertices, numInstances, firstVertex, firstInstance);
}

void EndRenderPass(RenderPass* p) {
    vkCmdEndRenderPass(p->commands->cb);
    for (Texture* t : p->swapchainTargets) touched(t);
    p->pipeline = nullptr;
}

// ------------------------------------------------------------------------------------------
// Compute passes
// ------------------------------------------------------------------------------------------

ComputePass* BeginComputePass(CommandBuffer* c, const StorageTextureReadWriteBinding*, uint32_t numTextures,
                              const StorageBufferReadWriteBinding* buffers, uint32_t numBuffers) {
    if (numTextures) setError("BeginComputePass: read-write storage textures are not supported");
    ComputePass* p = &c->computePass;
    *p = ComputePass{};
    p->commands = c;
    for (uint32_t i = 0; i < numBuffers; ++i) p->readWrite.push_back(buffers[i].buffer);
    fullBarrier(c->cb);
    return p;
}

void BindComputePipeline(ComputePass* p, ComputePipeline* pipeline) {
    vkCmdBindPipeline(p->commands->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
    p->pipeline = pipeline;
    p->dirty = true;
    p->commands->computeUniforms.dirty = true;
}

void BindComputeSamplers(ComputePass* p, uint32_t firstSlot, const TextureSamplerBinding* bindings, uint32_t count) {
    for (uint32_t i = 0; i < count && firstSlot + i < kMaxSamplers; ++i) p->samplers[firstSlot + i] = bindings[i];
    p->dirty = true;
}

void BindComputeStorageBuffers(ComputePass* p, uint32_t firstSlot, Buffer* const* buffers, uint32_t count) {
    for (uint32_t i = 0; i < count && firstSlot + i < kMaxStorageBuffers; ++i) p->readOnly[firstSlot + i] = buffers[i];
    p->dirty = true;
}

void DispatchCompute(ComputePass* p, uint32_t x, uint32_t y, uint32_t z) {
    CommandBuffer* c = p->commands;
    ComputePipeline* g = p->pipeline;
    if (!g) return;
    if (p->dirty) {
        bindResources(c, VK_PIPELINE_BIND_POINT_COMPUTE, g->layout, g->sets[0], 0, p->samplers.data(), g->samplers, p->readOnly.data(),
                      g->roBuffers, g->roTextures);
        if (g->rwBuffers)
            bindResources(c, VK_PIPELINE_BIND_POINT_COMPUTE, g->layout, g->sets[1], 1, nullptr, 0, p->readWrite.data(),
                          std::min<uint32_t>(g->rwBuffers, uint32_t(p->readWrite.size())), g->rwTextures);
        p->dirty = false;
    }
    if (c->computeUniforms.dirty) bindUniforms(c, VK_PIPELINE_BIND_POINT_COMPUTE, g->layout, g->sets[2], 2, c->computeUniforms, g->uniforms);
    vkCmdDispatch(c->cb, x, y, z);
}

void EndComputePass(ComputePass* p) {
    fullBarrier(p->commands->cb);
    p->pipeline = nullptr;
}

// ------------------------------------------------------------------------------------------
// Copies
// ------------------------------------------------------------------------------------------

CopyPass* BeginCopyPass(CommandBuffer* c) {
    CopyPass* p = &c->copyPass;
    p->commands = c;
    fullBarrier(c->cb);
    return p;
}

void EndCopyPass(CopyPass* p) { fullBarrier(p->commands->cb); }

namespace {

void useBacking(CommandBuffer* c, TransferBacking* b) {
    b->pending.fetch_add(1);
    c->backings.push_back(b);
}

VkBufferImageCopy bufferImageCopy(Texture* t, uint32_t offset, uint32_t pixelsPerRow, uint32_t rowsPerLayer, uint32_t mip, uint32_t layer,
                                  uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t dd) {
    VkBufferImageCopy r{};
    r.bufferOffset = offset;
    r.bufferRowLength = pixelsPerRow;
    r.bufferImageHeight = rowsPerLayer;
    const bool is3D = t->info.type == TEXTURETYPE_3D;
    r.imageSubresource = {isDepthFormat(t->info.format) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : t->aspect, mip, is3D ? 0 : layer,
                          is3D ? 1 : std::max(dd, 1u)};
    r.imageOffset = {int32_t(x), int32_t(y), is3D ? int32_t(z) : 0};
    r.imageExtent = {w, h, is3D ? std::max(dd, 1u) : 1u};
    return r;
}

}  // namespace

void UploadToTexture(CopyPass* p, const TextureTransferInfo* source, const TextureRegion* destination, bool) {
    CommandBuffer* c = p->commands;
    Texture* t = destination->texture;
    TransferBacking* b = currentBacking(source->transfer_buffer);
    useBacking(c, b);
    const VkImageLayout from = currentLayout(t);
    transition(c->cb, t, from, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkBufferImageCopy r = bufferImageCopy(t, source->offset, source->pixels_per_row, source->rows_per_layer, destination->mip_level,
                                                destination->layer, destination->x, destination->y, destination->z, destination->w,
                                                destination->h, destination->d);
    vkCmdCopyBufferToImage(c->cb, b->buffer, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    transition(c->cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, t->defaultLayout);
    touched(t);
}

void UploadToBuffer(CopyPass* p, const TransferBufferLocation* source, const BufferRegion* destination, bool) {
    CommandBuffer* c = p->commands;
    TransferBacking* b = currentBacking(source->transfer_buffer);
    useBacking(c, b);
    VkBufferCopy r{source->offset, destination->offset, destination->size};
    vkCmdCopyBuffer(c->cb, b->buffer, destination->buffer->buffer, 1, &r);
    fullBarrier(c->cb);
}

void CopyTextureToTexture(CopyPass* p, const TextureLocation* source, const TextureLocation* destination, uint32_t w, uint32_t h, uint32_t dd,
                          bool) {
    CommandBuffer* c = p->commands;
    Texture* s = source->texture;
    Texture* t = destination->texture;
    transition(c->cb, s, currentLayout(s), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(c->cb, t, currentLayout(t), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy r{};
    r.srcSubresource = {s->aspect, source->mip_level, source->layer, 1};
    r.srcOffset = {int32_t(source->x), int32_t(source->y), int32_t(source->z)};
    r.dstSubresource = {t->aspect, destination->mip_level, destination->layer, 1};
    r.dstOffset = {int32_t(destination->x), int32_t(destination->y), int32_t(destination->z)};
    r.extent = {w, h, std::max(dd, 1u)};
    vkCmdCopyImage(c->cb, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    transition(c->cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->defaultLayout);
    transition(c->cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, t->defaultLayout);
    touched(s);
    touched(t);
}

void DownloadFromTexture(CopyPass* p, const TextureRegion* source, const TextureTransferInfo* destination) {
    CommandBuffer* c = p->commands;
    Texture* t = source->texture;
    TransferBacking* b = currentBacking(destination->transfer_buffer);
    useBacking(c, b);
    transition(c->cb, t, currentLayout(t), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy r = bufferImageCopy(t, destination->offset, destination->pixels_per_row, destination->rows_per_layer, source->mip_level,
                                                source->layer, source->x, source->y, source->z, source->w, source->h, source->d);
    vkCmdCopyImageToBuffer(c->cb, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b->buffer, 1, &r);
    transition(c->cb, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->defaultLayout);
    touched(t);
    // The host reads it after the fence: make the transfer's writes visible to the host.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void DownloadFromBuffer(CopyPass* p, const BufferRegion* source, const TransferBufferLocation* destination) {
    CommandBuffer* c = p->commands;
    TransferBacking* b = currentBacking(destination->transfer_buffer);
    useBacking(c, b);
    VkBufferCopy r{source->offset, destination->offset, source->size};
    vkCmdCopyBuffer(c->cb, source->buffer->buffer, b->buffer, 1, &r);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void BlitTexture(CommandBuffer* c, const BlitInfo* info) {
    Texture* s = info->source.texture;
    Texture* t = info->destination.texture;
    fullBarrier(c->cb);
    transition(c->cb, s, currentLayout(s), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, info->source.mip_level, 1);
    transition(c->cb, t, currentLayout(t), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, info->destination.mip_level, 1);
    VkImageBlit r{};
    r.srcSubresource = {s->aspect, info->source.mip_level, info->source.layer_or_depth_plane, 1};
    r.srcOffsets[0] = {int32_t(info->source.x), int32_t(info->source.y), 0};
    r.srcOffsets[1] = {int32_t(info->source.x + info->source.w), int32_t(info->source.y + info->source.h), 1};
    r.dstSubresource = {t->aspect, info->destination.mip_level, info->destination.layer_or_depth_plane, 1};
    r.dstOffsets[0] = {int32_t(info->destination.x), int32_t(info->destination.y), 0};
    r.dstOffsets[1] = {int32_t(info->destination.x + info->destination.w), int32_t(info->destination.y + info->destination.h), 1};
    if (info->flip_mode & SDL_FLIP_HORIZONTAL) std::swap(r.dstOffsets[0].x, r.dstOffsets[1].x);
    if (info->flip_mode & SDL_FLIP_VERTICAL) std::swap(r.dstOffsets[0].y, r.dstOffsets[1].y);
    vkCmdBlitImage(c->cb, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r,
                   info->filter == FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    transition(c->cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->defaultLayout, info->source.mip_level, 1);
    transition(c->cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, t->defaultLayout, info->destination.mip_level, 1);
    // A fresh swapchain image's other mips do not exist; its whole image is now in its default layout.
    touched(s);
    touched(t);
}

// ------------------------------------------------------------------------------------------
// Windows and swapchains
// ------------------------------------------------------------------------------------------

bool ClaimWindowForDevice(Device* d, SDL_Window* window) {
    auto s = std::make_unique<Swapchain>();
    s->window = window;
    if (!SDL_Vulkan_CreateSurface(window, d->instance, nullptr, &s->surface)) {
        setError("SDL_Vulkan_CreateSurface failed: %s (the window needs SDL_WINDOW_VULKAN)", SDL_GetError());
        return false;
    }
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(d->physical, d->family, s->surface, &supported);
    if (!supported) {
        setError("the GPU's queue cannot present to this window");
        SDL_Vulkan_DestroySurface(d->instance, s->surface, nullptr);
        return false;
    }
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore& a : s->acquired) vkCreateSemaphore(d->device, &sem, nullptr, &a);
    createSwapchain(d, s.get());
    d->swapchains[window] = std::move(s);
    return true;
}

void ReleaseWindowFromDevice(Device* d, SDL_Window* window) {
    auto it = d->swapchains.find(window);
    if (it == d->swapchains.end()) return;
    {
        std::lock_guard<std::mutex> lock(d->queueMutex);
        vkDeviceWaitIdle(d->device);
    }
    Swapchain* s = it->second.get();
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        pollLocked(d);
    }
    destroySwapchainImages(d, s);
    for (VkSemaphore sem : s->acquired) vkDestroySemaphore(d->device, sem, nullptr);
    if (s->swapchain) vkDestroySwapchainKHR(d->device, s->swapchain, nullptr);
    SDL_Vulkan_DestroySurface(d->instance, s->surface, nullptr);
    d->swapchains.erase(it);
}

bool WindowSupportsPresentMode(Device* d, SDL_Window* window, PresentMode mode) {
    auto it = d->swapchains.find(window);
    if (it == d->swapchains.end()) return false;
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(d->physical, it->second->surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(d->physical, it->second->surface, &count, modes.data());
    const VkPresentModeKHR wanted = mode == PRESENTMODE_IMMEDIATE ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                    : mode == PRESENTMODE_MAILBOX ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    return std::find(modes.begin(), modes.end(), wanted) != modes.end();
}

bool SetSwapchainParameters(Device* d, SDL_Window* window, SwapchainComposition, PresentMode mode) {
    auto it = d->swapchains.find(window);
    if (it == d->swapchains.end()) return false;
    if (it->second->mode != mode) {
        it->second->mode = mode;
        it->second->outOfDate = true;
    }
    return true;
}

TextureFormat GetSwapchainTextureFormat(Device* d, SDL_Window* window) {
    auto it = d->swapchains.find(window);
    if (it == d->swapchains.end()) return TEXTUREFORMAT_INVALID;
    return it->second->format == VK_FORMAT_R8G8B8A8_UNORM ? TEXTUREFORMAT_R8G8B8A8_UNORM : TEXTUREFORMAT_B8G8R8A8_UNORM;
}

bool WaitAndAcquireSwapchainTexture(CommandBuffer* c, SDL_Window* window, Texture** texture, uint32_t* width, uint32_t* height) {
    Device* d = c->device;
    *texture = nullptr;
    auto it = d->swapchains.find(window);
    if (it == d->swapchains.end()) return false;
    Swapchain* s = it->second.get();
    // The frame slot's previous command buffer must be done before its semaphore is used again.
    const uint32_t slot = s->slot;
    if (s->slotCommands[slot]) {
        CommandBuffer* old = s->slotCommands[slot];
        bool wait = false;
        {
            std::lock_guard<std::mutex> lock(d->mutex);
            wait = old->submitted && old->serial == s->slotSerial[slot];
        }
        const uint64_t t0 = frameTimingWanted() ? SDL_GetTicksNS() : 0;
        if (wait) vkWaitForFences(d->device, 1, &old->fence, VK_TRUE, UINT64_MAX);
        if (t0) {
            std::lock_guard<std::mutex> lock(d->mutex);
            d->fenceWaitNs += double(SDL_GetTicksNS() - t0);
        }
        s->slotCommands[slot] = nullptr;
    }
    if (s->outOfDate && !createSwapchain(d, s)) return true;    // minimised: no image this frame (not an error)
    uint32_t index = 0;
    const uint64_t t1 = frameTimingWanted() ? SDL_GetTicksNS() : 0;
    VkResult r = vkAcquireNextImageKHR(d->device, s->swapchain, UINT64_MAX, s->acquired[slot], VK_NULL_HANDLE, &index);
    if (t1) {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->imageWaitNs += double(SDL_GetTicksNS() - t1);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        s->outOfDate = true;
        if (!createSwapchain(d, s)) return true;
        r = vkAcquireNextImageKHR(d->device, s->swapchain, UINT64_MAX, s->acquired[slot], VK_NULL_HANDLE, &index);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        setError("vkAcquireNextImageKHR failed (%d)", int(r));
        return false;
    }
    if (r == VK_SUBOPTIMAL_KHR) s->outOfDate = true;
    c->swapchain = s;
    c->imageIndex = index;
    c->frameSlot = slot;
    s->slotCommands[slot] = c;
    s->slotSerial[slot] = c->serial;
    s->slot = (slot + 1) % kFramesInFlight;
    Texture* image = s->images[index].get();
    image->fresh = true;
    *texture = image;
    if (width) *width = s->extent.width;
    if (height) *height = s->extent.height;
    return true;
}

// ------------------------------------------------------------------------------------------
// Queries
// ------------------------------------------------------------------------------------------

bool TextureSupportsFormat(Device* d, TextureFormat format, TextureType type, TextureUsageFlags usage) {
    const VkFormat f = vkFormat(format);
    if (f == VK_FORMAT_UNDEFINED) return false;
    if (type == TEXTURETYPE_CUBE_ARRAY && !d->features.imageCubeArray) return false;
    VkFormatProperties props{};
    vkGetPhysicalDeviceFormatProperties(d->physical, f, &props);
    const VkFormatFeatureFlags have = props.optimalTilingFeatures;
    if ((usage & TEXTUREUSAGE_SAMPLER) && !(have & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
    if ((usage & TEXTUREUSAGE_COLOR_TARGET) && !(have & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return false;
    if ((usage & TEXTUREUSAGE_DEPTH_STENCIL_TARGET) && !(have & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) return false;
    if ((usage & (TEXTUREUSAGE_GRAPHICS_STORAGE_READ | TEXTUREUSAGE_COMPUTE_STORAGE_READ | TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) &&
        !(have & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
        return false;
    return true;
}

bool TextureSupportsSampleCount(Device* d, TextureFormat format, SampleCount count) {
    const VkSampleCountFlags flags = isDepthFormat(format) ? d->properties.limits.framebufferDepthSampleCounts
                                                           : d->properties.limits.framebufferColorSampleCounts;
    return (flags & vkSamples(count)) != 0;
}


// ------------------------------------------------------------------------------------------
// Acceleration structures (ray queries)
// ------------------------------------------------------------------------------------------

namespace {

VkDeviceAddress bufferAddress(Device* d, VkBuffer buffer) {
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = buffer;
    return vkGetBufferDeviceAddressKHR(d->device, &info);
}

// A buffer for one command buffer's use (build scratch, instances), destroyed once that command buffer completes.
struct TemporaryBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkDeviceAddress address = 0;
    void* mapped = nullptr;
};
TemporaryBuffer temporaryBuffer(Device* d, VkDeviceSize bytes, VkBufferUsageFlags usage, bool host, VkDeviceSize alignment) {
    TemporaryBuffer t;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = std::max<VkDeviceSize>(bytes, 16);
    ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = host ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (host) alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBufferWithAlignment(d->allocator, &ci, &alloc, alignment, &t.buffer, &t.allocation, &info) != VK_SUCCESS) {
        setError("acceleration structure: a %llu-byte buffer could not be allocated", (unsigned long long)bytes);
        return TemporaryBuffer{};
    }
    t.mapped = info.pMappedData;
    t.address = bufferAddress(d, t.buffer);
    trackAddress(d, t.address, ci.size, "temporary");
    untrackAddress(d, t.address, false);
    VkBuffer buffer = t.buffer;
    VmaAllocation allocation = t.allocation;
    const uint64_t address = t.address;
    defer(d, [d, buffer, allocation, address] {
        untrackAddress(d, address, true);
        vmaDestroyBuffer(d->allocator, buffer, allocation);
    });
    return t;
}

// The structure's storage for `bytes`; false when it could not be allocated.
bool allocateStructure(Device* d, AccelerationStructure* a, VkDeviceSize bytes) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = bytes;
    ci.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateBuffer(d->allocator, &ci, &alloc, &a->buffer, &a->allocation, nullptr) != VK_SUCCESS) {
        setError("acceleration structure: %llu bytes could not be allocated", (unsigned long long)bytes);
        return false;
    }
    VkAccelerationStructureCreateInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    info.buffer = a->buffer;
    info.size = bytes;
    info.type = a->topLevel ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (vkCreateAccelerationStructureKHR(d->device, &info, nullptr, &a->handle) != VK_SUCCESS) {
        vmaDestroyBuffer(d->allocator, a->buffer, a->allocation);
        a->buffer = VK_NULL_HANDLE;
        setError("vkCreateAccelerationStructureKHR failed");
        return false;
    }
    a->bytes = bytes;
    trackAddress(d, bufferAddress(d, a->buffer), bytes, a->topLevel ? "top level" : "bottom level");
    VkAccelerationStructureDeviceAddressInfoKHR address{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    address.accelerationStructure = a->handle;
    a->address = vkGetAccelerationStructureDeviceAddressKHR(d->device, &address);
    return true;
}

// Destroys a structure's handle and storage once no command buffer in flight can use them.
// A buffer an acceleration structure keeps (KeptBuffer), or one freed once nothing in flight uses it.
bool makeKeptBuffer(Device* d, AccelerationStructure::KeptBuffer& k, VkDeviceSize bytes, VkBufferUsageFlags usage, bool host,
                    VkDeviceSize alignment) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = std::max<VkDeviceSize>(bytes, 16);
    ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = host ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (host) alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBufferWithAlignment(d->allocator, &ci, &alloc, alignment, &k.buffer, &k.allocation, &info) != VK_SUCCESS) {
        setError("acceleration structure: a %llu-byte buffer could not be allocated", (unsigned long long)bytes);
        k = AccelerationStructure::KeptBuffer{};
        return false;
    }
    k.bytes = ci.size;
    k.mapped = info.pMappedData;
    k.address = bufferAddress(d, k.buffer);
    trackAddress(d, k.address, ci.size, host ? "kept instances" : "kept scratch");
    k.serial = 0;
    return true;
}

void freeKeptBuffer(Device* d, AccelerationStructure::KeptBuffer& k) {
    if (!k.buffer) return;
    const VkBuffer buffer = k.buffer;
    VmaAllocation allocation = k.allocation;
    const uint64_t address = k.address;
    untrackAddress(d, address, false);
    defer(d, [d, buffer, allocation, address] {
        untrackAddress(d, address, true);
        vmaDestroyBuffer(d->allocator, buffer, allocation);
    });
    k = AccelerationStructure::KeptBuffer{};
}

void releaseStructureStorage(Device* d, AccelerationStructure* a) {
    if (!a->handle) return;
    const VkAccelerationStructureKHR handle = a->handle;
    const VkBuffer buffer = a->buffer;
    VmaAllocation allocation = a->allocation;
    const uint64_t storage = bufferAddress(d, buffer);
    untrackAddress(d, storage, false);
    defer(d, [d, handle, buffer, allocation, storage] {
        untrackAddress(d, storage, true);
        vkDestroyAccelerationStructureKHR(d->device, handle, nullptr);
        vmaDestroyBuffer(d->allocator, buffer, allocation);
    });
    a->handle = VK_NULL_HANDLE;
    a->buffer = VK_NULL_HANDLE;
    a->allocation = nullptr;
    a->address = 0;
    a->bytes = 0;
}


}  // namespace

namespace {
AccelerationStructure* createBottomLevel(Device* d, const BottomLevelGeometry* geometries, uint32_t count, bool dynamic);
}

AccelerationStructure* CreateBottomLevel(Device* d, const BottomLevelGeometry* geometries, uint32_t count) {
    return createBottomLevel(d, geometries, count, false);
}

AccelerationStructure* CreateDynamicBottomLevel(Device* d, const BottomLevelGeometry* geometries, uint32_t count) {
    return createBottomLevel(d, geometries, count, true);
}

namespace {
AccelerationStructure* createBottomLevel(Device* d, const BottomLevelGeometry* geometries, uint32_t count, bool dynamic) {
    if (!d->rayQuery || count == 0) return nullptr;
    auto a = std::make_unique<AccelerationStructure>();
    std::vector<uint32_t> primitives;
    for (uint32_t i = 0; i < count; ++i) {
        const BottomLevelGeometry& g = geometries[i];
        if (!g.vertices || !g.indices || g.vertexCount == 0 || g.indexCount < 3) continue;
        VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geometry.flags = g.opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
        VkAccelerationStructureGeometryTrianglesDataKHR& t = geometry.geometry.triangles;
        t.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        t.vertexData.deviceAddress = bufferAddress(d, g.vertices->buffer) + g.vertexOffset;
        t.vertexStride = g.vertexStride;
        t.maxVertex = g.vertexCount - 1;
        t.indexType = VK_INDEX_TYPE_UINT32;
        t.indexData.deviceAddress = bufferAddress(d, g.indices->buffer) + VkDeviceSize(g.firstIndex) * 4;
        a->geometries.push_back(geometry);
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount = g.indexCount / 3;
        a->ranges.push_back(range);
        primitives.push_back(range.primitiveCount);
    }
    if (a->geometries.empty()) return nullptr;
    VkAccelerationStructureBuildGeometryInfoKHR build{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    build.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    build.flags = dynamic ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR
                          : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    build.geometryCount = uint32_t(a->geometries.size());
    build.pGeometries = a->geometries.data();
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(d->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build, primitives.data(), &sizes);
    if (!allocateStructure(d, a.get(), sizes.accelerationStructureSize)) return nullptr;
    a->scratchBytes = sizes.buildScratchSize;
    a->dynamic = dynamic;
    a->updateScratchBytes = sizes.updateScratchSize;
    return a.release();
}
}  // namespace

void RefitBottomLevels(CommandBuffer* c, AccelerationStructure* const* structures, uint32_t count) {
    Device* d = c->device;
    if (!d->rayQuery || count == 0) return;
    VkDeviceSize scratch = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const AccelerationStructure* a = structures[i];
        if (a && a->dynamic) scratch += alignUp(a->built ? a->updateScratchBytes : a->scratchBytes, d->scratchAlignment);
    }
    if (scratch == 0) return;
    const TemporaryBuffer scratchBuffer =
        temporaryBuffer(d, scratch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, d->scratchAlignment);
    if (!scratchBuffer.buffer) return;
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> builds;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
    VkDeviceSize offset = 0;
    for (uint32_t i = 0; i < count; ++i) {
        AccelerationStructure* a = structures[i];
        if (!a || !a->dynamic) continue;
        VkAccelerationStructureBuildGeometryInfoKHR build{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        build.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        build.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        build.mode = a->built ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        build.srcAccelerationStructure = a->built ? a->handle : VK_NULL_HANDLE;
        build.dstAccelerationStructure = a->handle;
        build.geometryCount = uint32_t(a->geometries.size());
        build.pGeometries = a->geometries.data();
        build.scratchData.deviceAddress = scratchBuffer.address + offset;
        offset += alignUp(a->built ? a->updateScratchBytes : a->scratchBytes, d->scratchAlignment);
        builds.push_back(build);
        ranges.push_back(a->ranges.data());
    }
    // The vertices were written just before (the skinning pass); the previous frame's rays may still read the structures.
    fullBarrier(c->cb);
    vkCmdBuildAccelerationStructuresKHR(c->cb, uint32_t(builds.size()), builds.data(), ranges.data());
    fullBarrier(c->cb);
    for (uint32_t i = 0; i < count; ++i)
        if (structures[i] && structures[i]->dynamic) structures[i]->built = true;
}

void BuildBottomLevels(CommandBuffer* c, AccelerationStructure* const* structures, uint32_t count) {
    Device* d = c->device;
    if (!d->rayQuery || count == 0) return;
    // One scratch buffer, each build at its own aligned offset (builds in one call may run at once).
    VkDeviceSize scratch = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (structures[i] && !structures[i]->built && !structures[i]->dynamic) scratch += alignUp(structures[i]->scratchBytes, d->scratchAlignment);
    if (scratch == 0) return;
    const TemporaryBuffer scratchBuffer =
        temporaryBuffer(d, scratch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, d->scratchAlignment);
    if (!scratchBuffer.buffer) return;
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> builds;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
    VkDeviceSize offset = 0;
    for (uint32_t i = 0; i < count; ++i) {
        AccelerationStructure* a = structures[i];
        if (!a || a->built || a->dynamic) continue;
        VkAccelerationStructureBuildGeometryInfoKHR build{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        build.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        build.dstAccelerationStructure = a->handle;
        build.geometryCount = uint32_t(a->geometries.size());
        build.pGeometries = a->geometries.data();
        build.scratchData.deviceAddress = scratchBuffer.address + offset;
        offset += alignUp(a->scratchBytes, d->scratchAlignment);
        builds.push_back(build);
        ranges.push_back(a->ranges.data());
    }
    vkCmdBuildAccelerationStructuresKHR(c->cb, uint32_t(builds.size()), builds.data(), ranges.data());
    fullBarrier(c->cb);
    for (uint32_t i = 0; i < count; ++i) {
        AccelerationStructure* a = structures[i];
        if (!a || a->built || a->dynamic) continue;
        a->built = true;
        // The geometry pointed into the mesh's buffers: not needed once built (the buffers may go).
        a->geometries.clear();
        a->geometries.shrink_to_fit();
        a->ranges.clear();
        a->ranges.shrink_to_fit();
    }
}

bool AccelerationStructureBuilt(const AccelerationStructure* a) { return a && a->built; }
uint64_t AccelerationStructureBytes(const AccelerationStructure* a) { return a ? uint64_t(a->bytes) : 0; }

uint64_t BufferDeviceAddress(Device* d, Buffer* b) {
    if (!d->rayQuery || !b || !b->buffer) return 0;
    return uint64_t(bufferAddress(d, b->buffer));
}

AccelerationStructure* CreateTopLevel(Device* d) {
    if (!d->rayQuery) return nullptr;
    auto a = std::make_unique<AccelerationStructure>();
    a->topLevel = true;
    return a.release();
}

void BuildTopLevel(CommandBuffer* c, AccelerationStructure* top, const AccelerationInstance* instances, uint32_t count) {
    Device* d = c->device;
    if (!d->rayQuery || !top) return;
    // The instances as Vulkan reads them (ones without a built bottom level are left out), in a kept instance buffer no command
    // buffer in flight still reads - grown by half again when too small.
    const VkDeviceSize instanceBytes = VkDeviceSize(std::max<uint32_t>(count, 1)) * sizeof(VkAccelerationStructureInstanceKHR);
    AccelerationStructure::KeptBuffer* slot = nullptr;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        pollLocked(d);
        for (AccelerationStructure::KeptBuffer& k : top->instanceBuffers)
            if (k.serial == 0 || !d->liveSerials.count(k.serial)) {
                slot = &k;
                break;
            }
    }
    if (!slot) {
        top->instanceBuffers.emplace_back();
        slot = &top->instanceBuffers.back();
    }
    if (slot->bytes < instanceBytes) {
        freeKeptBuffer(d, *slot);
        if (!makeKeptBuffer(d, *slot, instanceBytes + instanceBytes / 2, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                            true, 16) || !slot->mapped)
            return;
    }
    slot->serial = c->serial;
    struct {
        VmaAllocation allocation;
        VkDeviceAddress address;
        void* mapped;
    } instanceBuffer{slot->allocation, slot->address, slot->mapped};
    auto* out = static_cast<VkAccelerationStructureInstanceKHR*>(instanceBuffer.mapped);
    uint32_t used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const AccelerationInstance& in = instances[i];
        if (!in.bottom || !in.bottom->built || !in.mask) continue;
        // Built in local memory and copied whole: the custom index and mask are bitfields, and assigning one reads the word back
        // first - from write-combined (often device-local) memory that cost ~2 us an instance.
        VkAccelerationStructureInstanceKHR v{};
        std::memcpy(v.transform.matrix, in.transform, sizeof v.transform.matrix);
        v.instanceCustomIndex = in.customIndex & 0xFFFFFFu;
        v.mask = in.mask;
        v.instanceShaderBindingTableRecordOffset = 0;
        v.flags = in.flags;
        v.accelerationStructureReference = in.bottom->address;
        std::memcpy(&out[used++], &v, sizeof v);
    }
    vmaFlushAllocation(d->allocator, instanceBuffer.allocation, 0, VK_WHOLE_SIZE);

    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    geometry.geometry.instances.arrayOfPointers = VK_FALSE;
    geometry.geometry.instances.data.deviceAddress = instanceBuffer.address;
    VkAccelerationStructureBuildGeometryInfoKHR build{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    build.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    build.geometryCount = 1;
    build.pGeometries = &geometry;

    // Sized for the capacity (grown by half again when exceeded), so a frame with a few more instances does not reallocate.
    if (!top->handle || used > top->capacity) {
        const uint32_t capacity = std::max<uint32_t>(used + used / 2, 256);
        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(d->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build, &capacity, &sizes);
        releaseStructureStorage(d, top);
        if (!allocateStructure(d, top, sizes.accelerationStructureSize)) {
            top->capacity = 0;
            return;
        }
        top->capacity = capacity;
        top->scratchBytes = sizes.buildScratchSize;
    }
    if (top->scratch.bytes < top->scratchBytes) {
        freeKeptBuffer(d, top->scratch);
        if (!makeKeptBuffer(d, top->scratch, top->scratchBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, d->scratchAlignment)) return;
    }
    build.dstAccelerationStructure = top->handle;
    build.scratchData.deviceAddress = top->scratch.address;
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = used;
    const VkAccelerationStructureBuildRangeInfoKHR* rangePointer = &range;
    // The previous frame's rays may still read the structure: everything before finishes first.
    fullBarrier(c->cb);
    vkCmdBuildAccelerationStructuresKHR(c->cb, 1, &build, &rangePointer);
    fullBarrier(c->cb);
    top->built = true;
}

void ReleaseAccelerationStructure(Device* d, AccelerationStructure* a) {
    if (!a) return;
    releaseStructureStorage(d, a);
    for (AccelerationStructure::KeptBuffer& k : a->instanceBuffers) freeKeptBuffer(d, k);
    freeKeptBuffer(d, a->scratch);
    delete a;
}

// ------------------------------------------------------------------------------------------
// Timestamps
// ------------------------------------------------------------------------------------------

struct TimestampQueries {
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t count = 0;
};

TimestampQueries* CreateTimestampQueries(Device* d, uint32_t count) {
    if (!d || d->timestampBits == 0 || d->properties.limits.timestampPeriod <= 0.0f || count == 0) return nullptr;
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = count;
    auto* q = new TimestampQueries;
    if (vkCreateQueryPool(d->device, &ci, nullptr, &q->pool) != VK_SUCCESS) {
        delete q;
        return nullptr;
    }
    q->count = count;
    return q;
}

void ReleaseTimestampQueries(Device* d, TimestampQueries* q) {
    if (!q) return;
    const VkQueryPool pool = q->pool;
    VkDevice device = d->device;
    defer(d, [device, pool] { vkDestroyQueryPool(device, pool, nullptr); });
    delete q;
}

void ResetTimestamps(CommandBuffer* c, TimestampQueries* q) {
    if (q) vkCmdResetQueryPool(c->cb, q->pool, 0, q->count);
}

void WriteTimestamp(CommandBuffer* c, TimestampQueries* q, uint32_t index) {
    if (q && index < q->count) vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q->pool, index);
}

void ReadTimestamps(Device* d, TimestampQueries* q, uint64_t* nanoseconds, bool* available) {
    if (!q) return;
    std::vector<uint64_t> values(size_t(q->count) * 2, 0);
    vkGetQueryPoolResults(d->device, q->pool, 0, q->count, values.size() * sizeof(uint64_t), values.data(), 2 * sizeof(uint64_t),
                          VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    const uint64_t mask = d->timestampBits >= 64 ? ~0ull : (1ull << d->timestampBits) - 1;
    const double period = d->properties.limits.timestampPeriod;
    for (uint32_t i = 0; i < q->count; ++i) {
        available[i] = values[2 * i + 1] != 0;
        nanoseconds[i] = uint64_t(double(values[2 * i] & mask) * period);
    }
}

}  // namespace gpu
