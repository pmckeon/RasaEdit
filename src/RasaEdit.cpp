#include <algorithm>
#include "RasaEdit.h"
#include "Editor.h"
#include "Renderer.h"
#include "imgui_impl_gpu.h"
#include "Version.h"
#include "image.h"

#include <cstdio>
#include <cstdlib>
#include <string>

// Main loop follows imgui 1.92.8's examples/example_sdl3_sdlgpu3, on trrender's gpu:: layer (Vulkan) and imgui_impl_gpu.
// ImGui sizes a TrueType font so its hhea ascent - descent spans the requested pixel size (stb_truetype ScaleForPixelHeight).
// The CJK system fonts reserve a lot of room above and below their em (Malgun Gothic's ascent - descent is ~1.3 em), so merged at
// the default font's size their glyphs came out far smaller than the Latin text. This reads that ratio from the font's own tables
// (the first face of a .ttc): (hhea ascender - descender) / head unitsPerEm; 1 when the file cannot be read.
static float fontEmScale(const char* path) {
    SDL_IOStream* io = SDL_IOFromFile(path, "rb");
    if (!io) return 1.0f;
    auto u16 = [&](Sint64 at) {
        Uint8 b[2] = {};
        if (SDL_SeekIO(io, at, SDL_IO_SEEK_SET) < 0 || SDL_ReadIO(io, b, 2) != 2) return 0u;
        return unsigned(b[0]) << 8 | unsigned(b[1]);
    };
    auto u32 = [&](Sint64 at) { return (u16(at) << 16) | u16(at + 2); };
    Sint64 face = 0;
    if (u32(0) == 0x74746366u) face = Sint64(u32(12));          // 'ttcf': the first font's offset
    const unsigned tables = u16(face + 4);
    unsigned unitsPerEm = 0;
    int ascender = 0, descender = 0;
    for (unsigned t = 0; t < tables && t < 64; ++t) {
        const Sint64 record = face + 12 + Sint64(t) * 16;
        const unsigned tag = u32(record), offset = u32(record + 8);
        if (tag == 0x68656164u) unitsPerEm = u16(offset + 18);                    // 'head'
        if (tag == 0x68686561u) {                                                   // 'hhea'
            ascender = int(int16_t(u16(offset + 4)));
            descender = int(int16_t(u16(offset + 6)));
        }
    }
    SDL_CloseIO(io);
    if (unitsPerEm == 0 || ascender - descender <= 0) return 1.0f;
    return std::clamp(float(ascender - descender) / float(unitsPerEm), 1.0f, 2.0f);
}

// RASAEDIT_SCREENSHOT: the frame's ImGui draw data drawn a second time into an offscreen texture of the swapchain's format and size,
// read back and written as a PNG (the swapchain's own images cannot be read). Only the main window: ImGui's own platform windows
// (panels dragged outside it) are not in it.
static bool saveWindowPng(gpu::Device* device, gpu::TextureFormat format, uint32_t width, uint32_t height, ImDrawData* drawData,
                          const std::string& path) {
    if (width == 0 || height == 0) return false;
    gpu::TextureCreateInfo info = {};
    info.type = gpu::TEXTURETYPE_2D;
    info.format = format;
    info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = gpu::SAMPLECOUNT_1;
    gpu::Texture* texture = gpu::CreateTexture(device, &info);
    if (!texture) return false;
    gpu::TransferBufferCreateInfo tb = {};
    tb.usage = gpu::TRANSFERBUFFERUSAGE_DOWNLOAD;
    tb.size = width * height * 4;
    gpu::TransferBuffer* download = gpu::CreateTransferBuffer(device, &tb);
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device);
    ImGui_ImplGpu_PrepareDrawData(drawData, commands);
    gpu::ColorTargetInfo target = {};
    target.texture = texture;
    target.clear_color = SDL_FColor{0.10f, 0.11f, 0.12f, 1.0f};
    target.load_op = gpu::LOADOP_CLEAR;
    target.store_op = gpu::STOREOP_STORE;
    gpu::RenderPass* pass = gpu::BeginRenderPass(commands, &target, 1, nullptr);
    ImGui_ImplGpu_RenderDrawData(drawData, commands, pass);
    gpu::EndRenderPass(pass);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TextureRegion from = {};
    from.texture = texture;
    from.w = width;
    from.h = height;
    from.d = 1;
    gpu::TextureTransferInfo to = {};
    to.transfer_buffer = download;
    gpu::DownloadFromTexture(copy, &from, &to);
    gpu::EndCopyPass(copy);
    gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(commands);
    gpu::WaitForFences(device, true, &fence, 1);
    gpu::ReleaseFence(device, fence);
    const uint8_t* pixels = static_cast<const uint8_t*>(gpu::MapTransferBuffer(device, download, false));
    const bool bgra = format == gpu::TEXTUREFORMAT_B8G8R8A8_UNORM || format == gpu::TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    tr::RgbaImage image;
    image.width = width;
    image.height = height;
    image.pixels.resize(size_t(width) * height);
    for (size_t i = 0; i < image.pixels.size(); ++i) {
        const uint8_t* p = pixels + i * 4;
        image.pixels[i].red = bgra ? p[2] : p[0];
        image.pixels[i].green = p[1];
        image.pixels[i].blue = bgra ? p[0] : p[2];
        image.pixels[i].alpha = 255;
    }
    gpu::UnmapTransferBuffer(device, download);
    gpu::ReleaseTransferBuffer(device, download);
    gpu::ReleaseTexture(device, texture);
    const tr::Bytes png = tr::writePng(image, false);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;
#ifdef __linux__
    // vcpkg's SDL3 is built with SDL_WAYLAND_LIBDECOR=OFF, so on a Wayland desktop that does not decorate windows itself (GNOME) a window
    // has no frame - it cannot be moved, resized or closed. X11 first (XWayland there): the desktop draws the frame. SDL_VIDEO_DRIVER
    // (environment) still picks the driver.
    if (!SDL_getenv("SDL_VIDEO_DRIVER")) SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11,wayland");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::cerr << "Failed to init SDL: " << SDL_GetError() << std::endl;
        return -1;
    }

    const float mainScale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    SDL_Window* window = SDL_CreateWindow("RasaEdit " RASAEDIT_VERSION, int(1280 * mainScale), int(800 * mainScale),
                                          SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                              gpu::RequiredWindowFlags());
    if (!window) {
        std::cerr << "Failed to create window: " << SDL_GetError() << std::endl;
        return -1;
    }
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_ShowWindow(window);

    // Vulkan (trrender's gpu:: layer); OPENRASA_VULKAN_DEBUG=1 turns on the validation layer when it is installed.
    gpu::Device* gpuDevice = gpu::CreateDevice(gpu::SHADERFORMAT_SPIRV, false, "vulkan", false);
    if (!gpuDevice) {
        std::cerr << "Failed to create the Vulkan device: " << gpu::GetError() << std::endl;
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "RasaEdit", "RasaEdit needs Vulkan, and no Vulkan device could be created.", window);
        return -1;
    }
    if (!gpu::ClaimWindowForDevice(gpuDevice, window)) {
        std::cerr << "Failed to claim window: " << gpu::GetError() << std::endl;
        return -1;
    }
    gpu::SetSwapchainParameters(gpuDevice, window, gpu::SWAPCHAINCOMPOSITION_SDR, gpu::PRESENTMODE_VSYNC);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(mainScale);
    style.FontScaleDpi = mainScale;
    io.ConfigDpiScaleFonts = true;
    io.ConfigDpiScaleViewports = true;
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        style.WindowRounding = 0.0f;
        style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    }

    // ImGui's default font, with system fonts merged in for the client's Korean, Japanese and Chinese text (the Text workspace):
    // the first existing file of each script, probed by path (no platform API). ImGui 1.92 rasterises glyphs on demand.
    io.Fonts->AddFontDefault();
    {
        const char* scripts[][6] = {
            {"C:/Windows/Fonts/malgun.ttf", "/System/Library/Fonts/AppleSDGothicNeo.ttc", "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
             "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", nullptr, nullptr},
            {"C:/Windows/Fonts/msgothic.ttc", "C:/Windows/Fonts/YuGothM.ttc", "/System/Library/Fonts/Hiragino Sans GB.ttc", nullptr, nullptr, nullptr},
            {"C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/simsun.ttc", "/System/Library/Fonts/PingFang.ttc", nullptr, nullptr, nullptr}};
        for (const auto& candidates : scripts)
            for (const char* path : candidates) {
                if (!path) break;
                if (SDL_GetPathInfo(path, nullptr)) {
                    ImFontConfig merge;
                    merge.MergeMode = true;
                    merge.ExtraSizeScale = fontEmScale(path);     // its em the size of the text around it
                    io.Fonts->AddFontFromFileTTF(path, 0.0f, &merge);
                    break;
                }
            }
    }

    ImGui_ImplSDL3_InitForVulkan(window);
    ImGui_ImplGpu_InitInfo initInfo = {};
    initInfo.Device = gpuDevice;
    initInfo.ColorTargetFormat = gpu::GetSwapchainTextureFormat(gpuDevice, window);
    initInfo.MSAASamples = gpu::SAMPLECOUNT_1;
    initInfo.SwapchainComposition = gpu::SWAPCHAINCOMPOSITION_SDR;
    initInfo.PresentMode = gpu::PRESENTMODE_VSYNC;
    ImGui_ImplGpu_Init(&initInfo);

    {
        Editor editor(window, gpuDevice);
        io.IniFilename = editor.imguiIniPath();      // layout saved next to the editor's settings

        // Test hooks: RASAEDIT_FRAMES=<n> stops after n drawn frames (no unsaved-changes prompt); RASAEDIT_SCREENSHOT=<file.png>
        // saves the last drawn frame of the main window (with RASAEDIT_FRAMES: frame n; without it: the frame before quitting).
        long framesLeft = -1;
        if (const char* frames = SDL_getenv("RASAEDIT_FRAMES"); frames && *frames) framesLeft = std::max(1L, std::strtol(frames, nullptr, 10));
        std::string screenshotPath;
        if (const char* shot = SDL_getenv("RASAEDIT_SCREENSHOT"); shot && *shot) screenshotPath = shot;

        bool done = false;
        while (!done) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                ImGui_ImplSDL3_ProcessEvent(&event);
                const bool closeRequested = event.type == SDL_EVENT_QUIT ||
                                            (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window));
                if (closeRequested && editor.requestQuit()) done = true;      // otherwise the editor asks about unsaved changes
            }
            if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
                SDL_Delay(10);
                continue;
            }

            if (editor.quitApproved()) break;
            editor.processPendingActions();          // loads happen here, outside any frame's draw lists

            ImGui_ImplGpu_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            editor.drawUi();
            ImGui::Render();

            ImDrawData* drawData = ImGui::GetDrawData();
            const bool isMinimized = drawData->DisplaySize.x <= 0.0f || drawData->DisplaySize.y <= 0.0f;
            gpu::CommandBuffer* commandBuffer = gpu::AcquireCommandBuffer(gpuDevice);
            editor.renderViewport(commandBuffer);        // offscreen pass, sampled by the ImGui pass below
            gpu::Texture* swapchainTexture = nullptr;
            uint32_t swapchainWidth = 0, swapchainHeight = 0;
            gpu::WaitAndAcquireSwapchainTexture(commandBuffer, window, &swapchainTexture, &swapchainWidth, &swapchainHeight);
            if (swapchainTexture != nullptr && !isMinimized) {
                ImGui_ImplGpu_PrepareDrawData(drawData, commandBuffer);
                gpu::ColorTargetInfo target = {};
                target.texture = swapchainTexture;
                target.clear_color = SDL_FColor{0.10f, 0.11f, 0.12f, 1.0f};
                target.load_op = gpu::LOADOP_CLEAR;
                target.store_op = gpu::STOREOP_STORE;
                gpu::RenderPass* renderPass = gpu::BeginRenderPass(commandBuffer, &target, 1, nullptr);
                ImGui_ImplGpu_RenderDrawData(drawData, commandBuffer, renderPass);
                gpu::EndRenderPass(renderPass);
            }
            if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
                ImGui::UpdatePlatformWindows();
                ImGui::RenderPlatformWindowsDefault();
            }
            gpu::SubmitCommandBuffer(commandBuffer);

            const bool lastFrame = framesLeft == 1 || (framesLeft < 0 && (done || editor.quitApproved()));
            if (!screenshotPath.empty() && lastFrame && swapchainTexture != nullptr && !isMinimized) {
                const bool saved = saveWindowPng(gpuDevice, initInfo.ColorTargetFormat, swapchainWidth, swapchainHeight, drawData, screenshotPath);
                std::printf("RASAEDIT_SCREENSHOT %s: %s (%u x %u)\n", screenshotPath.c_str(), saved ? "saved" : "FAILED", swapchainWidth,
                            swapchainHeight);
                std::fflush(stdout);
                screenshotPath.clear();
            }
            if (framesLeft > 0 && --framesLeft == 0) done = true;
        }

        gpu::WaitForIdle(gpuDevice);
        editor.releaseGpuResources();
        ImGui::SaveIniSettingsToDisk(io.IniFilename);
        io.IniFilename = nullptr;                      // the path string belongs to the editor
    }

    ImGui_ImplSDL3_Shutdown();
    ImGui_ImplGpu_Shutdown();
    ImGui::DestroyContext();
    gpu::ReleaseWindowFromDevice(gpuDevice, window);
    gpu::DestroyDevice(gpuDevice);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
