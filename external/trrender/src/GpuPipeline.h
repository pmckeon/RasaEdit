// GpuPipeline.h - the shader, pipeline, binding and draw half of OpenRasa's GPU layer (Gpu.h holds the resource half: devices,
// textures, buffers, copies, render passes, the swapchain). Only the Vulkan renderers include it - the engine and the scene code
// see resources alone, so a backend without SPIR-V pipelines (Direct3D 9: the game's own effects) can implement Gpu.h by itself.
#pragma once

#include "Gpu.h"

namespace gpu {

struct Sampler;
struct Shader;
struct ComputePipeline;
struct GraphicsPipeline;
struct ComputePass;
struct AccelerationStructure;   // a bottom-level (triangles) or top-level (instances) acceleration structure (ray queries)
enum ShaderStage { SHADERSTAGE_VERTEX, SHADERSTAGE_FRAGMENT };
enum VertexElementFormat {
    VERTEXELEMENTFORMAT_INVALID,
    VERTEXELEMENTFORMAT_INT,
    VERTEXELEMENTFORMAT_INT2,
    VERTEXELEMENTFORMAT_INT3,
    VERTEXELEMENTFORMAT_INT4,
    VERTEXELEMENTFORMAT_UINT,
    VERTEXELEMENTFORMAT_UINT2,
    VERTEXELEMENTFORMAT_UINT3,
    VERTEXELEMENTFORMAT_UINT4,
    VERTEXELEMENTFORMAT_FLOAT,
    VERTEXELEMENTFORMAT_FLOAT2,
    VERTEXELEMENTFORMAT_FLOAT3,
    VERTEXELEMENTFORMAT_FLOAT4,
    VERTEXELEMENTFORMAT_BYTE2,
    VERTEXELEMENTFORMAT_BYTE4,
    VERTEXELEMENTFORMAT_UBYTE2,
    VERTEXELEMENTFORMAT_UBYTE4,
    VERTEXELEMENTFORMAT_BYTE2_NORM,
    VERTEXELEMENTFORMAT_BYTE4_NORM,
    VERTEXELEMENTFORMAT_UBYTE2_NORM,
    VERTEXELEMENTFORMAT_UBYTE4_NORM,
    VERTEXELEMENTFORMAT_SHORT2,
    VERTEXELEMENTFORMAT_SHORT4,
    VERTEXELEMENTFORMAT_USHORT2,
    VERTEXELEMENTFORMAT_USHORT4,
    VERTEXELEMENTFORMAT_SHORT2_NORM,
    VERTEXELEMENTFORMAT_SHORT4_NORM,
    VERTEXELEMENTFORMAT_USHORT2_NORM,
    VERTEXELEMENTFORMAT_USHORT4_NORM,
    VERTEXELEMENTFORMAT_HALF2,
    VERTEXELEMENTFORMAT_HALF4
};
enum VertexInputRate { VERTEXINPUTRATE_VERTEX, VERTEXINPUTRATE_INSTANCE };
enum FillMode { FILLMODE_FILL, FILLMODE_LINE };
enum CullMode { CULLMODE_NONE, CULLMODE_FRONT, CULLMODE_BACK };
enum FrontFace { FRONTFACE_COUNTER_CLOCKWISE, FRONTFACE_CLOCKWISE };
enum CompareOp {
    COMPAREOP_INVALID, COMPAREOP_NEVER, COMPAREOP_LESS, COMPAREOP_EQUAL, COMPAREOP_LESS_OR_EQUAL, COMPAREOP_GREATER, COMPAREOP_NOT_EQUAL,
    COMPAREOP_GREATER_OR_EQUAL, COMPAREOP_ALWAYS
};
enum StencilOp {
    STENCILOP_INVALID, STENCILOP_KEEP, STENCILOP_ZERO, STENCILOP_REPLACE, STENCILOP_INCREMENT_AND_CLAMP, STENCILOP_DECREMENT_AND_CLAMP,
    STENCILOP_INVERT, STENCILOP_INCREMENT_AND_WRAP, STENCILOP_DECREMENT_AND_WRAP
};
enum BlendOp { BLENDOP_INVALID, BLENDOP_ADD, BLENDOP_SUBTRACT, BLENDOP_REVERSE_SUBTRACT, BLENDOP_MIN, BLENDOP_MAX };
enum BlendFactor {
    BLENDFACTOR_INVALID, BLENDFACTOR_ZERO, BLENDFACTOR_ONE, BLENDFACTOR_SRC_COLOR, BLENDFACTOR_ONE_MINUS_SRC_COLOR, BLENDFACTOR_DST_COLOR,
    BLENDFACTOR_ONE_MINUS_DST_COLOR, BLENDFACTOR_SRC_ALPHA, BLENDFACTOR_ONE_MINUS_SRC_ALPHA, BLENDFACTOR_DST_ALPHA,
    BLENDFACTOR_ONE_MINUS_DST_ALPHA, BLENDFACTOR_CONSTANT_COLOR, BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR, BLENDFACTOR_SRC_ALPHA_SATURATE
};
enum SamplerMipmapMode { SAMPLERMIPMAPMODE_NEAREST, SAMPLERMIPMAPMODE_LINEAR };
enum SamplerAddressMode { SAMPLERADDRESSMODE_REPEAT, SAMPLERADDRESSMODE_MIRRORED_REPEAT, SAMPLERADDRESSMODE_CLAMP_TO_EDGE };
struct Viewport {
    float x, y, w, h, min_depth, max_depth;
};
struct SamplerCreateInfo {
    Filter min_filter;
    Filter mag_filter;
    SamplerMipmapMode mipmap_mode;
    SamplerAddressMode address_mode_u, address_mode_v, address_mode_w;
    float mip_lod_bias;
    float max_anisotropy;
    CompareOp compare_op;
    float min_lod, max_lod;
    bool enable_anisotropy;
    bool enable_compare;
};
struct VertexBufferDescription {
    uint32_t slot;
    uint32_t pitch;
    VertexInputRate input_rate;
    uint32_t instance_step_rate;
};
struct VertexAttribute {
    uint32_t location;
    uint32_t buffer_slot;
    VertexElementFormat format;
    uint32_t offset;
};
struct VertexInputState {
    const VertexBufferDescription* vertex_buffer_descriptions;
    uint32_t num_vertex_buffers;
    const VertexAttribute* vertex_attributes;
    uint32_t num_vertex_attributes;
};
struct StencilOpState {
    StencilOp fail_op, pass_op, depth_fail_op;
    CompareOp compare_op;
};
struct ColorTargetBlendState {
    BlendFactor src_color_blendfactor, dst_color_blendfactor;
    BlendOp color_blend_op;
    BlendFactor src_alpha_blendfactor, dst_alpha_blendfactor;
    BlendOp alpha_blend_op;
    ColorComponentFlags color_write_mask;
    bool enable_blend;
    bool enable_color_write_mask;
};
struct ShaderCreateInfo {
    size_t code_size;
    const uint8_t* code;
    const char* entrypoint;
    ShaderFormat format;
    ShaderStage stage;
    uint32_t num_samplers, num_storage_textures, num_storage_buffers, num_uniform_buffers;
    // Acceleration structures (fragment shaders on a device with ray queries): bound after the storage buffers in the resource set.
    uint32_t num_acceleration_structures;
    // A texture table (fragment shaders on a device with ray queries): a set of its own (set 4) - binding 0 a sampler, binding 1 an
    // array of up to this many sampled images, indexed with NonUniformResourceIndex; 0 = none.
    uint32_t num_texture_table;
};
struct RasterizerState {
    FillMode fill_mode;
    CullMode cull_mode;
    FrontFace front_face;
    float depth_bias_constant_factor, depth_bias_clamp, depth_bias_slope_factor;
    bool enable_depth_bias;
    bool enable_depth_clip;
};
struct MultisampleState {
    SampleCount sample_count;
    uint32_t sample_mask;
    bool enable_mask;
    bool enable_alpha_to_coverage;
};
struct DepthStencilState {
    CompareOp compare_op;
    StencilOpState back_stencil_state, front_stencil_state;
    uint8_t compare_mask, write_mask;
    bool enable_depth_test, enable_depth_write, enable_stencil_test;
};
struct ColorTargetDescription {
    TextureFormat format;
    ColorTargetBlendState blend_state;
};
struct GraphicsPipelineTargetInfo {
    const ColorTargetDescription* color_target_descriptions;
    uint32_t num_color_targets;
    TextureFormat depth_stencil_format;
    bool has_depth_stencil_target;
};
struct GraphicsPipelineCreateInfo {
    Shader* vertex_shader;
    Shader* fragment_shader;
    VertexInputState vertex_input_state;
    PrimitiveType primitive_type;
    RasterizerState rasterizer_state;
    MultisampleState multisample_state;
    DepthStencilState depth_stencil_state;
    GraphicsPipelineTargetInfo target_info;
};
struct ComputePipelineCreateInfo {
    size_t code_size;
    const uint8_t* code;
    const char* entrypoint;
    ShaderFormat format;
    uint32_t num_samplers, num_readonly_storage_textures, num_readonly_storage_buffers, num_readwrite_storage_textures,
        num_readwrite_storage_buffers, num_uniform_buffers;
    uint32_t threadcount_x, threadcount_y, threadcount_z;
};
struct BufferBinding {
    Buffer* buffer;
    uint32_t offset;
};
struct TextureSamplerBinding {
    Texture* texture;
    Sampler* sampler;
};
struct StorageBufferReadWriteBinding {
    Buffer* buffer;
    bool cycle;
};
struct StorageTextureReadWriteBinding {
    Texture* texture;
    uint32_t mip_level;
    uint32_t layer;
    bool cycle;
};
ShaderFormat GetShaderFormats(Device* device);
ComputePipeline* CreateComputePipeline(Device* device, const ComputePipelineCreateInfo* info);
GraphicsPipeline* CreateGraphicsPipeline(Device* device, const GraphicsPipelineCreateInfo* info);
Sampler* CreateSampler(Device* device, const SamplerCreateInfo* info);
Shader* CreateShader(Device* device, const ShaderCreateInfo* info);
void ReleaseSampler(Device* device, Sampler* sampler);
void ReleaseComputePipeline(Device* device, ComputePipeline* pipeline);
void ReleaseShader(Device* device, Shader* shader);
void ReleaseGraphicsPipeline(Device* device, GraphicsPipeline* pipeline);
void PushVertexUniformData(CommandBuffer* commands, uint32_t slot, const void* data, uint32_t length);
void PushFragmentUniformData(CommandBuffer* commands, uint32_t slot, const void* data, uint32_t length);
void PushComputeUniformData(CommandBuffer* commands, uint32_t slot, const void* data, uint32_t length);
void BindGraphicsPipeline(RenderPass* pass, GraphicsPipeline* pipeline);
void SetViewport(RenderPass* pass, const Viewport* viewport);
void SetScissor(RenderPass* pass, const SDL_Rect* scissor);
void SetBlendConstants(RenderPass* pass, SDL_FColor constants);
void SetStencilReference(RenderPass* pass, uint8_t reference);
void BindVertexBuffers(RenderPass* pass, uint32_t firstSlot, const BufferBinding* bindings, uint32_t count);
void BindIndexBuffer(RenderPass* pass, const BufferBinding* binding, IndexElementSize size);
void BindVertexSamplers(RenderPass* pass, uint32_t firstSlot, const TextureSamplerBinding* bindings, uint32_t count);
void BindVertexStorageBuffers(RenderPass* pass, uint32_t firstSlot, Buffer* const* buffers, uint32_t count);
void BindFragmentSamplers(RenderPass* pass, uint32_t firstSlot, const TextureSamplerBinding* bindings, uint32_t count);
void BindFragmentStorageBuffers(RenderPass* pass, uint32_t firstSlot, Buffer* const* buffers, uint32_t count);
void DrawIndexedPrimitives(RenderPass* pass, uint32_t numIndices, uint32_t numInstances, uint32_t firstIndex, int32_t vertexOffset,
                           uint32_t firstInstance);
void DrawPrimitives(RenderPass* pass, uint32_t numVertices, uint32_t numInstances, uint32_t firstVertex, uint32_t firstInstance);
ComputePass* BeginComputePass(CommandBuffer* commands, const StorageTextureReadWriteBinding* textures, uint32_t numTextures,
                              const StorageBufferReadWriteBinding* buffers, uint32_t numBuffers);
void BindComputePipeline(ComputePass* pass, ComputePipeline* pipeline);
void BindComputeSamplers(ComputePass* pass, uint32_t firstSlot, const TextureSamplerBinding* bindings, uint32_t count);
void BindComputeStorageBuffers(ComputePass* pass, uint32_t firstSlot, Buffer* const* buffers, uint32_t count);
void DispatchCompute(ComputePass* pass, uint32_t x, uint32_t y, uint32_t z);
void EndComputePass(ComputePass* pass);

// Ray tracing (only when DeviceSupportsRayQueries). Builds are recorded outside render / compute / copy passes and are followed by
// a full barrier, like every other pass. Scratch and instance memory is released when the command buffer completes.
//
// One triangle geometry of a bottom-level structure: float3 positions at `vertexOffset` bytes into each `vertexStride`-byte vertex,
// 32-bit indices. Both buffers need BUFFERUSAGE_ACCELERATION_INPUT. `opaque` false: candidate hits go to the shader (alpha cut-outs).
struct BottomLevelGeometry {
    Buffer* vertices;
    uint32_t vertexOffset, vertexStride, vertexCount;
    Buffer* indices;
    uint32_t firstIndex, indexCount;
    bool opaque;
};
// Instance flags (VkGeometryInstanceFlagBitsKHR).
constexpr uint8_t INSTANCE_CULL_DISABLE = 0x1;
constexpr uint8_t INSTANCE_FLIP_FACING = 0x2;
constexpr uint8_t INSTANCE_FORCE_OPAQUE = 0x4;
constexpr uint8_t INSTANCE_FORCE_NO_OPAQUE = 0x8;
struct AccelerationInstance {
    float transform[3][4];                // object to world, rows (translation in column 3)
    AccelerationStructure* bottom;        // built bottom-level structure
    uint32_t customIndex;                 // 24 bits, the shader's InstanceID()
    uint8_t mask;                         // ANDed with the ray's mask: 0 = never hit
    uint8_t flags;
};
// Sizes the structure and allocates its memory; the geometry is recorded by BuildBottomLevels (the buffers must stay alive until then).
AccelerationStructure* CreateBottomLevel(Device* device, const BottomLevelGeometry* geometries, uint32_t count);
void BuildBottomLevels(CommandBuffer* commands, AccelerationStructure* const* structures, uint32_t count);
// A bottom level whose vertices change every frame (skinned pieces): built for fast builds and updates, its geometry kept.
// RefitBottomLevels builds it the first time and refits it (update mode) after that, from the vertices the buffers hold then.
AccelerationStructure* CreateDynamicBottomLevel(Device* device, const BottomLevelGeometry* geometries, uint32_t count);
void RefitBottomLevels(CommandBuffer* commands, AccelerationStructure* const* structures, uint32_t count);
bool AccelerationStructureBuilt(const AccelerationStructure* structure);
// A top-level structure, rebuilt from its instances by every BuildTopLevel (it grows as needed).
AccelerationStructure* CreateTopLevel(Device* device);
void BuildTopLevel(CommandBuffer* commands, AccelerationStructure* top, const AccelerationInstance* instances, uint32_t count);
uint64_t AccelerationStructureBytes(const AccelerationStructure* structure);
void ReleaseAccelerationStructure(Device* device, AccelerationStructure* structure);
// The fragment shader's acceleration structure (slot 0).
void BindFragmentAccelerationStructure(RenderPass* pass, AccelerationStructure* structure);
// The fragment shader's texture table: `count` textures (at most the shader's num_texture_table) and the sampler they share.
void BindFragmentTextureTable(RenderPass* pass, Texture* const* textures, uint32_t count, Sampler* sampler);
// A buffer's GPU address (buffers made with BUFFERUSAGE_ACCELERATION_INPUT; ray shaders read them with vk::RawBufferLoad).
uint64_t BufferDeviceAddress(Device* device, Buffer* buffer);

// GPU timestamps (a Vulkan timestamp query pool), for measuring how long passes take on the GPU. nullptr when the queue cannot write
// timestamps. ResetTimestamps and WriteTimestamp are recorded outside render / compute / copy passes; a timestamp is written once every
// command recorded before it has finished. ReadTimestamps does not wait: it gives each query's time in nanoseconds (from an arbitrary
// origin, so only differences mean anything) and whether it is available yet (written by a command buffer that has completed).
struct TimestampQueries;
TimestampQueries* CreateTimestampQueries(Device* device, uint32_t count);
void ReleaseTimestampQueries(Device* device, TimestampQueries* queries);
void ResetTimestamps(CommandBuffer* commands, TimestampQueries* queries);
void WriteTimestamp(CommandBuffer* commands, TimestampQueries* queries, uint32_t index);
void ReadTimestamps(Device* device, TimestampQueries* queries, uint64_t* nanoseconds, bool* available);

}  // namespace gpu
