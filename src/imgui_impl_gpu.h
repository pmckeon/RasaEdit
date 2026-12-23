// imgui_impl_gpu: Dear ImGui's renderer backend on trrender's gpu:: layer (Vulkan), for RasaEdit. A port of imgui 1.92.8's
// imgui_impl_sdlgpu3 (MIT licence, Omar Cornut and contributors): gpu:: has SDL GPU's API shape, so the code is the same with the
// names changed, using that backend's SPIR-V shaders. Used with the SDL3 platform backend; multi-viewports supported.
// ImTextureID is a gpu::Texture*. ImGui_ImplGpu_PrepareDrawData must be called before the render pass that draws the data.
#pragma once

#include "imgui.h"
#include "Gpu.h"
#include "GpuPipeline.h"

struct ImGui_ImplGpu_InitInfo {
    gpu::Device* Device = nullptr;
    gpu::TextureFormat ColorTargetFormat = gpu::TEXTUREFORMAT_INVALID;
    gpu::SampleCount MSAASamples = gpu::SAMPLECOUNT_1;
    gpu::SwapchainComposition SwapchainComposition = gpu::SWAPCHAINCOMPOSITION_SDR;   // secondary viewports' windows
    gpu::PresentMode PresentMode = gpu::PRESENTMODE_VSYNC;                            // secondary viewports' windows
};

bool ImGui_ImplGpu_Init(ImGui_ImplGpu_InitInfo* info);
void ImGui_ImplGpu_Shutdown();
void ImGui_ImplGpu_NewFrame();
void ImGui_ImplGpu_PrepareDrawData(ImDrawData* drawData, gpu::CommandBuffer* commands);
void ImGui_ImplGpu_RenderDrawData(ImDrawData* drawData, gpu::CommandBuffer* commands, gpu::RenderPass* pass,
                                  gpu::GraphicsPipeline* pipeline = nullptr);
void ImGui_ImplGpu_CreateDeviceObjects();
void ImGui_ImplGpu_DestroyDeviceObjects();
void ImGui_ImplGpu_UpdateTexture(ImTextureData* tex);

// Render state shared with draw callbacks (GetPlatformIO().Renderer_RenderState during ImGui_ImplGpu_RenderDrawData).
struct ImGui_ImplGpu_RenderState {
    gpu::Device* Device;
};
