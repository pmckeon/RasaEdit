// imgui_impl_gpu: Dear ImGui's renderer backend on trrender's gpu:: layer - see imgui_impl_gpu.h. Ported from imgui 1.92.8's
// imgui_impl_sdlgpu3.cpp (MIT licence; Copyright (c) 2014-2026 Omar Cornut): the same structure and behaviour, SDL GPU calls
// replaced by their gpu:: counterparts, Vulkan only (SPIR-V from imgui_impl_sdlgpu3_shaders.h).
#include "imgui_impl_gpu.h"

#include "imgui_impl_sdlgpu3_shaders.h"   // spirv_vertex / spirv_fragment (SDL GPU's SPIR-V layout, which gpu:: follows)

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstring>

namespace {

struct FrameData {
    gpu::Buffer* VertexBuffer = nullptr;
    gpu::TransferBuffer* VertexTransferBuffer = nullptr;
    uint32_t VertexBufferSize = 0;
    gpu::Buffer* IndexBuffer = nullptr;
    gpu::TransferBuffer* IndexTransferBuffer = nullptr;
    uint32_t IndexBufferSize = 0;
};

struct Data {
    ImGui_ImplGpu_InitInfo InitInfo;
    ImGui_ImplGpu_RenderState* RenderState = nullptr;
    gpu::Sampler* CurrentSampler = nullptr;
    gpu::Shader* VertexShader = nullptr;
    gpu::Shader* FragmentShader = nullptr;
    gpu::GraphicsPipeline* Pipeline = nullptr;
    gpu::Sampler* TexSamplerLinear = nullptr;
    gpu::Sampler* TexSamplerNearest = nullptr;
    gpu::TransferBuffer* TexTransferBuffer = nullptr;
    uint32_t TexTransferBufferSize = 0;
    FrameData MainWindowFrameData;
};

Data* backendData() {
    return ImGui::GetCurrentContext() ? static_cast<Data*>(ImGui::GetIO().BackendRendererUserData) : nullptr;
}

void setupRenderState(ImDrawData* drawData, gpu::GraphicsPipeline* pipeline, gpu::CommandBuffer* commands, gpu::RenderPass* pass, FrameData* fd,
                      uint32_t fbWidth, uint32_t fbHeight) {
    Data* bd = backendData();
    bd->CurrentSampler = bd->TexSamplerLinear;
    gpu::BindGraphicsPipeline(pass, pipeline);
    if (drawData->TotalVtxCount > 0) {
        gpu::BufferBinding vertexBinding = {fd->VertexBuffer, 0};
        gpu::BufferBinding indexBinding = {fd->IndexBuffer, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BindIndexBuffer(pass, &indexBinding, sizeof(ImDrawIdx) == 2 ? gpu::INDEXELEMENTSIZE_16BIT : gpu::INDEXELEMENTSIZE_32BIT);
    }
    gpu::Viewport viewport = {0, 0, float(fbWidth), float(fbHeight), 0.0f, 1.0f};
    gpu::SetViewport(pass, &viewport);
    struct Ubo { float scale[2]; float translation[2]; } ubo;
    ubo.scale[0] = 2.0f / drawData->DisplaySize.x;
    ubo.scale[1] = 2.0f / drawData->DisplaySize.y;
    ubo.translation[0] = -1.0f - drawData->DisplayPos.x * ubo.scale[0];
    ubo.translation[1] = -1.0f - drawData->DisplayPos.y * ubo.scale[1];
    gpu::PushVertexUniformData(commands, 0, &ubo, sizeof(Ubo));
}

void createOrResizeBuffers(gpu::Buffer** buffer, gpu::TransferBuffer** transfer, uint32_t* oldSize, uint32_t newSize, gpu::BufferUsageFlags usage) {
    Data* bd = backendData();
    gpu::Device* device = bd->InitInfo.Device;
    // Released buffers are kept until the GPU is done with them (as SDL GPU does).
    if (*buffer) gpu::ReleaseBuffer(device, *buffer);
    if (*transfer) gpu::ReleaseTransferBuffer(device, *transfer);
    gpu::BufferCreateInfo bufferInfo = {usage, newSize};
    *buffer = gpu::CreateBuffer(device, &bufferInfo);
    *oldSize = newSize;
    IM_ASSERT(*buffer != nullptr && "Failed to create GPU Buffer, call gpu::GetError() for more information");
    gpu::TransferBufferCreateInfo transferInfo = {gpu::TRANSFERBUFFERUSAGE_UPLOAD, newSize};
    *transfer = gpu::CreateTransferBuffer(device, &transferInfo);
    IM_ASSERT(*transfer != nullptr && "Failed to create GPU Transfer Buffer, call gpu::GetError() for more information");
}

void drawCallbackResetRenderState(const ImDrawList*, const ImDrawCmd*) {}   // an identifier only, as in imgui_impl_sdlgpu3
void drawCallbackSetSamplerLinear(const ImDrawList*, const ImDrawCmd*) { Data* bd = backendData(); bd->CurrentSampler = bd->TexSamplerLinear; }
void drawCallbackSetSamplerNearest(const ImDrawList*, const ImDrawCmd*) { Data* bd = backendData(); bd->CurrentSampler = bd->TexSamplerNearest; }

void destroyTexture(ImTextureData* tex) {
    Data* bd = backendData();
    if (tex->GetTexID() != ImTextureID_Invalid)
        if (gpu::Texture* raw = reinterpret_cast<gpu::Texture*>(intptr_t(tex->GetTexID())))
            gpu::ReleaseTexture(bd->InitInfo.Device, raw);
    tex->SetTexID(ImTextureID_Invalid);
    tex->SetStatus(ImTextureStatus_Destroyed);
}

void createShaders() {
    Data* bd = backendData();
    gpu::ShaderCreateInfo vertexInfo = {};
    vertexInfo.entrypoint = "main";
    vertexInfo.stage = gpu::SHADERSTAGE_VERTEX;
    vertexInfo.num_uniform_buffers = 1;
    vertexInfo.format = gpu::SHADERFORMAT_SPIRV;
    vertexInfo.code = spirv_vertex;
    vertexInfo.code_size = sizeof(spirv_vertex);
    gpu::ShaderCreateInfo fragmentInfo = {};
    fragmentInfo.entrypoint = "main";
    fragmentInfo.stage = gpu::SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 1;
    fragmentInfo.format = gpu::SHADERFORMAT_SPIRV;
    fragmentInfo.code = spirv_fragment;
    fragmentInfo.code_size = sizeof(spirv_fragment);
    bd->VertexShader = gpu::CreateShader(bd->InitInfo.Device, &vertexInfo);
    bd->FragmentShader = gpu::CreateShader(bd->InitInfo.Device, &fragmentInfo);
    IM_ASSERT(bd->VertexShader != nullptr && "Failed to create vertex shader, call gpu::GetError() for more information");
    IM_ASSERT(bd->FragmentShader != nullptr && "Failed to create fragment shader, call gpu::GetError() for more information");
}

void createGraphicsPipeline() {
    Data* bd = backendData();
    ImGui_ImplGpu_InitInfo* v = &bd->InitInfo;
    createShaders();
    gpu::VertexBufferDescription bufferDesc = {0, uint32_t(sizeof(ImDrawVert)), gpu::VERTEXINPUTRATE_VERTEX, 0};
    gpu::VertexAttribute attributes[3] = {
        {0, 0, gpu::VERTEXELEMENTFORMAT_FLOAT2, uint32_t(offsetof(ImDrawVert, pos))},
        {1, 0, gpu::VERTEXELEMENTFORMAT_FLOAT2, uint32_t(offsetof(ImDrawVert, uv))},
        {2, 0, gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM, uint32_t(offsetof(ImDrawVert, col))},
    };
    gpu::ColorTargetBlendState blend = {};
    blend.enable_blend = true;
    blend.src_color_blendfactor = gpu::BLENDFACTOR_SRC_ALPHA;
    blend.dst_color_blendfactor = gpu::BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    blend.color_blend_op = gpu::BLENDOP_ADD;
    blend.src_alpha_blendfactor = gpu::BLENDFACTOR_ONE;
    blend.dst_alpha_blendfactor = gpu::BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    blend.alpha_blend_op = gpu::BLENDOP_ADD;
    gpu::ColorTargetDescription target = {v->ColorTargetFormat, blend};
    gpu::GraphicsPipelineCreateInfo info = {};
    info.vertex_shader = bd->VertexShader;
    info.fragment_shader = bd->FragmentShader;
    info.vertex_input_state = {&bufferDesc, 1, attributes, 3};
    info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
    info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
    info.rasterizer_state.front_face = gpu::FRONTFACE_COUNTER_CLOCKWISE;
    info.multisample_state.sample_count = v->MSAASamples;
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = false;
    bd->Pipeline = gpu::CreateGraphicsPipeline(v->Device, &info);
    IM_ASSERT(bd->Pipeline != nullptr && "Failed to create graphics pipeline, call gpu::GetError() for more information");
}

void destroyFrameData() {
    Data* bd = backendData();
    gpu::Device* device = bd->InitInfo.Device;
    FrameData* fd = &bd->MainWindowFrameData;
    if (fd->VertexBuffer) gpu::ReleaseBuffer(device, fd->VertexBuffer);
    if (fd->IndexBuffer) gpu::ReleaseBuffer(device, fd->IndexBuffer);
    if (fd->VertexTransferBuffer) gpu::ReleaseTransferBuffer(device, fd->VertexTransferBuffer);
    if (fd->IndexTransferBuffer) gpu::ReleaseTransferBuffer(device, fd->IndexTransferBuffer);
    *fd = FrameData{};
}

// Multi-viewport support: each secondary window gets its own swapchain on the same device.
void createWindow(ImGuiViewport* viewport) {
    Data* bd = backendData();
    SDL_Window* window = SDL_GetWindowFromID(SDL_WindowID(intptr_t(viewport->PlatformHandle)));
    gpu::ClaimWindowForDevice(bd->InitInfo.Device, window);
    gpu::SetSwapchainParameters(bd->InitInfo.Device, window, bd->InitInfo.SwapchainComposition, bd->InitInfo.PresentMode);
    viewport->RendererUserData = reinterpret_cast<void*>(1);
}

void renderWindow(ImGuiViewport* viewport, void*) {
    Data* bd = backendData();
    SDL_Window* window = SDL_GetWindowFromID(SDL_WindowID(intptr_t(viewport->PlatformHandle)));
    ImDrawData* drawData = viewport->DrawData;
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(bd->InitInfo.Device);
    gpu::Texture* swapchain = nullptr;
    gpu::WaitAndAcquireSwapchainTexture(commands, window, &swapchain, nullptr, nullptr);
    if (swapchain) {
        ImGui_ImplGpu_PrepareDrawData(drawData, commands);
        gpu::ColorTargetInfo target = {};
        target.texture = swapchain;
        target.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        target.load_op = gpu::LOADOP_CLEAR;
        target.store_op = gpu::STOREOP_STORE;
        gpu::RenderPass* pass = gpu::BeginRenderPass(commands, &target, 1, nullptr);
        ImGui_ImplGpu_RenderDrawData(drawData, commands, pass);
        gpu::EndRenderPass(pass);
    }
    gpu::SubmitCommandBuffer(commands);
}

void destroyWindow(ImGuiViewport* viewport) {
    Data* bd = backendData();
    if (viewport->RendererUserData) {
        SDL_Window* window = SDL_GetWindowFromID(SDL_WindowID(intptr_t(viewport->PlatformHandle)));
        gpu::ReleaseWindowFromDevice(bd->InitInfo.Device, window);
    }
    viewport->RendererUserData = nullptr;
}

}  // namespace

void ImGui_ImplGpu_PrepareDrawData(ImDrawData* drawData, gpu::CommandBuffer* commands) {
    int fbWidth = int(drawData->DisplaySize.x * drawData->FramebufferScale.x);
    int fbHeight = int(drawData->DisplaySize.y * drawData->FramebufferScale.y);
    if (fbWidth <= 0 || fbHeight <= 0 || drawData->TotalVtxCount <= 0) return;
    if (drawData->Textures != nullptr)
        for (ImTextureData* tex : *drawData->Textures)
            if (tex->Status != ImTextureStatus_OK) ImGui_ImplGpu_UpdateTexture(tex);

    Data* bd = backendData();
    gpu::Device* device = bd->InitInfo.Device;
    FrameData* fd = &bd->MainWindowFrameData;
    uint32_t vertexSize = uint32_t(drawData->TotalVtxCount) * sizeof(ImDrawVert);
    uint32_t indexSize = uint32_t(drawData->TotalIdxCount) * sizeof(ImDrawIdx);
    if (!fd->VertexBuffer || fd->VertexBufferSize < vertexSize)
        createOrResizeBuffers(&fd->VertexBuffer, &fd->VertexTransferBuffer, &fd->VertexBufferSize, vertexSize, gpu::BUFFERUSAGE_VERTEX);
    if (!fd->IndexBuffer || fd->IndexBufferSize < indexSize)
        createOrResizeBuffers(&fd->IndexBuffer, &fd->IndexTransferBuffer, &fd->IndexBufferSize, indexSize, gpu::BUFFERUSAGE_INDEX);

    ImDrawVert* vtx = static_cast<ImDrawVert*>(gpu::MapTransferBuffer(device, fd->VertexTransferBuffer, true));
    ImDrawIdx* idx = static_cast<ImDrawIdx*>(gpu::MapTransferBuffer(device, fd->IndexTransferBuffer, true));
    for (const ImDrawList* list : drawData->CmdLists) {
        std::memcpy(vtx, list->VtxBuffer.Data, list->VtxBuffer.Size * sizeof(ImDrawVert));
        std::memcpy(idx, list->IdxBuffer.Data, list->IdxBuffer.Size * sizeof(ImDrawIdx));
        vtx += list->VtxBuffer.Size;
        idx += list->IdxBuffer.Size;
    }
    gpu::UnmapTransferBuffer(device, fd->VertexTransferBuffer);
    gpu::UnmapTransferBuffer(device, fd->IndexTransferBuffer);

    gpu::TransferBufferLocation vertexSource = {fd->VertexTransferBuffer, 0};
    gpu::TransferBufferLocation indexSource = {fd->IndexTransferBuffer, 0};
    gpu::BufferRegion vertexRegion = {fd->VertexBuffer, 0, vertexSize};
    gpu::BufferRegion indexRegion = {fd->IndexBuffer, 0, indexSize};
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::UploadToBuffer(copy, &vertexSource, &vertexRegion, true);
    gpu::UploadToBuffer(copy, &indexSource, &indexRegion, true);
    gpu::EndCopyPass(copy);
}

void ImGui_ImplGpu_RenderDrawData(ImDrawData* drawData, gpu::CommandBuffer* commands, gpu::RenderPass* pass, gpu::GraphicsPipeline* pipeline) {
    int fbWidth = int(drawData->DisplaySize.x * drawData->FramebufferScale.x);
    int fbHeight = int(drawData->DisplaySize.y * drawData->FramebufferScale.y);
    if (fbWidth <= 0 || fbHeight <= 0) return;
    Data* bd = backendData();
    FrameData* fd = &bd->MainWindowFrameData;
    if (!pipeline) pipeline = bd->Pipeline;
    ImVec2 clipOff = drawData->DisplayPos;
    ImVec2 clipScale = drawData->FramebufferScale;

    ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
    ImGui_ImplGpu_RenderState renderState;
    renderState.Device = bd->InitInfo.Device;
    platformIo.Renderer_RenderState = bd->RenderState = &renderState;
    setupRenderState(drawData, pipeline, commands, pass, fd, uint32_t(fbWidth), uint32_t(fbHeight));

    int globalVtxOffset = 0;
    int globalIdxOffset = 0;
    for (const ImDrawList* list : drawData->CmdLists) {
        for (int i = 0; i < list->CmdBuffer.Size; i++) {
            const ImDrawCmd* cmd = &list->CmdBuffer[i];
            if (cmd->UserCallback != nullptr) {
                if (cmd->UserCallback == drawCallbackResetRenderState)
                    setupRenderState(drawData, pipeline, commands, pass, fd, uint32_t(fbWidth), uint32_t(fbHeight));
                else
                    cmd->UserCallback(list, cmd);
                continue;
            }
            ImVec2 clipMin((cmd->ClipRect.x - clipOff.x) * clipScale.x, (cmd->ClipRect.y - clipOff.y) * clipScale.y);
            ImVec2 clipMax((cmd->ClipRect.z - clipOff.x) * clipScale.x, (cmd->ClipRect.w - clipOff.y) * clipScale.y);
            if (clipMin.x < 0.0f) clipMin.x = 0.0f;
            if (clipMin.y < 0.0f) clipMin.y = 0.0f;
            if (clipMax.x > float(fbWidth)) clipMax.x = float(fbWidth);
            if (clipMax.y > float(fbHeight)) clipMax.y = float(fbHeight);
            if (clipMax.x <= clipMin.x || clipMax.y <= clipMin.y) continue;
            SDL_Rect scissor = {int(clipMin.x), int(clipMin.y), int(clipMax.x - clipMin.x), int(clipMax.y - clipMin.y)};
            gpu::SetScissor(pass, &scissor);
            gpu::TextureSamplerBinding binding = {reinterpret_cast<gpu::Texture*>(intptr_t(cmd->GetTexID())), bd->CurrentSampler};
            gpu::BindFragmentSamplers(pass, 0, &binding, 1);
            gpu::DrawIndexedPrimitives(pass, cmd->ElemCount, 1, cmd->IdxOffset + uint32_t(globalIdxOffset),
                                       int32_t(cmd->VtxOffset) + globalVtxOffset, 0);
        }
        globalIdxOffset += list->IdxBuffer.Size;
        globalVtxOffset += list->VtxBuffer.Size;
    }
    SDL_Rect full = {0, 0, fbWidth, fbHeight};
    gpu::SetScissor(pass, &full);
    platformIo.Renderer_RenderState = bd->RenderState = nullptr;
}

void ImGui_ImplGpu_UpdateTexture(ImTextureData* tex) {
    Data* bd = backendData();
    gpu::Device* device = bd->InitInfo.Device;
    if (tex->Status == ImTextureStatus_WantCreate) {
        IM_ASSERT(tex->TexID == ImTextureID_Invalid && tex->BackendUserData == nullptr);
        IM_ASSERT(tex->Format == ImTextureFormat_RGBA32);
        gpu::TextureCreateInfo info = {};
        info.type = gpu::TEXTURETYPE_2D;
        info.format = gpu::TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.usage = gpu::TEXTUREUSAGE_SAMPLER;
        info.width = uint32_t(tex->Width);
        info.height = uint32_t(tex->Height);
        info.layer_count_or_depth = 1;
        info.num_levels = 1;
        info.sample_count = gpu::SAMPLECOUNT_1;
        gpu::Texture* raw = gpu::CreateTexture(device, &info);
        IM_ASSERT(raw != nullptr && "Failed to create texture, call gpu::GetError() for more info");
        tex->SetTexID(ImTextureID(intptr_t(raw)));
    }
    if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates) {
        gpu::Texture* raw = reinterpret_cast<gpu::Texture*>(intptr_t(tex->GetTexID()));
        const bool whole = tex->Status == ImTextureStatus_WantCreate;
        const int x = whole ? 0 : tex->UpdateRect.x;
        const int y = whole ? 0 : tex->UpdateRect.y;
        const int w = whole ? tex->Width : tex->UpdateRect.w;
        const int h = whole ? tex->Height : tex->UpdateRect.h;
        const uint32_t pitch = uint32_t(w * tex->BytesPerPixel);
        const uint32_t size = uint32_t(w * h * tex->BytesPerPixel);
        if (bd->TexTransferBufferSize < size) {
            if (bd->TexTransferBuffer) gpu::ReleaseTransferBuffer(device, bd->TexTransferBuffer);
            gpu::TransferBufferCreateInfo transferInfo = {gpu::TRANSFERBUFFERUSAGE_UPLOAD, size + 1024};
            bd->TexTransferBufferSize = size + 1024;
            bd->TexTransferBuffer = gpu::CreateTransferBuffer(device, &transferInfo);
            IM_ASSERT(bd->TexTransferBuffer != nullptr && "Failed to create transfer buffer, call gpu::GetError() for more information");
        }
        auto* mapped = static_cast<unsigned char*>(gpu::MapTransferBuffer(device, bd->TexTransferBuffer, true));
        for (int row = 0; row < h; row++) std::memcpy(mapped + size_t(row) * pitch, tex->GetPixelsAt(x, y + row), pitch);
        gpu::UnmapTransferBuffer(device, bd->TexTransferBuffer);
        gpu::TextureTransferInfo source = {bd->TexTransferBuffer, 0, 0, 0};
        gpu::TextureRegion region = {raw, 0, 0, uint32_t(x), uint32_t(y), 0, uint32_t(w), uint32_t(h), 1};
        gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::UploadToTexture(copy, &source, &region, false);
        gpu::EndCopyPass(copy);
        gpu::SubmitCommandBuffer(commands);
        tex->SetStatus(ImTextureStatus_OK);
    }
    if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0) destroyTexture(tex);
}

void ImGui_ImplGpu_CreateDeviceObjects() {
    Data* bd = backendData();
    ImGui_ImplGpu_DestroyDeviceObjects();
    if (!bd->TexSamplerLinear) {
        gpu::SamplerCreateInfo info = {};
        info.min_filter = gpu::FILTER_LINEAR;
        info.mag_filter = gpu::FILTER_LINEAR;
        info.mipmap_mode = gpu::SAMPLERMIPMAPMODE_LINEAR;
        info.address_mode_u = info.address_mode_v = info.address_mode_w = gpu::SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.min_lod = -1000.0f;
        info.max_lod = 1000.0f;
        info.max_anisotropy = 1.0f;
        bd->TexSamplerLinear = gpu::CreateSampler(bd->InitInfo.Device, &info);
        IM_ASSERT(bd->TexSamplerLinear != nullptr && "Failed to create sampler, call gpu::GetError() for more information");
        info.min_filter = gpu::FILTER_NEAREST;
        info.mag_filter = gpu::FILTER_NEAREST;
        info.mipmap_mode = gpu::SAMPLERMIPMAPMODE_NEAREST;
        bd->TexSamplerNearest = gpu::CreateSampler(bd->InitInfo.Device, &info);
        IM_ASSERT(bd->TexSamplerNearest != nullptr && "Failed to create sampler, call gpu::GetError() for more information");
    }
    createGraphicsPipeline();
}

void ImGui_ImplGpu_DestroyDeviceObjects() {
    Data* bd = backendData();
    gpu::Device* device = bd->InitInfo.Device;
    destroyFrameData();
    for (ImTextureData* tex : ImGui::GetPlatformIO().Textures)
        if (tex->RefCount == 1) destroyTexture(tex);
    if (bd->TexTransferBuffer) { gpu::ReleaseTransferBuffer(device, bd->TexTransferBuffer); bd->TexTransferBuffer = nullptr; bd->TexTransferBufferSize = 0; }
    if (bd->VertexShader) { gpu::ReleaseShader(device, bd->VertexShader); bd->VertexShader = nullptr; }
    if (bd->FragmentShader) { gpu::ReleaseShader(device, bd->FragmentShader); bd->FragmentShader = nullptr; }
    if (bd->TexSamplerLinear) { gpu::ReleaseSampler(device, bd->TexSamplerLinear); bd->TexSamplerLinear = nullptr; }
    if (bd->TexSamplerNearest) { gpu::ReleaseSampler(device, bd->TexSamplerNearest); bd->TexSamplerNearest = nullptr; }
    if (bd->Pipeline) { gpu::ReleaseGraphicsPipeline(device, bd->Pipeline); bd->Pipeline = nullptr; }
}

bool ImGui_ImplGpu_Init(ImGui_ImplGpu_InitInfo* info) {
    ImGuiIO& io = ImGui::GetIO();
    IMGUI_CHECKVERSION();
    IM_ASSERT(io.BackendRendererUserData == nullptr && "Already initialized a renderer backend!");
    Data* bd = IM_NEW(Data)();
    io.BackendRendererUserData = bd;
    io.BackendRendererName = "imgui_impl_gpu";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasViewports;
    ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
    platformIo.DrawCallback_ResetRenderState = drawCallbackResetRenderState;
    platformIo.DrawCallback_SetSamplerLinear = drawCallbackSetSamplerLinear;
    platformIo.DrawCallback_SetSamplerNearest = drawCallbackSetSamplerNearest;
    IM_ASSERT(info->Device != nullptr);
    IM_ASSERT(info->ColorTargetFormat != gpu::TEXTUREFORMAT_INVALID);
    bd->InitInfo = *info;
    platformIo.Renderer_RenderWindow = renderWindow;
    platformIo.Renderer_CreateWindow = createWindow;
    platformIo.Renderer_DestroyWindow = destroyWindow;
    return true;
}

void ImGui_ImplGpu_Shutdown() {
    Data* bd = backendData();
    IM_ASSERT(bd != nullptr && "No renderer backend to shutdown, or already shutdown?");
    ImGuiIO& io = ImGui::GetIO();
    ImGui::DestroyPlatformWindows();
    ImGui_ImplGpu_DestroyDeviceObjects();
    io.BackendRendererName = nullptr;
    io.BackendRendererUserData = nullptr;
    io.BackendFlags &= ~(ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasViewports);
    ImGui::GetPlatformIO().ClearRendererHandlers();
    IM_DELETE(bd);
}

void ImGui_ImplGpu_NewFrame() {
    Data* bd = backendData();
    IM_ASSERT(bd != nullptr && "Context or backend not initialized! Did you call ImGui_ImplGpu_Init()?");
    if (!bd->TexSamplerLinear) ImGui_ImplGpu_CreateDeviceObjects();
}
