#pragma once

#include "dds.h"
#include "Gpu.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <memory>
#include <vector>

// Textures for the editor. All functions throw std::runtime_error on GPU failures.
// ImGui can draw any of them directly (ImTextureID is gpu::Texture* in imgui 1.92.2+).

// RGBA8, single level (row 0 = top).
gpu::Texture* uploadRgbaTexture(gpu::Device* device, const void* pixels, uint32_t width, uint32_t height);
// RGBA8 with a full mip chain generated on the CPU (2x2 box filter).
gpu::Texture* uploadRgbaTextureMipmapped(gpu::Device* device, const std::vector<tr::Rgba8>& pixels, uint32_t width, uint32_t height);
// A DDS file: DXT1/3/5 uploaded compressed (BC1/2/3, every mip level in the file) when the device
// supports it and the size allows; otherwise decoded to RGBA8 with generated mips.
gpu::Texture* uploadDdsTexture(gpu::Device* device, const tr::Bytes& dds);
// A 2D array of DDS files as one BC1 array of size x size layers, using the files' own compressed mip levels (a larger
// file contributes its levels from size down). Returns nullptr (nothing created) when a file is not DXT1, not square,
// smaller than size or the device lacks BC1 arrays - callers then decode and use uploadRgbaArray.
gpu::Texture* uploadDxt1Array(gpu::Device* device, const std::vector<tr::Bytes>& files, uint32_t size);
// A 2D array of square RGBA8 layers (each size x size), mipmapped.
gpu::Texture* uploadRgbaArray(gpu::Device* device, const std::vector<std::vector<tr::Rgba8>>& layers, uint32_t size);
// A DDS cube map (6 faces of mip chains, +X, -X, +Y, -Y, +Z, -Z): DXT1/3/5 uploaded compressed with the file's own mip
// levels when the device supports it, otherwise decoded face by face to RGBA8 with generated mips. Throws if the file is
// not a cube map.
gpu::Texture* uploadDdsCubeTexture(gpu::Device* device, const tr::Bytes& dds);
// A volume DDS (top level only, decoded to RGBA8; tr::decodeDdsVolume) as a 3D texture.
gpu::Texture* uploadDdsVolumeTexture(gpu::Device* device, const tr::Bytes& dds);
// Cube map array: 6 faces per cube (+X, -X, +Y, -Y, +Z, -Z, as DDS stores them), each size x size RGBA8.
gpu::Texture* uploadRgbaCubeArray(gpu::Device* device, const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size);
// One cube map (exactly 6 faces, as above).
gpu::Texture* uploadRgbaCube(gpu::Device* device, const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size);

// A DDS texture's average colour (uploadDdsTexture notes it from a level of at most 16 x 16 texels): rgb, alpha, and rgb x alpha
// averaged per texel. The ray tracer's glow lights take their colour from it. False for textures not made by uploadDdsTexture.
struct TextureAverage {
    float red = 0, green = 0, blue = 0, alpha = 0;
    float premultipliedRed = 0, premultipliedGreen = 0, premultipliedBlue = 0;
    // The bright part: the average of the texels at least a quarter as bright (luminance) as the brightest, and the share of texels
    // they are - for a glow map, the colour of what glows and how much of it does (the ray tracer's glow lights).
    float brightRed = 0, brightGreen = 0, brightBlue = 0, brightShare = 0;
};
bool textureAverage(const gpu::Texture* texture, TextureAverage& out);
// A small decoded level (the first of at most 128 x 128, row 0 = top), kept only after setTextureThumbnailsKept(true), for sampling a
// texture where a mesh's triangles map it (the ray tracer's glow lights: power from the glowing texels a piece shows, not the whole
// texture). serial changes whenever a texture
// is noted again, so a cache keyed by the pointer can tell a new texture at a reused address. Null for textures without an average.
struct TextureThumbnail {
    uint32_t width = 0, height = 0;
    std::vector<tr::Rgba8> pixels;
    uint64_t serial = 0;
};
std::shared_ptr<const TextureThumbnail> textureThumbnail(const gpu::Texture* texture);
// Whether textures made from now on keep their thumbnail (off by default: only the ray tracer needs them - VulkanRenderer turns it on
// where ray queries exist; the 32-bit XP build would spend ~16 KB a texture).
void setTextureThumbnailsKept(bool kept);

// CPU helpers.
std::vector<tr::Rgba8> resizeRgba(const std::vector<tr::Rgba8>& source, uint32_t sourceWidth, uint32_t sourceHeight,
                                  uint32_t width, uint32_t height);                    // bilinear
std::vector<tr::Rgba8> halveRgba(const std::vector<tr::Rgba8>& source, uint32_t width, uint32_t height);   // 2x2 box
