cmake_minimum_required(VERSION 3.21)

# trrender: the renderer OpenRasa and RasaEdit share - the gpu:: layer (Vulkan, written against the SDL GPU API's shape), the Renderer
# interface with its types (MeshVertex, the materials, SceneLighting), the Vulkan renderer (the game's deferred passes, ray tracing),
# texture uploads, frame statistics and the shaders (shaders/build_shaders.py writes src/ShaderBytecode.h and src/RayShaders.h).
#
# A copy lives in OpenRasa's and RasaEdit's external/trrender (as trformats does): keep the two the same - change one, copy it to the
# other. Added by the including project with add_subdirectory after trformats (trrender uses its dds.h / trformats.h). The C++ standard is the
# includer's (C++17 is enough). TRRENDER_VULKAN OFF leaves out the Vulkan backend: the includer then supplies gpu:: and createRenderer
# itself (OpenRasa's Direct3D 9 build for XP).
project(trrender LANGUAGES CXX)

option(TRRENDER_VULKAN "Build the Vulkan gpu:: layer and renderer" ON)

add_library(trrender STATIC
    src/Gpu.h
    src/Renderer.h src/FrameStats.cpp
    src/GpuMath.h
    src/GpuTexture.cpp src/GpuTexture.h
    src/DevEnv.cpp src/DevEnv.h
)
target_include_directories(trrender PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(trrender PUBLIC cxx_std_17)
find_package(SDL3 CONFIG REQUIRED)
target_link_libraries(trrender PUBLIC SDL3::SDL3 trformats)

if (TRRENDER_VULKAN)
    find_package(volk CONFIG REQUIRED)
    find_package(VulkanMemoryAllocator CONFIG REQUIRED)
    target_sources(trrender PRIVATE
        src/GpuPipeline.h src/GpuVulkan.cpp
        src/VulkanRenderer.cpp src/VulkanRenderer.h src/ShaderBytecode.h src/RayShaders.h)
    target_link_libraries(trrender PUBLIC volk::volk GPUOpen::VulkanMemoryAllocator)
endif()

if (MSVC)
    target_compile_options(trrender PRIVATE /utf-8)
endif()
