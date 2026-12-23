// Gpu.h - OpenRasa's own GPU layer, implemented directly on Vulkan (GpuVulkan.cpp).
//
// It replaces SDL GPU. The API is the subset of SDL GPU the renderer used, with the same structures, field names and semantics
// (namespace gpu: SDL_GPUTexture -> gpu::Texture, SDL_CreateGPUTexture -> gpu::CreateTexture, SDL_GPU_LOADOP_LOAD ->
// gpu::LOADOP_LOAD), so the renderer's code and its SPIR-V shaders work unchanged. Shader resources follow SDL GPU's SPIR-V
// convention: vertex stage set 0 (combined image samplers, then storage textures, then storage buffers) and set 1 (uniform buffers),
// fragment stage sets 2 and 3; compute set 0 (samplers, read-only storage textures and buffers), set 1 (read-write storage textures and
// buffers), set 2 (uniform buffers).
//
// This header is the resource half (devices, textures, buffers, copies, render passes, the swapchain), which the whole engine uses;
// GpuPipeline.h is the shader / pipeline / draw half, which only the Vulkan renderers include.
//
// SDL itself stays for the window, input and audio (SDL_Vulkan_* makes the surface). Owning the Vulkan code lets the renderer use
// Vulkan features SDL GPU does not expose (ray tracing and the like, later) and keeps OpenRasa on Vulkan 1.1 drivers (Windows 7).
#pragma once

#include <SDL3/SDL.h>

#include <cstddef>
#include <cstdint>

namespace gpu {

struct Device;
struct Buffer;
struct TransferBuffer;
struct Texture;
struct CommandBuffer;
struct RenderPass;
struct CopyPass;
struct Fence;

enum PrimitiveType { PRIMITIVETYPE_TRIANGLELIST, PRIMITIVETYPE_TRIANGLESTRIP, PRIMITIVETYPE_LINELIST, PRIMITIVETYPE_LINESTRIP, PRIMITIVETYPE_POINTLIST };
enum LoadOp { LOADOP_LOAD, LOADOP_CLEAR, LOADOP_DONT_CARE };
enum StoreOp { STOREOP_STORE, STOREOP_DONT_CARE, STOREOP_RESOLVE, STOREOP_RESOLVE_AND_STORE };
enum IndexElementSize { INDEXELEMENTSIZE_16BIT, INDEXELEMENTSIZE_32BIT };
enum TextureFormat {
    TEXTUREFORMAT_INVALID,
    TEXTUREFORMAT_A8_UNORM,
    TEXTUREFORMAT_R8_UNORM,
    TEXTUREFORMAT_R8G8_UNORM,
    TEXTUREFORMAT_R8G8B8A8_UNORM,
    TEXTUREFORMAT_R16_UNORM,
    TEXTUREFORMAT_R16G16_UNORM,
    TEXTUREFORMAT_R16G16B16A16_UNORM,
    TEXTUREFORMAT_R10G10B10A2_UNORM,
    TEXTUREFORMAT_B5G6R5_UNORM,
    TEXTUREFORMAT_B5G5R5A1_UNORM,
    TEXTUREFORMAT_B4G4R4A4_UNORM,
    TEXTUREFORMAT_B8G8R8A8_UNORM,
    TEXTUREFORMAT_BC1_RGBA_UNORM,
    TEXTUREFORMAT_BC2_RGBA_UNORM,
    TEXTUREFORMAT_BC3_RGBA_UNORM,
    TEXTUREFORMAT_R16G16B16A16_FLOAT,
    TEXTUREFORMAT_R32_FLOAT,
    TEXTUREFORMAT_R32G32B32A32_FLOAT,
    TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB,
    TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB,
    TEXTUREFORMAT_D16_UNORM,
    TEXTUREFORMAT_D24_UNORM,
    TEXTUREFORMAT_D32_FLOAT,
    TEXTUREFORMAT_D24_UNORM_S8_UINT,
    TEXTUREFORMAT_D32_FLOAT_S8_UINT,
};
enum TextureType { TEXTURETYPE_2D, TEXTURETYPE_2D_ARRAY, TEXTURETYPE_3D, TEXTURETYPE_CUBE, TEXTURETYPE_CUBE_ARRAY };
enum SampleCount { SAMPLECOUNT_1, SAMPLECOUNT_2, SAMPLECOUNT_4, SAMPLECOUNT_8 };
enum TransferBufferUsage { TRANSFERBUFFERUSAGE_UPLOAD, TRANSFERBUFFERUSAGE_DOWNLOAD };
enum Filter { FILTER_NEAREST, FILTER_LINEAR };
enum PresentMode { PRESENTMODE_VSYNC, PRESENTMODE_IMMEDIATE, PRESENTMODE_MAILBOX };
enum SwapchainComposition { SWAPCHAINCOMPOSITION_SDR };

using TextureUsageFlags = uint32_t;
constexpr TextureUsageFlags TEXTUREUSAGE_SAMPLER = 1u << 0;
constexpr TextureUsageFlags TEXTUREUSAGE_COLOR_TARGET = 1u << 1;
constexpr TextureUsageFlags TEXTUREUSAGE_DEPTH_STENCIL_TARGET = 1u << 2;
constexpr TextureUsageFlags TEXTUREUSAGE_GRAPHICS_STORAGE_READ = 1u << 3;
constexpr TextureUsageFlags TEXTUREUSAGE_COMPUTE_STORAGE_READ = 1u << 4;
constexpr TextureUsageFlags TEXTUREUSAGE_COMPUTE_STORAGE_WRITE = 1u << 5;

using BufferUsageFlags = uint32_t;
constexpr BufferUsageFlags BUFFERUSAGE_VERTEX = 1u << 0;
constexpr BufferUsageFlags BUFFERUSAGE_INDEX = 1u << 1;
constexpr BufferUsageFlags BUFFERUSAGE_INDIRECT = 1u << 2;
constexpr BufferUsageFlags BUFFERUSAGE_GRAPHICS_STORAGE_READ = 1u << 3;
constexpr BufferUsageFlags BUFFERUSAGE_COMPUTE_STORAGE_READ = 1u << 4;
constexpr BufferUsageFlags BUFFERUSAGE_COMPUTE_STORAGE_WRITE = 1u << 5;
// Read by acceleration structure builds (GpuPipeline.h): vertex / index buffers of meshes the ray tracer sees. Ignored when the device
// has no ray queries (and by the Direct3D 9 backend).
constexpr BufferUsageFlags BUFFERUSAGE_ACCELERATION_INPUT = 1u << 6;

using ShaderFormat = uint32_t;
constexpr ShaderFormat SHADERFORMAT_INVALID = 0;
constexpr ShaderFormat SHADERFORMAT_SPIRV = 1u << 1;
constexpr ShaderFormat SHADERFORMAT_DXIL = 1u << 3;     // never supported; kept so callers can still test for it

using ColorComponentFlags = uint8_t;

struct TextureTransferInfo {
    TransferBuffer* transfer_buffer;
    uint32_t offset;
    uint32_t pixels_per_row;
    uint32_t rows_per_layer;
};
struct TransferBufferLocation {
    TransferBuffer* transfer_buffer;
    uint32_t offset;
};
struct TextureLocation {
    Texture* texture;
    uint32_t mip_level, layer, x, y, z;
};
struct TextureRegion {
    Texture* texture;
    uint32_t mip_level, layer, x, y, z, w, h, d;
};
struct BlitRegion {
    Texture* texture;
    uint32_t mip_level, layer_or_depth_plane, x, y, w, h;
};
struct BufferLocation {
    Buffer* buffer;
    uint32_t offset;
};
struct BufferRegion {
    Buffer* buffer;
    uint32_t offset, size;
};
struct TextureCreateInfo {
    TextureType type;
    TextureFormat format;
    TextureUsageFlags usage;
    uint32_t width, height, layer_count_or_depth, num_levels;
    SampleCount sample_count;
};
struct BufferCreateInfo {
    BufferUsageFlags usage;
    uint32_t size;
};
struct TransferBufferCreateInfo {
    TransferBufferUsage usage;
    uint32_t size;
};
struct ColorTargetInfo {
    Texture* texture;
    uint32_t mip_level;
    uint32_t layer_or_depth_plane;
    SDL_FColor clear_color;
    LoadOp load_op;
    StoreOp store_op;
    Texture* resolve_texture;
    uint32_t resolve_mip_level;
    uint32_t resolve_layer;
    bool cycle;                    // accepted and ignored: every pass is ordered after the work before it (see GpuVulkan.cpp)
    bool cycle_resolve_texture;
};
struct DepthStencilTargetInfo {
    Texture* texture;
    float clear_depth;
    LoadOp load_op;
    StoreOp store_op;
    LoadOp stencil_load_op;
    StoreOp stencil_store_op;
    bool cycle;
    uint8_t clear_stencil;
    uint8_t mip_level;
    uint8_t layer;
};
struct BlitInfo {
    BlitRegion source;
    BlitRegion destination;
    LoadOp load_op;
    SDL_FColor clear_color;
    SDL_FlipMode flip_mode;
    Filter filter;
    bool cycle;
};

// The device. `name` "vulkan" or nullptr; `debug` enables the validation layer when it is installed (also OPENRASA_VULKAN_DEBUG=1).
// `rayQueries` false: the ray-query extensions are not enabled even where the card has them (RasaEdit: no acceleration-structure
// inputs or ray targets at all).
Device* CreateDevice(ShaderFormat formats, bool debug, const char* name, bool rayQueries = true);
// The SDL window flags the backend needs on the window it presents to (Vulkan: SDL_WINDOW_VULKAN).
SDL_WindowFlags RequiredWindowFlags();
void DestroyDevice(Device* device);
const char* GetDeviceDriver(Device* device);
const char* GetDeviceName(Device* device);
// Ray queries (VK_KHR_ray_query on VK_KHR_acceleration_structure): enabled when the device has them, unless OPENRASA_NORAYTRACING=1.
// Optional: without them (older cards, Vulkan 1.1 drivers without the extensions, Direct3D 9) the renderer draws as before.
bool DeviceSupportsRayQueries(Device* device);
// The last error (CreateDevice failing, a pipeline that did not build ...).
const char* GetError();

Texture* CreateTexture(Device* device, const TextureCreateInfo* info);
Buffer* CreateBuffer(Device* device, const BufferCreateInfo* info);
TransferBuffer* CreateTransferBuffer(Device* device, const TransferBufferCreateInfo* info);

void ReleaseTexture(Device* device, Texture* texture);
void ReleaseBuffer(Device* device, Buffer* buffer);
void ReleaseTransferBuffer(Device* device, TransferBuffer* buffer);

// Command buffers may be acquired, recorded and submitted on any thread (each from one thread at a time).
CommandBuffer* AcquireCommandBuffer(Device* device);

RenderPass* BeginRenderPass(CommandBuffer* commands, const ColorTargetInfo* colours, uint32_t numColours, const DepthStencilTargetInfo* depth);
void EndRenderPass(RenderPass* pass);

void* MapTransferBuffer(Device* device, TransferBuffer* buffer, bool cycle);
void UnmapTransferBuffer(Device* device, TransferBuffer* buffer);
CopyPass* BeginCopyPass(CommandBuffer* commands);
void UploadToTexture(CopyPass* pass, const TextureTransferInfo* source, const TextureRegion* destination, bool cycle);
void UploadToBuffer(CopyPass* pass, const TransferBufferLocation* source, const BufferRegion* destination, bool cycle);
void CopyTextureToTexture(CopyPass* pass, const TextureLocation* source, const TextureLocation* destination, uint32_t w, uint32_t h, uint32_t d,
                          bool cycle);
void DownloadFromTexture(CopyPass* pass, const TextureRegion* source, const TextureTransferInfo* destination);
void DownloadFromBuffer(CopyPass* pass, const BufferRegion* source, const TransferBufferLocation* destination);
void EndCopyPass(CopyPass* pass);
void BlitTexture(CommandBuffer* commands, const BlitInfo* info);

bool WindowSupportsPresentMode(Device* device, SDL_Window* window, PresentMode mode);
bool ClaimWindowForDevice(Device* device, SDL_Window* window);
void ReleaseWindowFromDevice(Device* device, SDL_Window* window);
bool SetSwapchainParameters(Device* device, SDL_Window* window, SwapchainComposition composition, PresentMode mode);
TextureFormat GetSwapchainTextureFormat(Device* device, SDL_Window* window);
// Waits for a free frame slot and the next swapchain image; false (and *texture null) when the window cannot present now (minimised).
bool WaitAndAcquireSwapchainTexture(CommandBuffer* commands, SDL_Window* window, Texture** texture, uint32_t* width, uint32_t* height);

bool SubmitCommandBuffer(CommandBuffer* commands);
Fence* SubmitCommandBufferAndAcquireFence(CommandBuffer* commands);
bool WaitForIdle(Device* device);
bool WaitForFences(Device* device, bool waitAll, Fence* const* fences, uint32_t count);
void ReleaseFence(Device* device, Fence* fence);

bool TextureSupportsFormat(Device* device, TextureFormat format, TextureType type, TextureUsageFlags usage);
bool TextureSupportsSampleCount(Device* device, TextureFormat format, SampleCount count);

}  // namespace gpu
