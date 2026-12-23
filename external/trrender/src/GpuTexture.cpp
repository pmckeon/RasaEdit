#include "GpuTexture.h"
#include "Gpu.h"
#include "Renderer.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

struct Region {
    uint32_t mipLevel = 0;
    uint32_t layer = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    size_t offset = 0;                 // into the staging blob
    uint32_t depth = 1;                // 3D textures: slices
};

[[noreturn]] void fail(const char* what) { throw std::runtime_error(std::string(what) + ": " + gpu::GetError()); }

gpu::Texture* createTexture(gpu::Device* device, gpu::TextureFormat format, gpu::TextureType type, uint32_t width,
                              uint32_t height, uint32_t layers, uint32_t levels) {
    gpu::TextureCreateInfo info = {};
    info.type = type;
    info.format = format;
    info.usage = gpu::TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = layers;
    info.num_levels = levels;
    info.sample_count = gpu::SAMPLECOUNT_1;
    gpu::Texture* texture = gpu::CreateTexture(device, &info);
    if (!texture) fail("gpu::CreateTexture");
    return texture;
}

// Uploads every region from one staging blob in a single copy pass.
void uploadRegions(gpu::Device* device, gpu::Texture* texture, const std::vector<uint8_t>& blob, const std::vector<Region>& regions) {
    frameStats().textureBytes += blob.size();
    gpu::TransferBufferCreateInfo transferInfo = {};
    transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = uint32_t(blob.size());
    gpu::TransferBuffer* transfer = gpu::CreateTransferBuffer(device, &transferInfo);
    if (!transfer) fail("gpu::CreateTransferBuffer");
    void* mapped = gpu::MapTransferBuffer(device, transfer, false);
    std::memcpy(mapped, blob.data(), blob.size());
    gpu::UnmapTransferBuffer(device, transfer);

    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    for (const Region& r : regions) {
        gpu::TextureTransferInfo source = {};
        source.transfer_buffer = transfer;
        source.offset = uint32_t(r.offset);          // pixels_per_row / rows_per_layer 0 = tightly packed
        gpu::TextureRegion destination = {};
        destination.texture = texture;
        destination.mip_level = r.mipLevel;
        destination.layer = r.layer;
        destination.w = r.width;
        destination.h = r.height;
        destination.d = r.depth;
        gpu::UploadToTexture(copy, &source, &destination, false);
    }
    gpu::EndCopyPass(copy);
    gpu::SubmitCommandBuffer(commands);
    gpu::ReleaseTransferBuffer(device, transfer);
}

void appendBytes(std::vector<uint8_t>& blob, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    blob.insert(blob.end(), bytes, bytes + size);
}

uint32_t mipCount(uint32_t width, uint32_t height) {
    uint32_t levels = 1;
    while (width > 1 || height > 1) {
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
        ++levels;
    }
    return levels;
}

// Appends a full mip chain of an RGBA image to the blob as regions of one layer.
void appendMipChain(std::vector<uint8_t>& blob, std::vector<Region>& regions, std::vector<tr::Rgba8> level, uint32_t width,
                    uint32_t height, uint32_t layer) {
    for (uint32_t mip = 0;; ++mip) {
        regions.push_back(Region{mip, layer, width, height, blob.size()});
        appendBytes(blob, level.data(), level.size() * sizeof(tr::Rgba8));
        if (width == 1 && height == 1) break;
        level = halveRgba(level, width, height);
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
    }
}

}  // namespace

std::vector<tr::Rgba8> halveRgba(const std::vector<tr::Rgba8>& source, uint32_t width, uint32_t height) {
    const uint32_t w = width > 1 ? width / 2 : 1, h = height > 1 ? height / 2 : 1;
    std::vector<tr::Rgba8> out(size_t(w) * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t x0 = std::min(2 * x, width - 1), x1 = std::min(2 * x + 1, width - 1);
            const uint32_t y0 = std::min(2 * y, height - 1), y1 = std::min(2 * y + 1, height - 1);
            const tr::Rgba8& a = source[size_t(y0) * width + x0];
            const tr::Rgba8& b = source[size_t(y0) * width + x1];
            const tr::Rgba8& c = source[size_t(y1) * width + x0];
            const tr::Rgba8& d = source[size_t(y1) * width + x1];
            out[size_t(y) * w + x] = tr::Rgba8{uint8_t((a.red + b.red + c.red + d.red + 2) / 4), uint8_t((a.green + b.green + c.green + d.green + 2) / 4),
                                               uint8_t((a.blue + b.blue + c.blue + d.blue + 2) / 4), uint8_t((a.alpha + b.alpha + c.alpha + d.alpha + 2) / 4)};
        }
    return out;
}

std::vector<tr::Rgba8> resizeRgba(const std::vector<tr::Rgba8>& source, uint32_t sourceWidth, uint32_t sourceHeight, uint32_t width,
                                  uint32_t height) {
    // Halve first while the source is more than twice the target (keeps the bilinear step sharp and alias-free).
    std::vector<tr::Rgba8> current = source;
    uint32_t cw = sourceWidth, ch = sourceHeight;
    while (cw >= width * 2 && ch >= height * 2) {
        current = halveRgba(current, cw, ch);
        cw /= 2;
        ch /= 2;
    }
    std::vector<tr::Rgba8> out(size_t(width) * height);
    for (uint32_t y = 0; y < height; ++y) {
        const float sy = (float(y) + 0.5f) * float(ch) / float(height) - 0.5f;
        const int y0 = std::clamp(int(sy), 0, int(ch) - 1), y1 = std::min(y0 + 1, int(ch) - 1);
        const float fy = std::clamp(sy - float(y0), 0.0f, 1.0f);
        for (uint32_t x = 0; x < width; ++x) {
            const float sx = (float(x) + 0.5f) * float(cw) / float(width) - 0.5f;
            const int x0 = std::clamp(int(sx), 0, int(cw) - 1), x1 = std::min(x0 + 1, int(cw) - 1);
            const float fx = std::clamp(sx - float(x0), 0.0f, 1.0f);
            const tr::Rgba8& a = current[size_t(y0) * cw + x0];
            const tr::Rgba8& b = current[size_t(y0) * cw + x1];
            const tr::Rgba8& c = current[size_t(y1) * cw + x0];
            const tr::Rgba8& d = current[size_t(y1) * cw + x1];
            auto mixChannel = [&](uint8_t pa, uint8_t pb, uint8_t pc, uint8_t pd) {
                const float top = pa + (pb - pa) * fx, bottom = pc + (pd - pc) * fx;
                return uint8_t(std::clamp(top + (bottom - top) * fy + 0.5f, 0.0f, 255.0f));
            };
            out[size_t(y) * width + x] = tr::Rgba8{mixChannel(a.red, b.red, c.red, d.red), mixChannel(a.green, b.green, c.green, d.green),
                                                   mixChannel(a.blue, b.blue, c.blue, d.blue), mixChannel(a.alpha, b.alpha, c.alpha, d.alpha)};
        }
    }
    return out;
}

gpu::Texture* uploadRgbaTexture(gpu::Device* device, const void* pixels, uint32_t width, uint32_t height) {
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_2D, width, height, 1, 1);
    std::vector<uint8_t> blob;
    appendBytes(blob, pixels, size_t(width) * height * 4);
    uploadRegions(device, texture, blob, {Region{0, 0, width, height, 0}});
    return texture;
}

gpu::Texture* uploadRgbaTextureMipmapped(gpu::Device* device, const std::vector<tr::Rgba8>& pixels, uint32_t width, uint32_t height) {
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_2D, width, height, 1,
                                            mipCount(width, height));
    std::vector<uint8_t> blob;
    std::vector<Region> regions;
    appendMipChain(blob, regions, pixels, width, height, 0);
    uploadRegions(device, texture, blob, regions);
    return texture;
}

namespace {
std::mutex averagesMutex;
std::unordered_map<const gpu::Texture*, TextureAverage> averages;
std::unordered_map<const gpu::Texture*, std::shared_ptr<const TextureThumbnail>> thumbnails;
uint64_t thumbnailSerial = 0;
bool thumbnailsKept = false;

TextureAverage averageOf(const std::vector<tr::Rgba8>& pixels) {
    TextureAverage a;
    if (pixels.empty()) return a;
    for (const tr::Rgba8& p : pixels) {
        const float alpha = p.alpha / 255.0f;
        a.red += p.red / 255.0f;
        a.green += p.green / 255.0f;
        a.blue += p.blue / 255.0f;
        a.alpha += alpha;
        a.premultipliedRed += p.red / 255.0f * alpha;
        a.premultipliedGreen += p.green / 255.0f * alpha;
        a.premultipliedBlue += p.blue / 255.0f * alpha;
    }
    const float n = 1.0f / float(pixels.size());
    float peak = 0.0f;
    for (const tr::Rgba8& p : pixels) peak = std::max(peak, 0.299f * p.red + 0.587f * p.green + 0.114f * p.blue);
    size_t bright = 0;
    for (const tr::Rgba8& p : pixels) {
        if (peak <= 0.0f || 0.299f * p.red + 0.587f * p.green + 0.114f * p.blue < 0.25f * peak) continue;
        a.brightRed += p.red / 255.0f;
        a.brightGreen += p.green / 255.0f;
        a.brightBlue += p.blue / 255.0f;
        ++bright;
    }
    if (bright > 0) {
        const float m = 1.0f / float(bright);
        a.brightRed *= m; a.brightGreen *= m; a.brightBlue *= m;
        a.brightShare = float(bright) * n;
    }
    a.red *= n; a.green *= n; a.blue *= n; a.alpha *= n;
    a.premultipliedRed *= n; a.premultipliedGreen *= n; a.premultipliedBlue *= n;
    return a;
}

void noteAverage(const gpu::Texture* texture, const TextureAverage& a, std::vector<tr::Rgba8> pixels, uint32_t width, uint32_t height) {
    auto thumbnail = std::make_shared<TextureThumbnail>();
    bool keep;
    {
        std::lock_guard<std::mutex> lock(averagesMutex);
        keep = thumbnailsKept;
    }
    if (keep && width > 0 && height > 0 && pixels.size() == size_t(width) * height) {
        // At most 128 x 128 (a decoded RGBA texture comes whole): halved until it fits. 128, not 64: a screen's line art is a few texels
        // wide at 512, and averaged into 64 x 64 texels its lines fall below the additive shaders' - 0.5 detail offset and vanish (the
        // command tent's map table: a third of its light at 64, 90 % at 128 against the full texture).
        while (width > 128 || height > 128) {
            pixels = halveRgba(pixels, width, height);
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
        }
        thumbnail->width = width;
        thumbnail->height = height;
        thumbnail->pixels = std::move(pixels);
    }
    std::lock_guard<std::mutex> lock(averagesMutex);
    averages[texture] = a;
    thumbnail->serial = ++thumbnailSerial;
    if (thumbnail->pixels.empty())
        thumbnails.erase(texture);
    else
        thumbnails[texture] = std::move(thumbnail);
}

// A compressed level as a DDS file of its own (the header with that level's size and one mip), decoded.
std::vector<tr::Rgba8> decodeLevel(const tr::Bytes& dds, const tr::DdsLevel& level) {
    tr::Bytes one(dds.begin(), dds.begin() + 128);
    auto put = [&](size_t offset, uint32_t v) { for (int k = 0; k < 4; ++k) one[offset + k] = uint8_t(v >> (8 * k)); };
    put(12, level.height);
    put(16, level.width);
    put(20, level.size);
    put(28, 1);
    one.insert(one.end(), dds.begin() + level.offset, dds.begin() + level.offset + level.size);
    tr::DdsHeader header;
    return tr::decodeDds(one, header);
}
}  // namespace

bool textureAverage(const gpu::Texture* texture, TextureAverage& out) {
    std::lock_guard<std::mutex> lock(averagesMutex);
    auto it = averages.find(texture);
    if (it == averages.end()) return false;
    out = it->second;
    return true;
}

void setTextureThumbnailsKept(bool kept) {
    std::lock_guard<std::mutex> lock(averagesMutex);
    thumbnailsKept = kept;
}

std::shared_ptr<const TextureThumbnail> textureThumbnail(const gpu::Texture* texture) {
    std::lock_guard<std::mutex> lock(averagesMutex);
    auto it = thumbnails.find(texture);
    return it == thumbnails.end() ? nullptr : it->second;
}

gpu::Texture* uploadDdsTexture(gpu::Device* device, const tr::Bytes& dds) {
    const tr::DdsHeader header = tr::readDdsHeader(dds);
    const gpu::TextureFormat format = tr::ddsIsDxt1(header)   ? gpu::TEXTUREFORMAT_BC1_RGBA_UNORM
                                        : tr::ddsIsDxt3(header) ? gpu::TEXTUREFORMAT_BC2_RGBA_UNORM
                                        : tr::ddsIsDxt5(header) ? gpu::TEXTUREFORMAT_BC3_RGBA_UNORM
                                                                : gpu::TEXTUREFORMAT_INVALID;
    const bool blockAligned = (header.width & 0x3) == 0 && (header.height & 0x3) == 0;
    if (format != gpu::TEXTUREFORMAT_INVALID && blockAligned &&
        gpu::TextureSupportsFormat(device, format, gpu::TEXTURETYPE_2D, gpu::TEXTUREUSAGE_SAMPLER)) {
        const std::vector<tr::DdsLevel> levels = tr::ddsCompressedLevels(dds, header);
        if (!levels.empty()) {
            gpu::Texture* texture = createTexture(device, format, gpu::TEXTURETYPE_2D, header.width, header.height, 1, uint32_t(levels.size()));
            std::vector<uint8_t> blob;
            std::vector<Region> regions;
            for (uint32_t k = 0; k < levels.size(); ++k) {
                regions.push_back(Region{k, 0, levels[k].width, levels[k].height, blob.size()});
                appendBytes(blob, dds.data() + levels[k].offset, levels[k].size);
            }
            uploadRegions(device, texture, blob, regions);
            // Its average from the first level of at most 64 x 64 (box-filtered mips: about the whole texture's average; small enough
            // to decode quickly, large enough that a glow map's bright spots are still apart from the dark around them).
            size_t k = 0;
            while (k + 1 < levels.size() && (levels[k].width > 64 || levels[k].height > 64)) ++k;
            try {
                std::vector<tr::Rgba8> small = decodeLevel(dds, levels[k]);
                const TextureAverage average = averageOf(small);
                // The thumbnail (kept only for the ray tracer's glow lights) from the first level of at most 128 x 128.
                bool keep;
                {
                    std::lock_guard<std::mutex> lock(averagesMutex);
                    keep = thumbnailsKept;
                }
                size_t t = k;
                if (keep)
                    while (t > 0 && levels[t - 1].width <= 128 && levels[t - 1].height <= 128) --t;
                if (t != k)
                    noteAverage(texture, average, decodeLevel(dds, levels[t]), levels[t].width, levels[t].height);
                else
                    noteAverage(texture, average, std::move(small), levels[k].width, levels[k].height);
            } catch (const std::exception&) {
            }
            return texture;
        }
    }
    tr::DdsHeader decoded;
    const std::vector<tr::Rgba8> pixels = tr::decodeDds(dds, decoded);
    gpu::Texture* texture = uploadRgbaTextureMipmapped(device, pixels, decoded.width, decoded.height);
    noteAverage(texture, averageOf(pixels), pixels, decoded.width, decoded.height);
    return texture;
}

gpu::Texture* uploadDdsVolumeTexture(gpu::Device* device, const tr::Bytes& dds) {
    tr::DdsHeader header;
    const std::vector<tr::Rgba8> pixels = tr::decodeDdsVolume(dds, header);
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_3D, header.width, header.height,
                                            header.depth, 1);
    std::vector<uint8_t> blob;
    appendBytes(blob, pixels.data(), pixels.size() * 4);
    Region region{0, 0, header.width, header.height, 0};
    region.depth = header.depth;
    uploadRegions(device, texture, blob, {region});
    return texture;
}

gpu::Texture* uploadDdsCubeTexture(gpu::Device* device, const tr::Bytes& dds) {
    const tr::DdsHeader header = tr::readDdsHeader(dds);
    const std::vector<tr::DdsLevel> levels = tr::ddsCompressedLevels(dds, header);
    if (levels.empty()) throw std::runtime_error("not a block-compressed DDS");
    if (header.width != header.height) throw std::runtime_error("cube faces are not square");
    size_t faceBytes = 0;
    for (const tr::DdsLevel& level : levels) faceBytes += level.size;
    if (dds.size() < levels[0].offset + 6 * faceBytes) throw std::runtime_error("not a cube map");
    const gpu::TextureFormat format = tr::ddsIsDxt1(header)   ? gpu::TEXTUREFORMAT_BC1_RGBA_UNORM
                                        : tr::ddsIsDxt3(header) ? gpu::TEXTUREFORMAT_BC2_RGBA_UNORM
                                        : tr::ddsIsDxt5(header) ? gpu::TEXTUREFORMAT_BC3_RGBA_UNORM
                                                                : gpu::TEXTUREFORMAT_INVALID;
    if (format != gpu::TEXTUREFORMAT_INVALID && (header.width & 0x3) == 0 &&
        gpu::TextureSupportsFormat(device, format, gpu::TEXTURETYPE_CUBE, gpu::TEXTUREUSAGE_SAMPLER)) {
        gpu::Texture* texture = createTexture(device, format, gpu::TEXTURETYPE_CUBE, header.width, header.height, 6, uint32_t(levels.size()));
        std::vector<uint8_t> blob;
        std::vector<Region> regions;
        for (uint32_t face = 0; face < 6; ++face)
            for (uint32_t k = 0; k < levels.size(); ++k) {
                regions.push_back(Region{k, face, levels[k].width, levels[k].height, blob.size()});
                appendBytes(blob, dds.data() + levels[k].offset + face * faceBytes, levels[k].size);
            }
        uploadRegions(device, texture, blob, regions);
        return texture;
    }
    // Fallback: decode each face (a one-face copy of the file) and generate mips.
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_CUBE, header.width, header.height, 6,
                                            mipCount(header.width, header.height));
    std::vector<uint8_t> blob;
    std::vector<Region> regions;
    for (uint32_t face = 0; face < 6; ++face) {
        tr::Bytes one(dds.begin(), dds.begin() + levels[0].offset);
        one.insert(one.end(), dds.begin() + levels[0].offset + face * faceBytes, dds.begin() + levels[0].offset + (face + 1) * faceBytes);
        tr::DdsHeader decoded;
        appendMipChain(blob, regions, tr::decodeDds(one, decoded), decoded.width, decoded.height, face);
    }
    uploadRegions(device, texture, blob, regions);
    return texture;
}

gpu::Texture* uploadRgbaCubeArray(gpu::Device* device, const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size) {
    const uint32_t count = uint32_t(faces.size());
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_CUBE_ARRAY, size, size, count,
                                            mipCount(size, size));
    std::vector<uint8_t> blob;
    std::vector<Region> regions;
    for (uint32_t layer = 0; layer < count; ++layer) appendMipChain(blob, regions, faces[layer], size, size, layer);
    uploadRegions(device, texture, blob, regions);
    return texture;
}

gpu::Texture* uploadRgbaCube(gpu::Device* device, const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size) {
    if (faces.size() != 6) throw std::runtime_error("a cube map needs 6 faces");
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_CUBE, size, size, 6, mipCount(size, size));
    std::vector<uint8_t> blob;
    std::vector<Region> regions;
    for (uint32_t face = 0; face < 6; ++face) appendMipChain(blob, regions, faces[face], size, size, face);
    uploadRegions(device, texture, blob, regions);
    return texture;
}

gpu::Texture* uploadDxt1Array(gpu::Device* device, const std::vector<tr::Bytes>& files, uint32_t size) {
    if (files.empty() || (size & 0x3) != 0) return nullptr;
    if (!gpu::TextureSupportsFormat(device, gpu::TEXTUREFORMAT_BC1_RGBA_UNORM, gpu::TEXTURETYPE_2D_ARRAY, gpu::TEXTUREUSAGE_SAMPLER))
        return nullptr;
    std::vector<std::vector<tr::DdsLevel>> chains;
    uint32_t levelCount = 0xFFFFFFFF;
    for (const tr::Bytes& file : files) {
        tr::DdsHeader header;
        try {
            header = tr::readDdsHeader(file);
        } catch (const std::exception&) {
            return nullptr;
        }
        if (!tr::ddsIsDxt1(header) || header.width != header.height || header.width < size) return nullptr;
        std::vector<tr::DdsLevel> levels = tr::ddsCompressedLevels(file, header);
        while (!levels.empty() && levels.front().width > size) levels.erase(levels.begin());
        if (levels.empty() || levels.front().width != size) return nullptr;
        levelCount = std::min<uint32_t>(levelCount, uint32_t(levels.size()));
        chains.push_back(std::move(levels));
    }
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_BC1_RGBA_UNORM, gpu::TEXTURETYPE_2D_ARRAY, size, size,
                                            uint32_t(files.size()), levelCount);
    std::vector<uint8_t> blob;
    std::vector<Region> regions;
    for (uint32_t layer = 0; layer < files.size(); ++layer)
        for (uint32_t k = 0; k < levelCount; ++k) {
            const tr::DdsLevel& level = chains[layer][k];
            regions.push_back(Region{k, layer, level.width, level.height, blob.size()});
            appendBytes(blob, files[layer].data() + level.offset, level.size);
        }
    uploadRegions(device, texture, blob, regions);
    return texture;
}

gpu::Texture* uploadRgbaArray(gpu::Device* device, const std::vector<std::vector<tr::Rgba8>>& layers, uint32_t size) {
    const uint32_t count = std::max<uint32_t>(1, uint32_t(layers.size()));
    gpu::Texture* texture = createTexture(device, gpu::TEXTUREFORMAT_R8G8B8A8_UNORM, gpu::TEXTURETYPE_2D_ARRAY, size, size, count,
                                            mipCount(size, size));
    std::vector<uint8_t> blob;
    std::vector<Region> regions;
    for (uint32_t layer = 0; layer < layers.size(); ++layer) appendMipChain(blob, regions, layers[layer], size, size, layer);
    if (layers.empty()) appendMipChain(blob, regions, std::vector<tr::Rgba8>(size_t(size) * size, tr::Rgba8{128, 128, 128, 255}), size, size, 0);
    uploadRegions(device, texture, blob, regions);
    return texture;
}
