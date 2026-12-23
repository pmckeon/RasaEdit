#include <functional>
#include "DevEnv.h"
#include "VulkanRenderer.h"
#include "Gpu.h"
#include "GpuTexture.h"
#include "ShaderBytecode.h"
#include "RayShaders.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <string>

namespace {

struct RefractUniforms {   // shaders/refract.hlsl RefractUniforms
    Vec4f matDiffuse;
    Vec4f params;
    Vec4f cameraRight, cameraUp, cameraForward;
    Vec4f transform[4];
};

struct VertexUniforms {
    Mat4 viewProjection;
    Mat4 model;
    uint32_t skinned = 0, boneBase = 0, skinNormals = 0, aniso = 0;     // scene.hlsl `skin`
    Mat4 anisoNormal = identityMatrix();
    Vec4f eyePosition = Vec4f{0, 0, 0, 1};
    Vec4f anisoFog = Vec4f{0, 0, 0, 0};
    Vec4f sway = Vec4f{0, 0, 0, 0};       // scene.hlsl `sway`
    Vec4f extra = Vec4f{0, 0, 0, 0};      // scene.hlsl `extra`: x DepthBias
};

// The placed lights the shaders' uniform arrays hold (lighting.hlsli MAX_LOCAL_LIGHTS): the nearest 32 of SceneLighting's - the per-fragment
// forward path lights with these; the deferred composite and forward pieces read every light from the slot buffer's light list.
constexpr int kShaderLocalLights = 32;

// The lighting fields shared by both fragment shaders (shaders/lighting.hlsli), in cbuffer order.
struct LightingUniforms {
    Vec4f sunFront;
    Vec4f sunBack;
    Vec4f hemiTop;
    Vec4f hemiBottom;
    Vec4f fogColour;               // w: 1 = fog on
    Vec4f fogRange;                // x: start distance, y: density
    Vec4f cameraPosition;
    Vec4f localCount;              // x: number of placed lights
    Vec4f localPosition[kShaderLocalLights];
    Vec4f localColour[kShaderLocalLights];
    Vec4f localSpot[kShaderLocalLights];
    Vec4f localSpotInner[kShaderLocalLights];
    Vec4f localRotation[kShaderLocalLights];
    Mat4 shadowMatrix;             // world -> sun shadow map clip space
    Vec4f shadowParams;            // x: 1 = sun shadows on, y: opacity, z: 1 / map size, w: softness
    Vec4f shadowExtra;             // xyz: camera forward, w: shadow depth units per metre
    Vec4f extraTowards[SceneLighting::maxExtraDirectional];   // xyz towards the light; w: 1 = in use
    Vec4f extraFront[SceneLighting::maxExtraDirectional];
    Vec4f extraBack[SceneLighting::maxExtraDirectional];
    Vec4f localShadowBase[kShaderLocalLights];   // x first shadow view + 1, y view count, z shadow-light index
    Vec4f forwardTowards;          // the combined forward light (SceneLighting::forwardTowards / forwardColour)
    Vec4f forwardColour;
};

// A placed-light shadow slot as lighting.hlsli's LocalShadowSlot reads it from the fragment storage buffer (localShadowBuffer_). Not
// in the uniforms: SDL GPU's Vulkan backend takes at most 4 KiB per uniform push (MAX_UBO_SECTION_SIZE) and silently drops the rest -
// with 16 slots the fragment uniforms were ~4.8 KiB and every placed-light shadow vanished.
struct LocalShadowSlotGpu {
    Mat4 matrix;
    Vec4f view;
    Vec4f rect;
    Vec4f params;
    Vec4f bias;
    Vec4f camera;
};

struct SceneFragmentUniforms {
    Vec4f tint;
    Vec4f lightDirection;          // w: 1 = lit, 0 = unlit
    Vec4f options;                 // x: alpha test, z: additive, w: aniso additive
    Vec4f hue;                     // rgb added, weighted by the texture alpha; w: 1 = on
    LightingUniforms lighting;
    Vec4f specular;                // aniso additive: MatSpecular
    Vec4f layers;                  // aniso additive: x detail uses UV set 1, y decal uses UV set 1, z 1 = has detail, w 1 = has decal
    Vec4f material;                // x: 1 = normal map, y: 1 = gloss map, z: 1 = environment reflection (gloss.b), w: 1 = cut-out
                                   // by normal-map alpha (TRHair)
    Vec4f trFlags;                 // TrMaterial::flags, w bit 1 = active
    Vec4f trSpecular;
    Vec4f trEmissive;
    Vec4f trTransform0u, trTransform0v, trTransform1u, trTransform1v, trTransform2u, trTransform2v;
};

struct TerrainFragmentUniforms {
    Vec4f grid;                    // originX, originZ, 1 / spacing
    Vec4f gridSize;                // columns, rows, 1 / columns, 1 / rows
    Vec4f lightDirection;
    LightingUniforms lighting;
    Vec4f scales[32];             // 128 layers
};

// The G-buffer pass's material inputs (scene.hlsl, SCENE_GBUFFER): the forward block without the lighting.
struct GBufferFragmentUniforms {
    Vec4f tint;
    Vec4f lightDirection;          // w: 1 = lit, 0 = unlit
    Vec4f options;                 // x: alpha test
    Vec4f hue;
    Vec4f cameraPosition;
    Vec4f layers;
    Vec4f material;
    Vec4f trFlags;
    Vec4f trSpecular;
    Vec4f trEmissive;
    Vec4f trTransform0u, trTransform0v, trTransform1u, trTransform1v, trTransform2u, trTransform2v;
};

struct TerrainGBufferUniforms {    // terrain.hlsl, TERRAIN_GBUFFER
    Vec4f grid;
    Vec4f gridSize;
    Vec4f scales[32];
    Vec4f mode;                    // x: 1 = Terrain_Deferred_NormalGlowSpec
};

struct CompositeUniforms {         // deferred.hlsl
    Mat4 inverseViewProjection;
    Vec4f lightDirection;          // towards the sun
    Vec4f viewport;                // 1 / width, 1 / height
    LightingUniforms lighting;
};

// SDL GPU's Vulkan backend accepts at most 4 KiB per uniform push (MAX_UBO_SECTION_SIZE); anything beyond is lost without an error.
static_assert(sizeof(SceneFragmentUniforms) <= 4096, "scene fragment uniforms exceed one uniform push");
static_assert(sizeof(CompositeUniforms) <= 4096, "composite uniforms exceed one uniform push");
static_assert(sizeof(TerrainFragmentUniforms) <= 4096, "terrain fragment uniforms exceed one uniform push");

LightingUniforms lightingUniforms(const SceneLighting& l, const Vec4f& cameraPosition, const Mat4& shadowMatrix, bool shadows, float mapSize) {
    LightingUniforms u;
    u.shadowMatrix = shadowMatrix;
    u.shadowParams = Vec4f{shadows ? 1.0f : 0.0f, l.shadowOpacity, 1.0f / mapSize, l.shadowSoftness};
    u.shadowExtra = Vec4f{l.cameraForward.x, l.cameraForward.y, l.cameraForward.z, 1.0f / VulkanRenderer::shadowDepth};
    u.sunFront = l.sunFront;
    u.sunBack = l.sunBack;
    for (int k = 0; k < SceneLighting::maxExtraDirectional; ++k) {
        const bool used = k < l.extraDirectionalCount;
        const tr::Vec3 t = used ? normalized(l.extraTowards[k]) : tr::Vec3{0, 1, 0};
        u.extraTowards[k] = Vec4f{t.x, t.y, t.z, used ? 1.0f : 0.0f};
        u.extraFront[k] = used ? l.extraFront[k] : Vec4f{0, 0, 0, 0};
        u.extraBack[k] = used ? l.extraBack[k] : Vec4f{0, 0, 0, 0};
    }
    for (int k = 0; k < kShaderLocalLights; ++k) u.localShadowBase[k] = l.localShadowBase[k];
    const tr::Vec3 forward = normalized(l.forwardTowards);
    u.forwardTowards = Vec4f{forward.x, forward.y, forward.z, 0};
    u.forwardColour = l.forwardColour;
    u.hemiTop = l.hemiTop;
    u.hemiBottom = l.hemiBottom;
    u.fogColour = Vec4f{l.fogColour.x, l.fogColour.y, l.fogColour.z, l.fog ? 1.0f : 0.0f};
    u.fogRange = Vec4f{l.fogStart, l.fogDensity, l.showLight ? 1.0f : 0.0f, float(l.debugView)};
    u.cameraPosition = cameraPosition;
    u.localCount = Vec4f{float(std::min(l.localCount, kShaderLocalLights)), l.specular ? 0.0f : 1.0f, 0, 0};
    for (int i = 0; i < kShaderLocalLights; ++i) {
        u.localPosition[i] = l.localPosition[i];
        u.localColour[i] = l.localColour[i];
        u.localSpot[i] = l.localSpot[i];
        u.localSpotInner[i] = l.localSpotInner[i];
        u.localRotation[i] = l.localRotation[i];
    }
    return u;
}

// The inverse of a general 4 x 4 matrix (cofactor expansion, in double); the identity when it is singular.
Mat4 inverse(const Mat4& m) {
    const double a[16] = {m.row0.x, m.row0.y, m.row0.z, m.row0.w, m.row1.x, m.row1.y, m.row1.z, m.row1.w,
                          m.row2.x, m.row2.y, m.row2.z, m.row2.w, m.row3.x, m.row3.y, m.row3.z, m.row3.w};
    double inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    const double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (det == 0.0) return identityMatrix();
    const double k = 1.0 / det;
    Mat4 r;
    r.row0 = Vec4f{float(inv[0] * k), float(inv[1] * k), float(inv[2] * k), float(inv[3] * k)};
    r.row1 = Vec4f{float(inv[4] * k), float(inv[5] * k), float(inv[6] * k), float(inv[7] * k)};
    r.row2 = Vec4f{float(inv[8] * k), float(inv[9] * k), float(inv[10] * k), float(inv[11] * k)};
    r.row3 = Vec4f{float(inv[12] * k), float(inv[13] * k), float(inv[14] * k), float(inv[15] * k)};
    return r;
}

[[noreturn]] void fail(const char* what) { throw std::runtime_error(std::string(what) + ": " + gpu::GetError()); }

gpu::Sampler* createSampler(gpu::Device* device, bool linear, bool repeat, float anisotropy = 0) {
    gpu::SamplerCreateInfo info = {};
    info.min_filter = linear ? gpu::FILTER_LINEAR : gpu::FILTER_NEAREST;
    info.mag_filter = linear ? gpu::FILTER_LINEAR : gpu::FILTER_NEAREST;
    info.mipmap_mode = linear ? gpu::SAMPLERMIPMAPMODE_LINEAR : gpu::SAMPLERMIPMAPMODE_NEAREST;
    const gpu::SamplerAddressMode mode = repeat ? gpu::SAMPLERADDRESSMODE_REPEAT : gpu::SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    info.address_mode_u = mode;
    info.address_mode_v = mode;
    info.address_mode_w = mode;
    info.max_lod = linear ? 1000.0f : 0.0f;
    if (anisotropy > 1) {   // clamped to the device's limit, ignored without the feature (GpuVulkan.cpp)
        info.enable_anisotropy = true;
        info.max_anisotropy = anisotropy;
    }
    gpu::Sampler* sampler = gpu::CreateSampler(device, &info);
    if (!sampler) fail("gpu::CreateSampler");
    return sampler;
}

}  // namespace

gpu::Device* createGpuDevice(gpu::ShaderFormat formats, bool debug) {
    gpu::Device* device = gpu::CreateDevice(formats, debug, "vulkan");
    if (!device) SDL_Log("Vulkan unavailable: %s", gpu::GetError());
    return device;
}

VulkanRenderer::VulkanRenderer(gpu::Device* device) : device_(device) {
    sceneVertex_ = createShader(sceneVertexDxil, sizeof sceneVertexDxil, sceneVertexSpirv, sizeof sceneVertexSpirv, "vsMain",
                                gpu::SHADERSTAGE_VERTEX, 0, 2);       // storage buffers: skin vertices, bone rows
    sceneFragment_ = createShader(sceneFragmentDxil, sizeof sceneFragmentDxil, sceneFragmentSpirv, sizeof sceneFragmentSpirv, "psMain",
                                  gpu::SHADERSTAGE_FRAGMENT, 12, 1);   // storage buffer: placed-light shadow slots
    terrainVertex_ = createShader(terrainVertexDxil, sizeof terrainVertexDxil, terrainVertexSpirv, sizeof terrainVertexSpirv, "vsMain",
                                  gpu::SHADERSTAGE_VERTEX, 0);
    terrainFragment_ = createShader(terrainFragmentDxil, sizeof terrainFragmentDxil, terrainFragmentSpirv, sizeof terrainFragmentSpirv,
                                    "psMain", gpu::SHADERSTAGE_FRAGMENT, 7, 1);
    shadowFragment_ = createShader(shadowFragmentDxil, sizeof shadowFragmentDxil, shadowFragmentSpirv, sizeof shadowFragmentSpirv, "psShadow",
                                   gpu::SHADERSTAGE_FRAGMENT, 1);
    refractFragment_ = createShader(refractFragmentDxil, sizeof refractFragmentDxil, refractFragmentSpirv, sizeof refractFragmentSpirv, "psRefract",
                                    gpu::SHADERSTAGE_FRAGMENT, 5);
    transporterFragment_ = createShader(transporterFragmentDxil, sizeof transporterFragmentDxil, transporterFragmentSpirv,
                                        sizeof transporterFragmentSpirv, "psMain", gpu::SHADERSTAGE_FRAGMENT, 3);
    sceneGBufferFragment_ = createShader(sceneGBufferFragmentDxil, sizeof sceneGBufferFragmentDxil, sceneGBufferFragmentSpirv,
                                         sizeof sceneGBufferFragmentSpirv, "psGBuffer", gpu::SHADERSTAGE_FRAGMENT, 7);
    terrainGBufferFragment_ = createShader(terrainGBufferFragmentDxil, sizeof terrainGBufferFragmentDxil, terrainGBufferFragmentSpirv,
                                           sizeof terrainGBufferFragmentSpirv, "psGBuffer", gpu::SHADERSTAGE_FRAGMENT, 5);
    fullscreenVertex_ = createShader(fullscreenVertexDxil, sizeof fullscreenVertexDxil, fullscreenVertexSpirv, sizeof fullscreenVertexSpirv,
                                     "vsFullscreen", gpu::SHADERSTAGE_VERTEX, 0);
    compositeFragment_ = createShader(compositeFragmentDxil, sizeof compositeFragmentDxil, compositeFragmentSpirv, sizeof compositeFragmentSpirv,
                                      "psComposite", gpu::SHADERSTAGE_FRAGMENT, 10, 1);
    flatFragment_ = createShader(flatFragmentDxil, sizeof flatFragmentDxil, flatFragmentSpirv, sizeof flatFragmentSpirv, "psFlat",
                                 gpu::SHADERSTAGE_FRAGMENT, 0);
    overdrawDisplayFragment_ = createShader(overdrawDisplayFragmentDxil, sizeof overdrawDisplayFragmentDxil, overdrawDisplayFragmentSpirv,
                                            sizeof overdrawDisplayFragmentSpirv, "psOverdrawDisplay", gpu::SHADERSTAGE_FRAGMENT, 1);
    bloomExtractFragment_ = createShader(bloomExtractFragmentDxil, sizeof bloomExtractFragmentDxil, bloomExtractFragmentSpirv,
                                         sizeof bloomExtractFragmentSpirv, "psBloomExtract", gpu::SHADERSTAGE_FRAGMENT, 5);
    bloomDownFragment_ = createShader(bloomDownFragmentDxil, sizeof bloomDownFragmentDxil, bloomDownFragmentSpirv, sizeof bloomDownFragmentSpirv,
                                      "psBloomDown", gpu::SHADERSTAGE_FRAGMENT, 1);
    bloomBlurFragment_ = createShader(bloomBlurFragmentDxil, sizeof bloomBlurFragmentDxil, bloomBlurFragmentSpirv, sizeof bloomBlurFragmentSpirv,
                                      "psBloomBlur", gpu::SHADERSTAGE_FRAGMENT, 1);
    bloomAddFragment_ = createShader(bloomAddFragmentDxil, sizeof bloomAddFragmentDxil, bloomAddFragmentSpirv, sizeof bloomAddFragmentSpirv,
                                     "psBloomAdd", gpu::SHADERSTAGE_FRAGMENT, 4);
    if (!gpu::TextureSupportsFormat(device_, depthFormat_, gpu::TEXTURETYPE_2D, gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        depthFormat_ = gpu::TEXTUREFORMAT_D24_UNORM;
    if (!gpu::TextureSupportsFormat(device_, debugDepthFormat_, gpu::TEXTURETYPE_2D, gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        debugDepthFormat_ = gpu::TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    createForwardPipelines();
    softParticleFragment_ = createShader(softParticleFragmentDxil, sizeof softParticleFragmentDxil, softParticleFragmentSpirv,
                                         sizeof softParticleFragmentSpirv, "psSoftParticle", gpu::SHADERSTAGE_FRAGMENT, 13, 1);
    {
        // Soft particles: no depth attachment (the shader samples the depth and tests it), one sample (not used while multisampling).
        const int blends[4] = {1, 2, 3, 6};
        for (int k = 0; k < 4; ++k)
            softPipelines_[k] = createPipeline(sceneVertex_, softParticleFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, blends[k], false, false,
                                               false, false);
    }
    gbufferTrianglePipeline_ = createPipeline(sceneVertex_, sceneGBufferFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, false, false, true, true);
    gbufferCulledTrianglePipeline_ = createPipeline(sceneVertex_, sceneGBufferFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, true, false, true, true);
    gbufferLinePipeline_ = createPipeline(sceneVertex_, sceneGBufferFragment_, gpu::PRIMITIVETYPE_LINELIST, 0, false, false, true, true);
    gbufferTerrainPipeline_ = createPipeline(terrainVertex_, terrainGBufferFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, false, false, true, true);
    gbufferCulledTerrainPipeline_ = createPipeline(terrainVertex_, terrainGBufferFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, true, false, true, true);
    {
        // The lighting / composite pass: a full-screen triangle into the colour target, no vertex input, no depth target (the
        // shader samples the depth buffer).
        gpu::ColorTargetDescription target = {};
        target.format = colourFormat_;
        gpu::GraphicsPipelineCreateInfo info = {};
        info.vertex_shader = fullscreenVertex_;
        info.fragment_shader = compositeFragment_;
        info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
        info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
        info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &target;
        info.target_info.num_color_targets = 1;
        compositePipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!compositePipeline_) fail("gpu::CreateGraphicsPipeline (composite)");
    }
    {
        // Bloom's full-screen passes: the first three into RGBA16F targets, the last added over the colour target (alpha kept).
        auto make = [&](gpu::Shader* fragment, bool add, const char* what) {
            gpu::ColorTargetDescription target = {};
            target.format = add ? colourFormat_ : gbufferFormat_;
            if (add) {
                target.blend_state.enable_blend = true;
                target.blend_state.src_color_blendfactor = target.blend_state.dst_color_blendfactor = gpu::BLENDFACTOR_ONE;
                target.blend_state.src_alpha_blendfactor = gpu::BLENDFACTOR_ZERO;
                target.blend_state.dst_alpha_blendfactor = gpu::BLENDFACTOR_ONE;
                target.blend_state.color_blend_op = target.blend_state.alpha_blend_op = gpu::BLENDOP_ADD;
            }
            gpu::GraphicsPipelineCreateInfo info = {};
            info.vertex_shader = fullscreenVertex_;
            info.fragment_shader = fragment;
            info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
            info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
            info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
            info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
            info.target_info.color_target_descriptions = &target;
            info.target_info.num_color_targets = 1;
            gpu::GraphicsPipeline* p = gpu::CreateGraphicsPipeline(device_, &info);
            if (!p) fail(what);
            return p;
        };
        bloomExtractPipeline_ = make(bloomExtractFragment_, false, "gpu::CreateGraphicsPipeline (bloom extract)");
        bloomDownPipeline_ = make(bloomDownFragment_, false, "gpu::CreateGraphicsPipeline (bloom down)");
        bloomBlurPipeline_ = make(bloomBlurFragment_, false, "gpu::CreateGraphicsPipeline (bloom blur)");
        bloomAddPipeline_ = make(bloomAddFragment_, true, "gpu::CreateGraphicsPipeline (bloom add)");
    }
    createLightVolumes();
    rayQueries_ = gpu::DeviceSupportsRayQueries(device_);
    if (rayQueries_) setTextureThumbnailsKept(true);   // glowShape samples them
    {
        auto envOn = [](const char* name) {
            const char* v = devEnv(name);
            return v && *v && *v != '0';
        };
        rayStats_ = rayQueries_ && envOn("OPENRASA_RTSTATS");
        if (rayQueries_) rayTop_ = gpu::CreateTopLevel(device_);
    }
    if (rayQueries_) {
        gpu::ShaderCreateInfo s = {};
        s.code = rayViewFragmentSpirv;
        s.code_size = sizeof rayViewFragmentSpirv;
        s.format = gpu::SHADERFORMAT_SPIRV;
        s.entrypoint = "psRayView";
        s.stage = gpu::SHADERSTAGE_FRAGMENT;
        s.num_samplers = 1;
        s.num_storage_buffers = 1;
        s.num_uniform_buffers = 1;
        s.num_acceleration_structures = 1;
        s.num_texture_table = kRayTextureTable;
        rayViewFragment_ = gpu::CreateShader(device_, &s);
        if (!rayViewFragment_) fail("gpu::CreateShader (ray view)");
        gpu::ColorTargetDescription target = {};
        target.format = colourFormat_;
        gpu::GraphicsPipelineCreateInfo info = {};
        info.vertex_shader = fullscreenVertex_;
        info.fragment_shader = rayViewFragment_;
        info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
        info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
        info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &target;
        info.target_info.num_color_targets = 1;
        rayViewPipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!rayViewPipeline_) fail("gpu::CreateGraphicsPipeline (ray view)");
        // The ray-traced lighting pass: the composite's resources plus the ray instances, the scene and the alpha-test texture table.
        gpu::ShaderCreateInfo c = {};
        c.code = rayCompositeFragmentSpirv;
        c.code_size = sizeof rayCompositeFragmentSpirv;
        c.format = gpu::SHADERFORMAT_SPIRV;
        c.entrypoint = "psComposite";
        c.stage = gpu::SHADERSTAGE_FRAGMENT;
        c.num_samplers = 12;
        c.num_storage_buffers = 3;
        c.num_uniform_buffers = 1;
        c.num_acceleration_structures = 1;
        c.num_texture_table = kRayTextureTable;
        c.num_samplers = 19;                     // rtreflect.hlsli's four, the two accumulation targets, the three extras and the placed lights'
                                                 // two after the composite's eight
        rayCompositeFragment_ = gpu::CreateShader(device_, &c);
        if (!rayCompositeFragment_) fail("gpu::CreateShader (ray composite)");
        info.fragment_shader = rayCompositeFragment_;
        rayCompositePipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!rayCompositePipeline_) fail("gpu::CreateGraphicsPipeline (ray composite)");
        // The accumulation pass (rtaccum.hlsl): depth, normals, history; the ray instances, the scene, the texture table.
        gpu::ShaderCreateInfo a = {};
        a.code = rayAccumFragmentSpirv;
        a.code_size = sizeof rayAccumFragmentSpirv;
        a.format = gpu::SHADERFORMAT_SPIRV;
        a.entrypoint = "psAccumulate";
        a.stage = gpu::SHADERSTAGE_FRAGMENT;
        a.num_samplers = 19;                     // the composite's (the same source)
        a.num_storage_buffers = 3;
        a.num_uniform_buffers = 1;
        a.num_acceleration_structures = 1;
        a.num_texture_table = kRayTextureTable;
        rayAccumFragment_ = gpu::CreateShader(device_, &a);
        if (!rayAccumFragment_) fail("gpu::CreateShader (ray accumulation)");
        gpu::ColorTargetDescription accumTargets[5] = {};
        for (gpu::ColorTargetDescription& t : accumTargets) t.format = gbufferFormat_;
        gpu::GraphicsPipelineCreateInfo accumInfo = info;
        accumInfo.fragment_shader = rayAccumFragment_;
        accumInfo.target_info.color_target_descriptions = accumTargets;
        accumInfo.target_info.num_color_targets = 5;
        rayAccumPipeline_ = gpu::CreateGraphicsPipeline(device_, &accumInfo);
        if (!rayAccumPipeline_) fail("gpu::CreateGraphicsPipeline (ray accumulation)");
        // The denoiser (rtdenoise.hlsli): the composite's resources, one target.
        gpu::ShaderCreateInfo d = a;
        d.code = rayDenoiseFragmentSpirv;
        d.code_size = sizeof rayDenoiseFragmentSpirv;
        d.entrypoint = "psDenoise";
        rayDenoiseFragment_ = gpu::CreateShader(device_, &d);
        if (!rayDenoiseFragment_) fail("gpu::CreateShader (ray denoise)");
        gpu::GraphicsPipelineCreateInfo denoiseInfo = accumInfo;
        denoiseInfo.fragment_shader = rayDenoiseFragment_;
        denoiseInfo.target_info.num_color_targets = 1;
        rayDenoisePipeline_ = gpu::CreateGraphicsPipeline(device_, &denoiseInfo);
        if (!rayDenoisePipeline_) fail("gpu::CreateGraphicsPipeline (ray denoise)");
        // The light volumes with traced shadows (rtvolume): the eight samplers, the slots / ray instances / frame data, the scene, the
        // texture table.
        gpu::ShaderCreateInfo v = {};
        v.code = rayLightVolumeFragmentSpirv;
        v.code_size = sizeof rayLightVolumeFragmentSpirv;
        v.format = gpu::SHADERFORMAT_SPIRV;
        v.entrypoint = "psVolume";
        v.stage = gpu::SHADERSTAGE_FRAGMENT;
        v.num_samplers = 8;
        v.num_storage_buffers = 3;
        v.num_uniform_buffers = 1;
        v.num_acceleration_structures = 1;
        v.num_texture_table = kRayTextureTable;
        rayLightVolumeFragment_ = gpu::CreateShader(device_, &v);
        if (!rayLightVolumeFragment_) fail("gpu::CreateShader (ray light volumes)");
        createLightVolumePipelines(rayLightVolumeFragment_, rayLightVolumePipeline_, rayLightVolumeFullPipeline_);
        // Reflections' G-buffer: scene.hlsl's psGBuffer without the environment cube (its weight in the glow target's alpha).
        rayGBufferFragment_ = createShader(rayGBufferFragmentSpirv, sizeof rayGBufferFragmentSpirv, rayGBufferFragmentSpirv,
                                           sizeof rayGBufferFragmentSpirv, "psGBuffer", gpu::SHADERSTAGE_FRAGMENT, 7);
        rayGBufferTrianglePipeline_ = createPipeline(sceneVertex_, rayGBufferFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, false, false, true, true);
        rayGBufferCulledTrianglePipeline_ = createPipeline(sceneVertex_, rayGBufferFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, true, false, true, true);
        rayGBufferLinePipeline_ = createPipeline(sceneVertex_, rayGBufferFragment_, gpu::PRIMITIVETYPE_LINELIST, 0, false, false, true, true);
        {
            gpu::ShaderCreateInfo w = {};
            w.code = rayWaterFragmentSpirv;
            w.code_size = sizeof rayWaterFragmentSpirv;
            w.format = gpu::SHADERFORMAT_SPIRV;
            w.entrypoint = "psWater";
            w.stage = gpu::SHADERSTAGE_FRAGMENT;
            w.num_samplers = 14;
            w.num_storage_buffers = 3;
            w.num_uniform_buffers = 1;
            w.num_acceleration_structures = 1;
            w.num_texture_table = kRayTextureTable;
            rayWaterFragment_ = gpu::CreateShader(device_, &w);
            if (!rayWaterFragment_) fail("gpu::CreateShader (ray water)");   // its pipeline is made with the other water pipelines
            w.code = rayForwardFragmentSpirv;
            w.code_size = sizeof rayForwardFragmentSpirv;
            w.entrypoint = "psMain";
            w.num_samplers = 16;
            rayForwardFragment_ = gpu::CreateShader(device_, &w);
            if (!rayForwardFragment_) fail("gpu::CreateShader (ray forward)");
            rayTranslucentPipeline_ = createPipeline(sceneVertex_, rayForwardFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 1);
            rayCulledTranslucentPipeline_ = createPipeline(sceneVertex_, rayForwardFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 1, true);
            if (!rayTranslucentPipeline_ || !rayCulledTranslucentPipeline_) fail("gpu::CreateGraphicsPipeline (ray translucent)");
        }
        gpu::BufferCreateInfo frameInfo = {};
        frameInfo.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        frameInfo.size = kRayFrameEntries * sizeof(Vec4f);
        rayFrameBuffer_ = gpu::CreateBuffer(device_, &frameInfo);
        gpu::TransferBufferCreateInfo frameTransfer = {};
        frameTransfer.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        frameTransfer.size = kRayFrameEntries * sizeof(Vec4f);
        rayFrameTransfer_ = gpu::CreateTransferBuffer(device_, &frameTransfer);
        if (!rayGBufferTrianglePipeline_ || !rayGBufferCulledTrianglePipeline_ || !rayGBufferLinePipeline_ || !rayFrameBuffer_ || !rayFrameTransfer_)
            fail("ray reflection resources");
        gpu::ComputePipelineCreateInfo skin = {};
        skin.code = raySkinComputeSpirv;
        skin.code_size = sizeof raySkinComputeSpirv;
        skin.entrypoint = "csSkin";
        skin.format = gpu::SHADERFORMAT_SPIRV;
        skin.num_uniform_buffers = 1;
        skin.threadcount_x = 64;
        skin.threadcount_y = 1;
        skin.threadcount_z = 1;
        raySkinPipeline_ = gpu::CreateComputePipeline(device_, &skin);
        if (!raySkinPipeline_) fail("gpu::CreateComputePipeline (ray skinning)");
    }
    linearSampler_ = createSampler(device_, true, true);
    pointSampler_ = createSampler(device_, false, false);
    clampSampler_ = createSampler(device_, true, false);
    linearSamplers_[0] = linearSampler_;
    clampSamplers_[0] = clampSampler_;
    for (int i = 1; i < 5; ++i) {
        linearSamplers_[i] = createSampler(device_, true, true, float(1 << i));
        clampSamplers_[i] = createSampler(device_, true, false, float(1 << i));
    }
    {
        gpu::SamplerCreateInfo s = {};
        s.min_filter = gpu::FILTER_LINEAR;
        s.mag_filter = gpu::FILTER_LINEAR;
        s.mipmap_mode = gpu::SAMPLERMIPMAPMODE_NEAREST;
        s.address_mode_u = s.address_mode_v = s.address_mode_w = gpu::SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        s.enable_compare = true;
        s.compare_op = gpu::COMPAREOP_LESS_OR_EQUAL;
        shadowSampler_ = gpu::CreateSampler(device_, &s);
        if (!shadowSampler_) fail("gpu::CreateSampler (shadow)");
        gpu::TextureCreateInfo t = {};
        t.type = gpu::TEXTURETYPE_2D;
        t.width = t.height = shadowSize;
        t.layer_count_or_depth = 1;
        t.num_levels = 1;
        t.sample_count = gpu::SAMPLECOUNT_1;
        t.format = depthFormat_;
        t.usage = gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
        shadowMap_ = gpu::CreateTexture(device_, &t);
        if (!shadowMap_) fail("gpu::CreateTexture (shadow map)");
        // Depth only, no colour target; alpha-tested foliage casts dappled shadows; slope-scaled bias against acne.
        gpu::VertexBufferDescription buffer = {};
        buffer.slot = 0;
        buffer.pitch = sizeof(MeshVertex);
        buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
        gpu::VertexAttribute attributes[8] = {};
        const uint32_t offsets[8] = {uint32_t(offsetof(MeshVertex, positionX)), uint32_t(offsetof(MeshVertex, normalX)), uint32_t(offsetof(MeshVertex, colour)),
                                     uint32_t(offsetof(MeshVertex, texU)), uint32_t(offsetof(MeshVertex, texU1)), uint32_t(offsetof(MeshVertex, tangentX)),
                                     uint32_t(offsetof(MeshVertex, binormalX)), uint32_t(offsetof(MeshVertex, texU2))};
        const gpu::VertexElementFormat formats[8] = {gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM,
                                                       gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT3,
                                                       gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT2};
        for (uint32_t k = 0; k < 8; ++k) {
            attributes[k].location = k;
            attributes[k].format = formats[k];
            attributes[k].offset = offsets[k];
        }
        gpu::GraphicsPipelineCreateInfo info = {};
        info.vertex_shader = sceneVertex_;
        info.fragment_shader = shadowFragment_;
        info.vertex_input_state.vertex_buffer_descriptions = &buffer;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attributes;
        info.vertex_input_state.num_vertex_attributes = 8;
        info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
        info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
        info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
        info.rasterizer_state.enable_depth_bias = true;
        info.rasterizer_state.depth_bias_constant_factor = 2.0f;
        info.rasterizer_state.depth_bias_slope_factor = 2.0f;
        info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
        info.depth_stencil_state.compare_op = gpu::COMPAREOP_LESS_OR_EQUAL;
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write = true;
        info.target_info.num_color_targets = 0;
        info.target_info.depth_stencil_format = depthFormat_;
        info.target_info.has_depth_stencil_target = true;
        shadowPipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!shadowPipeline_) fail("gpu::CreateGraphicsPipeline (shadow)");
        // Placed-light shadow maps: the same layout without the depth bias (the game's TRSpotLight shadow test biases in the shader),
        // and with depth CLIPPING as Direct3D 9 always does - SDL GPU's default (enable_depth_clip false) clamps instead, which put
        // geometry behind a light's near plane at depth 0: Bootcamp's Light_29 (orthographic) was shadowed wholesale by the glowstick
        // pole 0.4 m behind it.
        info.rasterizer_state.enable_depth_bias = false;
        info.rasterizer_state.depth_bias_constant_factor = 0.0f;
        info.rasterizer_state.depth_bias_slope_factor = 0.0f;
        info.rasterizer_state.enable_depth_clip = true;
        localShadowTwoSidedPipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!localShadowTwoSidedPipeline_) fail("gpu::CreateGraphicsPipeline (local shadow)");
        info.rasterizer_state.cull_mode = gpu::CULLMODE_BACK;
        localShadowPipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!localShadowPipeline_) fail("gpu::CreateGraphicsPipeline (local shadow, culled)");
        // Clearing one view's square before it is redrawn (the atlas is kept between frames): a quad at depth 1, always written.
        info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
        info.rasterizer_state.enable_depth_clip = false;
        info.depth_stencil_state.compare_op = gpu::COMPAREOP_ALWAYS;
        localShadowClearPipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!localShadowClearPipeline_) fail("gpu::CreateGraphicsPipeline (local shadow clear)");
        t.width = t.height = shadowAtlasSize;
        shadowAtlas_ = gpu::CreateTexture(device_, &t);
        if (!shadowAtlas_) fail("gpu::CreateTexture (shadow atlas)");
        setCookieMaps({}, 4);
    }
    {
        // Water (shaders/water.hlsl): its own vertex shader with UV set 3; opaque, no culling (TRWaterReflectRefract sets
        // CULLMODE NONE), no depth target - the fragment shader tests against the sampled scene depth.
        waterVertex_ = createShader(waterVertexDxil, sizeof waterVertexDxil, waterVertexSpirv, sizeof waterVertexSpirv, "vsWater",
                                    gpu::SHADERSTAGE_VERTEX, 0);
        waterFragment_ = createShader(waterFragmentDxil, sizeof waterFragmentDxil, waterFragmentSpirv, sizeof waterFragmentSpirv, "psWater",
                                      gpu::SHADERSTAGE_FRAGMENT, 7);
        waterPipeline_ = createWaterPipeline();
        if (!waterPipeline_) fail("gpu::CreateGraphicsPipeline (water)");
        if (rayWaterFragment_) {
            rayWaterPipeline_ = createWaterPipeline(rayWaterFragment_);
            if (!rayWaterPipeline_) fail("gpu::CreateGraphicsPipeline (ray water)");
        }
        waterReflectFragment_ = createShader(waterReflectFragmentDxil, sizeof waterReflectFragmentDxil, waterReflectFragmentSpirv,
                                             sizeof waterReflectFragmentSpirv, "psWater", gpu::SHADERSTAGE_FRAGMENT, 8);
        waterReflectPipeline_ = createWaterPipeline(waterReflectFragment_);
        waterClipPipeline_ = createWaterPipeline(waterReflectFragment_, true);
        if (!waterReflectPipeline_ || !waterClipPipeline_) fail("gpu::CreateGraphicsPipeline (water reflection)");
        gpu::SamplerCreateInfo s = {};
        s.min_filter = s.mag_filter = gpu::FILTER_LINEAR;
        s.mipmap_mode = gpu::SAMPLERMIPMAPMODE_LINEAR;
        s.address_mode_u = s.address_mode_v = gpu::SAMPLERADDRESSMODE_REPEAT;
        s.address_mode_w = gpu::SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        s.max_lod = 1000.0f;
        volumeSampler_ = gpu::CreateSampler(device_, &s);
        if (!volumeSampler_) fail("gpu::CreateSampler (volume)");
    }
    setGlobeMaps({}, 4);
    const uint32_t white = 0xFFFFFFFF;
    white_ = uploadRgbaTexture(device_, &white, 1, 1);
    const uint32_t black = 0xFF000000;
    black_ = uploadRgbaTexture(device_, &black, 1, 1);
    const uint32_t grey = 0xFF808080;
    grey_ = uploadRgbaTexture(device_, &grey, 1, 1);
    const uint32_t clear = 0x00000000;
    clear_ = uploadRgbaTexture(device_, &clear, 1, 1);
    {
        gpu::TextureCreateInfo t = {};
        t.type = gpu::TEXTURETYPE_3D;
        t.format = gpu::TEXTUREFORMAT_R8G8B8A8_UNORM;
        t.usage = gpu::TEXTUREUSAGE_SAMPLER;
        t.width = t.height = 1;
        t.layer_count_or_depth = 1;
        t.num_levels = 1;
        whiteVolume_ = gpu::CreateTexture(device_, &t);
        if (!whiteVolume_) fail("gpu::CreateTexture (white volume)");
        gpu::TransferBufferCreateInfo ti = {};
        ti.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        ti.size = 4;
        gpu::TransferBuffer* transfer = gpu::CreateTransferBuffer(device_, &ti);
        void* mapped = gpu::MapTransferBuffer(device_, transfer, false);
        std::memcpy(mapped, &white, 4);
        gpu::UnmapTransferBuffer(device_, transfer);
        gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TextureTransferInfo source = {};
        source.transfer_buffer = transfer;
        gpu::TextureRegion destination = {};
        destination.texture = whiteVolume_;
        destination.w = destination.h = destination.d = 1;
        gpu::UploadToTexture(copy, &source, &destination, false);
        gpu::EndCopyPass(copy);
        gpu::SubmitCommandBuffer(commands);
        gpu::ReleaseTransferBuffer(device_, transfer);
    }
    blackCube_ = uploadRgbaCube(device_, std::vector<std::vector<tr::Rgba8>>(6, std::vector<tr::Rgba8>(1, tr::Rgba8{0, 0, 0, 255})), 1);
    viewProjection_ = identityMatrix();
}

VulkanRenderer::~VulkanRenderer() {
    if (worker_) {
        {
            std::lock_guard<std::mutex> lock(workerMutex_);
            workerStop_ = true;
            workerWake_.notify_one();
        }
        worker_->join();   // a record in flight finishes first (the loop checks stop only while idle)
    }
    for (gpu::TimestampQueries*& q : gpuTimes_) {
        gpu::ReleaseTimestampQueries(device_, q);
        q = nullptr;
    }
    for (auto& m : rayMeshes_) gpu::ReleaseAccelerationStructure(device_, m.second.bottom);
    rayMeshes_.clear();
    for (gpu::AccelerationStructure* b : rayParticleBottoms_) gpu::ReleaseAccelerationStructure(device_, b);
    if (rayParticleIndices_) gpu::ReleaseBuffer(device_, rayParticleIndices_);
    if (rayTop_) gpu::ReleaseAccelerationStructure(device_, rayTop_);
    if (rayViewPipeline_) gpu::ReleaseGraphicsPipeline(device_, rayViewPipeline_);
    if (rayViewFragment_) gpu::ReleaseShader(device_, rayViewFragment_);
    if (rayCompositePipeline_) gpu::ReleaseGraphicsPipeline(device_, rayCompositePipeline_);
    if (lightVolumePipeline_) gpu::ReleaseGraphicsPipeline(device_, lightVolumePipeline_);
    if (lightVolumeFullPipeline_) gpu::ReleaseGraphicsPipeline(device_, lightVolumeFullPipeline_);
    if (rayLightVolumePipeline_) gpu::ReleaseGraphicsPipeline(device_, rayLightVolumePipeline_);
    if (rayLightVolumeFullPipeline_) gpu::ReleaseGraphicsPipeline(device_, rayLightVolumeFullPipeline_);
    if (rayLightVolumeFragment_) gpu::ReleaseShader(device_, rayLightVolumeFragment_);
    if (lightVolumeVertex_) gpu::ReleaseShader(device_, lightVolumeVertex_);
    if (lightVolumeFragment_) gpu::ReleaseShader(device_, lightVolumeFragment_);
    if (lightVolumeMesh_) gpu::ReleaseBuffer(device_, lightVolumeMesh_);
    if (rayAccumPipeline_) gpu::ReleaseGraphicsPipeline(device_, rayAccumPipeline_);
    if (rayAccumFragment_) gpu::ReleaseShader(device_, rayAccumFragment_);
    if (rayDenoisePipeline_) gpu::ReleaseGraphicsPipeline(device_, rayDenoisePipeline_);
    if (rayDenoiseFragment_) gpu::ReleaseShader(device_, rayDenoiseFragment_);
    for (gpu::Texture* t : rayAccum_)
        if (t) gpu::ReleaseTexture(device_, t);
    for (gpu::Texture* t : rayBounceTarget_)
        if (t) gpu::ReleaseTexture(device_, t);
    for (gpu::Texture** set : {rayReservoirA_, rayReservoirB_, rayGlowTarget_, rayDenoise_})
        for (int k = 0; k < 2; ++k)
            if (set[k]) gpu::ReleaseTexture(device_, set[k]);
    releaseRayHalfTargets();
    if (rayEmitterBuffer_) gpu::ReleaseBuffer(device_, rayEmitterBuffer_);
    if (rayEmitterTransfer_) gpu::ReleaseTransferBuffer(device_, rayEmitterTransfer_);
    for (RaySkinSlot& slot : raySkins_) dropRaySkinSlot(slot);
    if (raySkinPipeline_) gpu::ReleaseComputePipeline(device_, raySkinPipeline_);
    for (gpu::GraphicsPipeline* p : {rayGBufferTrianglePipeline_, rayGBufferCulledTrianglePipeline_, rayGBufferLinePipeline_})
        if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    if (rayGBufferFragment_) gpu::ReleaseShader(device_, rayGBufferFragment_);
    if (rayWaterPipeline_) gpu::ReleaseGraphicsPipeline(device_, rayWaterPipeline_);
    if (rayWaterFragment_) gpu::ReleaseShader(device_, rayWaterFragment_);
    if (rayTranslucentPipeline_) gpu::ReleaseGraphicsPipeline(device_, rayTranslucentPipeline_);
    if (rayCulledTranslucentPipeline_) gpu::ReleaseGraphicsPipeline(device_, rayCulledTranslucentPipeline_);
    if (rayForwardFragment_) gpu::ReleaseShader(device_, rayForwardFragment_);
    if (rayFrameBuffer_) gpu::ReleaseBuffer(device_, rayFrameBuffer_);
    if (rayFrameTransfer_) gpu::ReleaseTransferBuffer(device_, rayFrameTransfer_);
    if (rayCompositeFragment_) gpu::ReleaseShader(device_, rayCompositeFragment_);
    if (rayInfoBuffer_) gpu::ReleaseBuffer(device_, rayInfoBuffer_);
    if (rayInfoTransfer_) gpu::ReleaseTransferBuffer(device_, rayInfoTransfer_);
    if (colour_) gpu::ReleaseTexture(device_, colour_);
    if (depth_) gpu::ReleaseTexture(device_, depth_);
    if (msColour_) gpu::ReleaseTexture(device_, msColour_);
    if (msDepth_) gpu::ReleaseTexture(device_, msDepth_);
    for (gpu::GraphicsPipeline* p : msPipelines_)
        if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    if (depthPrepassPipeline_) gpu::ReleaseGraphicsPipeline(device_, depthPrepassPipeline_);
    if (depthPrepassTwoSidedPipeline_) gpu::ReleaseGraphicsPipeline(device_, depthPrepassTwoSidedPipeline_);
    if (white_) gpu::ReleaseTexture(device_, white_);
    if (black_) gpu::ReleaseTexture(device_, black_);
    if (grey_) gpu::ReleaseTexture(device_, grey_);
    if (clear_) gpu::ReleaseTexture(device_, clear_);
    if (blackCube_) gpu::ReleaseTexture(device_, blackCube_);
    if (whiteVolume_) gpu::ReleaseTexture(device_, whiteVolume_);
    for (gpu::Sampler* sampler : linearSamplers_)
        if (sampler) gpu::ReleaseSampler(device_, sampler);
    for (gpu::Sampler* sampler : clampSamplers_)
        if (sampler) gpu::ReleaseSampler(device_, sampler);
    if (pointSampler_) gpu::ReleaseSampler(device_, pointSampler_);
    if (shadowSampler_) gpu::ReleaseSampler(device_, shadowSampler_);
    if (volumeSampler_) gpu::ReleaseSampler(device_, volumeSampler_);
    if (waterPipeline_) gpu::ReleaseGraphicsPipeline(device_, waterPipeline_);
    if (waterReflectPipeline_) gpu::ReleaseGraphicsPipeline(device_, waterReflectPipeline_);
    if (waterClipPipeline_) gpu::ReleaseGraphicsPipeline(device_, waterClipPipeline_);
    if (waterReflectFragment_) gpu::ReleaseShader(device_, waterReflectFragment_);
    if (reflectColour_) gpu::ReleaseTexture(device_, reflectColour_);
    if (reflectDepth_) gpu::ReleaseTexture(device_, reflectDepth_);
    if (waterVertex_) gpu::ReleaseShader(device_, waterVertex_);
    if (waterFragment_) gpu::ReleaseShader(device_, waterFragment_);
    if (shadowMap_) gpu::ReleaseTexture(device_, shadowMap_);
    if (globes_) gpu::ReleaseTexture(device_, globes_);
    if (shadowPipeline_) gpu::ReleaseGraphicsPipeline(device_, shadowPipeline_);
    if (shadowFragment_) gpu::ReleaseShader(device_, shadowFragment_);
    if (localShadowBuffer_) gpu::ReleaseBuffer(device_, localShadowBuffer_);
    if (localShadowTransfer_) gpu::ReleaseTransferBuffer(device_, localShadowTransfer_);
    if (boneBuffer_) gpu::ReleaseBuffer(device_, boneBuffer_);
    if (boneTransfer_) gpu::ReleaseTransferBuffer(device_, boneTransfer_);
    if (skinDummy_) gpu::ReleaseBuffer(device_, skinDummy_);
    if (particleBuffer_) gpu::ReleaseBuffer(device_, particleBuffer_);
    if (particleTransfer_) gpu::ReleaseTransferBuffer(device_, particleTransfer_);
    for (gpu::GraphicsPipeline* p : {trianglePipeline_, culledTrianglePipeline_, linePipeline_, terrainPipeline_, culledTerrainPipeline_, translucentPipeline_, additivePipeline_, culledAdditivePipeline_, culledTranslucentPipeline_, subtractivePipeline_, multiplyPipeline_, ghostPipeline_, culledGhostPipeline_, refractPipeline_, transporterPipeline_, culledTransporterPipeline_,
                                       addedAlphaPipeline_, culledAddedAlphaPipeline_, depthTranslucentPipeline_, culledDepthTranslucentPipeline_,
                                       depthOnlyPipeline_, culledDepthOnlyPipeline_,
                                       gbufferTrianglePipeline_, gbufferCulledTrianglePipeline_, gbufferLinePipeline_, gbufferTerrainPipeline_, gbufferCulledTerrainPipeline_, compositePipeline_})
        if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    for (gpu::Texture* t : gbuffer_)
        if (t) gpu::ReleaseTexture(device_, t);
    if (frameCopy_) gpu::ReleaseTexture(device_, frameCopy_);
    for (auto& byKind : debugPipelines_)
        for (auto& byPass : byKind)
            for (gpu::GraphicsPipeline* p : byPass)
                if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    if (overdrawDisplayPipeline_) gpu::ReleaseGraphicsPipeline(device_, overdrawDisplayPipeline_);
    for (gpu::GraphicsPipeline* p : softPipelines_)
        if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    if (softParticleFragment_) gpu::ReleaseShader(device_, softParticleFragment_);
    for (gpu::GraphicsPipeline* p : {bloomExtractPipeline_, bloomDownPipeline_, bloomBlurPipeline_, bloomAddPipeline_})
        if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    for (gpu::Shader* sh : {bloomExtractFragment_, bloomDownFragment_, bloomBlurFragment_, bloomAddFragment_})
        if (sh) gpu::ReleaseShader(device_, sh);
    releaseBloomTargets();
    if (debugDepth_) gpu::ReleaseTexture(device_, debugDepth_);
    for (gpu::Shader* s : {flatFragment_, overdrawDisplayFragment_})
        if (s) gpu::ReleaseShader(device_, s);
    for (gpu::Shader* s : {sceneVertex_, sceneFragment_, terrainVertex_, terrainFragment_, refractFragment_, transporterFragment_,
                             sceneGBufferFragment_, terrainGBufferFragment_, fullscreenVertex_, compositeFragment_})
        if (s) gpu::ReleaseShader(device_, s);
    if (shadowAtlas_) gpu::ReleaseTexture(device_, shadowAtlas_);
    if (cookies_) gpu::ReleaseTexture(device_, cookies_);
    if (localShadowPipeline_) gpu::ReleaseGraphicsPipeline(device_, localShadowPipeline_);
    if (localShadowTwoSidedPipeline_) gpu::ReleaseGraphicsPipeline(device_, localShadowTwoSidedPipeline_);
    if (localShadowClearPipeline_) gpu::ReleaseGraphicsPipeline(device_, localShadowClearPipeline_);
    destroyMesh(localShadowClearQuad_);
    for (gpu::GraphicsPipeline* p : {pvsDepthPipeline_, pvsDepthTwoSidedPipeline_})
        if (p) gpu::ReleaseGraphicsPipeline(device_, p);
    for (gpu::ComputePipeline* p : {pvsCountPipeline_, pvsMarkPipeline_})
        if (p) gpu::ReleaseComputePipeline(device_, p);
    for (gpu::Buffer* b : {pvsNodes_, pvsCounts_, pvsBits_})
        if (b) gpu::ReleaseBuffer(device_, b);
    if (pvsDownload_) gpu::ReleaseTransferBuffer(device_, pvsDownload_);
}

gpu::Shader* VulkanRenderer::createShader(const unsigned char* dxil, size_t dxilSize, const unsigned char* spirv, size_t spirvSize,
                                      const char* entryPoint, gpu::ShaderStage stage, uint32_t samplers, uint32_t storageBuffers) {
    const gpu::ShaderFormat formats = gpu::GetShaderFormats(device_);
    gpu::ShaderCreateInfo info = {};
    if (formats & gpu::SHADERFORMAT_DXIL) {
        info.code = dxil;
        info.code_size = dxilSize;
        info.format = gpu::SHADERFORMAT_DXIL;
    } else if (formats & gpu::SHADERFORMAT_SPIRV) {
        info.code = spirv;
        info.code_size = spirvSize;
        info.format = gpu::SHADERFORMAT_SPIRV;
    } else {
        throw std::runtime_error("the GPU device accepts neither DXIL nor SPIR-V shaders");
    }
    info.entrypoint = entryPoint;
    info.stage = stage;
    info.num_samplers = samplers;
    info.num_storage_buffers = storageBuffers;
    info.num_uniform_buffers = 1;
    gpu::Shader* shader = gpu::CreateShader(device_, &info);
    if (!shader) fail("gpu::CreateShader");
    return shader;
}

gpu::GraphicsPipeline* VulkanRenderer::createPipeline(gpu::Shader* vertexShader, gpu::Shader* fragmentShader, gpu::PrimitiveType primitive,
                                                  int blend, bool cullBack, bool cullFront, bool depthTarget, bool gbuffer) {
    gpu::VertexBufferDescription buffer = {};
    buffer.slot = 0;
    buffer.pitch = sizeof(MeshVertex);
    buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
    gpu::VertexAttribute attributes[8] = {};
    attributes[0].location = 0;
    attributes[0].format = gpu::VERTEXELEMENTFORMAT_FLOAT3;
    attributes[0].offset = offsetof(MeshVertex, positionX);
    attributes[1].location = 1;
    attributes[1].format = gpu::VERTEXELEMENTFORMAT_FLOAT3;
    attributes[1].offset = offsetof(MeshVertex, normalX);
    attributes[2].location = 2;
    attributes[2].format = gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attributes[2].offset = offsetof(MeshVertex, colour);
    attributes[3].location = 3;
    attributes[3].format = gpu::VERTEXELEMENTFORMAT_FLOAT2;
    attributes[3].offset = offsetof(MeshVertex, texU);
    attributes[4].location = 4;
    attributes[4].format = gpu::VERTEXELEMENTFORMAT_FLOAT2;
    attributes[4].offset = offsetof(MeshVertex, texU1);
    attributes[5].location = 5;
    attributes[5].format = gpu::VERTEXELEMENTFORMAT_FLOAT3;
    attributes[5].offset = offsetof(MeshVertex, tangentX);
    attributes[6].location = 6;
    attributes[6].format = gpu::VERTEXELEMENTFORMAT_FLOAT3;
    attributes[6].offset = offsetof(MeshVertex, binormalX);

    gpu::ColorTargetDescription target = {};
    target.format = colourFormat_;
    if (blend == 8) {                                  // 8: depth only (the fade band's pre-pass): no colour written, depth written
        target.blend_state.enable_color_write_mask = true;
        target.blend_state.color_write_mask = 0;
    } else if (blend != 0) {                           // 1: alpha blend, 2: additive (one, one), 3: reverse subtract (one, one),
                                                       // 4: alpha blend with depth writes (refraction), 5: added (src alpha, one)
        target.blend_state.enable_blend = true;
        // 6: multiply (SrcBlend ZERO, DestBlend SRCCOLOR - one shipped particle group, vfx_env_arieki_lava_bubble_v01 "disease smoke").
        // 7: alpha blend where the surface is HIDDEN (depth GREATER, no depth write: PalToolMaterialNoMap's Ghost pass).
        const bool added = blend == 2 || blend == 3;
        target.blend_state.src_color_blendfactor = blend == 6 ? gpu::BLENDFACTOR_ZERO : added ? gpu::BLENDFACTOR_ONE : gpu::BLENDFACTOR_SRC_ALPHA;
        target.blend_state.dst_color_blendfactor = blend == 6 ? gpu::BLENDFACTOR_SRC_COLOR : added || blend == 5 ? gpu::BLENDFACTOR_ONE : gpu::BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        target.blend_state.color_blend_op = blend == 3 ? gpu::BLENDOP_REVERSE_SUBTRACT : gpu::BLENDOP_ADD;
        target.blend_state.src_alpha_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.dst_alpha_blendfactor = gpu::BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        target.blend_state.alpha_blend_op = gpu::BLENDOP_ADD;
    }

    gpu::GraphicsPipelineCreateInfo info = {};
    info.vertex_shader = vertexShader;
    info.fragment_shader = fragmentShader;
    info.vertex_input_state.vertex_buffer_descriptions = &buffer;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attributes;
    attributes[7].location = 7;
    attributes[7].format = gpu::VERTEXELEMENTFORMAT_FLOAT2;
    attributes[7].offset = offsetof(MeshVertex, texU2);
    info.vertex_input_state.num_vertex_attributes = 8;
    info.primitive_type = primitive;
    info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
    info.rasterizer_state.cull_mode = cullFront ? gpu::CULLMODE_FRONT : cullBack ? gpu::CULLMODE_BACK : gpu::CULLMODE_NONE;
    info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
    info.multisample_state.sample_count = gbuffer ? gpu::SAMPLECOUNT_1 : pipelineSamples_;
    info.depth_stencil_state.compare_op = blend == 7 ? gpu::COMPAREOP_GREATER : gpu::COMPAREOP_LESS_OR_EQUAL;
    info.depth_stencil_state.enable_depth_test = depthTarget;
    info.depth_stencil_state.enable_depth_write = depthTarget && (blend == 0 || blend == 4 || blend == 8);
    gpu::ColorTargetDescription gbufferTargets[3] = {};
    for (gpu::ColorTargetDescription& t : gbufferTargets) t.format = gbufferFormat_;
    info.target_info.color_target_descriptions = gbuffer ? gbufferTargets : &target;
    info.target_info.num_color_targets = gbuffer ? 3 : 1;
    info.target_info.depth_stencil_format = depthFormat_;
    info.target_info.has_depth_stencil_target = depthTarget;
    gpu::GraphicsPipeline* pipeline = gpu::CreateGraphicsPipeline(device_, &info);
    if (!pipeline) fail("gpu::CreateGraphicsPipeline");
    return pipeline;
}

// The colour pass's pipelines (the forward path and the forward phases after the deferred composite), made at pipelineSamples_.
void VulkanRenderer::createForwardPipelines() {
    trianglePipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST);
    culledTrianglePipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, true);
    linePipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_LINELIST);
    terrainPipeline_ = createPipeline(terrainVertex_, terrainFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST);
    culledTerrainPipeline_ = createPipeline(terrainVertex_, terrainFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 0, true);
    translucentPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 1);
    additivePipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 2);
    // Diagnostic: RASA_FLIPBLENDCULL=1 culls the other faces of blended pieces (winding checks against in-game shots).
    const char* flipBlend = devEnv("RASA_FLIPBLENDCULL");
    const bool flip = flipBlend && *flipBlend && *flipBlend != '0';
    culledAdditivePipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 2, true, flip);
    culledTranslucentPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 1, true, flip);
    depthTranslucentPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 4);
    culledDepthTranslucentPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 4, true, flip);
    depthOnlyPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 8);
    culledDepthOnlyPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 8, true, flip);
    // PhaseAdditive.fx (SRCALPHA / ONE): pieces moved to the Additive phase by GraphicsUtil::SetOpacity (motion blur ghosts).
    addedAlphaPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 5);
    culledAddedAlphaPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 5, true, flip);
    subtractivePipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 3);
    multiplyPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 6);
    ghostPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 7);
    culledGhostPipeline_ = createPipeline(sceneVertex_, sceneFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 7, true, flip);
    refractPipeline_ = createPipeline(sceneVertex_, refractFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 4, false, false, false);   // no depth target
    transporterPipeline_ = createPipeline(sceneVertex_, transporterFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 2);
    culledTransporterPipeline_ = createPipeline(sceneVertex_, transporterFragment_, gpu::PRIMITIVETYPE_TRIANGLELIST, 2, true, flip);
}

// Water (shaders/water.hlsl): its own vertex shader with UV set 3; opaque, no culling (TRWaterReflectRefract sets CULLMODE NONE), no
// depth target - the fragment shader tests against the sampled scene depth.
gpu::GraphicsPipeline* VulkanRenderer::createWaterPipeline(gpu::Shader* fragment, bool clip) {
    gpu::VertexBufferDescription buffer = {};
    buffer.slot = 0;
    buffer.pitch = sizeof(MeshVertex);
    buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
    gpu::VertexAttribute attributes[9] = {};
    const uint32_t offsets[9] = {uint32_t(offsetof(MeshVertex, positionX)), uint32_t(offsetof(MeshVertex, normalX)), uint32_t(offsetof(MeshVertex, colour)),
                                 uint32_t(offsetof(MeshVertex, texU)), uint32_t(offsetof(MeshVertex, texU1)), uint32_t(offsetof(MeshVertex, tangentX)),
                                 uint32_t(offsetof(MeshVertex, binormalX)), uint32_t(offsetof(MeshVertex, texU2)), uint32_t(offsetof(MeshVertex, texU3))};
    const gpu::VertexElementFormat formats[9] = {gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM,
                                                   gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT3,
                                                   gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT2};
    for (uint32_t k = 0; k < 9; ++k) {
        attributes[k].location = k;
        attributes[k].format = formats[k];
        attributes[k].offset = offsets[k];
    }
    gpu::ColorTargetDescription target = {};
    target.format = colourFormat_;
    gpu::GraphicsPipelineCreateInfo info = {};
    info.vertex_shader = waterVertex_;
    info.fragment_shader = fragment ? fragment : waterFragment_;
    info.vertex_input_state.vertex_buffer_descriptions = &buffer;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attributes;
    info.vertex_input_state.num_vertex_attributes = 9;
    info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
    info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
    info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
    info.multisample_state.sample_count = clip ? gpu::SAMPLECOUNT_1 : pipelineSamples_;
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = clip;
    if (clip) {   // TRWaterReflectClip: ZENABLE, ZFUNC GREATEREQUAL, no depth writes, no culling
        info.target_info.depth_stencil_format = depthFormat_;
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write = false;
        info.depth_stencil_state.compare_op = gpu::COMPAREOP_GREATER_OR_EQUAL;
    }
    return gpu::CreateGraphicsPipeline(device_, &info);
}

gpu::GraphicsPipeline** VulkanRenderer::forwardPipelineSlot(int i) {
    gpu::GraphicsPipeline** slots[forwardPipelineCount] = {&trianglePipeline_, &culledTrianglePipeline_, &linePipeline_, &terrainPipeline_,
                                                             &culledTerrainPipeline_, &translucentPipeline_, &additivePipeline_,
                                                             &culledAdditivePipeline_, &culledTranslucentPipeline_, &subtractivePipeline_,
                                                             &refractPipeline_, &transporterPipeline_, &culledTransporterPipeline_,
                                                             &waterPipeline_, &waterReflectPipeline_, &addedAlphaPipeline_, &culledAddedAlphaPipeline_,
                                                             &multiplyPipeline_, &ghostPipeline_, &culledGhostPipeline_,
                                                             &depthTranslucentPipeline_, &culledDepthTranslucentPipeline_,
                                                             &depthOnlyPipeline_, &culledDepthOnlyPipeline_};
    return slots[i];
}

void VulkanRenderer::swapRayGBufferPipelines() {
    std::swap(gbufferTrianglePipeline_, rayGBufferTrianglePipeline_);
    std::swap(gbufferCulledTrianglePipeline_, rayGBufferCulledTrianglePipeline_);
    std::swap(gbufferLinePipeline_, rayGBufferLinePipeline_);
}

void VulkanRenderer::swapForwardPipelines() {
    for (int i = 0; i < forwardPipelineCount; ++i) std::swap(*forwardPipelineSlot(i), msPipelines_[i]);
}

std::vector<uint32_t> VulkanRenderer::supportedSampleCounts(gpu::Device* device) {
    std::vector<uint32_t> out;
    if (!device) return out;
    const gpu::TextureFormat colour = gpu::TEXTUREFORMAT_R8G8B8A8_UNORM;
    gpu::TextureFormat depth = gpu::TEXTUREFORMAT_D32_FLOAT;   // as the constructor picks it
    if (!gpu::TextureSupportsFormat(device, depth, gpu::TEXTURETYPE_2D, gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        depth = gpu::TEXTUREFORMAT_D24_UNORM;
    for (gpu::SampleCount c : {gpu::SAMPLECOUNT_2, gpu::SAMPLECOUNT_4, gpu::SAMPLECOUNT_8})
        if (gpu::TextureSupportsSampleCount(device, colour, c) && gpu::TextureSupportsSampleCount(device, depth, c))
            out.push_back(c == gpu::SAMPLECOUNT_2 ? 2 : c == gpu::SAMPLECOUNT_4 ? 4 : 8);
    return out;
}

// The frame's multisampling: only on the forward path, at the highest count up to the request that the device supports for both
// target formats. The multisample pipelines are made once per count (createForwardPipelines into the members, then exchanged with
// the single-sample ones), the targets at the colour target's size.
void VulkanRenderer::updateMultisample() {
    multisampling_ = false;
    if (deferred_ || requestedSamples_ < 2) return;
    gpu::SampleCount samples = gpu::SAMPLECOUNT_1;
    for (gpu::SampleCount c : {gpu::SAMPLECOUNT_8, gpu::SAMPLECOUNT_4, gpu::SAMPLECOUNT_2}) {
        const uint32_t n = c == gpu::SAMPLECOUNT_8 ? 8 : c == gpu::SAMPLECOUNT_4 ? 4 : 2;
        if (n <= requestedSamples_ && gpu::TextureSupportsSampleCount(device_, colourFormat_, c) &&
            gpu::TextureSupportsSampleCount(device_, depthFormat_, c)) {
            samples = c;
            break;
        }
    }
    if (samples == gpu::SAMPLECOUNT_1) return;
    if (samples != msSamples_) {
        for (gpu::GraphicsPipeline*& p : msPipelines_) {
            if (p) gpu::ReleaseGraphicsPipeline(device_, p);
            p = nullptr;
        }
        gpu::GraphicsPipeline* single[forwardPipelineCount];
        for (int i = 0; i < forwardPipelineCount; ++i) single[i] = *forwardPipelineSlot(i);
        pipelineSamples_ = samples;
        createForwardPipelines();
        waterPipeline_ = createWaterPipeline();
        waterReflectPipeline_ = createWaterPipeline(waterReflectFragment_);
        pipelineSamples_ = gpu::SAMPLECOUNT_1;
        for (int i = 0; i < forwardPipelineCount; ++i) {
            msPipelines_[i] = *forwardPipelineSlot(i);
            *forwardPipelineSlot(i) = single[i];
        }
        for (gpu::GraphicsPipeline* p : msPipelines_)
            if (!p) fail("gpu::CreateGraphicsPipeline (multisample)");
        msSamples_ = samples;
        msWidth_ = msHeight_ = 0;
    }
    if (msWidth_ != width_ || msHeight_ != height_) {
        if (msColour_) gpu::ReleaseTexture(device_, msColour_);
        if (msDepth_) gpu::ReleaseTexture(device_, msDepth_);
        gpu::TextureCreateInfo info = {};
        info.type = gpu::TEXTURETYPE_2D;
        info.width = width_;
        info.height = height_;
        info.layer_count_or_depth = 1;
        info.num_levels = 1;
        info.sample_count = samples;
        info.format = colourFormat_;
        info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET;
        msColour_ = gpu::CreateTexture(device_, &info);
        info.format = depthFormat_;
        info.usage = gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        msDepth_ = gpu::CreateTexture(device_, &info);
        if (!msColour_ || !msDepth_) fail("gpu::CreateTexture (multisample targets)");
        msWidth_ = width_;
        msHeight_ = height_;
    }
    if (!depthPrepassPipeline_) {
        gpu::VertexBufferDescription buffer = {};
        buffer.slot = 0;
        buffer.pitch = sizeof(MeshVertex);
        buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
        gpu::VertexAttribute attributes[8] = {};
        const uint32_t offsets[8] = {uint32_t(offsetof(MeshVertex, positionX)), uint32_t(offsetof(MeshVertex, normalX)), uint32_t(offsetof(MeshVertex, colour)),
                                     uint32_t(offsetof(MeshVertex, texU)), uint32_t(offsetof(MeshVertex, texU1)), uint32_t(offsetof(MeshVertex, tangentX)),
                                     uint32_t(offsetof(MeshVertex, binormalX)), uint32_t(offsetof(MeshVertex, texU2))};
        const gpu::VertexElementFormat formats[8] = {gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM,
                                                       gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT3,
                                                       gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT2};
        for (uint32_t k = 0; k < 8; ++k) {
            attributes[k].location = k;
            attributes[k].format = formats[k];
            attributes[k].offset = offsets[k];
        }
        for (int culled = 0; culled < 2; ++culled) {
            gpu::GraphicsPipelineCreateInfo info = {};
            info.vertex_shader = sceneVertex_;
            info.fragment_shader = shadowFragment_;
            info.vertex_input_state.vertex_buffer_descriptions = &buffer;
            info.vertex_input_state.num_vertex_buffers = 1;
            info.vertex_input_state.vertex_attributes = attributes;
            info.vertex_input_state.num_vertex_attributes = 8;
            info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
            info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
            info.rasterizer_state.cull_mode = culled ? gpu::CULLMODE_BACK : gpu::CULLMODE_NONE;
            info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
            info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
            info.depth_stencil_state.compare_op = gpu::COMPAREOP_LESS_OR_EQUAL;
            info.depth_stencil_state.enable_depth_test = true;
            info.depth_stencil_state.enable_depth_write = true;
            info.target_info.num_color_targets = 0;
            info.target_info.depth_stencil_format = depthFormat_;
            info.target_info.has_depth_stencil_target = true;
            gpu::GraphicsPipeline* pipeline = gpu::CreateGraphicsPipeline(device_, &info);
            if (!pipeline) fail("gpu::CreateGraphicsPipeline (depth prepass)");
            (culled ? depthPrepassPipeline_ : depthPrepassTwoSidedPipeline_) = pipeline;
        }
    }
    multisampling_ = true;
}

// With multisampling, water and refraction still sample a single-sample depth_ (a multisample texture cannot be sampled): the opaque
// draws' depth as the colour pass writes it (same vertex shader and culling; psShadow discards cut-out texels and terrain holes).
void VulkanRenderer::recordDepthPrepass(gpu::CommandBuffer*& commands) {
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = depth_;
    depth.clear_depth = 1.0f;
    depth.load_op = gpu::LOADOP_CLEAR;
    depth.store_op = gpu::STOREOP_STORE;
    depth.stencil_load_op = gpu::LOADOP_DONT_CARE;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    depth.cycle = true;
    gpu::RenderPass* pass = beginPass(commands, nullptr, &depth);
    gpu::GraphicsPipeline* bound = nullptr;
    for (const DrawItem& item : draws_) {
        if (item.mesh->lines) continue;
        const bool culled = item.terrain ? cullBackFaces : cullBackFaces && (item.lit || item.sky) && !item.twoSided;
        gpu::GraphicsPipeline* pipeline = culled ? depthPrepassPipeline_ : depthPrepassTwoSidedPipeline_;
        if (pipeline != bound) {
            gpu::BindGraphicsPipeline(pass, pipeline);
            bound = pipeline;
        }
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        VertexUniforms vertexUniforms{viewProjection_, item.model, item.skinVertices ? 1u : 0u, item.boneBase, item.skinNormals ? 1u : 0u, 0};
        vertexUniforms.sway = item.sway;
        gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
        bindSkin(pass, item.skinVertices);
        const bool alphaTest = !item.terrain && item.alphaTest;
        const gpu::TextureSamplerBinding sampler = {alphaTest && item.texture ? item.texture : white_, linearSampler_};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, &sampler, 1);
        const Vec4f options{alphaTest ? std::fabs(item.alphaReference) : 0.0f, item.terrain ? 1.0f : 0.0f, 0, 0};
        SceneFragmentUniforms u{Vec4f{1, 1, 1, 1}, towardsLight_, options, Vec4f{0, 0, 0, 0},
                                lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, false, float(shadowSize))};
        gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        countDraw(item.mesh->indexCount);
        gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
    }
    gpu::EndRenderPass(pass);
}

void VulkanRenderer::resize(uint32_t width, uint32_t height) {
    width = width < 1 ? 1 : width;
    height = height < 1 ? 1 : height;
    if (colour_ && width == width_ && height == height_) return;
    if (colour_) gpu::ReleaseTexture(device_, colour_);       // SDL defers destruction until the GPU is done with it
    if (depth_) gpu::ReleaseTexture(device_, depth_);
    if (frameCopy_) gpu::ReleaseTexture(device_, frameCopy_);
    for (gpu::Texture*& t : gbuffer_) {
        if (t) gpu::ReleaseTexture(device_, t);
        t = nullptr;
    }
    for (gpu::Texture*& t : rayAccum_) {
        if (t) gpu::ReleaseTexture(device_, t);
        t = nullptr;
    }
    for (gpu::Texture*& t : rayBounceTarget_) {
        if (t) gpu::ReleaseTexture(device_, t);
        t = nullptr;
    }
    for (gpu::Texture** set : {rayReservoirA_, rayReservoirB_, rayGlowTarget_, rayDenoise_})
        for (int k = 0; k < 2; ++k) {
            if (set[k]) gpu::ReleaseTexture(device_, set[k]);
            set[k] = nullptr;
        }
    releaseRayHalfTargets();
    releaseBloomTargets();
    rayAccumValid_ = false;
    gpu::TextureCreateInfo info = {};
    info.type = gpu::TEXTURETYPE_2D;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = gpu::SAMPLECOUNT_1;
    info.format = colourFormat_;
    info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
    colour_ = gpu::CreateTexture(device_, &info);
    if (!colour_) fail("gpu::CreateTexture (colour target)");
    info.usage = gpu::TEXTUREUSAGE_SAMPLER;
    frameCopy_ = gpu::CreateTexture(device_, &info);
    if (!frameCopy_) fail("gpu::CreateTexture (frame copy)");
    info.format = depthFormat_;
    info.usage = gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET | gpu::TEXTUREUSAGE_SAMPLER;     // sampled by the water pass
    depth_ = gpu::CreateTexture(device_, &info);
    if (!depth_) fail("gpu::CreateTexture (depth target)");
    width_ = width;
    height_ = height;
    if (deferred_) createDeferredTargets();
}

// The G-buffer and the ray-tracing accumulation targets: made only while the deferred path is on (a forward renderer - RasaEdit's
// viewport - never needs them), at the colour target's size; resize releases them.
void VulkanRenderer::createDeferredTargets() {
    if (gbuffer_[0] || !colour_) return;
    gpu::TextureCreateInfo info = {};
    info.type = gpu::TEXTURETYPE_2D;
    info.width = width_;
    info.height = height_;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = gpu::SAMPLECOUNT_1;
    info.format = gbufferFormat_;
    info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
    for (gpu::Texture*& t : gbuffer_) {
        t = gpu::CreateTexture(device_, &info);
        if (!t) fail("gpu::CreateTexture (G-buffer)");
    }
    if (rayQueries_)
        for (gpu::Texture** set : {rayAccum_, rayBounceTarget_, rayReservoirA_, rayReservoirB_, rayGlowTarget_, rayDenoise_})
            for (int k = 0; k < 2; ++k) {
                set[k] = gpu::CreateTexture(device_, &info);
                if (!set[k]) fail("gpu::CreateTexture (ray accumulation)");
            }
    rayAccumValid_ = false;
}

void VulkanRenderer::setDeferred(bool on) {
    deferred_ = on;
    requestedDeferred_ = on;
    if (deferred_) createDeferredTargets();
}

GpuMesh VulkanRenderer::createMesh(const std::vector<MeshVertex>& vertices, const std::vector<uint32_t>& indices, bool lines) {
    GpuMesh mesh;
    mesh.lines = lines;
    mesh.indexCount = uint32_t(indices.size());
    mesh.vertexCount = uint32_t(vertices.size());
    if (vertices.empty() || indices.empty()) return mesh;
    for (const MeshVertex& v : vertices)
        if ((v.colour >> 24) < 128u) {
            mesh.holes = true;
            break;
        }
    {
        float lo[3] = {vertices[0].positionX, vertices[0].positionY, vertices[0].positionZ}, hi[3] = {lo[0], lo[1], lo[2]};
        for (const MeshVertex& v : vertices) {
            const float p[3] = {v.positionX, v.positionY, v.positionZ};
            for (int k = 0; k < 3; ++k) {
                lo[k] = std::min(lo[k], p[k]);
                hi[k] = std::max(hi[k], p[k]);
            }
        }
        mesh.centreX = (lo[0] + hi[0]) * 0.5f;
        mesh.centreY = (lo[1] + hi[1]) * 0.5f;
        mesh.centreZ = (lo[2] + hi[2]) * 0.5f;
        float r2 = 0;
        for (const MeshVertex& v : vertices) {
            const float dx = v.positionX - mesh.centreX, dy = v.positionY - mesh.centreY, dz = v.positionZ - mesh.centreZ;
            r2 = std::max(r2, dx * dx + dy * dy + dz * dz);
        }
        mesh.radius = std::sqrt(r2);
        double sr = 0, sg = 0, sb = 0;
        for (const MeshVertex& v : vertices) {
            const double a = double(v.colour >> 24) / 255.0;
            const double r = 2.0 * double(v.colour & 0xFF) / 255.0, g = 2.0 * double((v.colour >> 8) & 0xFF) / 255.0,
                         b = 2.0 * double((v.colour >> 16) & 0xFF) / 255.0;
            sr += r * r * a;
            sg += g * g * a;
            sb += b * b * a;
        }
        mesh.additiveR = float(sr / double(vertices.size()));
        mesh.additiveG = float(sg / double(vertices.size()));
        mesh.additiveB = float(sb / double(vertices.size()));
        if (!lines) {
            double area = 0;
            for (size_t i = 0; i + 2 < indices.size(); i += 3) {
                if (indices[i] >= vertices.size() || indices[i + 1] >= vertices.size() || indices[i + 2] >= vertices.size()) continue;
                const MeshVertex& v0 = vertices[indices[i]];
                const MeshVertex& v1 = vertices[indices[i + 1]];
                const MeshVertex& v2 = vertices[indices[i + 2]];
                const double ax = v1.positionX - v0.positionX, ay = v1.positionY - v0.positionY, az = v1.positionZ - v0.positionZ;
                const double bx = v2.positionX - v0.positionX, by = v2.positionY - v0.positionY, bz = v2.positionZ - v0.positionZ;
                const double cx = ay * bz - az * by, cy = az * bx - ax * bz, cz = ax * by - ay * bx;
                area += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
            }
            mesh.surfaceArea = float(area);
        }
    }
    // A compact copy for the ray tracer's glow lights (glowShape), kept only where ray queries exist.
    std::shared_ptr<GlowMeshData> glowData;
    if (rayQueries_ && !lines) {
        auto data = std::make_shared<GlowMeshData>();
        data->vertices.reserve(vertices.size());
        for (const MeshVertex& v : vertices)
            data->vertices.push_back(GlowVertex{v.positionX, v.positionY, v.positionZ, v.texU, v.texV, v.texU1, v.texV1, v.texU2, v.texV2, v.colour});
        data->indices = indices;
        glowData = std::move(data);
    }
    const uint32_t vertexBytes = uint32_t(vertices.size() * sizeof(MeshVertex));
    const uint32_t indexBytes = uint32_t(indices.size() * sizeof(uint32_t));

    // Triangle meshes may become ray tracing geometry (their buffers are then build inputs).
    const gpu::BufferUsageFlags rayInput = rayQueries_ && !lines ? gpu::BUFFERUSAGE_ACCELERATION_INPUT : 0;
    gpu::BufferCreateInfo bufferInfo = {};
    bufferInfo.usage = gpu::BUFFERUSAGE_VERTEX | rayInput;
    bufferInfo.size = vertexBytes;
    mesh.vertices = gpu::CreateBuffer(device_, &bufferInfo);
    bufferInfo.usage = gpu::BUFFERUSAGE_INDEX | rayInput;
    bufferInfo.size = indexBytes;
    mesh.indices = gpu::CreateBuffer(device_, &bufferInfo);
    if (!mesh.vertices || !mesh.indices) {
        destroyMesh(mesh);
        fail("gpu::CreateBuffer");
    }

    gpu::TransferBufferCreateInfo transferInfo = {};
    transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = vertexBytes + indexBytes;
    gpu::TransferBuffer* transfer = gpu::CreateTransferBuffer(device_, &transferInfo);
    if (!transfer) {
        destroyMesh(mesh);
        fail("gpu::CreateTransferBuffer");
    }
    auto* mapped = static_cast<uint8_t*>(gpu::MapTransferBuffer(device_, transfer, false));
    std::memcpy(mapped, vertices.data(), vertexBytes);
    std::memcpy(mapped + vertexBytes, indices.data(), indexBytes);
    gpu::UnmapTransferBuffer(device_, transfer);

    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = transfer;
    gpu::BufferRegion destination = {};
    destination.buffer = mesh.vertices;
    destination.size = vertexBytes;
    gpu::UploadToBuffer(copy, &source, &destination, false);
    source.offset = vertexBytes;
    destination.buffer = mesh.indices;
    destination.size = indexBytes;
    gpu::UploadToBuffer(copy, &source, &destination, false);
    gpu::EndCopyPass(copy);
    gpu::SubmitCommandBuffer(commands);
    gpu::ReleaseTransferBuffer(device_, transfer);
    if (glowData) {
        std::lock_guard<std::mutex> lock(glowShapeMutex_);
        glowMeshes_[mesh.vertices] = std::move(glowData);
    }
    return mesh;
}

void VulkanRenderer::destroyMesh(GpuMesh& mesh) {
    if (mesh.vertices) {
        std::lock_guard<std::mutex> lock(glowShapeMutex_);
        if (glowMeshes_.erase(mesh.vertices) > 0)
            for (auto it = glowShapes_.begin(); it != glowShapes_.end();)
                it = it->first.buffer == mesh.vertices ? glowShapes_.erase(it) : std::next(it);
    }
    if (rayQueries_ && mesh.vertices) {
        std::lock_guard<std::mutex> lock(rayDeadMutex_);
        rayDead_.push_back(mesh.vertices);
    }
    if (mesh.vertices) gpu::ReleaseBuffer(device_, mesh.vertices);
    if (mesh.indices) gpu::ReleaseBuffer(device_, mesh.indices);
    mesh = GpuMesh();
}

bool VulkanRenderer::sunMapCovers(const tr::Vec3& centre, float radius) const {
    if ((rayShadows_ || rayReflections_ || raySky_ || rayGlow_ || rayBounce_) && deferred_) {
        // Ray tracing: casters out of view within 400 m join the scene (their shadows reach the view at a low sun; reflections show
        // them) - also where there is no sun map (indoors and caves: Purgas Station's catwalks shade the floor below through the sky,
        // glow and placed-light rays; out of view they dropped out and their shadows came and went with the camera's pitch).
        const float dx = centre.x - cameraPosition_.x, dy = centre.y - cameraPosition_.y, dz = centre.z - cameraPosition_.z;
        const float reach = 400.0f + radius;
        return dx * dx + dy * dy + dz * dz <= reach * reach;
    }
    if (!shadowsActive_) return false;
    const tr::Vec3 ndc = transformPoint(shadowMatrix_, centre);
    const float r = radius / shadowExtent;
    return !(ndc.x < -1.0f - r || ndc.x > 1.0f + r || ndc.y < -1.0f - r || ndc.y > 1.0f + r);
}

bool VulkanRenderer::rayKeepsBody(const tr::Vec3& centre, float radius) const {
    if (!(rayShadows_ || rayReflections_ || raySky_ || rayGlow_ || rayBounce_) || !deferred_) return false;
    const float dx = centre.x - cameraPosition_.x, dy = centre.y - cameraPosition_.y, dz = centre.z - cameraPosition_.z;
    const float reach = 400.0f + radius;
    return dx * dx + dy * dy + dz * dz <= reach * reach;
}

bool VulkanRenderer::wantsOffscreenGlow(const tr::Vec3& centre, float radius) const {
    // Ray-traced glow: emitters within 400 m out of view as well (gatherGlowEmitters keeps them by their reach). Dropped out of view,
    // the light under glowing caps beside or behind the camera came and went as the camera turned (user report, Torden Incline).
    if (!rayGlow_ || !deferred_) return false;
    const float dx = centre.x - cameraPosition_.x, dy = centre.y - cameraPosition_.y, dz = centre.z - cameraPosition_.z;
    const float reach = 400.0f + radius;
    return dx * dx + dy * dy + dz * dz <= reach * reach;
}

bool VulkanRenderer::sunShadowsBody(const tr::Vec3& centre, float radius) const {
    // Ray-traced sun shadows: every body within 400 m, while the sun shines (shadowsActive_). Other ray tracing (glow, sky, ...) does
    // not shadow it from the sun: with only /rt_glow on in a cave, the player lost its blob shadow and nothing shaded it (user report).
    if (rayShadows_ && deferred_) {
        if (!shadowsActive_) return false;
        const float dx = centre.x - cameraPosition_.x, dy = centre.y - cameraPosition_.y, dz = centre.z - cameraPosition_.z;
        const float reach = 400.0f + radius;
        return dx * dx + dy * dy + dz * dz <= reach * reach;
    }
    if (!shadowsActive_) return false;
    const tr::Vec3 ndc = transformPoint(shadowMatrix_, centre);
    const float r = radius / shadowExtent;
    return !(ndc.x < -1.0f - r || ndc.x > 1.0f + r || ndc.y < -1.0f - r || ndc.y > 1.0f + r);
}

void VulkanRenderer::beginFrame(const Mat4& viewProjection, const tr::Vec3& cameraPosition, const SceneLighting& lighting) {
    viewProjection_ = viewProjection;
    localCasters_.clear();
    towardsLight_ = Vec4f{lighting.towardsLight.x, lighting.towardsLight.y, lighting.towardsLight.z, 1.0f};
    clearColour_ = lighting.clearColour;
    pieceComplexity_ = 0.3f;
    pieceOverdraw_ = true;
    lighting_ = lighting;
    // Sun shadow map: orthographic from the sun, centred ahead of the camera as the game's (see shadowExtent).
    shadowsActive_ = lighting.sunShadows && lighting.towardsLight.y > 0.02f;
    {
        // The sun map's size from the shadow-distance limit (FUN_00808b70; _ftol truncates), recreated when it changes.
        int s = int(lighting.sunShadowLimit / 0.035f);
        s = (s + 64) >= 0 ? (s + 64) >> 7 : -((-(s + 64) + 127) >> 7);
        if (s == 0) s = 1;
        const uint32_t size = std::min(uint32_t(std::max(s, 1)) << 7, 2048u);
        if (size != shadowSize) {
            gpu::TextureCreateInfo t = {};
            t.type = gpu::TEXTURETYPE_2D;
            t.width = t.height = size;
            t.layer_count_or_depth = 1;
            t.num_levels = 1;
            t.sample_count = gpu::SAMPLECOUNT_1;
            t.format = depthFormat_;
            t.usage = gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
            if (gpu::Texture* map = gpu::CreateTexture(device_, &t)) {
                if (shadowMap_) gpu::ReleaseTexture(device_, shadowMap_);
                shadowMap_ = map;
                shadowSize = size;
            }
        }
        const float width = float(shadowSize) * 0.035f;
        shadowExtent = width * 0.5f;
        shadowAhead = 28.0f * std::clamp((width - 15.0f) / 58.0f, 0.0f, 1.0f);
    }
    if (shadowsActive_) {
        const tr::Vec3 toward = normalized(lighting.towardsLight);
        const tr::Vec3 forward = scaled(toward, -1.0f);
        const tr::Vec3 right = normalized(cross(std::fabs(forward.y) > 0.99f ? tr::Vec3{0, 0, 1} : tr::Vec3{0, 1, 0}, forward));
        const tr::Vec3 up = cross(forward, right);
        const tr::Vec3 level{lighting.cameraForward.x, 0, lighting.cameraForward.z};
        const float levelLength = std::sqrt(level.x * level.x + level.z * level.z);
        const tr::Vec3 ahead = levelLength > 1e-4f ? add(cameraPosition, scaled(level, shadowAhead / levelLength)) : cameraPosition;
        // The shadow camera stands 300 m toward the sun from the point ahead (ComputeGlobalShadowMapParams 0x00808d30: the position less
        // the light's direction x 300.0 - double 0x00c2bb60 -, depth 400 - float 0x00c2bb78): casters up to 300 m up-sun and 100 m beyond
        // the point. Centred on the camera (+-200 m) it clipped tall casters 200 - 300 m up-sun - the Twin Pillars outpost beacons
        // (arch_hum_outpost_beacon, 164 m bounding radius) lost their shadows, and the cut moved with the camera.
        const Mat4 view = viewLH(subtract(ahead, scaled(forward, shadowUpSun)), right, up, forward);
        Mat4 ortho = identityMatrix();
        ortho.row0 = {1.0f / shadowExtent, 0, 0, 0};
        ortho.row1 = {0, 1.0f / shadowExtent, 0, 0};
        ortho.row2 = {0, 0, 1.0f / shadowDepth, 0};
        shadowMatrix_ = multiply(ortho, view);
    } else {
        shadowMatrix_ = identityMatrix();
    }
    cameraPosition_ = Vec4f{cameraPosition.x, cameraPosition.y, cameraPosition.z, 1.0f};
    draws_.clear();
    shadowOnlyDraws_.clear();
    glowOnlyDraws_.clear();
    translucentDraws_.clear();
    additiveDraws_.clear();
    projectileGlows_.clear();
    glowGroupKeys_.clear();
    glowGroupsReflectOnly_.clear();
    glowGroup_ = 0;
    transporterDraws_.clear();
    skyDraws_.clear();
    hudDraws_.clear();
    hudOpen_ = false;
    refractDraws_.clear();
    waterDraws_.clear();
    bones_.clear();
    currentSkin_ = nullptr;
    particleVertices_.clear();
    particleBatches_.clear();
}

void VulkanRenderer::draw(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, bool lit, gpu::Texture* texture, bool alphaTest, const Vec4f& hue,
                    gpu::Texture* glow, bool twoSided, float alphaReference, gpu::Texture* normalMap, gpu::Texture* glossMap,
                    bool environment, const TrMaterial* trMaterial, bool hairCutout, gpu::Texture* palDecal) {
    const bool noShadow = nextNoShadow_;      // setNextCastsNoShadow: this draw only
    nextNoShadow_ = false;
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, lit, texture ? texture : white_, alphaTest, nullptr, false, hue, glow ? glow : black_};
    item.twoSided = twoSided;
    item.alphaReference = alphaReference;
    item.normalMap = normalMap;
    item.glossMap = glossMap;
    item.environment = environment;
    item.trHairCutout = hairCutout;
    item.shadowCut = hairCutout ? 0.8f : alphaTest ? (alphaReference > 0.0f && alphaReference < 0.3f ? alphaReference : 0.8f) : 0.0f;
    item.castsShadow = shadowCasting_ && !noShadow;
    item.glowLight = glowLights_;
    if (trMaterial && trMaterial->active) {
        item.tr = *trMaterial;
        item.detail = trMaterial->slot1;         // slot 1 / 2 maps use the detail (t2) and decal (t3) bindings
        item.decal = trMaterial->slot2;
    } else if (palDecal) {
        item.decal = palDecal;                   // Pal*Dec* decal map (t3, UV set 2): layers.w = 2
        item.layers.w = 2.0f;
    }
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.sway = currentSway_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    if (shadowOnly_) {
        if (nextFading_ == 0 && item.castsShadow && item.lit && !mesh.lines) shadowOnlyDraws_.push_back(item);
        else if (rayGlow_ && deferred_ && glowLights_ && nextFading_ == 0 && !mesh.lines && item.glow && item.glow != black_)
            glowOnlyDraws_.push_back(item);      // out of view, not casting: its glow map a light alone (wantsOffscreenGlow)
        nextFading_ = 0;
        nextFadingDepth_ = false;
        nextFadeBand_ = false;
        return;
    }
    if (nextFading_ != 0) {
        item.translucent = true;
        item.tr.flags.w = float(int(item.tr.flags.w) | 0x10 | ((nextFading_ & 0x7) << 6));
        item.castsShadow = false;
        item.cullBlended = !twoSided;
        item.depthWrite = nextFadingDepth_;
        item.fadeBand = nextFadeBand_;
        if (item.fadeBand) item.tr.flags.w = float(int(item.tr.flags.w) | 0x800);
        nextFading_ = 0;
        nextFadingDepth_ = false;
        nextFadeBand_ = false;
        if (gbufferView()) {
            nextSky_ = false;
            return;
        }
        if (nextSky_) {                          // a sky layer piece with its forward technique (setNextSky)
            nextSky_ = false;
            item.sky = item.skyForward = true;
            skyDraws_.push_back(item);
            return;
        }
        if (addedBlend_) {                       // the Additive phase (motion blur ghosts): after the translucent pieces, SRCALPHA / ONE
            item.addedAlpha = true;
            item.glowLight = glowLights_;
            additiveDraws_.push_back(item);
            return;
        }
        translucentDraws_.push_back(item);
        return;
    }
    draws_.push_back(item);
}

void VulkanRenderer::drawTransporter(const GpuMesh& mesh, const Mat4& model, const TransporterOverlay& overlay, bool cullBack) {
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    transporterDraws_.push_back(TransporterItem{&mesh, model, overlay, currentSkin_, currentBoneBase_, currentSkinNormals_, cullBack});
}

void VulkanRenderer::drawRefract(const GpuMesh& mesh, const Mat4& model, const RefractMaterial& material) {
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!refractions_) return;          // Refractions off (retail: RefractionPhase::AddPieceInstance, render settings bit 18)
    if (!mesh.vertices || mesh.indexCount == 0) return;
    refractDraws_.push_back(RefractItem{&mesh, model, material, currentSkin_, currentBoneBase_, currentSkinNormals_});
}

void VulkanRenderer::drawTranslucent(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, gpu::Texture* detail,
                               int detailSet, bool cullBack, const TrMaterial* uvTransforms) {
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, true, texture ? texture : white_, false, nullptr, true, Vec4f{0, 0, 0, 0}, black_};
    item.detail = detail;
    item.layers = Vec4f{float(detailSet), 0, detail ? 1.0f : 0.0f, 0};
    if (uvTransforms) {
        item.forwardUv = true;                   // tr.active stays false
        item.tr.transform0u = uvTransforms->transform0u; item.tr.transform0v = uvTransforms->transform0v;
        item.tr.transform1u = uvTransforms->transform1u; item.tr.transform1v = uvTransforms->transform1v;
        item.tr.transform2u = uvTransforms->transform2u; item.tr.transform2v = uvTransforms->transform2v;
        item.tr.emissive = uvTransforms->emissive;   // trBits 0x200 when non-zero: added by the forward shaders
    }
    item.cullBlended = cullBack;
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.sway = currentSway_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    if (addedBlend_) {
        item.addedAlpha = true;
        item.glowLight = glowLights_;
        additiveDraws_.push_back(item);
        return;
    }
    translucentDraws_.push_back(item);
}

void VulkanRenderer::drawFadingForward(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, const TrMaterial& material,
                                 bool cullBack, int alphaMode, float alphaReference, bool emissive, bool ghost, float depthBias) {
    const bool sky = nextSky_;
    nextSky_ = false;
    const bool fadeBand = nextFadeBand_;
    nextFadeBand_ = false;
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, true, texture ? texture : white_, alphaReference > 0.0f, nullptr, true, Vec4f{0, 0, 0, 0}, black_};
    item.alphaReference = alphaReference;
    item.tr = material;
    // trFlags.w: 0x10 fading forward; bits 0x1c0 = the alpha mode (SceneView ModelPiece::fadeAlphaMode) << 6.
    item.tr.flags.w = float(int(material.flags.w) | 0x10 | ((alphaMode & 0x7) << 6) | (emissive ? 0x200 : 0) | (fadeBand ? 0x800 : 0));
    item.fadeBand = fadeBand;
    item.detail = material.slot1;                // as draw(): slot 1 / 2 maps on the detail (t2) and decal (t3) bindings
    item.decal = material.slot2;
    item.cullBlended = cullBack;
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.sway = currentSway_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    item.castsShadow = false;
    item.ghost = ghost;
    item.depthBias = depthBias;
    if (sky) {
        item.sky = item.skyForward = true;
        skyDraws_.push_back(item);
        return;
    }
    if (addedBlend_) {
        item.addedAlpha = true;
        item.glowLight = glowLights_;
        additiveDraws_.push_back(item);
        return;
    }
    translucentDraws_.push_back(item);
}

void VulkanRenderer::drawAdditiveForward(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, const TrMaterial& material,
                                   bool cullBack, int alphaMode, bool emissive) {
    if (shadowOnly_ && !offscreenGlow()) return;   // out of view: a glow light alone (wantsOffscreenGlow)
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, false, texture ? texture : white_, false, nullptr, true, Vec4f{0, 0, 0, 0}, black_};
    item.additive = true;
    item.forwardLit = true;
    item.tr = material;
    item.tr.flags.w = float(int(material.flags.w) | 0x10 | ((alphaMode & 0x7) << 6) | (emissive ? 0x200 : 0));
    item.detail = material.slot1;
    item.decal = material.slot2;
    item.cullBlended = cullBack;
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.sway = currentSway_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    item.glowLight = glowLights_;
    (shadowOnly_ ? glowOnlyDraws_ : additiveDraws_).push_back(item);
}

void VulkanRenderer::drawAdditive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, bool lit, gpu::Texture* detail,
                            int detailSet, bool cullBack, const TrMaterial* uvTransforms) {
    if (shadowOnly_ && !offscreenGlow()) return;   // out of view: a glow light alone (wantsOffscreenGlow)
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, false, texture ? texture : white_, false, nullptr, true, Vec4f{0, 0, 0, 0}, black_};
    item.additive = true;
    item.forwardLit = lit;
    item.cullBlended = cullBack;
    item.detail = detail;
    item.layers = Vec4f{float(detailSet), 0, detail ? 1.0f : 0.0f, 0};
    if (uvTransforms) {
        item.forwardUv = true;                   // tr.active stays false
        item.tr.transform0u = uvTransforms->transform0u; item.tr.transform0v = uvTransforms->transform0v;
        item.tr.transform1u = uvTransforms->transform1u; item.tr.transform1v = uvTransforms->transform1v;
        item.tr.transform2u = uvTransforms->transform2u; item.tr.transform2v = uvTransforms->transform2v;
        item.tr.emissive = uvTransforms->emissive;   // trBits 0x200 when non-zero: added by the forward shaders
    }
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.sway = currentSway_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    item.glowLight = glowLights_;
    (shadowOnly_ ? glowOnlyDraws_ : additiveDraws_).push_back(item);
}

void VulkanRenderer::drawEmissive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, const Vec4f& offset, gpu::Texture* texture, bool cullBack,
                            gpu::Texture* detail, gpu::Texture* decal, uint32_t clampMask) {
    if (shadowOnly_ || gbufferView()) return;  // a forward phase: no shadow view, not in the G-buffer
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, false, texture ? texture : white_, false, nullptr, true, Vec4f{0, 0, 0, 0}, black_};
    item.emissivePiece = true;
    item.specular = offset;                      // scene.hlsl options.y 3 branch: + specular.rgb
    item.twoSided = !cullBack;
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    item.castsShadow = false;
    item.clampMask = clampMask;                  // the sampler AddressU / V the material sets (bit 0 diffuse, 1 detail, 2 decal)
    if (detail || decal) {
        item.detail = detail;
        item.decal = decal;
        item.layers = Vec4f{1, 0, detail ? 1.0f : 0.0f, decal ? 3.0f : 0.0f};
    }
    // Deferred frames: recorded with the forward draws after the composite (the Sky list, depth written at the piece's own depth).
    (deferred_ ? skyDraws_ : draws_).push_back(item);
}

void VulkanRenderer::drawSkyEmissive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, bool cullBack,
                               gpu::Texture* detail, gpu::Texture* decal, uint32_t clampMask) {
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, tint, false, texture ? texture : white_, false, nullptr, true, Vec4f{0, 0, 0, 0}, black_};
    item.sky = true;                             // blended SRCALPHA / INVSRCALPHA, no depth writes (the translucent pipelines)
    item.cullBlended = cullBack;
    item.skinVertices = currentSkin_;            // skinned layers (e.g. the Bane dropships, animated)
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    item.castsShadow = false;
    item.clampMask = clampMask;                  // the sampler AddressU / V the material sets (bit 0 diffuse, 1 detail, 2 decal)
    if (detail || decal) {                       // scene.hlsl sky branch: layers.z detail (UV set in texU1), layers.w 3 decal (texU2)
        item.detail = detail;
        item.decal = decal;
        item.layers = Vec4f{1, 0, detail ? 1.0f : 0.0f, decal ? 3.0f : 0.0f};
    }
    skyDraws_.push_back(item);
}

void VulkanRenderer::drawAnisoAdditive(const GpuMesh& mesh, const Mat4& model, const AnisoMaterial& material, bool cullBack, bool sky) {
    if (shadowOnly_ && (sky || !offscreenGlow())) return;   // out of view: a glow light alone (wantsOffscreenGlow)
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    DrawItem item{&mesh, model, material.diffuseAlpha, false, material.diffuse ? material.diffuse : white_, false, nullptr, true, Vec4f{0, 0, 0, 0},
                  black_};
    item.additive = true;
    item.detail = material.detail;
    item.decal = material.decal;
    item.light = material.light;
    item.specular = material.specular;
    item.aniso = true;
    item.anisoPlain = material.plain;
    item.clampMask = material.clampMask;
    item.hue = material.hue;
    item.cullBlended = cullBack;
    item.layers = Vec4f{0, 0, material.detail ? 1.0f : 0.0f, material.decal ? 1.0f : 0.0f};
    item.anisoNormal = material.normalMatrix;
    item.tr.transform0u = material.transform0u; item.tr.transform0v = material.transform0v;     // tr.active stays false
    item.tr.transform1u = material.transform1u; item.tr.transform1v = material.transform1v;
    item.tr.transform2u = material.transform2u; item.tr.transform2v = material.transform2v;
    item.skinVertices = currentSkin_;
    item.forwardLightMask = forwardLightMask_;
    item.complexity = pieceComplexity_;
    item.overdraw = pieceOverdraw_;
    item.sway = currentSway_;
    item.boneBase = currentBoneBase_;
    item.skinNormals = currentSkinNormals_;
    item.sky = sky;
    (sky ? skyDraws_ : shadowOnly_ ? glowOnlyDraws_ : additiveDraws_).push_back(item);
}

void VulkanRenderer::drawWater(const GpuMesh& mesh, const Mat4& model, const WaterMaterial& material) {
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (!mesh.vertices || mesh.indexCount == 0) return;
    waterDraws_.push_back(WaterItem{&mesh, model, material});
}

void VulkanRenderer::drawParticles(const std::vector<MeshVertex>& vertices, gpu::Texture* texture, uint32_t blendType, bool fog, bool sky) {
    if (shadowOnly_) return;
    if (gbufferView()) return;                 // a G-buffer view shows the G-buffer alone
    if (vertices.empty()) return;
    ParticleBatch batch;
    batch.first = uint32_t(particleVertices_.size());
    batch.count = uint32_t(vertices.size());
    batch.texture = texture ? texture : white_;
    batch.blendType = blendType;
    batch.fog = fog;
    batch.sky = sky;
    batch.skyIndex = sky ? skyDraws_.size() : 0;
    batch.glowGroup = sky ? 0 : glowGroup_;
    // Consecutive quads of the same texture, blend and fog share one draw.
    if (!particleBatches_.empty() && particleBatches_.back().texture == batch.texture && particleBatches_.back().blendType == blendType &&
        particleBatches_.back().fog == fog && particleBatches_.back().sky == sky &&
        particleBatches_.back().skyIndex == batch.skyIndex && particleBatches_.back().glowGroup == batch.glowGroup)
        particleBatches_.back().count += batch.count;
    else
        particleBatches_.push_back(batch);
    particleVertices_.insert(particleVertices_.end(), vertices.begin(), vertices.end());
}

gpu::Buffer* VulkanRenderer::createSkinBuffer(const std::vector<SkinVertex>& vertices) {
    if (vertices.empty()) return nullptr;
    const uint32_t bytes = uint32_t(vertices.size() * sizeof(SkinVertex));
    gpu::BufferCreateInfo info = {};
    // Ray tracing: the skinning pass for the ray scene reads it by its address (rtskin.hlsl).
    info.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ | (rayQueries_ ? gpu::BUFFERUSAGE_ACCELERATION_INPUT : 0);
    info.size = bytes;
    gpu::Buffer* buffer = gpu::CreateBuffer(device_, &info);
    if (!buffer) fail("gpu::CreateBuffer (skin)");
    gpu::TransferBufferCreateInfo transferInfo = {};
    transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = bytes;
    gpu::TransferBuffer* transfer = gpu::CreateTransferBuffer(device_, &transferInfo);
    if (!transfer) fail("gpu::CreateTransferBuffer (skin)");
    std::memcpy(gpu::MapTransferBuffer(device_, transfer, false), vertices.data(), bytes);
    gpu::UnmapTransferBuffer(device_, transfer);
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = transfer;
    gpu::BufferRegion destination = {};
    destination.buffer = buffer;
    destination.size = bytes;
    gpu::UploadToBuffer(copy, &source, &destination, false);
    gpu::EndCopyPass(copy);
    gpu::SubmitCommandBuffer(commands);
    gpu::ReleaseTransferBuffer(device_, transfer);
    return buffer;
}

void VulkanRenderer::destroyBuffer(gpu::Buffer*& buffer) {
    if (rayQueries_ && buffer) {
        std::lock_guard<std::mutex> lock(rayDeadMutex_);
        rayDead_.push_back(buffer);            // a skin buffer: skinned slots using it go (buildRayScene)
    }
    if (buffer) gpu::ReleaseBuffer(device_, buffer);
    buffer = nullptr;
}

uint32_t VulkanRenderer::addBones(const std::vector<Mat4>& skinMatrices) {
    const uint32_t base = uint32_t(bones_.size());
    for (const Mat4& m : skinMatrices) {
        bones_.push_back(m.row0);
        bones_.push_back(m.row1);
        bones_.push_back(m.row2);
    }
    return base;
}

void VulkanRenderer::setSkin(gpu::Buffer* skinVertices, uint32_t boneBase, bool skinNormals) {
    currentSkin_ = skinVertices;
    currentBoneBase_ = boneBase;
    currentSkinNormals_ = skinNormals;
}

// The frame's bone rows into boneBuffer_ (grown as needed; always at least one row so it can be bound).
void VulkanRenderer::uploadBones(gpu::CommandBuffer* commands) {
    const uint32_t rows = std::max<uint32_t>(uint32_t(bones_.size()), 1);
    if (rows > boneCapacity_ || !boneBuffer_) {
        if (boneBuffer_) gpu::ReleaseBuffer(device_, boneBuffer_);
        if (boneTransfer_) gpu::ReleaseTransferBuffer(device_, boneTransfer_);
        boneCapacity_ = std::max<uint32_t>(rows + rows / 2, 3 * 256);
        gpu::BufferCreateInfo info = {};
        info.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ | (rayQueries_ ? gpu::BUFFERUSAGE_ACCELERATION_INPUT : 0);   // rtskin.hlsl
        info.size = boneCapacity_ * uint32_t(sizeof(Vec4f));
        boneBuffer_ = gpu::CreateBuffer(device_, &info);
        gpu::TransferBufferCreateInfo transferInfo = {};
        transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = info.size;
        boneTransfer_ = gpu::CreateTransferBuffer(device_, &transferInfo);
        if (!boneBuffer_ || !boneTransfer_) fail("bone buffers");
    }
    if (!skinDummy_) {
        gpu::BufferCreateInfo info = {};
        info.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = uint32_t(sizeof(SkinVertex));
        skinDummy_ = gpu::CreateBuffer(device_, &info);
        if (!skinDummy_) fail("skin dummy buffer");
    }
    if (bones_.empty()) return;
    const uint32_t bytes = uint32_t(bones_.size() * sizeof(Vec4f));
    std::memcpy(gpu::MapTransferBuffer(device_, boneTransfer_, true), bones_.data(), bytes);
    gpu::UnmapTransferBuffer(device_, boneTransfer_);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = boneTransfer_;
    gpu::BufferRegion destination = {};
    destination.buffer = boneBuffer_;
    destination.size = bytes;
    gpu::UploadToBuffer(copy, &source, &destination, true);
    gpu::EndCopyPass(copy);
}

// The frame's placed-light shadow slots into localShadowBuffer_ (lighting.hlsli LocalShadowSlot), read by the scene and terrain
// fragment shaders.
void VulkanRenderer::uploadLocalShadows(gpu::CommandBuffer* commands) {
    // The shadow views, then one entry per array light (view = its back colour; lighting.hlsli MAX_LOCAL_SHADOWS), then the light list:
    // every placed light as one entry (lighting.hlsli LOCAL_LIGHT_LIST: matrix rows position / colour / spot / spotInner, view the back
    // colour, rect the rotation, params the shadow base). Only the used part is uploaded.
    constexpr int listStart = SceneLighting::maxLocalShadows + kShaderLocalLights;
    const int listCount = std::clamp(lighting_.localCount, 0, SceneLighting::maxLocalLights);
    const uint32_t bytes = uint32_t((listStart + SceneLighting::maxLocalLights) * sizeof(LocalShadowSlotGpu));
    const uint32_t usedBytes = uint32_t((listStart + std::max(listCount, 1)) * sizeof(LocalShadowSlotGpu));
    if (!localShadowBuffer_) {
        gpu::BufferCreateInfo info = {};
        info.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = bytes;
        localShadowBuffer_ = gpu::CreateBuffer(device_, &info);
        gpu::TransferBufferCreateInfo transferInfo = {};
        transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = bytes;
        localShadowTransfer_ = gpu::CreateTransferBuffer(device_, &transferInfo);
        if (!localShadowBuffer_ || !localShadowTransfer_) fail("local shadow buffers");
    }
    LocalShadowSlotGpu* slots = static_cast<LocalShadowSlotGpu*>(gpu::MapTransferBuffer(device_, localShadowTransfer_, true));
    for (int k = 0; k < SceneLighting::maxLocalShadows; ++k)
        slots[k] = LocalShadowSlotGpu{lighting_.localShadowMatrix[k], lighting_.localShadowView[k], lighting_.localShadowRect[k],
                                      lighting_.localShadowParams[k], lighting_.localShadowBias[k], lighting_.localShadowCamera[k]};
    for (int k = 0; k < kShaderLocalLights; ++k)
        slots[SceneLighting::maxLocalShadows + k] = LocalShadowSlotGpu{Mat4{}, lighting_.localBackColour[k], Vec4f{}, Vec4f{}, Vec4f{}, Vec4f{}};
    for (int k = 0; k < listCount; ++k)
        slots[listStart + k] = LocalShadowSlotGpu{Mat4{lighting_.localPosition[k], lighting_.localColour[k], lighting_.localSpot[k], lighting_.localSpotInner[k]},
                                                  lighting_.localBackColour[k], lighting_.localRotation[k], lighting_.localShadowBase[k], Vec4f{}, Vec4f{}};
    if (listCount == 0) slots[listStart] = LocalShadowSlotGpu{};
    gpu::UnmapTransferBuffer(device_, localShadowTransfer_);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = localShadowTransfer_;
    gpu::BufferRegion destination = {};
    destination.buffer = localShadowBuffer_;
    destination.size = usedBytes;
    gpu::UploadToBuffer(copy, &source, &destination, true);
    gpu::EndCopyPass(copy);
}

// Every draw through the scene vertex shader binds its two storage buffers (the dummy skin when not skinned).
void VulkanRenderer::bindSkin(gpu::RenderPass* pass, gpu::Buffer* skinVertices) {
    if (skinVertices == boundSkin_) return;
    boundSkin_ = skinVertices;
    gpu::Buffer* buffers[2] = {skinVertices ? skinVertices : skinDummy_, boneBuffer_};
    gpu::BindVertexStorageBuffers(pass, 0, buffers, 2);
}

void VulkanRenderer::resetBindCache() {
    boundMesh_ = nullptr;
    boundSamplerCount_ = 0;
    boundStorage_ = false;
    boundSkin_ = reinterpret_cast<gpu::Buffer*>(1);
    boundFragment_.clear();
}

// The fragment samplers and the placed-light shadow storage buffer, bound only when they differ from the pass's current ones.
void VulkanRenderer::bindSamplers(gpu::RenderPass* pass, const gpu::TextureSamplerBinding* samplers, uint32_t count, bool storage) {
    bool same = boundSamplerCount_ == count;
    for (uint32_t k = 0; same && k < count; ++k) same = boundSamplers_[k] == samplers[k].texture;
    if (!same) {
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, count);
        for (uint32_t k = 0; k < count; ++k) boundSamplers_[k] = samplers[k].texture;
        boundSamplerCount_ = count;
    }
    if (storage && !boundStorage_) {
        gpu::BindFragmentStorageBuffers(pass, 0, &localShadowBuffer_, 1);
        boundStorage_ = true;
    }
}

// Fragment uniforms persist for the following draws, so identical bytes are not pushed again.
void VulkanRenderer::pushFragment(gpu::CommandBuffer* commands, const void* data, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    if (boundFragment_.size() == size && std::memcmp(boundFragment_.data(), bytes, size) == 0) return;
    boundFragment_.assign(bytes, bytes + size);
    gpu::PushFragmentUniformData(commands, 0, data, uint32_t(size));
}

namespace {
// The lighting block of the scene / terrain fragment uniforms is the same for every draw of a frame: built once per record().
// Per thread: the world's renderer records on its own thread while the UI's scene views record on the main one.
struct LightingCache {
    uint64_t frame = ~0ull;
    LightingUniforms lit;
};
thread_local LightingCache lightingCache;
thread_local uint64_t lightingCacheFrame = 0;
}  // namespace

void VulkanRenderer::uploadParticles(gpu::CommandBuffer* commands) {
    if (particleVertices_.empty()) return;
    const uint32_t count = uint32_t(particleVertices_.size());
    if (count > particleCapacity_) {
        if (particleBuffer_) gpu::ReleaseBuffer(device_, particleBuffer_);
        if (particleTransfer_) gpu::ReleaseTransferBuffer(device_, particleTransfer_);
        particleCapacity_ = std::max<uint32_t>(count + count / 2, 6 * 4096);
        gpu::BufferCreateInfo bufferInfo = {};
        bufferInfo.usage = gpu::BUFFERUSAGE_VERTEX | (rayQueries_ ? gpu::BUFFERUSAGE_ACCELERATION_INPUT : 0);   // glow groups' ray geometry
        bufferInfo.size = particleCapacity_ * uint32_t(sizeof(MeshVertex));
        particleBuffer_ = gpu::CreateBuffer(device_, &bufferInfo);
        gpu::TransferBufferCreateInfo transferInfo = {};
        transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = bufferInfo.size;
        particleTransfer_ = gpu::CreateTransferBuffer(device_, &transferInfo);
        if (!particleBuffer_ || !particleTransfer_) fail("particle buffers");
    }
    const uint32_t bytes = count * uint32_t(sizeof(MeshVertex));
    void* mapped = gpu::MapTransferBuffer(device_, particleTransfer_, true);     // cycle: the previous upload may still be in flight
    std::memcpy(mapped, particleVertices_.data(), bytes);
    gpu::UnmapTransferBuffer(device_, particleTransfer_);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = particleTransfer_;
    gpu::BufferRegion destination = {};
    destination.buffer = particleBuffer_;
    destination.size = bytes;
    gpu::UploadToBuffer(copy, &source, &destination, true);
    gpu::EndCopyPass(copy);
}

void VulkanRenderer::recordParticles(gpu::CommandBuffer*& commands, gpu::RenderPass*& pass, bool sky, size_t skyIndex, bool soft) {
    if (particleBatches_.empty() || !particleBuffer_) return;
    gpu::GraphicsPipeline* bound = nullptr;
    gpu::BufferBinding vertexBinding = {particleBuffer_, 0};
    VertexUniforms vertexUniforms{viewProjection_, identityMatrix()};
    if (sky) vertexUniforms.anisoFog.w = 1.0f;                // scene.hlsl: at the far plane - only where the background shows
    for (const ParticleBatch& b : particleBatches_) {
        if (b.sky != sky || (sky && skyIndex != SIZE_MAX && b.skyIndex != skyIndex)) continue;
        gpu::GraphicsPipeline* pipeline = b.blendType == 0 ? additivePipeline_ : b.blendType == 3 ? subtractivePipeline_ : b.blendType == 1 ? multiplyPipeline_ : translucentPipeline_;
        if (soft) pipeline = b.blendType == 0 ? softPipelines_[1] : b.blendType == 3 ? softPipelines_[2] : b.blendType == 1 ? softPipelines_[3] : softPipelines_[0];
        if (pipeline != bound) {
            gpu::BindGraphicsPipeline(pass, pipeline);
            gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
            bindSkin(pass, nullptr);
            bound = pipeline;
        }
        gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
        const gpu::TextureSamplerBinding samplers[13] = {{b.texture, linearSampler_}, {black_, linearSampler_}, {black_, linearSampler_},
                                                           {black_, linearSampler_}, {white_, clampSampler_}, {shadowMap_, shadowSampler_},
                                                           {globes_, clampSampler_}, {black_, linearSampler_}, {black_, linearSampler_},
                                                           {blackCube_, clampSampler_}, {shadowAtlas_, pointSampler_}, {cookies_, clampSampler_},
                                                           {depth_, pointSampler_}};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, soft ? 13 : 12);
        gpu::BindFragmentStorageBuffers(pass, 0, &localShadowBuffer_, 1);
        // Additive and subtractive use the additive path (rgb x alpha, faded by fog); alpha-blended ones options.y.
        const bool added = b.blendType == 0 || b.blendType == 3;
        SceneFragmentUniforms u{Vec4f{1, 1, 1, 1}, towardsLight_, Vec4f{0, added ? 0.0f : 1.0f, added ? 1.0f : 0.0f, 0}, Vec4f{0, 0, 0, 0},
                                lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, false, float(shadowSize))};
        u.lightDirection.w = 0;
        if (!b.fog) u.lighting.fogColour.w = 0;
        if (soft) {
            // scene.hlsl's softParticles after the scene uniforms: depth = x + y / view depth (from two points along the view), the
            // fade distance, the blend kind.
            struct SoftUniforms {
                SceneFragmentUniforms scene;
                Vec4f soft;
            } su{u, {}};
            static_assert(sizeof(SoftUniforms) <= 4096, "soft particle uniforms exceed one uniform push");
            auto clipOf = [&](float distance) {
                const Vec4f p{cameraPosition_.x + cameraForward_.x * distance, cameraPosition_.y + cameraForward_.y * distance,
                              cameraPosition_.z + cameraForward_.z * distance, 1.0f};
                const Mat4& m = viewProjection_;
                return Vec4f{0, 0, m.row2.x * p.x + m.row2.y * p.y + m.row2.z * p.z + m.row2.w,
                             m.row3.x * p.x + m.row3.y * p.y + m.row3.z * p.z + m.row3.w};
            };
            const Vec4f c1 = clipOf(1.0f), c2 = clipOf(2.0f);
            const float a = (c2.z - c1.z) / (c2.w - c1.w);
            su.soft = Vec4f{a, c1.z - a * c1.w, softParticles_, b.blendType == 1 ? 2.0f : added ? 1.0f : 0.0f};
            gpu::PushFragmentUniformData(commands, 0, &su, sizeof su);
        } else {
            gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        }
        countDraw(b.count);
        gpu::DrawPrimitives(pass, b.count, 1, b.first, 0);
    }
}

void VulkanRenderer::setGlobeMaps(const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size) {
    std::vector<std::vector<tr::Rgba8>> all(6, std::vector<tr::Rgba8>(size_t(size) * size, tr::Rgba8{255, 255, 255, 255}));
    all.insert(all.end(), faces.begin(), faces.end());
    if (globes_) gpu::ReleaseTexture(device_, globes_);
    globes_ = uploadRgbaCubeArray(device_, all, size);
}

void VulkanRenderer::setCookieMaps(const std::vector<std::vector<tr::Rgba8>>& layers, uint32_t size) {
    std::vector<std::vector<tr::Rgba8>> all(1, std::vector<tr::Rgba8>(size_t(size) * size, tr::Rgba8{255, 255, 255, 255}));
    all.insert(all.end(), layers.begin(), layers.end());
    if (cookies_) gpu::ReleaseTexture(device_, cookies_);
    cookies_ = uploadRgbaArray(device_, all, size);
}

void VulkanRenderer::drawLocalShadowCaster(const GpuMesh& mesh, const Mat4& model, gpu::Texture* alphaTexture, float alphaReference, bool terrain,
                                     bool twoSided, uint32_t lightMask) {
    if (!mesh.vertices || mesh.indexCount == 0 || mesh.lines || lightMask == 0) return;
    localCasters_.push_back(LocalCaster{&mesh, model, alphaTexture, alphaReference, terrain, terrain || twoSided || !cullBackFaces, lightMask,
                                        terrain ? nullptr : currentSkin_, currentBoneBase_});
}

// The placed lights' shadow maps: each view's square of the atlas, its casters drawn depth-only with the light's view (psShadow:
// alpha cut-outs and terrain holes discard). Only the views of lights in lighting_.localShadowRedraw are drawn - cleared to depth 1
// first; the atlas keeps the others from earlier frames (the game renders a static light's map once, at its creation).
void VulkanRenderer::recordLocalShadows(gpu::CommandBuffer*& commands) {
    bool any = false;
    for (int slot = 0; slot < lighting_.localShadowCount && slot < SceneLighting::maxLocalShadows; ++slot)
        any = any || ((lighting_.localShadowRedraw >> uint32_t(lighting_.localShadowRect[slot].w)) & 0x1) != 0;
    if (!any) return;
    ++localShadowPasses_;
    if (!localShadowClearQuad_.vertices) {
        std::vector<MeshVertex> corners(4);
        const float xy[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int k = 0; k < 4; ++k) {
            corners[size_t(k)].positionX = xy[k][0];
            corners[size_t(k)].positionY = xy[k][1];
            corners[size_t(k)].positionZ = 1.0f;
        }
        localShadowClearQuad_ = createMesh(corners, {0, 1, 2, 0, 2, 3}, false);
    }
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = shadowAtlas_;
    depth.clear_depth = 1.0f;
    depth.load_op = localShadowAtlasCleared_ ? gpu::LOADOP_LOAD : gpu::LOADOP_CLEAR;
    localShadowAtlasCleared_ = true;
    depth.store_op = gpu::STOREOP_STORE;
    depth.stencil_load_op = gpu::LOADOP_DONT_CARE;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    gpu::RenderPass* pass = beginPass(commands, nullptr, &depth);
    gpu::GraphicsPipeline* bound = nullptr;
    for (int slot = 0; slot < lighting_.localShadowCount && slot < SceneLighting::maxLocalShadows; ++slot) {
        const Vec4f& rect = lighting_.localShadowRect[slot];
        if (((lighting_.localShadowRedraw >> uint32_t(rect.w)) & 0x1) == 0) continue;     // kept from an earlier frame
        gpu::Viewport viewport = {rect.x, rect.y, rect.z, rect.z, 0.0f, 1.0f};
        gpu::SetViewport(pass, &viewport);
        const SDL_Rect scissor = {int(rect.x), int(rect.y), int(rect.z), int(rect.z)};
        gpu::SetScissor(pass, &scissor);
        {
            gpu::BindGraphicsPipeline(pass, localShadowClearPipeline_);
            bound = localShadowClearPipeline_;
            gpu::BufferBinding vertexBinding = {localShadowClearQuad_.vertices, 0};
            gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
            gpu::BufferBinding indexBinding = {localShadowClearQuad_.indices, 0};
            gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
            const VertexUniforms vertexUniforms{identityMatrix(), identityMatrix(), 0u, 0u, 1u, 0};
            gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
            bindSkin(pass, nullptr);
            const gpu::TextureSamplerBinding sampler = {white_, linearSampler_};
            countTextureBind();
            gpu::BindFragmentSamplers(pass, 0, &sampler, 1);
            SceneFragmentUniforms u{Vec4f{1, 1, 1, 1}, towardsLight_, Vec4f{0, 0, 0, 0}, Vec4f{0, 0, 0, 0},
                                    lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, false, float(shadowSize))};
            gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
            countDraw(localShadowClearQuad_.indexCount);
            gpu::DrawIndexedPrimitives(pass, localShadowClearQuad_.indexCount, 1, 0, 0, 0);
        }
        for (const LocalCaster& c : localCasters_) {
            if (((c.lightMask >> uint32_t(rect.w)) & 0x1) == 0) continue;    // rect.w: the view's shadow light
            gpu::GraphicsPipeline* pipeline = c.twoSided ? localShadowTwoSidedPipeline_ : localShadowPipeline_;
            if (pipeline != bound) {
                gpu::BindGraphicsPipeline(pass, pipeline);
                bound = pipeline;
            }
            gpu::BufferBinding vertexBinding = {c.mesh->vertices, 0};
            gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
            gpu::BufferBinding indexBinding = {c.mesh->indices, 0};
            gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
            const VertexUniforms vertexUniforms{lighting_.localShadowMatrix[slot], c.model, c.skinVertices ? 1u : 0u, c.boneBase, 1u, 0};
            gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
            bindSkin(pass, c.skinVertices);
            const gpu::TextureSamplerBinding sampler = {c.alphaTexture ? c.alphaTexture : white_, linearSampler_};
            countTextureBind();
            gpu::BindFragmentSamplers(pass, 0, &sampler, 1);
            const Vec4f options{c.alphaTexture ? c.alphaReference : 0.0f, c.terrain ? 1.0f : 0.0f, 0, 0};
            SceneFragmentUniforms u{Vec4f{1, 1, 1, 1}, towardsLight_, options, Vec4f{0, 0, 0, 0},
                                    lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, false, float(shadowSize))};
            gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
            countDraw(c.mesh->indexCount);
            gpu::DrawIndexedPrimitives(pass, c.mesh->indexCount, 1, 0, 0, 0);
        }
    }
    gpu::EndRenderPass(pass);
}

void VulkanRenderer::drawTerrain(const GpuMesh& mesh, const TerrainMaterial& material) {
    if (!mesh.vertices || mesh.indexCount == 0 || !material.layers || !material.layerIndices || !material.layerRelativeOpacities) return;
    (shadowOnly_ ? shadowOnlyDraws_ : draws_).push_back(DrawItem{&mesh, identityMatrix(), Vec4f{1, 1, 1, 1}, true, nullptr, false, &material, false, Vec4f{0, 0, 0, 0}, nullptr});
}

void VulkanRenderer::beginHudPhase() {
    hudMarks_[0] = draws_.size();
    hudMarks_[1] = shadowOnlyDraws_.size();
    hudMarks_[2] = translucentDraws_.size();
    hudMarks_[3] = additiveDraws_.size();
    hudMarks_[4] = skyDraws_.size();
    hudOpen_ = true;
}
void VulkanRenderer::endHudPhase() {
    if (!hudOpen_) return;
    hudOpen_ = false;
    // In submission order as far as the lists allow: a model's additive pieces are submitted before its others (drawModelPieces), and the
    // game draws them so - the sniper scope's reticle plate (additive) first, then its tube over it (tabula_rasa.15.trace calls 19859504 /
    // 19859574), which crops the plate to the scope's circle.
    std::vector<DrawItem>* lists[5] = {&additiveDraws_, &draws_, &shadowOnlyDraws_, &translucentDraws_, &skyDraws_};
    const size_t marks[5] = {hudMarks_[3], hudMarks_[0], hudMarks_[1], hudMarks_[2], hudMarks_[4]};
    for (int i = 0; i < 5; ++i) {
        std::vector<DrawItem>& l = *lists[i];
        if (l.size() <= marks[i]) continue;
        const size_t hudFirst = hudDraws_.size();
        if (lists[i] != &shadowOnlyDraws_) hudDraws_.insert(hudDraws_.end(), l.begin() + std::ptrdiff_t(marks[i]), l.end());   // the HUD body casts no sun shadow
        for (size_t h = hudFirst; h < hudDraws_.size(); ++h) hudDraws_[h].hud = true;
        l.resize(marks[i]);
    }
}

void VulkanRenderer::record(gpu::CommandBuffer* /*caller's command buffer: the scene is recorded and submitted separately*/) {
    if (!colour_) return;
    {
        const int level = anisotropyWanted_.load();
        const int index = level >= 16 ? 4 : level >= 8 ? 3 : level >= 4 ? 2 : level >= 2 ? 1 : 0;
        if (index != anisotropyIndex_ && linearSamplers_[index]) {
            anisotropyIndex_ = index;
            linearSampler_ = linearSamplers_[index];
            clampSampler_ = clampSamplers_[index];
            std::fprintf(stderr, "[renderer] anisotropic filtering %dx\n", index ? 1 << index : 0);
        }
    }
    // The scene goes into the renderer's own command buffer(s), submitted here - before the caller's (ImGui, downloads), so the
    // queue runs it first.
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
    if (!commands) fail("gpu::AcquireCommandBuffer");
    ++lightingCacheFrame;
    uint64_t phaseMark = SDL_GetTicksNS();
    auto phase = [&](int i) {
        const uint64_t t = SDL_GetTicksNS();
        recordMs[i] = double(t - phaseMark) / 1e6;
        phaseMark = t;
    };
    recordCounts[0] = draws_.size();
    recordCounts[1] = skyDraws_.size();
    recordCounts[2] = translucentDraws_.size();
    recordCounts[3] = additiveDraws_.size();
    recordCounts[4] = particleBatches_.size();
    gpuTimeFrame(commands);
    uploadBones(commands);
    rayShadowsFrame_ = rayShadows_ && deferred_ && rayCompositePipeline_;
    rayReflectionsFrame_ = rayReflections_ && deferred_ && rayCompositePipeline_ && !gbufferView();
    raySkyFrame_ = raySky_ && deferred_ && rayCompositePipeline_ && !gbufferView();
    rayGlowFrame_ = rayGlow_ && deferred_ && rayCompositePipeline_ && !gbufferView();
    rayBounceFrame_ = rayBounce_ && deferred_ && rayCompositePipeline_ && !gbufferView();
    rayRestirFrame_ = rayGlowFrame_ && rayAccumPipeline_ && rayReservoirA_[0];
    rayAccumFrame_ = (rayShadowsFrame_ || raySkyFrame_ || rayBounceFrame_ || rayRestirFrame_) && rayAccumPipeline_ && rayAccum_[0] && rayAccum_[1];
    if (!rayAccumFrame_) rayRestirFrame_ = false;
    if (!rayAccumFrame_) rayShadowsFrame_ = raySkyFrame_ = rayBounceFrame_ = false;
    rayGlossyAccumFrame_ = rayAccumFrame_ && rayReflectionsFrame_ && rayReservoirB_[0] && rayReservoirB_[1];
    rayCompositeFrame_ = rayShadowsFrame_ || rayReflectionsFrame_ || raySkyFrame_ || rayGlowFrame_ || rayBounceFrame_;
    uploadParticles(commands);   // before the ray scene: glow groups' quads are ray geometry
    if (rayQueries_ && (rayView_ || rayStats_ || rayCompositeFrame_)) buildRayScene(commands);
    if (rayCompositeFrame_ || rayView_) uploadRayInfos(commands);
    gpuMark(commands, kGpuRayTop);
    if (!(gpu::AccelerationStructureBuilt(rayTop_) && rayInfoBuffer_))
        rayShadowsFrame_ = rayReflectionsFrame_ = raySkyFrame_ = rayGlowFrame_ = rayBounceFrame_ = rayAccumFrame_ = rayCompositeFrame_ = rayRestirFrame_ = false;
    if (!rayAccumFrame_) rayAccumValid_ = false;
    // Reflections: the G-buffer variant for this frame, the usual pipelines back at every way out of record.
    struct RestoreGBuffer {
        std::function<void()> f;
        ~RestoreGBuffer() { if (f) f(); }
    } restoreGBuffer;
    if (rayReflectionsFrame_) {
        swapRayGBufferPipelines();
        restoreGBuffer.f = [this] { swapRayGBufferPipelines(); };
    }
    if (lighting_.debugRenderMode == 2 || lighting_.debugRenderMode == 3) {
        phase(0);
        phase(1);
        recordDebug(commands);
        phase(2);
        phase(3);
        gpuMark(commands, kGpuEnd);
        gpu::SubmitCommandBuffer(commands);
        phase(4);
        return;
    }
    uploadLocalShadows(commands);
    if (shadowsActive_) recordShadows(commands);
    phase(0);
    if (lighting_.localShadowCount > 0) recordLocalShadows(commands);
    reflectionDrawn_ = false;
    if (waterReflections_ && refractions_ && !waterDraws_.empty() && frameCopy_ && !gbufferView()) recordReflection(commands);
    updateMultisample();
    if (multisampling_) swapForwardPipelines();
    gpuMark(commands, kGpuShadowMaps);
    phase(1);
    gpu::ColorTargetInfo colour = {};
    colour.texture = colour_;
    colour.clear_color = clearColour_;
    colour.load_op = gpu::LOADOP_CLEAR;
    colour.store_op = gpu::STOREOP_STORE;
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = depth_;
    if (multisampling_) {
        // Every colour pass resolves into colour_ as it ends (the frame copies for water / refraction and the caller read colour_).
        colour.texture = msColour_;
        colour.resolve_texture = colour_;
        colour.store_op = gpu::STOREOP_RESOLVE_AND_STORE;
        depth.texture = msDepth_;
    }
    depth.clear_depth = 1.0f;
    depth.load_op = gpu::LOADOP_CLEAR;
    const bool refraction = !refractDraws_.empty() && frameCopy_;
    const bool water = !waterDraws_.empty() && frameCopy_ && waterPipeline_;
    const bool bloomFrame = deferred_ && bloom_ > 0.0f && gbuffer_[2];   // OpenRasa's bloom (recordBloom reads the depth)
    // OpenRasa's soft particles (they sample the depth; not while multisampling - the depth is then multisampled).
    const bool softFrame = softParticles_ > 0.0f && !multisampling_ &&
                           std::any_of(particleBatches_.begin(), particleBatches_.end(), [](const ParticleBatch& b) { return !b.sky; });
    depth.store_op = refraction || water || deferred_ || rayView_ || softFrame || !hudDraws_.empty() ? gpu::STOREOP_STORE : gpu::STOREOP_DONT_CARE;
    depth.stencil_load_op = gpu::LOADOP_DONT_CARE;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    depth.cycle = true;

    // Opaque draws are order-independent (depth-tested), so they are grouped by material and mesh: consecutive draws then share
    // their bindings (recordItem skips a bind / uniform push whose state is already set). Terrain first, then by texture and mesh.
    std::stable_sort(draws_.begin(), draws_.end(), [](const DrawItem& a, const DrawItem& b) {
        if ((a.terrain != nullptr) != (b.terrain != nullptr)) return a.terrain != nullptr;
        if (a.mesh->lines != b.mesh->lines) return !a.mesh->lines;
        if (a.texture != b.texture) return a.texture < b.texture;
        if (a.normalMap != b.normalMap) return a.normalMap < b.normalMap;
        return a.mesh < b.mesh;
    });
    gpu::GraphicsPipeline* bound = nullptr;
    gpu::RenderPass* pass = nullptr;
    if (deferred_) {
        // The game's deferred structure: the opaque pieces and the terrain write the G-buffer (no lighting), one pass lights and
        // composites it into the colour target (deferred.hlsl), then the Sky phase and the forward phases draw over it with the same
        // depth buffer.
        gpu::ColorTargetInfo targets[3] = {};
        for (int k = 0; k < 3; ++k) {
            targets[k].texture = gbuffer_[k];
            targets[k].clear_color = SDL_FColor{0, 0, 0, 0};
            targets[k].load_op = gpu::LOADOP_CLEAR;
            targets[k].store_op = gpu::STOREOP_STORE;
            targets[k].cycle = true;
        }
        pass = beginPass(commands, targets, &depth, 3);
        resetBindCache();
        gbufferPass_ = true;
        for (const DrawItem& item : draws_) recordItem(commands, pass, item, bound);
        gbufferPass_ = false;
        gpu::EndRenderPass(pass);
        gpuMark(commands, kGpuOpaque);
        rayDenoised_ = nullptr;
        if (rayAccumFrame_) {
            recordRayAccumulation(commands);
            if ((rayBounceFrame_ || rayRestirFrame_) && rayDenoisePipeline_ && rayDenoise_[0] && rayDenoise_[1]) recordRayDenoise(commands);
        }
        gpuMark(commands, kGpuRayAccum);
        recordLightVolumes(commands);
        recordComposite(commands);
        gpuMark(commands, kGpuComposite);
        if (rayView_ && rayViewPipeline_) {
            recordRayView(commands);
            gpuMark(commands, kGpuEnd);
            gpu::SubmitCommandBuffer(commands);
            phase(2);
            phase(3);
            phase(4);
            return;
        }
        if (gbufferView()) {
            // PostRender_DisplayDebug draws its view over the whole finished frame: nothing drawn after the composite would show.
            gpuMark(commands, kGpuEnd);
            gpu::SubmitCommandBuffer(commands);
            phase(2);
            phase(3);
            phase(4);
            return;
        }
        colour.load_op = gpu::LOADOP_LOAD;
        depth.load_op = gpu::LOADOP_LOAD;
        depth.store_op = refraction || water || bloomFrame || softFrame || !hudDraws_.empty() ? gpu::STOREOP_STORE : gpu::STOREOP_DONT_CARE;
        depth.cycle = false;
        pass = beginPass(commands, &colour, &depth);
        bound = nullptr;
        resetBindCache();
    } else {
        if (multisampling_ && (water || refraction)) recordDepthPrepass(commands);
        pass = beginPass(commands, &colour, &depth);
        resetBindCache();
        for (const DrawItem& item : draws_) recordItem(commands, pass, item, bound);
        if (rayView_ && rayViewPipeline_ && !multisampling_) {
            // The ray view over the opaque pass (as on the deferred path, after the composite).
            gpu::EndRenderPass(pass);
            gpuMark(commands, kGpuOpaque);
            recordRayView(commands);
            gpuMark(commands, kGpuEnd);
            gpu::SubmitCommandBuffer(commands);
            phase(2);
            phase(3);
            phase(4);
            return;
        }
    }
    // The Sky phase: after opaque, background only. A sky layer's own particle systems draw right after that layer's pieces (the phase
    // draws the layer bodies in the sky file's order; the systems are connected to their layer's body).
    for (size_t i = 0; i <= skyDraws_.size(); ++i) {
        if (std::any_of(particleBatches_.begin(), particleBatches_.end(), [&](const ParticleBatch& b) { return b.sky && b.skyIndex == i; })) {
            recordParticles(commands, pass, true, i);
            bound = nullptr;
            resetBindCache();
        }
        if (i < skyDraws_.size()) recordItem(commands, pass, skyDraws_[i], bound);
    }
    phase(2);
    if (gpuTimeOn_) {
        // Timestamps go outside render passes, so while measuring the pass is split here (on the forward path the opaque pieces and the
        // sky share this pass: its opaque time is in "sky" there).
        gpu::EndRenderPass(pass);
        gpuMark(commands, kGpuSky);
        colour.load_op = gpu::LOADOP_LOAD;
        colour.cycle = false;
        depth.load_op = gpu::LOADOP_LOAD;
        depth.store_op = gpu::STOREOP_STORE;
        depth.cycle = false;
        pass = beginPass(commands, &colour, &depth);
        bound = nullptr;
        resetBindCache();
    }
    if (water) {
        // Water after the opaque geometry, before translucent / additive pieces and particles (the game's order in the
        // fountain trace: StretchRect of the frame after the sky phase, the water draws, then the glowstick's fins etc.).
        gpu::EndRenderPass(pass);
        recordWater(commands);
        colour.load_op = gpu::LOADOP_LOAD;
        depth.load_op = gpu::LOADOP_LOAD;
        depth.store_op = refraction || bloomFrame || softFrame || !hudDraws_.empty() ? gpu::STOREOP_STORE : gpu::STOREOP_DONT_CARE;
        depth.cycle = false;
        pass = beginPass(commands, &colour, &depth);
        bound = nullptr;
        resetBindCache();
    }
    // OpenRasa's fade-band fix (setNextFadeBand): the fading opaque pieces' depth first, so their colour draws below blend only
    // their front surface.
    for (const DrawItem& item : translucentDraws_)
        if (item.fadeBand) {
            pipelineOverride_ = cullBackFaces && item.cullBlended ? culledDepthOnlyPipeline_ : depthOnlyPipeline_;
            recordItem(commands, pass, item, bound);
        }
    pipelineOverride_ = nullptr;
    for (const DrawItem& item : translucentDraws_) recordItem(commands, pass, item, bound);     // after all opaque geometry
    // Bloom's copies of the frame (recordBloom takes what the additive pieces and the particles add): the pass ended, colour_ copied,
    // the pass begun again over the same targets.
    auto bloomCopy = [&](gpu::Texture* into) {
        gpu::EndRenderPass(pass);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TextureLocation from = {}, to = {};
        from.texture = colour_;
        to.texture = into;
        gpu::CopyTextureToTexture(copy, &from, &to, width_, height_, 1, false);
        gpu::EndCopyPass(copy);
        colour.load_op = gpu::LOADOP_LOAD;
        colour.cycle = false;
        depth.load_op = gpu::LOADOP_LOAD;
        depth.store_op = gpu::STOREOP_STORE;   // the extract reads it
        depth.cycle = false;
        pass = beginPass(commands, &colour, &depth);
        bound = nullptr;
        resetBindCache();
    };
    if (bloomFrame) {
        ensureBloomTargets();
        bloomCopy(bloomBase_);
    }
    for (const TransporterItem& item : transporterDraws_) {                                     // TRN2 overlays over their bodies
        gpu::GraphicsPipeline* pipeline = cullBackFaces && item.cullBack ? culledTransporterPipeline_ : transporterPipeline_;
        if (pipeline != bound) {
            gpu::BindGraphicsPipeline(pass, pipeline);
            bound = pipeline;
        }
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        VertexUniforms vertexUniforms{viewProjection_, item.model, item.skinVertices ? 1u : 0u, item.boneBase, item.skinNormals ? 1u : 0u, 0};
        gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
        bindSkin(pass, item.skinVertices);
        // A missing decal is transparent (black_ has alpha 1, so the TRNS lerp would take it): the grey 0.5 detail is neutral.
        const gpu::TextureSamplerBinding samplers[3] = {{item.overlay.diffuse ? item.overlay.diffuse : black_, linearSampler_},
                                                          {item.overlay.detail ? item.overlay.detail : grey_, linearSampler_},
                                                          {item.overlay.decal ? item.overlay.decal : clear_, linearSampler_}};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, 3);
        const TransporterOverlay& o = item.overlay;
        const Vec4f u[9] = {o.diffuseU, o.diffuseV, o.detailU, o.detailV, o.decalU, o.decalV, o.anchor, o.projection, o.colour};
        gpu::PushFragmentUniformData(commands, 0, u, sizeof u);
        countDraw(item.mesh->indexCount);
        gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
    }
    for (const DrawItem& item : additiveDraws_) recordItem(commands, pass, item, bound);        // glows, holograms, light cones
    if (bloomFrame) bloomCopy(bloomMid_);
    if (softFrame) {
        // Soft particles: their own pass over the colour target alone (the depth is sampled), then the colour + depth pass again.
        gpu::EndRenderPass(pass);
        colour.load_op = gpu::LOADOP_LOAD;
        colour.cycle = false;
        pass = beginPass(commands, &colour, nullptr);
        recordParticles(commands, pass, false, SIZE_MAX, true);
        gpu::EndRenderPass(pass);
        depth.load_op = gpu::LOADOP_LOAD;
        depth.store_op = gpu::STOREOP_STORE;
        depth.cycle = false;
        pass = beginPass(commands, &colour, &depth);
        bound = nullptr;
        resetBindCache();
    } else {
        recordParticles(commands, pass, false);
    }
    phase(3);
    if (refraction) {
        // Refraction last, over a copy of the finished frame: in game the additive hologram shows through its refraction
        // shell (which writes depth), so it must already be in the frame (the phase registration order in FUN_00858480 -
        // Water, Refraction, Translucent, Flora, Additive - is not the draw order). Exact phase order NOT traced.
        gpu::EndRenderPass(pass);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TextureLocation from = {}, to = {};
        from.texture = colour_;
        to.texture = frameCopy_;
        gpu::CopyTextureToTexture(copy, &from, &to, width_, height_, 1, false);
        gpu::EndCopyPass(copy);
        colour.load_op = gpu::LOADOP_LOAD;
        colour.cycle = false;
        pass = beginPass(commands, &colour, nullptr);         // the shader tests against the sampled depth
        gpu::BindGraphicsPipeline(pass, refractPipeline_);
        for (const RefractItem& item : refractDraws_) {
            gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
            gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
            gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
            gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
            VertexUniforms vertexUniforms{viewProjection_, item.model, item.skinVertices ? 1u : 0u, item.boneBase, item.skinNormals ? 1u : 0u, 0};
            gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
            bindSkin(pass, item.skinVertices);
            const RefractMaterial& m = item.material;
            const gpu::TextureSamplerBinding samplers[5] = {{m.diffuse ? m.diffuse : white_, linearSampler_}, {m.normalMap ? m.normalMap : white_, linearSampler_},
                                                              {m.fade ? m.fade : white_, clampSampler_}, {frameCopy_, clampSampler_},
                                                              {depth_, pointSampler_}};
            countTextureBind();
            gpu::BindFragmentSamplers(pass, 0, samplers, 5);
            RefractUniforms u{};
            u.matDiffuse = m.matDiffuse;
            u.params = Vec4f{m.displacement, 1.0f / float(width_), 1.0f / float(height_), item.skinVertices || m.worldNormals ? 1.0f : 0.0f};
            u.cameraRight = Vec4f{cameraRight_.x, cameraRight_.y, cameraRight_.z, 0};
            u.cameraUp = Vec4f{cameraUp_.x, cameraUp_.y, cameraUp_.z, 0};
            u.cameraForward = Vec4f{cameraForward_.x, cameraForward_.y, cameraForward_.z, 0};
            u.transform[0] = m.transform0u;
            u.transform[1] = m.transform0v;
            u.transform[2] = m.transform1u;
            u.transform[3] = m.transform1v;
            gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
            countDraw(item.mesh->indexCount);
            gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
        }
        bound = nullptr;
    }
    if (bloomFrame) {
        // Bloom over the finished scene, before the HUD phase (OpenRasa's, setBloom).
        gpu::EndRenderPass(pass);
        pass = nullptr;
        recordBloom(commands);
    }
    if (!hudDraws_.empty()) {
        // The HUD phase (see beginHudPhase): over everything, depth test off.
        if (pass) gpu::EndRenderPass(pass);
        colour.load_op = gpu::LOADOP_LOAD;
        colour.cycle = false;
        depth.load_op = gpu::LOADOP_LOAD;
        depth.store_op = gpu::STOREOP_DONT_CARE;
        depth.cycle = false;
        pass = beginPass(commands, &colour, &depth);
        bound = nullptr;
        resetBindCache();
        const gpu::Viewport viewport = {0.0f, 0.0f, float(width_), float(height_), 0.0f, 0.0f};
        gpu::SetViewport(pass, &viewport);
        for (const DrawItem& item : hudDraws_) recordItem(commands, pass, item, bound);
    }
    if (pass) gpu::EndRenderPass(pass);
    gpuMark(commands, kGpuEnd);
    gpu::SubmitCommandBuffer(commands);
    if (multisampling_) swapForwardPipelines();
    phase(4);
}

// Writes every mark not yet written this frame up to `mark` (a skipped pass's marks fall on the same moment: 0 ms).
void VulkanRenderer::gpuMark(gpu::CommandBuffer* commands, uint32_t mark) {
    if (!gpuTimeOn_) return;
    gpu::TimestampQueries* q = gpuTimes_[gpuTimeSlot_];
    for (; gpuNextMark_ <= mark && gpuNextMark_ < kGpuMarkCount; ++gpuNextMark_) gpu::WriteTimestamp(commands, q, gpuNextMark_);
}

// At the start of record: reads the ring slot's earlier frame (once its command buffer has completed), resets the slot and writes the
// start mark; prints the averages every 2 s.
void VulkanRenderer::gpuTimeFrame(gpu::CommandBuffer* commands) {
    static const bool wanted = devEnv("OPENRASA_GPUTIME") != nullptr;
    if (!wanted) return;
    if (!gpuTimes_[0]) {
        for (gpu::TimestampQueries*& q : gpuTimes_) q = gpu::CreateTimestampQueries(device_, kGpuMarkCount);
        if (!gpuTimes_[kGpuTimeRing - 1]) {
            std::printf("[gputime] timestamps not supported by this device's queue\n");
            std::fflush(stdout);
            for (gpu::TimestampQueries*& q : gpuTimes_) {
                gpu::ReleaseTimestampQueries(device_, q);
                q = nullptr;
            }
            return;
        }
        gpuTimeReportAt_ = SDL_GetTicksNS() + 2000000000ull;
    }
    gpuTimeOn_ = true;
    gpuTimeSlot_ = (gpuTimeSlot_ + 1) % kGpuTimeRing;
    gpu::TimestampQueries* q = gpuTimes_[gpuTimeSlot_];
    if (gpuTimeRecorded_[gpuTimeSlot_]) {
        uint64_t ns[kGpuMarkCount];
        bool available[kGpuMarkCount];
        gpu::ReadTimestamps(device_, q, ns, available);
        bool all = true;
        for (bool a : available) all = all && a;
        if (all) {
            for (uint32_t i = 1; i < kGpuMarkCount; ++i) gpuTimeSums_[i] += double(ns[i] - ns[i - 1]) / 1e6;
            gpuFrameTotals_.push_back(double(ns[kGpuEnd] - ns[kGpuStart]) / 1e6);
        }
    }
    const uint64_t now = SDL_GetTicksNS();
    if (now >= gpuTimeReportAt_ && !gpuFrameTotals_.empty()) {
        const double n = double(gpuFrameTotals_.size());
        std::vector<double> sorted = gpuFrameTotals_;
        std::sort(sorted.begin(), sorted.end());
        double mean = 0;
        for (double t : sorted) mean += t;
        mean /= n;
        const double* s = gpuTimeSums_;
        std::printf("[gputime] %zu frames, GPU frame median %.2f ms, mean %.2f, p95 %.2f\n", sorted.size(), sorted[sorted.size() / 2], mean,
                    sorted[std::min(sorted.size() - 1, size_t(double(sorted.size()) * 0.95))]);
        std::printf("[gputime] mean ms: rayskin %.2f raybottom %.2f raytop %.2f shadowmaps %.2f opaque %.2f rayaccum %.2f composite %.2f "
                    "sky %.2f forward %.2f\n",
                    s[kGpuRaySkin] / n, s[kGpuRayBottom] / n, s[kGpuRayTop] / n, s[kGpuShadowMaps] / n, s[kGpuOpaque] / n,
                    s[kGpuRayAccum] / n, s[kGpuComposite] / n, s[kGpuSky] / n, s[kGpuEnd] / n);
        std::fflush(stdout);
        for (double& v : gpuTimeSums_) v = 0;
        gpuFrameTotals_.clear();
        gpuTimeReportAt_ = now + 2000000000ull;
    }
    gpu::ResetTimestamps(commands, q);
    gpuTimeRecorded_[gpuTimeSlot_] = true;
    gpuNextMark_ = kGpuStart;
    gpuMark(commands, kGpuStart);
}

// Begins a render pass (at most three colour targets: the G-buffer).
gpu::RenderPass* VulkanRenderer::beginPass(gpu::CommandBuffer* commands, const gpu::ColorTargetInfo* colour, gpu::DepthStencilTargetInfo* depth,
                                        uint32_t colourCount) {
    return gpu::BeginRenderPass(commands, colour, colour ? std::min(colourCount, 8u) : 0, depth);
}

// The deferred lighting and composite pass (deferred.hlsl): a full-screen triangle that lights every G-buffer pixel with the
// frame's sky, sun (shadow map), extra directional and placed lights, adds glow and specular and fogs it; background pixels keep the
// clear colour.
// The frame's ray tracing scene: bottom-level structures for meshes not yet seen (a batch a frame), then the top level from this
// frame's opaque draws, terrain and sun shadow casters. Left out for now: GPU-skinned pieces (their stored vertices are not the pose),
// lines, translucent / additive / sky pieces and particles. Every instance is two-sided.
void VulkanRenderer::buildRayScene(gpu::CommandBuffer* commands) {
    ++rayFrame_;
    const uint64_t t0 = SDL_GetTicksNS();
    {
        std::vector<gpu::Buffer*> dead;
        {
            std::lock_guard<std::mutex> lock(rayDeadMutex_);
            dead.swap(rayDead_);
        }
        for (gpu::Buffer* b : dead)
            for (RaySkinSlot& slot : raySkins_)
                if (slot.vertices == b || slot.skin == b) dropRaySkinSlot(slot);
        if (!dead.empty()) {
            std::sort(dead.begin(), dead.end());
            auto isDead = [&](gpu::Buffer* b) { return std::binary_search(dead.begin(), dead.end(), b); };
            for (auto it = rayMeshes_.begin(); it != rayMeshes_.end();) {
                if (!isDead(it->first.vertices) && !isDead(it->first.indices)) {
                    ++it;
                    continue;
                }
                gpu::AccelerationStructure* bottom = it->second.bottom;
                if (bottom) rayBottomBytes_ -= gpu::AccelerationStructureBytes(bottom);
                rayPending_.erase(std::remove(rayPending_.begin(), rayPending_.end(), bottom), rayPending_.end());
                gpu::ReleaseAccelerationStructure(device_, bottom);
                it = rayMeshes_.erase(it);
            }
        }
    }
    // New bottom levels: at most this many triangles a frame (the builds run on the GPU before the frame's passes).
    constexpr uint64_t kTrianglesPerFrame = 4000000;
    uint64_t triangles = 0;
    skinForRays(commands);
    gpuMark(commands, kGpuRaySkin);
    rayInstances_.clear();
    rayTerrain_ = nullptr;
    rayInfos_.clear();
    rayTextures_.clear();
    rayTextureIndex_.clear();
    uint32_t skipped = 0;
    auto add = [&](const DrawItem& item, uint8_t mask, uint32_t extraFlags = 0) {
        const GpuMesh* m = item.mesh;
        const bool glow = mask == 32;   // additive pieces: light that reflections add up along their rays (rtreflect rayGlowAlong)
        if (!m || m->lines || !m->vertices || !m->indices || m->vertexCount == 0 || m->indexCount < 3) return;
        if (item.sky || item.skyForward || item.ghost) return;
        if (!glow && (item.translucent || item.additive)) return;
        // Skinned pieces: their slot's posed copy and refitted bottom level (skinForRays).
        gpu::AccelerationStructure* skinnedBottom = nullptr;
        gpu::Buffer* skinnedVertices = nullptr;
        if (item.skinVertices) {
            auto s = raySkinOf_.find(&item);
            if (s == raySkinOf_.end()) return;
            const RaySkinSlot& slot = raySkins_[s->second];
            if (!gpu::AccelerationStructureBuilt(slot.bottom)) return;
            skinnedBottom = slot.bottom;
            skinnedVertices = slot.posed;
        }
        const RayMeshKey key{m->vertices, m->indices};
        auto it = skinnedBottom ? rayMeshes_.end() : rayMeshes_.find(key);
        if (it != rayMeshes_.end() && (it->second.vertexCount != m->vertexCount || it->second.indexCount != m->indexCount)) {
            // The same buffers with other counts: the structure no longer matches what the shaders read. Not expected (meshes are never
            // updated in place) - logged, and this draw left out of the ray scene.
            if (rayMismatchReports_ < 20) {
                ++rayMismatchReports_;
                std::printf("[rt] mesh changed under its structure: %u -> %u vertices, %u -> %u indices (left out)\n", it->second.vertexCount,
                            m->vertexCount, it->second.indexCount, m->indexCount);
                std::fflush(stdout);
            }
            return;
        }
        if (!skinnedBottom && it == rayMeshes_.end()) {
            if (triangles >= kTrianglesPerFrame) {
                ++skipped;
                return;
            }
            gpu::BottomLevelGeometry g = {};
            g.vertices = m->vertices;
            g.vertexOffset = uint32_t(offsetof(MeshVertex, positionX));
            g.vertexStride = uint32_t(sizeof(MeshVertex));
            g.vertexCount = m->vertexCount;
            g.indices = m->indices;
            g.firstIndex = 0;
            g.indexCount = m->indexCount;
            g.opaque = true;
            gpu::AccelerationStructure* bottom = gpu::CreateBottomLevel(device_, &g, 1);
            it = rayMeshes_.emplace(key, RayMesh{bottom, m->vertexCount, m->indexCount}).first;   // null (not buildable) is remembered too
            if (bottom) {
                rayPending_.push_back(bottom);
                rayBottomBytes_ += gpu::AccelerationStructureBytes(bottom);
                triangles += m->indexCount / 3;
            }
        }
        gpu::AccelerationStructure* bottom = skinnedBottom ? skinnedBottom : it->second.bottom;
        if (!bottom) return;
        gpu::AccelerationInstance instance = {};
        const Vec4f* rows[3] = {&item.model.row0, &item.model.row1, &item.model.row2};
        for (int r = 0; r < 3; ++r) {
            instance.transform[r][0] = rows[r]->x;
            instance.transform[r][1] = rows[r]->y;
            instance.transform[r][2] = rows[r]->z;
            instance.transform[r][3] = rows[r]->w;
        }
        instance.bottom = bottom;
        instance.mask = mask;
        // Faces as the shadow passes cull them: back faces culled (PalGlobalEffect's CCW) unless the piece is two-sided; terrain
        // both sides (the local shadow passes draw it two-sided).
        instance.flags = item.terrain || item.twoSided || !cullBackFaces ? gpu::INSTANCE_CULL_DISABLE : 0;
        instance.customIndex = uint32_t(rayInstances_.size());
        // What a shadow ray needs to test a candidate (rtshadows.hlsli): alpha cut-outs as the sun shadow pass cuts them (the diffuse
        // texture's alpha on UV set 0 below shadowCut), terrain holes as psShadow (vertex alpha < 0.5). Either makes the instance
        // non-opaque, so its hits go through the shader.
        RayInstanceInfo info = {};
        const uint64_t vertices = gpu::BufferDeviceAddress(device_, skinnedVertices ? skinnedVertices : m->vertices),
                       indices = gpu::BufferDeviceAddress(device_, m->indices);
        info.vertices[0] = uint32_t(vertices);
        info.vertices[1] = uint32_t(vertices >> 32);
        info.indices[0] = uint32_t(indices);
        info.indices[1] = uint32_t(indices >> 32);
        info.vertexCount = skinnedVertices ? raySkins_[raySkinOf_[&item]].vertexCount : m->vertexCount;
        info.indexCount = m->indexCount;
        // Every textured piece's diffuse texture (reflections shade their hits with it); bit 2 textured, 3 terrain, 4 unlit.
        if (!item.terrain && item.texture) {
            auto t = rayTextureIndex_.find(item.texture);
            if (t == rayTextureIndex_.end() && rayTextures_.size() < kRayTextureTable) {
                t = rayTextureIndex_.emplace(item.texture, uint32_t(rayTextures_.size())).first;
                rayTextures_.push_back(item.texture);
            }
            if (t != rayTextureIndex_.end()) {
                info.texture = t->second;
                info.flags |= 4u;
                if (item.shadowCut > 0.0f) {
                    info.cut = item.shadowCut;
                    info.flags |= 1u;
                }
            }
        }
        if (item.terrain) {
            info.flags |= 8u;
            if (!rayTerrain_) rayTerrain_ = item.terrain;
        }
        if (!item.lit) info.flags |= 16u;
        if (item.hue.w > 0.5f) {
            auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
            info.hue = byte(item.hue.x) | byte(item.hue.y) << 8 | byte(item.hue.z) << 16 | (item.hue.w > 1.5f ? 2u : 1u) << 24;
        }
        if (item.terrain && m->holes) info.flags |= 2u;
        info.flags |= extraFlags;
        // Glow maps (UV set 1, added after lighting as the scene shader's glowTexture): what a bounce or reflection ray that hits the
        // piece sees it give off.
        if (!item.terrain && item.glow && item.glow != black_ && !glow) {
            auto t = rayTextureIndex_.find(item.glow);
            if (t == rayTextureIndex_.end() && rayTextures_.size() < kRayTextureTable) {
                t = rayTextureIndex_.emplace(item.glow, uint32_t(rayTextures_.size())).first;
                rayTextures_.push_back(item.glow);
            }
            if (t != rayTextureIndex_.end()) info.glow = t->second + 1u;
        }
        if (info.flags & 3u) instance.flags |= gpu::INSTANCE_FORCE_NO_OPAQUE;
        if (glow) {
            instance.flags = gpu::INSTANCE_CULL_DISABLE | gpu::INSTANCE_FORCE_NO_OPAQUE;
            // The glow's strength (rtreflect rayGlowAlong, in the cut field): the draw's alpha (MatDiffuse.a and the distance fade);
            // aniso shells (holograms, force fields) a quarter of it - they glow by their facing ramp, mostly at their edges, which
            // the rays do not model (UNVERIFIED stand-in).
            info.cut = std::max(item.tint.w, 0.0f) * (item.aniso ? 0.25f : 1.0f);
        }
        rayInfos_.push_back(info);
        rayInstances_.push_back(instance);
    };
    // Mask bits: 1 opaque pieces, 2 alpha-tested pieces, 4 terrain, 8 drawn only into the sun shadow map, 16 drawn but casting no
    // shadow (not lit or not castsShadow - left out of the sun map too). Shadow rays test 1 - 8, the ray view everything.
    for (const DrawItem& item : draws_)
        add(item, !item.terrain && (!item.lit || !item.castsShadow) ? 16 : item.terrain ? 4 : item.alphaTest ? 2 : 1);
    for (const DrawItem& item : shadowOnlyDraws_) add(item, !item.lit || !item.castsShadow ? 16 : 8);
    if (rayReflections_ || rayBounce_)
        for (const DrawItem& item : additiveDraws_) add(item, 32);
    for (gpu::AccelerationStructure* b : rayParticleBottoms_) gpu::ReleaseAccelerationStructure(device_, b);   // last frame's (deferred)
    rayParticleBottoms_.clear();
    if ((rayReflections_ || rayBounce_) && particleBuffer_ && !particleVertices_.empty()) {
        const uint32_t vertexCount = uint32_t(particleVertices_.size());
        if (vertexCount > rayParticleIndexCapacity_) {
            if (rayParticleIndices_) gpu::ReleaseBuffer(device_, rayParticleIndices_);
            rayParticleIndexCapacity_ = std::max<uint32_t>(particleCapacity_, vertexCount);
            gpu::BufferCreateInfo info = {};
            info.usage = gpu::BUFFERUSAGE_INDEX | gpu::BUFFERUSAGE_ACCELERATION_INPUT;
            info.size = rayParticleIndexCapacity_ * 4u;
            rayParticleIndices_ = gpu::CreateBuffer(device_, &info);
            gpu::TransferBufferCreateInfo transferInfo = {};
            transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
            transferInfo.size = info.size;
            gpu::TransferBuffer* transfer = gpu::CreateTransferBuffer(device_, &transferInfo);
            if (!rayParticleIndices_ || !transfer) fail("ray particle indices");
            auto* mapped = static_cast<uint32_t*>(gpu::MapTransferBuffer(device_, transfer, false));
            for (uint32_t i = 0; i < rayParticleIndexCapacity_; ++i) mapped[i] = i;
            gpu::UnmapTransferBuffer(device_, transfer);
            gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
            gpu::TransferBufferLocation source = {};
            source.transfer_buffer = transfer;
            gpu::BufferRegion destination = {};
            destination.buffer = rayParticleIndices_;
            destination.size = info.size;
            gpu::UploadToBuffer(copy, &source, &destination, false);
            gpu::EndCopyPass(copy);
            gpu::ReleaseTransferBuffer(device_, transfer);
        }
        const uint64_t vertexAddress = gpu::BufferDeviceAddress(device_, particleBuffer_),
                       indexAddress = gpu::BufferDeviceAddress(device_, rayParticleIndices_);
        for (const ParticleBatch& batch : particleBatches_) {
            // Additive quads (blend 0) of glow groups only: other particles (smoke, haze) stay out of the ray scene.
            if (batch.glowGroup == 0 || batch.blendType != 0 || batch.sky || batch.count < 3) continue;
            const uint32_t count = batch.count - batch.count % 3u;
            gpu::BottomLevelGeometry g = {};
            g.vertices = particleBuffer_;
            g.vertexOffset = uint32_t(offsetof(MeshVertex, positionX));
            g.vertexStride = uint32_t(sizeof(MeshVertex));
            g.vertexCount = vertexCount;
            g.indices = rayParticleIndices_;
            g.firstIndex = batch.first;
            g.indexCount = count;
            g.opaque = false;
            gpu::AccelerationStructure* bottom = gpu::CreateBottomLevel(device_, &g, 1);
            if (!bottom) continue;
            rayParticleBottoms_.push_back(bottom);
            rayPending_.push_back(bottom);
            gpu::AccelerationInstance instance = {};
            instance.transform[0][0] = instance.transform[1][1] = instance.transform[2][2] = 1.0f;
            instance.bottom = bottom;
            instance.mask = 32;
            instance.flags = gpu::INSTANCE_CULL_DISABLE | gpu::INSTANCE_FORCE_NO_OPAQUE;
            instance.customIndex = uint32_t(rayInstances_.size());
            RayInstanceInfo info = {};
            info.vertices[0] = uint32_t(vertexAddress);
            info.vertices[1] = uint32_t(vertexAddress >> 32);
            const uint64_t indices = indexAddress + uint64_t(batch.first) * 4u;
            info.indices[0] = uint32_t(indices);
            info.indices[1] = uint32_t(indices >> 32);
            info.vertexCount = vertexCount;
            info.indexCount = count;
            info.cut = 1.0f;
            info.flags = 64u;   // particle shading in rayGlowAlong: texture x vertex colour, alpha once
            auto t = rayTextureIndex_.find(batch.texture);
            if (t == rayTextureIndex_.end() && rayTextures_.size() < kRayTextureTable) {
                t = rayTextureIndex_.emplace(batch.texture, uint32_t(rayTextures_.size())).first;
                rayTextures_.push_back(batch.texture);
            }
            if (t != rayTextureIndex_.end()) {
                info.texture = t->second;
                info.flags |= 4u;
            }
            rayInfos_.push_back(info);
            rayInstances_.push_back(instance);
        }
    }
    // Lava (TRLava, the water phase) as a light source: mask 64 - seen by the bounce and reflection rays (rayTraceNearest), never
    // blocking shadow or sky rays; flag 32: rtreflect rayShadeHit returns its displayed colour as emitted light - lerp(diffuse, emissive,
    // vertex alpha) as PS_LavaCompiled, without the volume map's (volume - 0.5) x 2 and the decal; texture animation left out (OpenRasa deviation:
    // the game's lava lights nothing, its glow is placed lights).
    if (rayBounce_ || rayReflections_)
        for (const WaterItem& w : waterDraws_) {
            if (!w.material.lava || !w.material.diffuse) continue;
            DrawItem item{};
            item.mesh = w.mesh;
            item.model = w.model;
            item.tint = Vec4f{1, 1, 1, 1};
            item.lit = true;
            item.texture = w.material.diffuse;
            item.glow = black_;
            item.twoSided = true;
            const size_t before = rayInfos_.size();
            add(item, 64, 32u);
            // The emissive texture (lerped in by vertex alpha, UV set 1 - LavaTec's EmissiveTexCoord) in the hue field: its table index
            // + 1 (0: none, the diffuse alone).
            gpu::Texture* emissive = w.material.normalMap;
            if (rayInfos_.size() > before && emissive) {
                auto t = rayTextureIndex_.find(emissive);
                if (t == rayTextureIndex_.end() && rayTextures_.size() < kRayTextureTable) {
                    t = rayTextureIndex_.emplace(emissive, uint32_t(rayTextures_.size())).first;
                    rayTextures_.push_back(emissive);
                }
                if (t != rayTextureIndex_.end()) rayInfos_.back().hue = t->second + 1u;
            }
        }
    const uint64_t t1 = SDL_GetTicksNS();
    if (!rayPending_.empty()) {
        gpu::BuildBottomLevels(commands, rayPending_.data(), uint32_t(rayPending_.size()));
        rayPending_.clear();
    }
    gpuMark(commands, kGpuRayBottom);
    const uint64_t t2 = SDL_GetTicksNS();
    gpu::BuildTopLevel(commands, rayTop_, rayInstances_.data(), uint32_t(rayInstances_.size()));
    const uint64_t t3 = SDL_GetTicksNS();
    rayTimes_[0] += double(t1 - t0) / 1e6;
    rayTimes_[1] += double(t2 - t1) / 1e6;
    rayTimes_[2] += double(t3 - t2) / 1e6;
    ++rayTimedFrames_;
    if (rayStats_ && (rayFrame_ % 300 == 1 || triangles > 0)) {
        const double n = double(std::max<uint64_t>(rayTimedFrames_, 1));
        std::printf("[rt] frame %llu: %zu instances, %zu meshes (%.1f MB), top %.1f MB, %llu new triangles, %u deferred; mean ms: instances "
                    "%.3f, bottom builds %.3f, top build %.3f, upload %.3f; skinned %zu, posed this frame %u, glow emitters %u\n",
                    (unsigned long long)rayFrame_, rayInstances_.size(), rayMeshes_.size(), double(rayBottomBytes_) / 1048576.0,
                    double(gpu::AccelerationStructureBytes(rayTop_)) / 1048576.0, (unsigned long long)triangles, skipped,
                    rayTimes_[0] / n, rayTimes_[1] / n, rayTimes_[2] / n, rayTimes_[3] / n, raySkinOf_.size(), raySkinJobs_, rayGlowEmitters_);
        std::fflush(stdout);
        rayTimes_[0] = rayTimes_[1] = rayTimes_[2] = rayTimes_[3] = 0;
        rayTimedFrames_ = 0;
    }
}

void VulkanRenderer::dropRaySkinSlot(RaySkinSlot& slot) {
    if (slot.bottom) gpu::ReleaseAccelerationStructure(device_, slot.bottom);
    if (slot.posed) gpu::ReleaseBuffer(device_, slot.posed);
    slot = RaySkinSlot{};
}

// Skinned draws into the ray scene: a slot per draw (matched by buffers and nearest position), its posed copy written by rtskin.hlsl
// with the frame's bones, its bottom level refitted.
void VulkanRenderer::skinForRays(gpu::CommandBuffer* commands) {
    raySkinOf_.clear();
    raySkinJobs_ = 0;
    static const bool noSkin = devEnv("OPENRASA_RTNOSKIN") != nullptr;   // diagnostic: characters left out of the ray scene
    if (!raySkinPipeline_ || noSkin) return;
    struct Job {
        const DrawItem* item;
        size_t slot;
    };
    std::vector<Job> jobs;
    for (const std::vector<DrawItem>* list : {&draws_, &shadowOnlyDraws_})
        for (const DrawItem& item : *list) {
            const GpuMesh* m = item.mesh;
            if (!item.skinVertices || !m || m->lines || !m->vertices || !m->indices || m->vertexCount == 0 || m->indexCount < 3) continue;
            if (item.translucent || item.additive || item.sky || item.skyForward || item.ghost) continue;
            const float x = item.model.row0.w, y = item.model.row1.w, z = item.model.row2.w;
            // Only within 60 m of the camera (each piece is a skinning dispatch and a refit a frame; beyond that their shadows and
            // reflections are a few pixels). The 400 m out-of-view caster range would bring in every NPC's pieces around.
            const float cx = x - cameraPosition_.x, cy = y - cameraPosition_.y, cz = z - cameraPosition_.z;
            const float cameraDistance2 = cx * cx + cy * cy + cz * cz;
            if (cameraDistance2 > 60.0f * 60.0f) continue;
            size_t best = raySkins_.size();
            float bestDistance = 1e30f;
            size_t freeSlot = raySkins_.size();
            for (size_t k = 0; k < raySkins_.size(); ++k) {
                const RaySkinSlot& s = raySkins_[k];
                if (!s.posed) {
                    if (freeSlot == raySkins_.size()) freeSlot = k;
                    continue;
                }
                if (s.usedFrame == rayFrame_ || s.vertices != m->vertices || s.skin != item.skinVertices || s.indices != m->indices ||
                    s.vertexCount != m->vertexCount || s.indexCount != m->indexCount)
                    continue;
                const float d = (s.x - x) * (s.x - x) + (s.y - y) * (s.y - y) + (s.z - z) * (s.z - z);
                if (d < bestDistance) {
                    bestDistance = d;
                    best = k;
                }
            }
            if (best == raySkins_.size()) {
                RaySkinSlot slot;
                slot.vertices = m->vertices;
                slot.indices = m->indices;
                slot.skin = item.skinVertices;
                slot.vertexCount = m->vertexCount;
                slot.indexCount = m->indexCount;
                gpu::BufferCreateInfo info = {};
                info.usage = gpu::BUFFERUSAGE_COMPUTE_STORAGE_WRITE | gpu::BUFFERUSAGE_ACCELERATION_INPUT;
                info.size = m->vertexCount * uint32_t(sizeof(MeshVertex));
                slot.posed = gpu::CreateBuffer(device_, &info);
                if (!slot.posed) continue;
                gpu::BottomLevelGeometry g = {};
                g.vertices = slot.posed;
                g.vertexOffset = uint32_t(offsetof(MeshVertex, positionX));
                g.vertexStride = uint32_t(sizeof(MeshVertex));
                g.vertexCount = m->vertexCount;
                g.indices = m->indices;
                g.indexCount = m->indexCount;
                g.opaque = true;
                slot.bottom = gpu::CreateDynamicBottomLevel(device_, &g, 1);
                if (!slot.bottom) {
                    gpu::ReleaseBuffer(device_, slot.posed);
                    continue;
                }
                if (freeSlot < raySkins_.size()) {
                    raySkins_[freeSlot] = slot;
                    best = freeSlot;
                } else {
                    raySkins_.push_back(slot);
                    best = raySkins_.size() - 1;
                }
            }
            RaySkinSlot& slot = raySkins_[best];
            const bool fresh = slot.usedFrame == 0;
            slot.usedFrame = rayFrame_;
            slot.x = x;
            slot.y = y;
            slot.z = z;
            raySkinOf_[&item] = best;
            // Beyond 25 m posed every second frame (the slot keeps its last pose and structure in between).
            if (fresh || cameraDistance2 <= 25.0f * 25.0f || ((rayFrame_ + best) & 1) == 0) jobs.push_back(Job{&item, best});
        }
    // Slots unused for a while go (their memory: a posed copy and a structure each).
    for (RaySkinSlot& slot : raySkins_)
        if (slot.posed && slot.usedFrame + 300 < rayFrame_) dropRaySkinSlot(slot);
    if (jobs.empty() || !boneBuffer_) return;
    struct SkinUniforms {
        uint32_t source[2], skin[2], target[2], bones[2];
        uint32_t boneBase, vertexCount, skinNormals, boneRows;   // boneRows: rows in the bone buffer (reads beyond are left out)
    };
    const uint64_t bones = gpu::BufferDeviceAddress(device_, boneBuffer_);
    gpu::ComputePass* pass = gpu::BeginComputePass(commands, nullptr, 0, nullptr, 0);
    gpu::BindComputePipeline(pass, raySkinPipeline_);
    std::vector<gpu::AccelerationStructure*> refits;
    for (const Job& job : jobs) {
        const RaySkinSlot& slot = raySkins_[job.slot];
        const uint64_t source = gpu::BufferDeviceAddress(device_, slot.vertices), skin = gpu::BufferDeviceAddress(device_, slot.skin),
                       target = gpu::BufferDeviceAddress(device_, slot.posed);
        if (!source || !skin || !target || !bones) continue;
        SkinUniforms u{{uint32_t(source), uint32_t(source >> 32)}, {uint32_t(skin), uint32_t(skin >> 32)},
                       {uint32_t(target), uint32_t(target >> 32)}, {uint32_t(bones), uint32_t(bones >> 32)},
                       job.item->boneBase, slot.vertexCount, job.item->skinNormals ? 1u : 0u, uint32_t(bones_.size())};
        gpu::PushComputeUniformData(commands, 0, &u, sizeof u);
        gpu::DispatchCompute(pass, (slot.vertexCount + 63) / 64, 1, 1);
        refits.push_back(slot.bottom);
    }
    gpu::EndComputePass(pass);
    if (!refits.empty()) gpu::RefitBottomLevels(commands, refits.data(), uint32_t(refits.size()));
    raySkinJobs_ = uint32_t(refits.size());
}

// The frame's RayInstanceInfo entries into a storage buffer (grown as needed; at least one entry so there is always one to bind).
void VulkanRenderer::uploadRayInfos(gpu::CommandBuffer* commands) {
    const uint64_t t0 = SDL_GetTicksNS();
    struct Timer {
        double& sum;
        uint64_t start;
        ~Timer() { sum += double(SDL_GetTicksNS() - start) / 1e6; }
    } timer{rayTimes_[3], t0};
    const uint32_t count = std::max<uint32_t>(1, uint32_t(rayInfos_.size()));
    if (count > rayInfoCapacity_) {
        if (rayInfoBuffer_) gpu::ReleaseBuffer(device_, rayInfoBuffer_);
        if (rayInfoTransfer_) gpu::ReleaseTransferBuffer(device_, rayInfoTransfer_);
        rayInfoCapacity_ = std::max<uint32_t>(1024, count + count / 2);
        const uint32_t bytes = rayInfoCapacity_ * uint32_t(sizeof(RayInstanceInfo));
        gpu::BufferCreateInfo info = {};
        info.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = bytes;
        rayInfoBuffer_ = gpu::CreateBuffer(device_, &info);
        gpu::TransferBufferCreateInfo transferInfo = {};
        transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = bytes;
        rayInfoTransfer_ = gpu::CreateTransferBuffer(device_, &transferInfo);
        if (!rayInfoBuffer_ || !rayInfoTransfer_) fail("ray instance buffers");
    }
    {
        // rayFrameData: [0] x shadows, y reflections, z metres a pixel covers at 1 m (2 / (projection y scale x height): the
        // view-projection's second row has length P11, its view rotation rows being unit), w terrain bound; [1] grid; [2] grid size;
        // [3 ..] scales.
        Vec4f* f = static_cast<Vec4f*>(gpu::MapTransferBuffer(device_, rayFrameTransfer_, true));
        std::memset(f, 0, kRayFrameEntries * sizeof(Vec4f));
        const Vec4f& r1 = viewProjection_.row1;
        const float p11 = std::sqrt(r1.x * r1.x + r1.y * r1.y + r1.z * r1.z);
        static const bool reflectDebug = devEnv("OPENRASA_RTREFLECTDEBUG") != nullptr;   // reflections only (rtreflect)
        f[0] = Vec4f{rayShadowsFrame_ ? 1.0f : 0.0f, rayReflectionsFrame_ ? (reflectDebug ? 2.0f : 1.0f) : 0.0f, p11 > 0.0f ? 2.0f / (p11 * float(height_)) : 0.001f,
                     rayTerrain_ ? 1.0f : 0.0f};
        if (const TerrainMaterial* t = rayTerrain_) {
            f[1] = Vec4f{t->originX, t->originZ, t->inverseSpacing, 0};
            f[2] = Vec4f{float(t->columns), float(t->rows), 1.0f / float(std::max<uint32_t>(t->columns, 1)), 1.0f / float(std::max<uint32_t>(t->rows, 1))};
            for (size_t k = 0; k < t->scales.size() && k < 128; ++k) (&f[3].x)[k] = t->scales[k];
        }
        static const float alphaDebug = devEnv("OPENRASA_RTALPHADEBUG") ? float(SDL_atoi(devEnv("OPENRASA_RTALPHADEBUG"))) : 0.0f;
        f[35] = Vec4f{rayGlossy_ ? 1.0f : 0.0f, alphaDebug, raySkyFrame_ ? 1.0f : 0.0f, rayGlowFrame_ ? 1.0f : 0.0f};   // y: diagnostic, 1 cut-outs never block, 2 always block, 3 every instance opaque (rtshadows.hlsli rayDebugFlags); z sky occlusion; w glow as light
        rayGlowEmitters_ = rayGlowFrame_ ? gatherGlowEmitters(f + 37, kRayGlowEmitters) : 0;
        if (!rayGlowFrame_) {
            rayEmitterList_.clear();
            rayEmitterKeys_.clear();
            rayEmitterRemap_.clear();
        }
        {
            // ReSTIR's emitter buffer (grown as needed; read by address) and its entry: address bits, count, on.
            // 12 floats an emitter, then the remap table (one uint each, in 48-byte units rounded up).
            const size_t areaBytes = rayEmitterArea_.empty() ? 0 : ((rayEmitterList_.size() * 4 + rayEmitterRemap_.size() * 4 + 15) / 16) * 16 +
                                                                   rayEmitterArea_.size() * 4;
            const uint32_t entries = std::max<uint32_t>(1, std::max(uint32_t(rayEmitterList_.size() / 12 + (rayEmitterRemap_.size() + 11) / 12),
                                                                    uint32_t((areaBytes + 47) / 48)));
            if (entries > rayEmitterCapacity_) {
                if (rayEmitterBuffer_) gpu::ReleaseBuffer(device_, rayEmitterBuffer_);
                if (rayEmitterTransfer_) gpu::ReleaseTransferBuffer(device_, rayEmitterTransfer_);
                rayEmitterCapacity_ = std::max<uint32_t>(256, entries + entries / 2);
                gpu::BufferCreateInfo info = {};
                info.usage = gpu::BUFFERUSAGE_GRAPHICS_STORAGE_READ | gpu::BUFFERUSAGE_ACCELERATION_INPUT;   // the input flag gives it an address
                info.size = rayEmitterCapacity_ * 48u;
                rayEmitterBuffer_ = gpu::CreateBuffer(device_, &info);
                gpu::TransferBufferCreateInfo transferInfo = {};
                transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
                transferInfo.size = info.size;
                rayEmitterTransfer_ = gpu::CreateTransferBuffer(device_, &transferInfo);
                if (!rayEmitterBuffer_ || !rayEmitterTransfer_) fail("ray emitter buffers");
            }
            const uint64_t address = gpu::BufferDeviceAddress(device_, rayEmitterBuffer_);
            Vec4f& e = f[kRayAccumEntries + 6];
            e.x = float(uint32_t(address & 0xFFFFFFu));
            e.y = float(uint32_t((address >> 24) & 0xFFFFFFu));
            e.z = float(uint32_t((address >> 48) & 0xFFFFu));
            e.w = float(rayEmitterList_.size() / 12);
            const bool usable = address != 0 && (address & 3u) == 0 && address < (uint64_t(1) << 64 - 8);
            // z: glass's reflectance face-on (rtreflect.hlsli rayReflect): 0.25 - real glass's 0.04 read as barely reflecting, user report at
            // Purgas Station's control room.
            constexpr float glassF0 = 0.25f;
            f[kRayAccumEntries + 7] = Vec4f{rayRestirFrame_ && usable && !rayEmitterList_.empty() ? 1.0f : 0.0f, float(rayEmitterRemap_.size()), glassF0, 0};
        }
        // w: blurred reflections traced by the accumulation pass, blended over frames and filtered (rtaccum.hlsli; without the
        // accumulation pass the composite traces them, two rays a pixel).
        f[kRayAccumEntries + 7].w = rayGlossyAccumFrame_ ? 1.0f : 0.0f;
        static const bool glowDebugEnv = devEnv("OPENRASA_RTGLOWDEBUG") != nullptr;   // the glow light alone (the composite)
        static const bool bounceDebugEnv = devEnv("OPENRASA_RTBOUNCEDEBUG") != nullptr;   // the bounced light alone (the composite)
        const bool glowDebug = glowDebugEnv || rayLightView_ == 1;     // /dl_showglowlight
        const bool bounceDebug = bounceDebugEnv || rayLightView_ == 2;   // /dl_showbouncelight
        // Emitted light as the bounce sees it (lava, glow maps, additive glow pieces) x 8.
        constexpr float lavaScale = 8.0f;
        constexpr bool multiBounce = true;   // more bounces through the previous frame's bounce light
        f[36] = Vec4f{float(rayGlowEmitters_), bounceDebug && rayBounceFrame_ ? 2.0f : glowDebug && rayGlowFrame_ ? 1.0f : 0.0f, lavaScale,
                      multiBounce ? 1.0f : 0.0f};
        // The accumulation pass (rtaccum.hlsli): the previous frame's view-projection and eye (w: the history is usable), the frame
        // number and what to trace.
        const bool history = rayAccumValid_ && rayAccumLastFrame_ + 1 == rayFrame_;
        const Mat4& previous = history ? rayPreviousViewProjection_ : viewProjection_;
        {
            const Mat4 inversePrevious = inverse(previous);
            f[kRayAccumEntries + 8] = inversePrevious.row0;
            f[kRayAccumEntries + 9] = inversePrevious.row1;
            f[kRayAccumEntries + 10] = inversePrevious.row2;
            f[kRayAccumEntries + 11] = inversePrevious.row3;
        }
        f[kRayAccumEntries] = previous.row0;
        f[kRayAccumEntries + 1] = previous.row1;
        f[kRayAccumEntries + 2] = previous.row2;
        f[kRayAccumEntries + 3] = previous.row3;
        f[kRayAccumEntries + 4] = Vec4f{rayPreviousCamera_.x, rayPreviousCamera_.y, rayPreviousCamera_.z, history ? 1.0f : 0.0f};
        f[kRayAccumEntries + 5] = Vec4f{float(rayAccumFrameNumber_ % 1024u), rayShadowsFrame_ ? 1.0f : 0.0f, raySkyFrame_ ? 1.0f : 0.0f,
                                        rayBounceFrame_ ? 1.0f : 0.0f};
        // 4 sun and 2 sky rays at every level (the fewer the rays, the more leaves and the sky under canopies ripple).
        // OPENRASA_RTSUNRAYS=1..4 (diagnostic): the sun's rays a pixel for one run, whatever the level.
        static const float sunRays = devEnv("OPENRASA_RTSUNRAYS") ? float(std::clamp(SDL_atoi(devEnv("OPENRASA_RTSUNRAYS")), 1, 4)) : 4.0f;
        // z: the quality's reductions (rtshadows.hlsli rayReduction): 0 high, 1 medium, 2 low.
        // w: OPENRASA_RTWATERDEBUG (diagnostic) - the ray-traced water shows 1 its reflected share (Fresnel), 2 the reflected colour,
        // 3 its colour without the reflection.
        static const float waterDebug = devEnv("OPENRASA_RTWATERDEBUG") ? float(SDL_atoi(devEnv("OPENRASA_RTWATERDEBUG"))) : 0.0f;
        f[kRayAccumEntries + 12] = Vec4f{sunRays, 2.0f, float(2 - rayQuality_), waterDebug};
        gpu::UnmapTransferBuffer(device_, rayFrameTransfer_);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TransferBufferLocation source = {};
        source.transfer_buffer = rayFrameTransfer_;
        gpu::BufferRegion destination = {};
        destination.buffer = rayFrameBuffer_;
        destination.size = kRayFrameEntries * sizeof(Vec4f);
        gpu::UploadToBuffer(copy, &source, &destination, true);
        gpu::EndCopyPass(copy);
    }
    if (!rayEmitterList_.empty() && rayEmitterBuffer_) {
        const uint32_t listBytes = uint32_t(rayEmitterList_.size() * sizeof(float));
        const uint32_t tableBytes = listBytes + uint32_t(rayEmitterRemap_.size() * sizeof(uint32_t));
        const uint32_t areaStart = ((tableBytes + 15u) / 16u) * 16u;
        const uint32_t emitterBytes = rayEmitterArea_.empty() ? tableBytes : areaStart + uint32_t(rayEmitterArea_.size() * sizeof(float));
        auto* e = static_cast<uint8_t*>(gpu::MapTransferBuffer(device_, rayEmitterTransfer_, true));
        std::memcpy(e, rayEmitterList_.data(), listBytes);
        if (!rayEmitterRemap_.empty()) std::memcpy(e + listBytes, rayEmitterRemap_.data(), rayEmitterRemap_.size() * sizeof(uint32_t));
        if (!rayEmitterArea_.empty()) std::memcpy(e + areaStart, rayEmitterArea_.data(), rayEmitterArea_.size() * sizeof(float));
        gpu::UnmapTransferBuffer(device_, rayEmitterTransfer_);
        gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
        gpu::TransferBufferLocation source = {};
        source.transfer_buffer = rayEmitterTransfer_;
        gpu::BufferRegion destination = {};
        destination.buffer = rayEmitterBuffer_;
        destination.size = emitterBytes;
        gpu::UploadToBuffer(copy, &source, &destination, true);
        gpu::EndCopyPass(copy);
    }
    const uint32_t bytes = count * uint32_t(sizeof(RayInstanceInfo));
    auto* mapped = static_cast<RayInstanceInfo*>(gpu::MapTransferBuffer(device_, rayInfoTransfer_, true));
    if (rayInfos_.empty()) mapped[0] = RayInstanceInfo{};
    else std::memcpy(mapped, rayInfos_.data(), bytes);
    gpu::UnmapTransferBuffer(device_, rayInfoTransfer_);
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = rayInfoTransfer_;
    gpu::BufferRegion destination = {};
    destination.buffer = rayInfoBuffer_;
    destination.size = bytes;
    gpu::UploadToBuffer(copy, &source, &destination, true);
    gpu::EndCopyPass(copy);
}

// Glow as light (rtglow.hlsli): the frame's emitters - additive pieces, solid pieces with a glow map, additive particles in 2 m cells -
// as spheres with a power (average displayed colour x area; GpuTexture's textureAverage for the texture), the brightest `capacity` for
// the camera (power over the squared distance) written two entries each (centre + radius, power). Returns how many.
std::shared_ptr<const VulkanRenderer::GlowShape> VulkanRenderer::glowShape(const GpuMesh& mesh, const gpu::Texture* texture, int mode,
                                                                          const GlowLayers& layers) {
    if (!mesh.vertices || !texture) return nullptr;
    const std::shared_ptr<const TextureThumbnail> thumb = textureThumbnail(texture);
    if (!thumb || thumb->pixels.empty()) return nullptr;
    // The additive layers (a layer whose thumbnail is not known is left out).
    const std::shared_ptr<const TextureThumbnail> detailThumb = mode != 0 && layers.detail ? textureThumbnail(layers.detail) : nullptr;
    const std::shared_ptr<const TextureThumbnail> decalThumb = mode != 0 && layers.decal ? textureThumbnail(layers.decal) : nullptr;
    // A layer whose texture transform is not the identity: screens scroll their layers with material tracks (the command tent's map
    // table: its detail down the texture, its static decal across, once in 40 s), so where a triangle samples it now is not what it
    // shows over time - the shown colour is averaged over the layer moved through the texture (below).
    auto moved = [](const Vec4f& tu, const Vec4f& tv) {
        return !(tu.x == 1.0f && tu.y == 0.0f && tu.z == 0.0f && tv.x == 0.0f && tv.y == 1.0f && tv.z == 0.0f);
    };
    const bool moved0 = mode != 0 && moved(layers.t0u, layers.t0v);
    const bool moved1 = mode != 0 && layers.detail && moved(layers.t1u, layers.t1v);
    const bool moved2 = mode != 0 && layers.decal && moved(layers.t2u, layers.t2v);
    const bool scrolled = moved0 || moved1 || moved2;
    const GlowShapeKey key{mesh.vertices, thumb->serial, detailThumb ? detailThumb->serial : 0, decalThumb ? decalThumb->serial : 0,
                           mode + (scrolled ? 8 : 0)};
    std::shared_ptr<const GlowMeshData> data;
    {
        std::lock_guard<std::mutex> lock(glowShapeMutex_);
        auto it = glowShapes_.find(key);
        if (it != glowShapes_.end()) return it->second;
        auto m = glowMeshes_.find(mesh.vertices);
        if (m == glowMeshes_.end()) return nullptr;
        data = m->second;
    }
    // A thumbnail at (u, v): bilinear, wrapped, rows top down (as the samplers see it).
    auto sampleOf = [](const TextureThumbnail& img, float u, float v, float out[4]) {
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        const uint32_t tw = img.width, th = img.height;
        auto texel = [&](int x, int y) -> const tr::Rgba8& {
            x %= int(tw);
            y %= int(th);
            if (x < 0) x += int(tw);
            if (y < 0) y += int(th);
            return img.pixels[size_t(y) * tw + size_t(x)];
        };
        const float fx = u * float(tw) - 0.5f, fy = v * float(th) - 0.5f;
        if (!std::isfinite(fx) || !std::isfinite(fy) || std::abs(fx) > 1e7f || std::abs(fy) > 1e7f) return;
        const float x0f = std::floor(fx), y0f = std::floor(fy);
        const int x0 = int(x0f), y0 = int(y0f);
        const float ax = fx - x0f, ay = fy - y0f;
        const tr::Rgba8* t[4] = {&texel(x0, y0), &texel(x0 + 1, y0), &texel(x0, y0 + 1), &texel(x0 + 1, y0 + 1)};
        const float w[4] = {(1 - ax) * (1 - ay), ax * (1 - ay), (1 - ax) * ay, ax * ay};
        for (int k = 0; k < 4; ++k) {
            out[0] += w[k] * t[k]->red;
            out[1] += w[k] * t[k]->green;
            out[2] += w[k] * t[k]->blue;
            out[3] += w[k] * t[k]->alpha;
        }
        for (int k = 0; k < 4; ++k) out[k] /= 255.0f;
    };
    auto tc = [](const Vec4f& tu, const Vec4f& tv, float u, float v, float& ou, float& ov) {
        ou = tu.x * u + tu.y * v + tu.z;
        ov = tv.x * u + tv.y * v + tv.z;
    };
    // The moments a scrolled piece is averaged over: each moved layer shifted through the texture along the way it scrolls, as far as
    // the transform tells (its tracks are not known here): its offset mostly along u - shifted along u only, mostly along v - v only
    // (the map table: detail along v, decal along u), else both, by frac(i a / n) / frac(i b / n), a different (a, b) per layer so the
    // layers' shifts do not move together. Shifting a layer that scrolls one way also the other moves it off what it shows (the
    // table's picture slid into the empty half of its texture: a third of the light).
    constexpr int kMoments = 16;
    constexpr int kShift[3][2] = {{1, 5}, {3, 7}, {5, 3}};
    auto axesOf = [](const Vec4f& tu, const Vec4f& tv, bool& alongU, bool& alongV) {
        const float ou = std::abs(tu.z), ov = std::abs(tv.z);
        alongU = !(ov > 4.0f * ou);
        alongV = !(ou > 4.0f * ov);
    };
    bool along[3][2] = {};
    axesOf(layers.t0u, layers.t0v, along[0][0], along[0][1]);
    axesOf(layers.t1u, layers.t1v, along[1][0], along[1][1]);
    axesOf(layers.t2u, layers.t2v, along[2][0], along[2][1]);
    auto shiftOf = [&](int layer, int moment, float& du, float& dv) {
        du = along[layer][0] ? float((moment * kShift[layer][0]) % kMoments) / float(kMoments) : 0.0f;
        dv = along[layer][1] ? float((moment * kShift[layer][1]) % kMoments) / float(kMoments) : 0.0f;
    };
    // A point's shown colour for the mode (vc: the vertex colour rgba, 0..1). Additive pieces as their pixel shaders combine the
    // layers (PSAdditiveDetDecCompiled, vs2x_AnisoDetDec): lerp(diffuse + detail - 0.5, decal, decal.a), x diffuse alpha x vertex alpha.
    auto colourAt = [&](float u0, float v0, float u1, float v1, float u2, float v2, const float vc[4], float out[3]) {
        float s[4];
        if (mode == 0) {
            sampleOf(*thumb, u1, v1, s);
            out[0] = s[0];
            out[1] = s[1];
            out[2] = s[2];
            return;
        }
        out[0] = out[1] = out[2] = 0.0f;
        const int moments = scrolled ? kMoments : 1;
        for (int i = 0; i < moments; ++i) {
            float u, v, du = 0.0f, dv = 0.0f;
            tc(layers.t0u, layers.t0v, u0, v0, u, v);
            if (moved0) shiftOf(0, i, du, dv);
            sampleOf(*thumb, u + du, v + dv, s);
            float albedo[3] = {s[0], s[1], s[2]};
            const float alpha = s[3];
            if (detailThumb) {
                float d[4];
                tc(layers.t1u, layers.t1v, u1, v1, u, v);
                du = dv = 0.0f;
                if (moved1) shiftOf(1, i, du, dv);
                sampleOf(*detailThumb, u + du, v + dv, d);
                for (int k = 0; k < 3; ++k) albedo[k] += d[k] - 0.5f;
            }
            if (decalThumb) {
                float d[4];
                tc(layers.t2u, layers.t2v, u2, v2, u, v);
                du = dv = 0.0f;
                if (moved2) shiftOf(2, i, du, dv);
                sampleOf(*decalThumb, u + du, v + dv, d);
                for (int k = 0; k < 3; ++k) albedo[k] += (d[k] - albedo[k]) * d[3];
            }
            // Plain pieces (scene.hlsl anisoAdditive, options.w 2): saturate(albedo x (2 x vertex colour)^2 x alpha) x alpha, alpha =
            // diffuse.a x vertex.a (the draw's alpha is k); aniso shells: albedo x alpha (their facing term is the camera's, not modelled).
            const float a = alpha * vc[3];
            for (int k = 0; k < 3; ++k)
                out[k] += mode == 1 ? std::clamp(albedo[k] * 4.0f * vc[k] * vc[k] * a, 0.0f, 1.0f) * a : std::max(albedo[k], 0.0f) * a;
        }
        for (int k = 0; k < 3; ++k) out[k] /= float(moments);
    };
    struct Tri {
        float r, g, b, area;
        float cx, cy, cz;
        float lo[3], hi[3];
        float p[3][3];
    };
    std::vector<Tri> tris;
    float peak = 0.0f;
    const std::vector<GlowVertex>& vs = data->vertices;
    const std::vector<uint32_t>& is = data->indices;
    for (size_t i = 0; i + 2 < is.size(); i += 3) {
        if (is[i] >= vs.size() || is[i + 1] >= vs.size() || is[i + 2] >= vs.size()) continue;
        const GlowVertex* p[3] = {&vs[is[i]], &vs[is[i + 1]], &vs[is[i + 2]]};
        const float ax = p[1]->x - p[0]->x, ay = p[1]->y - p[0]->y, az = p[1]->z - p[0]->z;
        const float bx = p[2]->x - p[0]->x, by = p[2]->y - p[0]->y, bz = p[2]->z - p[0]->z;
        const float qx = ay * bz - az * by, qy = az * bx - ax * bz, qz = ax * by - ay * bx;
        const float area = 0.5f * std::sqrt(qx * qx + qy * qy + qz * qz);
        if (!(area > 0.0f)) continue;
        // The triangle's mean colour: its corners (1/6 each) and its centre (1/2).
        float vc[3][4];
        for (int k = 0; k < 3; ++k) {
            const uint32_t c = p[k]->colour;
            vc[k][0] = float(c & 0xFF) / 255.0f;
            vc[k][1] = float((c >> 8) & 0xFF) / 255.0f;
            vc[k][2] = float((c >> 16) & 0xFF) / 255.0f;
            vc[k][3] = float(c >> 24) / 255.0f;
        }
        float sum[3] = {0, 0, 0}, col[3];
        for (int k = 0; k < 3; ++k) {
            colourAt(p[k]->u0, p[k]->v0, p[k]->u1, p[k]->v1, p[k]->u2, p[k]->v2, vc[k], col);
            for (int j = 0; j < 3; ++j) sum[j] += col[j] / 6.0f;
        }
        float vm[4];
        for (int j = 0; j < 4; ++j) vm[j] = (vc[0][j] + vc[1][j] + vc[2][j]) / 3.0f;
        colourAt((p[0]->u0 + p[1]->u0 + p[2]->u0) / 3.0f, (p[0]->v0 + p[1]->v0 + p[2]->v0) / 3.0f, (p[0]->u1 + p[1]->u1 + p[2]->u1) / 3.0f,
                 (p[0]->v1 + p[1]->v1 + p[2]->v1) / 3.0f, (p[0]->u2 + p[1]->u2 + p[2]->u2) / 3.0f, (p[0]->v2 + p[1]->v2 + p[2]->v2) / 3.0f, vm,
                 col);
        for (int j = 0; j < 3; ++j) sum[j] += col[j] * 0.5f;
        const float strongest = std::max(sum[0], std::max(sum[1], sum[2]));
        if (!(strongest > 0.0f)) continue;
        peak = std::max(peak, strongest);
        Tri t{sum[0] * area, sum[1] * area, sum[2] * area, area, (p[0]->x + p[1]->x + p[2]->x) / 3.0f, (p[0]->y + p[1]->y + p[2]->y) / 3.0f,
              (p[0]->z + p[1]->z + p[2]->z) / 3.0f, {}, {}};
        t.lo[0] = std::min(p[0]->x, std::min(p[1]->x, p[2]->x));
        t.hi[0] = std::max(p[0]->x, std::max(p[1]->x, p[2]->x));
        t.lo[1] = std::min(p[0]->y, std::min(p[1]->y, p[2]->y));
        t.hi[1] = std::max(p[0]->y, std::max(p[1]->y, p[2]->y));
        t.lo[2] = std::min(p[0]->z, std::min(p[1]->z, p[2]->z));
        t.hi[2] = std::max(p[0]->z, std::max(p[1]->z, p[2]->z));
        for (int k = 0; k < 3; ++k) {
            t.p[k][0] = p[k]->x;
            t.p[k][1] = p[k]->y;
            t.p[k][2] = p[k]->z;
        }
        tris.push_back(t);
    }
    auto shape = std::make_shared<GlowShape>();
    if (peak > 0.0f) {
        // What glows: triangles at least 1/20 as bright as the brightest (a glow map's dark noise around them would stretch a cluster
        // over the whole piece; its power is small).
        std::vector<const Tri*> lit;
        for (const Tri& t : tris)
            if (std::max(t.r, std::max(t.g, t.b)) >= 0.05f * peak * t.area) lit.push_back(&t);
        // Clusters: the lit triangles binned by their centres into cells of s mesh units, s doubled from 0.5 until at most 16 cells.
        float s = 0.5f;
        std::unordered_map<uint64_t, std::vector<const Tri*>> cells;
        for (int pass = 0; pass < 24; ++pass) {
            cells.clear();
            for (const Tri* t : lit) {
                const uint64_t key = (uint64_t(uint32_t(int32_t(std::floor(t->cx / s)) & 0x1FFFFF)) << 42) |
                                     (uint64_t(uint32_t(int32_t(std::floor(t->cy / s)) & 0x1FFFFF)) << 21) |
                                     uint64_t(uint32_t(int32_t(std::floor(t->cz / s)) & 0x1FFFFF));
                cells[key].push_back(t);
            }
            if (cells.size() <= 16) break;
            s *= 2.0f;
        }
        for (const auto& [key, list] : cells) {
            GlowCluster c{};
            double wx = 0, wy = 0, wz = 0, w = 0;
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (const Tri* t : list) {
                c.r += t->r;
                c.g += t->g;
                c.b += t->b;
                c.area += t->area;
                const double tw2 = double(t->r) + t->g + t->b;
                wx += t->cx * tw2;
                wy += t->cy * tw2;
                wz += t->cz * tw2;
                w += tw2;
                for (int j = 0; j < 3; ++j) {
                    lo[j] = std::min(lo[j], t->lo[j]);
                    hi[j] = std::max(hi[j], t->hi[j]);
                }
            }
            if (w <= 0.0) continue;
            c.x = float(wx / w);
            c.y = float(wy / w);
            c.z = float(wz / w);
            const float ex = hi[0] - lo[0], ey = hi[1] - lo[1], ez = hi[2] - lo[2];
            c.radius = std::max(0.5f * std::sqrt(ex * ex + ey * ey + ez * ez), 0.02f);
            // Which way it faces: the triangles' unit normals by their light, each turned to agree with the sum so far (two-sided).
            {
                double sx = 0, sy = 0, sz = 0, sw = 0;
                for (const Tri* t : list) {
                    const double ax = t->p[1][0] - t->p[0][0], ay = t->p[1][1] - t->p[0][1], az = t->p[1][2] - t->p[0][2];
                    const double bx = t->p[2][0] - t->p[0][0], by = t->p[2][1] - t->p[0][1], bz = t->p[2][2] - t->p[0][2];
                    double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
                    const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (len <= 0.0) continue;
                    const double tw = 0.299 * t->r + 0.587 * t->g + 0.114 * t->b;
                    nx /= len; ny /= len; nz /= len;
                    if (nx * sx + ny * sy + nz * sz < 0.0) { nx = -nx; ny = -ny; nz = -nz; }
                    sx += nx * tw; sy += ny * tw; sz += nz * tw;
                    sw += tw;
                }
                const double sl = std::sqrt(sx * sx + sy * sy + sz * sz);
                if (sl > 0.0 && sw > 0.0) {
                    c.nx = float(sx / sl);
                    c.ny = float(sy / sl);
                    c.nz = float(sz / sl);
                    c.flatness = float(std::min(sl / sw, 1.0));
                }
            }
            // Its triangles for area lighting, picked by luminance x area - brightest first (the exact light reads only the first ones).
            std::vector<const Tri*> sorted(list.begin(), list.end());
            std::stable_sort(sorted.begin(), sorted.end(), [](const Tri* a, const Tri* b) {
                return 0.299 * a->r + 0.587 * a->g + 0.114 * a->b > 0.299 * b->r + 0.587 * b->g + 0.114 * b->b;
            });
            double total = 0.0;
            for (const Tri* t : sorted) total += 0.299 * t->r + 0.587 * t->g + 0.114 * t->b;
            double running = 0.0;
            c.tris.reserve(sorted.size());
            for (const Tri* t : sorted) {
                GlowCluster::AreaTri a{};
                for (int j = 0; j < 3; ++j) {
                    a.p0[j] = t->p[0][j];
                    a.e1[j] = t->p[1][j] - t->p[0][j];
                    a.e2[j] = t->p[2][j] - t->p[0][j];
                }
                a.r = t->r / t->area;
                a.g = t->g / t->area;
                a.b = t->b / t->area;
                a.area = t->area;
                running += 0.299 * t->r + 0.587 * t->g + 0.114 * t->b;
                a.cdf = total > 0.0 ? float(running / total) : 1.0f;
                c.tris.push_back(a);
            }
            if (!c.tris.empty()) c.tris.back().cdf = 1.0f;
            shape->clusters.push_back(c);
        }
    }
    std::lock_guard<std::mutex> lock(glowShapeMutex_);
    glowShapes_[key] = shape;
    return shape;
}

uint32_t VulkanRenderer::gatherGlowEmitters(Vec4f* out, uint32_t capacity) {
    constexpr float scale = 1.0f;
    constexpr float kGlowFloor = 0.002f;
    struct Emitter {
        float x, y, z, radius;
        float r, g, b;
        float score;
        char kind;
        bool segment = false;                   // a line from (x, y, z) to (ex, ey, ez), its power spread along it (a beam's cell)
        float ex = 0, ey = 0, ez = 0;
        // An area light: the cluster of the piece's glow shape, its world matrix and its radiance scale.
        std::shared_ptr<const GlowShape> shape;
        uint32_t cluster = 0;
        Mat4 world{};
        float radiance = 0;
    };
    std::vector<Emitter> emitters;
    char kind = 'p';
    const float cx = cameraPosition_.x, cy = cameraPosition_.y, cz = cameraPosition_.z;
    // With ReSTIR (thousands of emitters): kept while the camera is within its reach (where its light falls to kGlowFloor) + kGlowMargin
    // metres (40) - the surfaces it lights may be in view though the camera is outside them.
    const float margin = rayRestirFrame_ ? 40.0f : 0.0f;
    auto add = [&](float x, float y, float z, float radius, float r, float g, float b) {
        const float power = 0.299f * r + 0.587f * g + 0.114f * b;
        if (!(power > 1e-4f) || !(radius > 0.0f)) return;
        const float dx = x - cx, dy = y - cy, dz = z - cz;
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float score = power / std::max(d2, radius * radius);
        // Without ReSTIR: left out when its light at the camera would be under kGlowFloor (the sun gives about 1.7), i.e. the camera
        // outside its reach. With it: outside its reach + margin.
        if (margin <= 0.0f) {
            if (score < 3.14159265f * kGlowFloor) return;
        } else {
            const float reach = std::max(std::sqrt(power / (3.14159265f * kGlowFloor)), radius) + margin;
            if (d2 > reach * reach) return;
        }
        emitters.push_back(Emitter{x, y, z, radius, r, g, b, score, kind});
    };
    // A segment a -> b (radius: its thickness): scored and kept by its point nearest the camera; written as two list entries.
    auto addSegment = [&](const tr::Vec3& a, const tr::Vec3& b, float radius, float r, float g, float bl) {
        const float power = 0.299f * r + 0.587f * g + 0.114f * bl;
        if (!(power > 1e-4f) || !(radius > 0.0f)) return;
        const float abx = b.x - a.x, aby = b.y - a.y, abz = b.z - a.z;
        const float ab2 = std::max(abx * abx + aby * aby + abz * abz, 1e-8f);
        const float t = std::clamp(((cx - a.x) * abx + (cy - a.y) * aby + (cz - a.z) * abz) / ab2, 0.0f, 1.0f);
        const float dx = a.x + abx * t - cx, dy = a.y + aby * t - cy, dz = a.z + abz * t - cz;
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float score = power / std::max(d2, radius * radius);
        if (margin <= 0.0f) {
            if (score < 3.14159265f * kGlowFloor) return;
        } else {
            const float reach = std::max(std::sqrt(power / (3.14159265f * kGlowFloor)), radius) + margin;
            if (d2 > reach * reach) return;
        }
        Emitter e{a.x, a.y, a.z, radius, r, g, bl, score, kind};
        e.segment = true;
        e.ex = b.x;
        e.ey = b.y;
        e.ez = b.z;
        emitters.push_back(e);
    };
    // A piece: its mesh's bounding sphere through its world matrix (radius x the largest axis scale).
    auto piece = [&](const DrawItem& item, float r, float g, float b, bool boost) {
        const GpuMesh* m = item.mesh;
        if (!m || m->radius <= 0.0f) return;
        const Mat4& w = item.model;
        const tr::Vec3 c = transformPoint(w, tr::Vec3{m->centreX, m->centreY, m->centreZ});
        const float sx = std::sqrt(w.row0.x * w.row0.x + w.row1.x * w.row1.x + w.row2.x * w.row2.x);
        const float sy = std::sqrt(w.row0.y * w.row0.y + w.row1.y * w.row1.y + w.row2.y * w.row2.y);
        const float sz = std::sqrt(w.row0.z * w.row0.z + w.row1.z * w.row1.z + w.row2.z * w.row2.z);
        const float radius = m->radius * std::max(sx, std::max(sy, sz));
        // x the emissive boost the bounce gives glow (8): a glow map's average over its whole texture is
        // small (the barnacle's 0.018 red - bright spots on black), and these pieces no longer add their glow to the bounce.
        constexpr float emissiveScale = 8.0f;
        // Its area as seen from around it: a quarter of the triangles' surface (a closed surface's mean projected area; Cauchy), x the
        // squared scale, at most the bounding sphere's disc - which alone made a tall thin light column or a 90 m reactor shaft (see-through
        // shells) a sphere the size of the whole thing, lighting everything inside it like the sun.
        const float scale2 = std::max(sx, std::max(sy, sz)) * std::max(sx, std::max(sy, sz));
        const float disc = 3.14159265f * radius * radius;
        const float seen = m->surfaceArea <= 0.0f ? disc : std::min(0.25f * m->surfaceArea * scale2, disc);
        const float area = seen * scale * (boost ? emissiveScale : 1.0f);
        add(c.x, c.y, c.z, radius, r * area, g * area, b * area);
    };
    // A piece by its glow shape (glowShape): a light per cluster of glowing triangles, at their centre, its power the area x colour they
    // show x a quarter (a flat emitter's mean projected area over all directions) x the squared scale, at most the cluster's disc;
    // k: the draw's own factor (alpha, aniso), boost: glow maps' emissive scale. False when the shape is not known (then by the
    // texture's average, piece()).
    auto pieceShape = [&](const DrawItem& item, const gpu::Texture* texture, int mode, float k, bool boost) {
        const GpuMesh* m = item.mesh;
        if (!m) return false;
        GlowLayers layers;
        if (mode != 0) {
            // Only the layers the shader uses (layers.z / w; a default texture may be bound otherwise).
            layers.detail = item.layers.z > 0.5f ? item.detail : nullptr;
            layers.decal = item.layers.w > 0.5f ? item.decal : nullptr;
            layers.t0u = item.tr.transform0u;
            layers.t0v = item.tr.transform0v;
            layers.t1u = item.tr.transform1u;
            layers.t1v = item.tr.transform1v;
            layers.t2u = item.tr.transform2u;
            layers.t2v = item.tr.transform2v;
        }
        const std::shared_ptr<const GlowShape> shape = glowShape(*m, texture, mode, layers);
        if (!shape) return false;
        const Mat4& w = item.model;
        const float sx = std::sqrt(w.row0.x * w.row0.x + w.row1.x * w.row1.x + w.row2.x * w.row2.x);
        const float sy = std::sqrt(w.row0.y * w.row0.y + w.row1.y * w.row1.y + w.row2.y * w.row2.y);
        const float sz = std::sqrt(w.row0.z * w.row0.z + w.row1.z * w.row1.z + w.row2.z * w.row2.z);
        const float s = std::max(sx, std::max(sy, sz));
        constexpr float emissiveScale = 8.0f;
        for (const GlowCluster& cluster : shape->clusters) {
            const tr::Vec3 centre = transformPoint(w, tr::Vec3{cluster.x, cluster.y, cluster.z});
            const float radius = cluster.radius * s;
            const float seen = 0.25f * cluster.area * s * s;
            const float disc = 3.14159265f * radius * radius;
            const float fit = seen > disc && seen > 0.0f ? disc / seen : 1.0f;
            const float f = 0.25f * s * s * fit * scale * k * (boost ? emissiveScale : 1.0f) * rayGlowPower_;
            const size_t before = emitters.size();
            add(centre.x, centre.y, centre.z, radius, cluster.r * f, cluster.g * f, cluster.b * f);
            // As an area light: the triangles' shown colour x this radiance scale, matched to the sphere's light on average (a flat
            // emitter of radiance L and area A gives L A |cos| / d^2, on average over its turns L A / (2 d^2); the sphere's power
            // L A / 4 over pi d^2 - so L = shown x boost / (2 pi) gives the same total).
            if (emitters.size() > before && !cluster.tris.empty()) {
                Emitter& e = emitters.back();
                e.shape = shape;
                e.cluster = uint32_t(&cluster - shape->clusters.data());
                e.world = w;
                e.radiance = scale * k * (boost ? emissiveScale : 1.0f) * rayGlowPower_ / (2.0f * 3.14159265f);
            }
        }
        return true;
    };
    // A projectile / glow group light's strength for its power: its brightest channel.
    auto glowStrength = [](float r, float g, float b) { return std::max(r, std::max(g, b)); };
    TextureAverage a;
    // Projectiles in flight: one light each, in the colour of its additive pieces (their textures' averages x alpha, summed), at
    // kProjectilePower - a tracer lighting the ground and walls it passes, about 0.5 at 2 m (the sun gives about 1.7); by their own
    // small area (a streak half a metre long) they lit nothing. Its pieces are not counted again below.
    // 10: tuned in game 2026-11-27 with the strips' power per metre, below (6 at the old spread lit only what a tracer nearly touched -
    // user report).
    constexpr float kProjectilePower = 10.0f;
    std::vector<bool> inProjectile(additiveDraws_.size(), false);
    // A group with particle or tracer quads lights from those instead (below): the light comes from what is seen, the same way for
    // every weapon (user: the rifle's bullet by its tracer).
    std::unordered_set<uint32_t> quadGroups;
    for (const ParticleBatch& batch : particleBatches_)
        if (batch.glowGroup != 0 && batch.blendType == 0 && !batch.sky && glowGroupsReflectOnly_.count(batch.glowGroup) == 0) quadGroups.insert(batch.glowGroup);
    for (const ProjectileGlow& glowRange : projectileGlows_) {
        const size_t first = glowRange.first, end = glowRange.end;
        const bool lightFromQuads = quadGroups.count(glowRange.group) != 0;
        float r = 0, g = 0, b = 0, radius = 0;
        double x = 0, y = 0, z = 0, weight = 0;
        for (size_t i = first; i < end && i < additiveDraws_.size(); ++i) {
            inProjectile[i] = true;
            const DrawItem& item = additiveDraws_[i];
            if (!item.texture || !item.mesh || !textureAverage(item.texture, a)) continue;
            // Displayed colour: texture x (2 x vertex colour)^2 x alpha (the pistol's streak is a white texture on red vertices).
            const float k = std::max(item.tint.w, 0.0f);
            const float pr = a.premultipliedRed * item.mesh->additiveR * k, pg = a.premultipliedGreen * item.mesh->additiveG * k,
                        pb = a.premultipliedBlue * item.mesh->additiveB * k;
            const float w = pr + pg + pb;
            if (w <= 0.0f) continue;
            r += pr;
            g += pg;
            b += pb;
            const tr::Vec3 c = transformPoint(item.model, tr::Vec3{item.mesh->centreX, item.mesh->centreY, item.mesh->centreZ});
            x += c.x * w;
            y += c.y * w;
            z += c.z * w;
            weight += w;
            radius = std::max(radius, item.mesh->radius);
        }
        // Scaled so its brightest channel is kProjectilePower: by luminance a saturated red got 3.3 x the power in red and a pale
        // purple about 1 x, so red beams lit far more than green or purple ones (user report).
        const float luminance = glowStrength(r, g, b);
        if (weight <= 0.0 || luminance <= 1e-5f || lightFromQuads) continue;
        const float k = kProjectilePower * scale / luminance;
        add(float(x / weight), float(y / weight), float(z / weight), std::clamp(radius, 0.05f, 0.5f), r * k, g * k, b * k);
    }
    // Glowing pieces as spheres: lit directly, one shadow ray a pixel to one picked emitter (rtglow.hlsli) - the only way glow maps and
    // additive glow pieces light anything (the bounce leaves their emission out, rtaccum.hlsli).
    rayGlowPieceSpheres_ = true;
    // Additive pieces: the texture's rgb x alpha, x the draw's alpha (aniso shells a quarter, as rtreflect's glow pass).
    // Additive pieces as they are shown (texture rgb x alpha): not boosted - the boost is for glow maps' sparse bright spots, and a light
    // column's layers boosted lit everything near it brighter than the sun.
    kind = 'a';
    // Out of view too (glowOnlyDraws_, wantsOffscreenGlow): the light under glowing caps beside or behind the camera came and went as it
    // turned (user report, Torden Incline).
    std::vector<const DrawItem*> additiveLights;
    additiveLights.reserve(additiveDraws_.size() + glowOnlyDraws_.size());
    for (size_t index = 0; index < additiveDraws_.size(); ++index)
        if (!inProjectile[index]) additiveLights.push_back(&additiveDraws_[index]);
    for (const DrawItem& item : glowOnlyDraws_)
        if (item.additive) additiveLights.push_back(&item);
    for (const DrawItem* additiveItem : additiveLights) {
        const DrawItem& item = *additiveItem;
        if (!item.glowLight || !item.texture || !textureAverage(item.texture, a)) continue;
        // Plain additive pieces (AnisoMaterial::plain) take the aniso draw path too, but show their full colour: only the aniso
        // shells get the quarter (the tent's console screens were at a sixteenth - a quarter, and no vertex colour).
        const bool shell = item.aniso && !item.anisoPlain;
        const float k = std::max(item.tint.w, 0.0f) * (shell ? 0.25f : 1.0f);
        // Plain additive pieces show texture x (2 x vertex colour)^2 x vertex alpha; aniso shells their own facing term (not modelled:
        // the texture as it is).
        if (pieceShape(item, item.texture, shell ? 2 : 1, k, false)) continue;
        piece(item, a.premultipliedRed * k, a.premultipliedGreen * k, a.premultipliedBlue * k, false);
    }
    // Solid pieces with a glow map (added to the lit colour as it is).
    kind = 'g';
    // Out of view too (the casters ray tracing keeps within 400 m, sunMapCovers): a screen behind the camera still lights the room, and
    // its light came and went as the camera turned.
    for (const std::vector<DrawItem>* list : {&draws_, &shadowOnlyDraws_, &glowOnlyDraws_})
        for (const DrawItem& item : *list) {
            if (item.additive || !item.glowLight || !item.glow || item.glow == black_ || item.terrain || !textureAverage(item.glow, a)) continue;
            // Skinned pieces (characters and what they carry) are left out: their stored bounds do not place them (an NPC's rifle
            // reported a 14.6 m sphere), and a sphere that size would light the room.
            if (item.skinVertices) continue;
            if (pieceShape(item, item.glow, 0, 1.0f, true)) continue;
            // Without a shape (no mesh copy): the texture's plain average over the piece.
            piece(item, a.red, a.green, a.blue, true);
        }
    // Additive particles: each triangle's colour x alpha x area x its texture's rgb x alpha, summed in 2 m cells per batch.
    struct Cell {
        double x = 0, y = 0, z = 0, weight = 0;
        double xx = 0, xy = 0, xz = 0, yy = 0, yz = 0, zz = 0;   // weighted second moments of the triangles' centres (glow groups)
        float r = 0, g = 0, b = 0;
        float minX = 1e30f, minY = 1e30f, minZ = 1e30f, maxX = -1e30f, maxY = -1e30f, maxZ = -1e30f;
    };
    std::unordered_map<uint64_t, Cell> cells;
    kind = 'x';
    // Glow groups' quads (projectiles' particles and tracers, beams - beginProjectileGlow): their cells gathered per group, made
    // projectile lights below.
    std::map<uint32_t, std::unordered_map<uint64_t, Cell>> groupCells;
    for (const ParticleBatch& batch : particleBatches_) {
        if (batch.blendType != 0 || batch.sky || !batch.texture || !textureAverage(batch.texture, a)) continue;
        const bool grouped = batch.glowGroup != 0 && glowGroupsReflectOnly_.count(batch.glowGroup) == 0;
        std::unordered_map<uint64_t, Cell>& cellsOf = grouped ? groupCells[batch.glowGroup] : cells;
        if (!grouped) cells.clear();
        for (uint32_t i = batch.first; i + 2 < batch.first + batch.count && i + 2 < particleVertices_.size(); i += 3) {
            const MeshVertex& v0 = particleVertices_[i];
            const MeshVertex& v1 = particleVertices_[i + 1];
            const MeshVertex& v2 = particleVertices_[i + 2];
            const float e1x = v1.positionX - v0.positionX, e1y = v1.positionY - v0.positionY, e1z = v1.positionZ - v0.positionZ;
            const float e2x = v2.positionX - v0.positionX, e2y = v2.positionY - v0.positionY, e2z = v2.positionZ - v0.positionZ;
            const float qx = e1y * e2z - e1z * e2y, qy = e1z * e2x - e1x * e2z, qz = e1x * e2y - e1y * e2x;
            const float area = 0.5f * std::sqrt(qx * qx + qy * qy + qz * qz);
            float r = 0, g = 0, b = 0;
            for (const MeshVertex* v : {&v0, &v1, &v2}) {
                const float alpha = float(v->colour >> 24) / 255.0f;
                r += float(v->colour & 0xFF) / 255.0f * alpha;
                g += float((v->colour >> 8) & 0xFF) / 255.0f * alpha;
                b += float((v->colour >> 16) & 0xFF) / 255.0f * alpha;
            }
            const float k = area / 3.0f * scale;
            r *= k * a.premultipliedRed;
            g *= k * a.premultipliedGreen;
            b *= k * a.premultipliedBlue;
            const float weight = r + g + b;
            if (weight <= 0.0f) continue;
            // A glow group's triangles are split into pieces under kGlowPieceEdge (by halving the longest edge) and each piece binned by
            // its own centre with its share of the weight: a tracer's ribbon is a few quads metres long (one a frame of flight), and binned
            // by their centres they lit two points of a shot's path (user report, the laser chaingun); in pieces they fill every cell along
            // it, which the group's cells then light as segments (below).
            constexpr float kGlowPieceEdge = 0.5f;
            struct Piece {
                tr::Vec3 p0, p1, p2;
            };
            Piece pieces[64];
            size_t pieceCount = 0;
            Piece stack[64];
            size_t stackSize = 0;
            stack[stackSize++] = Piece{tr::Vec3{v0.positionX, v0.positionY, v0.positionZ}, tr::Vec3{v1.positionX, v1.positionY, v1.positionZ},
                                       tr::Vec3{v2.positionX, v2.positionY, v2.positionZ}};
            auto edge2 = [](const tr::Vec3& a, const tr::Vec3& b) {
                return (a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z);
            };
            auto mid = [](const tr::Vec3& a, const tr::Vec3& b) { return tr::Vec3{0.5f * (a.x + b.x), 0.5f * (a.y + b.y), 0.5f * (a.z + b.z)}; };
            while (stackSize > 0) {
                const Piece t = stack[--stackSize];
                const float d01 = edge2(t.p0, t.p1), d12 = edge2(t.p1, t.p2), d20 = edge2(t.p2, t.p0);
                const float longest = std::max(d01, std::max(d12, d20));
                // Kept whole when small enough, not grouped, or when the budget is used (stack + kept pieces at most 64).
                if (!grouped || longest <= kGlowPieceEdge * kGlowPieceEdge || stackSize + pieceCount + 2 > 64) {
                    if (pieceCount < 64) pieces[pieceCount++] = t;
                    continue;
                }
                if (d01 >= d12 && d01 >= d20) {
                    const tr::Vec3 m = mid(t.p0, t.p1);
                    stack[stackSize++] = Piece{t.p0, m, t.p2};
                    stack[stackSize++] = Piece{m, t.p1, t.p2};
                } else if (d12 >= d20) {
                    const tr::Vec3 m = mid(t.p1, t.p2);
                    stack[stackSize++] = Piece{t.p0, t.p1, m};
                    stack[stackSize++] = Piece{t.p0, m, t.p2};
                } else {
                    const tr::Vec3 m = mid(t.p2, t.p0);
                    stack[stackSize++] = Piece{t.p0, t.p1, m};
                    stack[stackSize++] = Piece{m, t.p1, t.p2};
                }
            }
            // Halving an edge halves the area, so each piece's share is its own area over the triangle's.
            float pieceAreaSum = 0.0f;
            float pieceArea[64];
            for (size_t q = 0; q < pieceCount; ++q) {
                const Piece& t = pieces[q];
                const float ax = t.p1.x - t.p0.x, ay = t.p1.y - t.p0.y, az = t.p1.z - t.p0.z;
                const float bx = t.p2.x - t.p0.x, by = t.p2.y - t.p0.y, bz = t.p2.z - t.p0.z;
                const float cx2 = ay * bz - az * by, cy2 = az * bx - ax * bz, cz2 = ax * by - ay * bx;
                pieceArea[q] = std::sqrt(cx2 * cx2 + cy2 * cy2 + cz2 * cz2);
                pieceAreaSum += pieceArea[q];
            }
            for (size_t q = 0; q < pieceCount; ++q) {
                const Piece& t = pieces[q];
                const float share = pieceAreaSum > 0.0f ? pieceArea[q] / pieceAreaSum : 1.0f / float(pieceCount);
                const float pw = weight * share;
                const float px = (t.p0.x + t.p1.x + t.p2.x) / 3.0f, py = (t.p0.y + t.p1.y + t.p2.y) / 3.0f, pz = (t.p0.z + t.p1.z + t.p2.z) / 3.0f;
                const uint64_t key = (uint64_t(uint32_t(int32_t(std::floor(px * 0.5f)) & 0x1FFFFF)) << 42) |
                                     (uint64_t(uint32_t(int32_t(std::floor(py * 0.5f)) & 0x1FFFFF)) << 21) |
                                     uint64_t(uint32_t(int32_t(std::floor(pz * 0.5f)) & 0x1FFFFF));
                Cell& c = cellsOf[key];
                c.x += px * pw;
                c.y += py * pw;
                c.z += pz * pw;
                c.xx += double(px) * px * pw;
                c.xy += double(px) * py * pw;
                c.xz += double(px) * pz * pw;
                c.yy += double(py) * py * pw;
                c.yz += double(py) * pz * pw;
                c.zz += double(pz) * pz * pw;
                c.weight += pw;
                c.r += r * share;
                c.g += g * share;
                c.b += b * share;
                for (const tr::Vec3* v : {&t.p0, &t.p1, &t.p2}) {
                    c.minX = std::min(c.minX, v->x); c.maxX = std::max(c.maxX, v->x);
                    c.minY = std::min(c.minY, v->y); c.maxY = std::max(c.maxY, v->y);
                    c.minZ = std::min(c.minZ, v->z); c.maxZ = std::max(c.maxZ, v->z);
                }
            }
        }
        if (grouped) continue;
        for (const auto& [key, c] : cells) {
            const float x = float(c.x / c.weight), y = float(c.y / c.weight), z = float(c.z / c.weight);
            const float ex = c.maxX - c.minX, ey = c.maxY - c.minY, ez = c.maxZ - c.minZ;
            const float radius = std::max(0.5f * std::sqrt(ex * ex + ey * ey + ez * ez), 0.05f);
            add(x, y, z, radius, c.r, c.g, c.b);
        }
    }
    // A glow group's cells (2 m each) as projectile lights in their colour: the brightest cell of the group at kProjectilePower, the
    // others in proportion - a beam lights along its length, a tracer along its trail (by their quads' own area a bolt lit nothing).
    // A cell whose quads lie along a line (a beam's or trail's stretch: the spread of their centres along its main axis over 9 x the
    // spread across it) is a segment through it, its length from that spread (a uniform line of length L has variance L^2 / 12), so
    // the cells join into one strip of light; a sphere per cell lit the ground in separate pools (user report, the laser chaingun).
    constexpr bool sphereCells = false;
    // A keyed group (a projectile) that moved since last frame lights as one segment along the way it went, its power spread evenly
    // over it - the light's motion blur over the frame. A fast shot covers metres a frame (the laser chaingun's ~6 m), so its light
    // stood at the same few points of its path each frame and rapid fire lit a row of pools (user report); now one strip. Moves under
    // 0.25 m or over kGlowMoveMax are not (a group seen again elsewhere is not the same flight).
    constexpr bool noMotion = false;
    constexpr float kGlowMoveMax = 60.0f;
    std::unordered_map<uint32_t, uint64_t> keyOfGroup;
    for (const auto& [key, group] : glowGroupKeys_) keyOfGroup[group] = key;
    std::unordered_map<uint64_t, tr::Vec3> previous;
    previous.swap(glowGroupPrevious_);
    // A strip's power: kProjectilePower per kStripMetres of its length (at least kProjectilePower), in the group's colour (brightest
    // channel). rtglow.hlsli spreads a strip's power evenly along it, and a line of q per metre lights a surface d away facing it
    // q x 2 / (pi d) against a point light's P / (pi d^2): q = P / 3 matches the pistol's point light 1.5 m away. Before, a whole
    // tracer's cells summed (about 77 over 40 m, ~2 per metre) lit 3.5 x weaker than the pistol's point (user report, measured with
    // the projectile glow log: laser chaingun 1.9 / m, pulse chaingun 2.0 / m, Thrax trainee 2.6 / m - each weaker the longer its trail).
    constexpr float kStripMetres = 3.0f;
    auto stripPower = [&](float length, float& r, float& g, float& b) {
        const float peak = std::max(r, std::max(g, b));
        if (peak <= 1e-6f) return;
        const float k = kProjectilePower * scale * std::max(1.0f, length / kStripMetres) / peak;
        r *= k;
        g *= k;
        b *= k;
    };
    kind = 'p';
    for (const auto& [group, gc] : groupCells) {
        float strongest = 0.0f;
        for (const auto& [key, c] : gc) strongest = std::max(strongest, glowStrength(c.r, c.g, c.b));
        if (strongest <= 1e-6f) continue;
        {
            // The group's light centre and power (its cells as below, summed).
            double gx = 0, gy = 0, gz = 0, gw = 0;
            float gr = 0, gg = 0, gb = 0, thickness = 0.05f;
            for (const auto& [key, c] : gc) {
                const float luminance = glowStrength(c.r, c.g, c.b);
                if (luminance <= 1e-6f) continue;
                const float k = kProjectilePower * scale / strongest;
                gr += c.r * k;
                gg += c.g * k;
                gb += c.b * k;
                gx += c.x;
                gy += c.y;
                gz += c.z;
                gw += c.weight;
                const float ex = c.maxX - c.minX, ey = c.maxY - c.minY, ez = c.maxZ - c.minZ;
                thickness = std::max(thickness, std::min(0.5f * std::sqrt(ex * ex + ey * ey + ez * ez), 0.5f));
            }
            // Only a small glow (the group's cells within kGlowMotionSize): a group already spread along a ribbon lights from its cells.
            constexpr float kGlowMotionSize = 1.0f;
            float minX = 1e30f, minY = 1e30f, minZ = 1e30f, maxX = -1e30f, maxY = -1e30f, maxZ = -1e30f;
            for (const auto& [key, c] : gc) {
                minX = std::min(minX, c.minX); minY = std::min(minY, c.minY); minZ = std::min(minZ, c.minZ);
                maxX = std::max(maxX, c.maxX); maxY = std::max(maxY, c.maxY); maxZ = std::max(maxZ, c.maxZ);
            }
            const float size = std::sqrt((maxX - minX) * (maxX - minX) + (maxY - minY) * (maxY - minY) + (maxZ - minZ) * (maxZ - minZ));
            const auto keyIt = keyOfGroup.find(group);
            if (gw > 0.0 && size <= kGlowMotionSize && keyIt != keyOfGroup.end() && keyIt->second != 0) {
                const tr::Vec3 now{float(gx / gw), float(gy / gw), float(gz / gw)};
                glowGroupPrevious_[keyIt->second] = now;
                const auto was = previous.find(keyIt->second);
                if (!noMotion && was != previous.end()) {
                    const tr::Vec3& p = was->second;
                    const float move = std::sqrt((now.x - p.x) * (now.x - p.x) + (now.y - p.y) * (now.y - p.y) + (now.z - p.z) * (now.z - p.z));
                    if (move >= 0.25f && move <= kGlowMoveMax) {
                        float sr = gr, sg = gg, sb = gb;
                        stripPower(move, sr, sg, sb);
                        addSegment(p, now, thickness, sr, sg, sb);
                        continue;
                    }
                }
            }
            // A group spread along a line (a shot's tracer, a beam: the spread of its cells' centres along its main axis over 9 x the
            // spread across it) is one segment over its whole length with the group's power spread evenly along it - the light mirrors
            // the beam as one unbroken strip. Lit cell by cell it showed a pool per cell (the cells' powers differ with how much ribbon
            // falls in each), and a burst of shots, several segments each, overflowed the per-frame list's 64 entries, so the weakest
            // cells left gaps (user report, the laser chaingun at Purgas Station). Its length: the cells' boxes projected on the axis.
            if (!sphereCells && gw > 0.0) {
                double sxx = 0, sxy = 0, sxz = 0, syy = 0, syz = 0, szz = 0;
                for (const auto& [key, c] : gc) {
                    sxx += c.xx; sxy += c.xy; sxz += c.xz; syy += c.yy; syz += c.yz; szz += c.zz;
                }
                const double mx = gx / gw, my = gy / gw, mz = gz / gw;
                sxx = sxx / gw - mx * mx; sxy = sxy / gw - mx * my; sxz = sxz / gw - mx * mz;
                syy = syy / gw - my * my; syz = syz / gw - my * mz; szz = szz / gw - mz * mz;
                double vx = maxX - minX + 1e-3, vy = maxY - minY + 2e-3, vz = maxZ - minZ + 3e-3;
                for (int iteration = 0; iteration < 24; ++iteration) {
                    const double nx = sxx * vx + sxy * vy + sxz * vz, ny = sxy * vx + syy * vy + syz * vz, nz = sxz * vx + syz * vy + szz * vz;
                    const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (len <= 1e-12) break;
                    vx = nx / len;
                    vy = ny / len;
                    vz = nz / len;
                }
                const double vlen = std::sqrt(vx * vx + vy * vy + vz * vz);
                const double trace = sxx + syy + szz;
                if (vlen > 1e-9 && trace > 0.0) {
                    vx /= vlen;
                    vy /= vlen;
                    vz /= vlen;
                    const double along = std::max(0.0, sxx * vx * vx + syy * vy * vy + szz * vz * vz + 2.0 * (sxy * vx * vy + sxz * vx * vz + syz * vy * vz));
                    const double across = std::max(0.0, trace - along);
                    double lo = 1e30, hi = -1e30;
                    for (const auto& [key, c] : gc)
                        for (int corner = 0; corner < 8; ++corner) {
                            const double cxp = (corner & 1 ? c.maxX : c.minX) - mx, cyp = (corner & 2 ? c.maxY : c.minY) - my,
                                         czp = (corner & 4 ? c.maxZ : c.minZ) - mz;
                            const double t = cxp * vx + cyp * vy + czp * vz;
                            lo = std::min(lo, t);
                            hi = std::max(hi, t);
                        }
                    if (along > 9.0 * across && hi - lo > 0.5) {
                        const float lineThickness = std::clamp(float(std::sqrt(across)) * 2.0f, 0.05f, 0.5f);
                        float sr = gr, sg = gg, sb = gb;
                        stripPower(float(hi - lo), sr, sg, sb);
                        addSegment(tr::Vec3{float(mx + vx * lo), float(my + vy * lo), float(mz + vz * lo)},
                                   tr::Vec3{float(mx + vx * hi), float(my + vy * hi), float(mz + vz * hi)}, lineThickness, sr, sg, sb);
                        continue;
                    }
                }
            }
        }
        for (const auto& [key, c] : gc) {
            const float luminance = glowStrength(c.r, c.g, c.b);
            if (luminance <= 1e-6f) continue;
            const float k = kProjectilePower * scale * (luminance / strongest) / luminance;
            const float x = float(c.x / c.weight), y = float(c.y / c.weight), z = float(c.z / c.weight);
            const float ex = c.maxX - c.minX, ey = c.maxY - c.minY, ez = c.maxZ - c.minZ;
            const float radius = std::clamp(0.5f * std::sqrt(ex * ex + ey * ey + ez * ez), 0.05f, 1.0f);
            if (!sphereCells) {
                // Covariance of the centres; its main axis by power iteration from the cell's box diagonal.
                const double w = c.weight, mx = c.x / w, my = c.y / w, mz = c.z / w;
                const double sxx = c.xx / w - mx * mx, sxy = c.xy / w - mx * my, sxz = c.xz / w - mx * mz;
                const double syy = c.yy / w - my * my, syz = c.yz / w - my * mz, szz = c.zz / w - mz * mz;
                double vx = ex + 1e-3, vy = ey + 2e-3, vz = ez + 3e-3;
                for (int iteration = 0; iteration < 16; ++iteration) {
                    const double nx = sxx * vx + sxy * vy + sxz * vz, ny = sxy * vx + syy * vy + syz * vz, nz = sxz * vx + syz * vy + szz * vz;
                    const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (len <= 1e-12) break;
                    vx = nx / len;
                    vy = ny / len;
                    vz = nz / len;
                }
                const double vlen = std::sqrt(vx * vx + vy * vy + vz * vz);
                const double trace = sxx + syy + szz;
                if (vlen > 1e-9 && trace > 0.0) {
                    vx /= vlen;
                    vy /= vlen;
                    vz /= vlen;
                    const double along = std::max(0.0, sxx * vx * vx + syy * vy * vy + szz * vz * vz + 2.0 * (sxy * vx * vy + sxz * vx * vz + syz * vy * vz));
                    const double across = std::max(0.0, trace - along);   // the other two axes' variance together
                    const float length = std::min(float(std::sqrt(12.0 * along)), std::sqrt(ex * ex + ey * ey + ez * ez));
                    if (along > 9.0 * across && length > 0.25f) {
                        const float half = 0.5f * length;
                        const float thickness = std::clamp(float(std::sqrt(across)) * 2.0f, 0.05f, 0.5f);
                        addSegment(tr::Vec3{x - float(vx) * half, y - float(vy) * half, z - float(vz) * half},
                                   tr::Vec3{x + float(vx) * half, y + float(vy) * half, z + float(vz) * half}, thickness, c.r * k, c.g * k, c.b * k);
                        continue;
                    }
                }
            }
            add(x, y, z, radius, c.r * k, c.g * k, c.b * k);
        }
    }
    // OPENRASA_RTGLOWLOG (diagnostic): the twelve strongest emitters for the camera every 300 gathers (OPENRASA_RTGLOWALL: all of them).
    static const bool glowLog = devEnv("OPENRASA_RTGLOWLOG") != nullptr;
    static const bool glowLogAll = devEnv("OPENRASA_RTGLOWALL") != nullptr;   // every emitter, not the twelve strongest
    static uint32_t glowLogCount = 0;
    if (glowLog && glowLogCount++ % 300 == 0) {
        std::vector<Emitter> top = emitters;
        std::sort(top.begin(), top.end(), [](const Emitter& p, const Emitter& q) { return p.score > q.score; });
        std::fprintf(stderr, "[rtglow] %zu emitters, camera %.1f %.1f %.1f\n", emitters.size(), cx, cy, cz);
        for (size_t i = 0; i < top.size() && (i < 12 || glowLogAll); ++i)
            std::fprintf(stderr, "[rtglow]  %c at %.1f %.1f %.1f r %.2f power %.3f %.3f %.3f score %.4f\n", top[i].kind, top[i].x, top[i].y,
                         top[i].z, top[i].radius, top[i].r, top[i].g, top[i].b, top[i].score);
    }
    // With ReSTIR, projectiles are left out of its list and go to the per-frame list instead (out[], summed exactly every frame by
    // rtglow.hlsli in the composite, unblended): ReSTIR's glow joins the bounce, blended over ~24 frames, and a tracer crossing a room
    // in a few frames was averaged away (user report: nothing lit unless it nearly touched a surface).
    std::vector<Emitter> perFrame;
    if (rayRestirFrame_) {
        for (const Emitter& e : emitters)
            if (e.kind == 'p') perFrame.push_back(e);
        emitters.erase(std::remove_if(emitters.begin(), emitters.end(), [](const Emitter& e) { return e.kind == 'p'; }), emitters.end());
    }
    // Every emitter for ReSTIR (rtaccum.hlsli), at most kMaxEmitters (the strongest for the camera kept): centre + radius, power + reach,
    // and the source distribution the shader draws candidates from - a CDF over 0.7 x its share of the camera score + 0.3 / count
    // (some chance for every emitter, so lights weak at the camera still reach the pixels near them), and that probability.
    constexpr size_t kMaxEmitters = 8192;
    if (emitters.size() > kMaxEmitters) {
        std::nth_element(emitters.begin(), emitters.begin() + std::ptrdiff_t(kMaxEmitters), emitters.end(),
                         [](const Emitter& p, const Emitter& q) { return p.score > q.score; });
        emitters.resize(kMaxEmitters);
    }
    rayEmitterList_.clear();
    double scoreSum = 0.0;
    for (const Emitter& e : emitters) scoreSum += e.score;
    double cumulative = 0.0;
    for (const Emitter& e : emitters) {
        const float power = 0.299f * e.r + 0.587f * e.g + 0.114f * e.b;
        const double pdf = 0.7 * e.score / std::max(scoreSum, 1e-12) + 0.3 / double(emitters.size());
        cumulative += pdf;
        const float list[12] = {e.x, e.y, e.z, e.radius, e.r, e.g, e.b, std::max(std::sqrt(power / (3.14159265f * kGlowFloor)), e.radius),
                                float(cumulative), float(pdf), 0.0f, 0.0f};
        rayEmitterList_.insert(rayEmitterList_.end(), list, list + 12);
    }
    if (!rayEmitterList_.empty()) rayEmitterList_[rayEmitterList_.size() - 4] = 1.0f;   // the last CDF entry exactly 1
    // Identities, and the table from last frame's numbers to this frame's (ReSTIR's reservoirs keep an emitter's number).
    {
        auto keyOf = [](const Emitter& e) {
            const auto q = [](float v, float scale) { return uint64_t(int64_t(std::llround(double(v) * scale)) & 0xFFFFF); };
            return q(e.x, 8.0f) | (q(e.y, 8.0f) << 20) | (q(e.z, 8.0f) << 40) ^ (q(e.radius, 16.0f) << 44);
        };
        std::unordered_map<uint64_t, uint32_t> current;
        std::vector<uint64_t> keys;
        keys.reserve(emitters.size());
        for (size_t i = 0; i < emitters.size(); ++i) {
            const uint64_t k = keyOf(emitters[i]);
            keys.push_back(k);
            current.emplace(k, uint32_t(i));
        }
        rayEmitterRemap_.assign(rayEmitterKeys_.size(), 0xFFFFFFFFu);
        for (size_t i = 0; i < rayEmitterKeys_.size(); ++i) {
            const auto it = current.find(rayEmitterKeys_[i]);
            if (it != current.end()) rayEmitterRemap_[i] = it->second;
        }
        rayEmitterKeys_.swap(keys);
    }
    // Area lights: after the list and the remap table, a record per area emitter (6 float4) - its world matrix's rows, (the first
    // triangle, the count, the radiance scale, 0), (the way it faces in world space, how flat it is), (its light: radiance x area,
    // rgb, world units; its world area) - then each cluster's triangles once (4 float4 each: corner + cdf, edge 1 + area, edge 2,
    // colour); the emitter's entry floats 10 / 11 = its record's place in 16-byte units from the buffer's start, 1.
    rayEmitterArea_.clear();
    {
        constexpr size_t kRecord16 = 6;
        const size_t base16 = (rayEmitterList_.size() * 4 + rayEmitterRemap_.size() * 4 + 15) / 16;
        size_t records = 0;
        for (const Emitter& e : emitters)
            if (e.shape) ++records;
        if (records > 0) {
            std::vector<float> tris;
            std::unordered_map<const GlowCluster*, size_t> placed;   // the cluster's first triangle in tris (triangle number)
            rayEmitterArea_.reserve(records * kRecord16 * 4);
            for (size_t i = 0; i < emitters.size(); ++i) {
                const Emitter& e = emitters[i];
                if (!e.shape) continue;
                const GlowCluster& c = e.shape->clusters[e.cluster];
                auto it = placed.find(&c);
                if (it == placed.end()) {
                    it = placed.emplace(&c, tris.size() / 16).first;
                    for (const GlowCluster::AreaTri& t : c.tris) {
                        const float block[16] = {t.p0[0], t.p0[1], t.p0[2], t.cdf, t.e1[0], t.e1[1], t.e1[2], t.area,
                                                 t.e2[0], t.e2[1], t.e2[2], 0.0f,  t.r,     t.g,     t.b,     0.0f};
                        tris.insert(tris.end(), block, block + 16);
                    }
                }
                const Mat4& w = e.world;
                const float sx = std::sqrt(w.row0.x * w.row0.x + w.row1.x * w.row1.x + w.row2.x * w.row2.x);
                const float sy = std::sqrt(w.row0.y * w.row0.y + w.row1.y * w.row1.y + w.row2.y * w.row2.y);
                const float sz = std::sqrt(w.row0.z * w.row0.z + w.row1.z * w.row1.z + w.row2.z * w.row2.z);
                const float scale2 = std::max(sx, std::max(sy, sz)) * std::max(sx, std::max(sy, sz));
                float nx = w.row0.x * c.nx + w.row0.y * c.ny + w.row0.z * c.nz;
                float ny = w.row1.x * c.nx + w.row1.y * c.ny + w.row1.z * c.nz;
                float nz = w.row2.x * c.nx + w.row2.y * c.ny + w.row2.z * c.nz;
                const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (nl > 0.0f) { nx /= nl; ny /= nl; nz /= nl; } else { nx = 0.0f; ny = 1.0f; nz = 0.0f; }
                const float k = scale2 * e.radiance;
                const size_t record16 = base16 + rayEmitterArea_.size() / 4;
                const size_t firstTri16 = base16 + records * kRecord16 + it->second * 4;
                const float record[kRecord16 * 4] = {w.row0.x, w.row0.y, w.row0.z, w.row0.w,
                                                     w.row1.x, w.row1.y, w.row1.z, w.row1.w,
                                                     w.row2.x, w.row2.y, w.row2.z, w.row2.w,
                                                     float(firstTri16), float(c.tris.size()), e.radiance, 0.0f,
                                                     nx, ny, nz, c.flatness,
                                                     c.r * k, c.g * k, c.b * k, c.area * scale2};
                rayEmitterArea_.insert(rayEmitterArea_.end(), record, record + kRecord16 * 4);
                rayEmitterList_[i * 12 + 10] = float(record16);
                rayEmitterList_[i * 12 + 11] = 1.0f;
            }
            rayEmitterArea_.insert(rayEmitterArea_.end(), tris.begin(), tris.end());
        }
    }
    if (rayRestirFrame_) emitters.swap(perFrame);   // out[]: the projectiles only (see above)
    const size_t n = std::min<size_t>(emitters.size(), capacity);
    std::partial_sort(emitters.begin(), emitters.begin() + std::ptrdiff_t(n), emitters.end(),
                      [](const Emitter& p, const Emitter& q) { return p.score > q.score; });
    // A segment takes two entries: its start with the thickness negated, then its end (rtreflect.hlsli rayGlowEntryLight).
    uint32_t slots = 0;
    for (size_t i = 0; i < n; ++i) {
        const Emitter& e = emitters[i];
        const uint32_t need = e.segment ? 2u : 1u;
        if (slots + need > capacity) continue;
        out[2 * slots] = Vec4f{e.x, e.y, e.z, e.segment ? -e.radius : e.radius};
        // w: its reach, where its light falls to kGlowFloor (the shader skips it beyond; for a segment, from its nearest point).
        const float power = 0.299f * e.r + 0.587f * e.g + 0.114f * e.b;
        out[2 * slots + 1] = Vec4f{e.r, e.g, e.b, std::max(std::sqrt(power / (3.14159265f * kGlowFloor)), e.radius)};
        if (e.segment) {
            out[2 * slots + 2] = Vec4f{e.ex, e.ey, e.ez, 0.0f};
            out[2 * slots + 3] = Vec4f{0.0f, 0.0f, 0.0f, 0.0f};
        }
        slots += need;
    }
    return slots;
}

// OPENRASA_RTVIEW: every pixel's camera ray against the scene, compared with the depth buffer (shaders/rtview.hlsl).
void VulkanRenderer::recordRayView(gpu::CommandBuffer* commands) {
    struct RayViewUniforms {
        Mat4 inverseViewProjection;
        Vec4f cameraPosition;
        Vec4f viewport;
    } u{};
    u.inverseViewProjection = inverse(viewProjection_);
    u.cameraPosition = cameraPosition_;
    u.viewport = Vec4f{1.0f / float(width_), 1.0f / float(height_), 0, 0};
    gpu::ColorTargetInfo colour = {};
    colour.texture = colour_;
    colour.load_op = gpu::LOADOP_DONT_CARE;
    colour.store_op = gpu::STOREOP_STORE;
    gpu::RenderPass* pass = beginPass(commands, &colour, nullptr);
    gpu::BindGraphicsPipeline(pass, rayViewPipeline_);
    const gpu::TextureSamplerBinding depthBinding = {depth_, pointSampler_};
    gpu::BindFragmentSamplers(pass, 0, &depthBinding, 1);
    gpu::BindFragmentStorageBuffers(pass, 0, &rayInfoBuffer_, 1);
    gpu::BindFragmentAccelerationStructure(pass, rayTop_);
    gpu::BindFragmentTextureTable(pass, rayTextures_.data(), uint32_t(rayTextures_.size()), linearSampler_);
    gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
    gpu::DrawPrimitives(pass, 3, 1, 0, 0);
    gpu::EndRenderPass(pass);
}

// The lighting pass's samplers, storage buffers, scene, texture table and uniforms (deferred.hlsl patched by build_shaders.py), shared by
// the composite and the accumulation pass: rtreflect.hlsli's four after the composite's eight (the environment cube, the terrain's
// layers / indices / relative opacities - stand-ins when there is no terrain; read only with rayFrameData[0].w set), then the accumulation targets.
void VulkanRenderer::bindRayLighting(gpu::CommandBuffer* commands, gpu::RenderPass* pass, gpu::Texture* accumulation, gpu::Texture* bounce, bool ray,
                                     gpu::Texture* extra0, gpu::Texture* extra1, float accumulationPass, gpu::Texture* extra2) {
    const TerrainMaterial* t = rayTerrain_;
    const gpu::TextureSamplerBinding samplers[17] = {{gbuffer_[0], pointSampler_}, {gbuffer_[1], pointSampler_}, {gbuffer_[2], pointSampler_},
                                                       {depth_, pointSampler_}, {shadowMap_, shadowSampler_}, {globes_, clampSampler_},
                                                       {shadowAtlas_, pointSampler_}, {cookies_, clampSampler_},
                                                       {environment_ ? environment_ : blackCube_, clampSampler_},
                                                       {t && t->layers ? t->layers : cookies_, linearSampler_},
                                                       {t && t->layerIndices ? t->layerIndices : white_, pointSampler_},
                                                       {t && t->layerRelativeOpacities ? t->layerRelativeOpacities : white_, pointSampler_},
                                                       {accumulation ? accumulation : white_, clampSampler_},
                                                       {bounce ? bounce : black_, clampSampler_},
                                                       {extra0 ? extra0 : black_, pointSampler_},
                                                       {extra1 ? extra1 : black_, pointSampler_},
                                                       {extra2 ? extra2 : black_, clampSampler_}};
    countTextureBind();
    if (ray) {
        // rtcomposite: the seventeen, then the placed lights' light and specular (17, 18; recordLightVolumes) - read by the composite;
        // the accumulation pass (the same layout) does not read them.
        gpu::TextureSamplerBinding all[19];
        for (int k = 0; k < 17; ++k) all[k] = samplers[k];
        all[17] = {gbuffer_[3] ? gbuffer_[3] : black_, pointSampler_};
        all[18] = {gbuffer_[4] ? gbuffer_[4] : black_, pointSampler_};
        gpu::BindFragmentSamplers(pass, 0, all, 19);
    } else {
        // deferred.hlsl's composite: the eight, then the placed lights' light and specular (recordLightVolumes).
        gpu::TextureSamplerBinding plain[10];
        for (int k = 0; k < 8; ++k) plain[k] = samplers[k];
        plain[8] = {gbuffer_[3] ? gbuffer_[3] : black_, pointSampler_};
        plain[9] = {gbuffer_[4] ? gbuffer_[4] : black_, pointSampler_};
        gpu::BindFragmentSamplers(pass, 0, plain, 10);
    }
    if (ray) {
        gpu::Buffer* buffers[3] = {localShadowBuffer_, rayInfoBuffer_, rayFrameBuffer_};
        gpu::BindFragmentStorageBuffers(pass, 0, buffers, 3);
        gpu::BindFragmentAccelerationStructure(pass, rayTop_);
        gpu::BindFragmentTextureTable(pass, rayTextures_.data(), uint32_t(rayTextures_.size()), linearSampler_);
    } else {
        gpu::BindFragmentStorageBuffers(pass, 0, &localShadowBuffer_, 1);
    }
    CompositeUniforms u{};
    u.inverseViewProjection = inverse(viewProjection_);
    u.lightDirection = towardsLight_;
    u.viewport = Vec4f{1.0f / float(width_), 1.0f / float(height_), gbufferView() ? float(lighting_.displayDebug) : 0.0f, accumulationPass};
    u.lighting = lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, shadowsActive_, float(shadowSize));
    u.lighting.localCount.z = float(std::clamp(lighting_.localCount, 0, SceneLighting::maxLocalLights));   // the light list (deferred.hlsl)
    gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
}

// The sun's shadow, the sky's occlusion and the bounced light, one ray each per pixel, blended with the previous frames
// (shaders/rtaccum.hlsli, the lighting pass's second entry point). Writes rayAccum_ / rayBounceTarget_[rayAccumCurrent_] from the
// other pair (the history); the frame data (uploadRayInfos) says whether the history is usable - dropped after a frame without this
// pass or a resize.
void VulkanRenderer::releaseRayHalfTargets() {
    for (gpu::Texture** set : {rayHalfAccum_, rayHalfBounce_})
        for (int k = 0; k < 2; ++k) {
            if (set[k]) gpu::ReleaseTexture(device_, set[k]);
            set[k] = nullptr;
        }
    for (gpu::Texture*& t : rayHalfScratch_) {
        if (t) gpu::ReleaseTexture(device_, t);
        t = nullptr;
    }
    rayHalfCleared_ = false;
}

void VulkanRenderer::recordRayAccumulation(gpu::CommandBuffer* commands) {
    const uint32_t previous = rayAccumCurrent_;
    rayAccumCurrent_ ^= 1u;
    // Medium / low quality: the bounce (medium, rtaccum.hlsli pass 4) or the sky and the bounce (low, pass 1) first, at half size, into
    // their own history pair; the full-size pass below takes them from rayHalfBounce_[current] (passes 3 / 2).
    float fullPass = 0.0f;
    const bool halfSky = rayQuality_ == 0 && raySkyFrame_;
    if (rayQuality_ < 2 && (rayBounceFrame_ || halfSky)) {
        if (!rayHalfAccum_[0]) {
            gpu::TextureCreateInfo info = {};
            info.type = gpu::TEXTURETYPE_2D;
            info.width = (width_ + 1) / 2;
            info.height = (height_ + 1) / 2;
            info.layer_count_or_depth = 1;
            info.num_levels = 1;
            info.sample_count = gpu::SAMPLECOUNT_1;
            info.format = gbufferFormat_;
            info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
            for (gpu::Texture** set : {rayHalfAccum_, rayHalfBounce_})
                for (int k = 0; k < 2; ++k) {
                    set[k] = gpu::CreateTexture(device_, &info);
                    if (!set[k]) fail("gpu::CreateTexture (half-size ray accumulation)");
                }
            for (gpu::Texture*& t : rayHalfScratch_) {
                t = gpu::CreateTexture(device_, &info);
                if (!t) fail("gpu::CreateTexture (half-size ray accumulation)");
            }
        }
        if (!rayHalfCleared_) {
            // New targets hold garbage: the history pair cleared (w 0 = no history).
            gpu::ColorTargetInfo clear[4] = {};
            gpu::Texture* const textures[4] = {rayHalfAccum_[0], rayHalfAccum_[1], rayHalfBounce_[0], rayHalfBounce_[1]};
            for (int k = 0; k < 4; ++k) {
                clear[k].texture = textures[k];
                clear[k].clear_color = SDL_FColor{0, 0, 0, 0};
                clear[k].load_op = gpu::LOADOP_CLEAR;
                clear[k].store_op = gpu::STOREOP_STORE;
            }
            gpu::EndRenderPass(beginPass(commands, clear, nullptr, 4));
            rayHalfCleared_ = true;
        }
        gpu::ColorTargetInfo half[5] = {};
        half[0].texture = rayHalfAccum_[rayAccumCurrent_];
        half[1].texture = rayHalfBounce_[rayAccumCurrent_];
        half[2].texture = rayHalfScratch_[0];
        half[3].texture = rayHalfScratch_[1];
        half[4].texture = rayHalfScratch_[2];
        for (gpu::ColorTargetInfo& target : half) {
            target.load_op = gpu::LOADOP_DONT_CARE;
            target.store_op = gpu::STOREOP_STORE;
        }
        gpu::RenderPass* halfPass = beginPass(commands, half, nullptr, 5);
        gpu::BindGraphicsPipeline(halfPass, rayAccumPipeline_);
        bindRayLighting(commands, halfPass, rayHalfAccum_[previous], rayHalfBounce_[previous], true, nullptr, nullptr,
                        rayQuality_ == 0 ? 1.0f : 4.0f);
        countDraw(3);
        gpu::DrawPrimitives(halfPass, 3, 1, 0, 0);
        gpu::EndRenderPass(halfPass);
        fullPass = rayQuality_ == 0 ? 2.0f : 3.0f;
    } else if (rayHalfAccum_[0]) {
        releaseRayHalfTargets();
    }
    gpu::ColorTargetInfo targets[5] = {};
    targets[0].texture = rayAccum_[rayAccumCurrent_];
    targets[1].texture = rayBounceTarget_[rayAccumCurrent_];
    targets[2].texture = rayReservoirA_[rayAccumCurrent_];
    targets[3].texture = rayReservoirB_[rayAccumCurrent_];
    targets[4].texture = rayGlowTarget_[rayAccumCurrent_];
    for (gpu::ColorTargetInfo& target : targets) {
        target.load_op = gpu::LOADOP_DONT_CARE;
        target.store_op = gpu::STOREOP_STORE;
    }
    gpu::RenderPass* pass = beginPass(commands, targets, nullptr, 5);
    gpu::BindGraphicsPipeline(pass, rayAccumPipeline_);
    bindRayLighting(commands, pass, rayAccum_[previous], rayBounceTarget_[previous], true, rayReservoirA_[previous], rayReservoirB_[previous],
                    fullPass, fullPass > 0.0f ? rayHalfBounce_[rayAccumCurrent_] : nullptr);
    countDraw(3);
    gpu::DrawPrimitives(pass, 3, 1, 0, 0);
    gpu::EndRenderPass(pass);
    rayPreviousViewProjection_ = viewProjection_;
    rayPreviousCamera_ = cameraPosition_;
    rayAccumLastFrame_ = rayFrame_;
    rayAccumValid_ = true;
    ++rayAccumFrameNumber_;
}

// The bounced light denoised (rtdenoise.hlsli: SVGF): the variance (pass 10), then four a-trous rounds (11 .. 14, taps 1 .. 8 pixels
// apart), each a full-screen draw reading the previous result as the bounce (slot 13) and writing the other rayDenoise_ target.
void VulkanRenderer::recordRayDenoise(gpu::CommandBuffer* commands) {
    gpu::Texture* source = rayBounceTarget_[rayAccumCurrent_];
    int target = 0;
    for (int round = 0; round < 5; ++round) {
        gpu::ColorTargetInfo colour = {};
        colour.texture = rayDenoise_[target];
        colour.load_op = gpu::LOADOP_DONT_CARE;
        colour.store_op = gpu::STOREOP_STORE;
        gpu::RenderPass* pass = beginPass(commands, &colour, nullptr);
        gpu::BindGraphicsPipeline(pass, rayDenoisePipeline_);
        bindRayLighting(commands, pass, rayAccum_[rayAccumCurrent_], source, true, nullptr, nullptr, 10.0f + float(round));
        countDraw(3);
        gpu::DrawPrimitives(pass, 3, 1, 0, 0);
        gpu::EndRenderPass(pass);
        source = rayDenoise_[target];
        target ^= 1;
    }
    rayDenoised_ = source;
}

// The light volumes (lightvolume.hlsl): a unit sphere - an icosahedron split once (80 faces), pushed out so its faces lie outside the unit
// sphere - and a unit cone - apex at the origin, a 10-sided base at z 1 around the unit circle (the game's spot volume has 10 sides) -
// both wound so that the outside faces are the front faces (clockwise in this renderer). The pipeline culls front faces: each volume
// draws its far side, which covers every pixel it can light whether the camera is in it or not; no depth target (the vertex shader keeps z
// inside the depth range).
void VulkanRenderer::createLightVolumes() {
    lightVolumeVertex_ = createShader(lightVolumeVertexDxil, sizeof lightVolumeVertexDxil, lightVolumeVertexSpirv, sizeof lightVolumeVertexSpirv,
                                      "vsVolume", gpu::SHADERSTAGE_VERTEX, 0);
    lightVolumeFragment_ = createShader(lightVolumeFragmentDxil, sizeof lightVolumeFragmentDxil, lightVolumeFragmentSpirv,
                                        sizeof lightVolumeFragmentSpirv, "psVolume", gpu::SHADERSTAGE_FRAGMENT, 8, 1);
    struct P {
        float x, y, z;
    };
    auto sub3 = [](P a, P b) { return P{a.x - b.x, a.y - b.y, a.z - b.z}; };
    auto cross3 = [](P a, P b) { return P{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    auto dot3 = [](P a, P b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    auto norm3 = [&](P a) {
        const float l = std::sqrt(dot3(a, a));
        return P{a.x / l, a.y / l, a.z / l};
    };
    std::vector<P> triangles;
    // Each triangle wound so that cross(b - a, c - a) points away from the solid's inner point.
    auto add = [&](P a, P b, P c, P inner) {
        const P centre{(a.x + b.x + c.x) / 3, (a.y + b.y + c.y) / 3, (a.z + b.z + c.z) / 3};
        if (dot3(cross3(sub3(b, a), sub3(c, a)), sub3(centre, inner)) < 0) std::swap(b, c);
        triangles.push_back(a);
        triangles.push_back(b);
        triangles.push_back(c);
    };
    {
        const float t = (1.0f + std::sqrt(5.0f)) / 2.0f;
        const P v[12] = {{-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t}, {0, -1, -t}, {0, 1, -t},
                         {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}};
        const int f[20][3] = {{0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4}, {11, 10, 2}, {10, 7, 6}, {7, 1, 8},
                              {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8}, {3, 8, 9}, {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1}};
        std::vector<P> faces;
        for (const auto& face : f) {
            const P a = norm3(v[face[0]]), b = norm3(v[face[1]]), c = norm3(v[face[2]]);
            const P ab = norm3(P{a.x + b.x, a.y + b.y, a.z + b.z}), bc = norm3(P{b.x + c.x, b.y + c.y, b.z + c.z}),
                    ca = norm3(P{c.x + a.x, c.y + a.y, c.z + a.z});
            for (const P* q : {&a, &ab, &ca, &ab, &b, &bc, &ca, &bc, &c, &ab, &bc, &ca}) faces.push_back(*q);
        }
        // Faces pushed out to the unit sphere's tangent planes at the least: scaled by 1 / the least distance of a face plane.
        float inner = 1.0f;
        for (size_t k = 0; k < faces.size(); k += 3) {
            const P n = norm3(cross3(sub3(faces[k + 1], faces[k]), sub3(faces[k + 2], faces[k])));
            inner = std::min(inner, std::fabs(dot3(n, faces[k])));
        }
        for (size_t k = 0; k < faces.size(); k += 3) {
            const P a{faces[k].x / inner, faces[k].y / inner, faces[k].z / inner};
            const P b{faces[k + 1].x / inner, faces[k + 1].y / inner, faces[k + 1].z / inner};
            const P c{faces[k + 2].x / inner, faces[k + 2].y / inner, faces[k + 2].z / inner};
            add(a, b, c, P{0, 0, 0});
        }
    }
    lightVolumeSphereVertices_ = uint32_t(triangles.size());
    {
        const int sides = 10;
        const float radius = 1.0f / std::cos(3.14159265f / float(sides));   // the base's sides outside the unit circle
        const P apex{0, 0, 0}, base{0, 0, 1}, inner{0, 0, 0.75f};
        for (int k = 0; k < sides; ++k) {
            const float a0 = 2.0f * 3.14159265f * float(k) / float(sides), a1 = 2.0f * 3.14159265f * float(k + 1) / float(sides);
            const P r0{radius * std::cos(a0), radius * std::sin(a0), 1}, r1{radius * std::cos(a1), radius * std::sin(a1), 1};
            add(apex, r0, r1, inner);
            add(base, r1, r0, inner);
        }
    }
    lightVolumeConeVertices_ = uint32_t(triangles.size()) - lightVolumeSphereVertices_;
    gpu::BufferCreateInfo bufferInfo = {};
    bufferInfo.usage = gpu::BUFFERUSAGE_VERTEX;
    bufferInfo.size = uint32_t(triangles.size() * sizeof(P));
    lightVolumeMesh_ = gpu::CreateBuffer(device_, &bufferInfo);
    if (!lightVolumeMesh_) fail("gpu::CreateBuffer (light volumes)");
    uploadBuffer(lightVolumeMesh_, triangles.data(), bufferInfo.size);
    createLightVolumePipelines(lightVolumeFragment_, lightVolumePipeline_, lightVolumeFullPipeline_);
}

// The volume pipeline (front faces culled, ONE / ONE into the two RGBA16F targets) and its full-screen twin, for a fragment shader.
void VulkanRenderer::createLightVolumePipelines(gpu::Shader* fragment, gpu::GraphicsPipeline*& volume, gpu::GraphicsPipeline*& full) {
    gpu::VertexBufferDescription buffer = {};
    buffer.slot = 0;
    buffer.pitch = sizeof(float) * 3;
    buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
    gpu::VertexAttribute attribute = {};
    attribute.location = 0;
    attribute.format = gpu::VERTEXELEMENTFORMAT_FLOAT3;
    gpu::ColorTargetDescription targets[2] = {};
    for (gpu::ColorTargetDescription& target : targets) {
        target.format = gbufferFormat_;
        target.blend_state.enable_blend = true;
        target.blend_state.src_color_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.dst_color_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.color_blend_op = gpu::BLENDOP_ADD;
        target.blend_state.src_alpha_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.dst_alpha_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.alpha_blend_op = gpu::BLENDOP_ADD;
    }
    gpu::GraphicsPipelineCreateInfo info = {};
    info.vertex_shader = lightVolumeVertex_;
    info.fragment_shader = fragment;
    info.vertex_input_state.vertex_buffer_descriptions = &buffer;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = &attribute;
    info.vertex_input_state.num_vertex_attributes = 1;
    info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
    info.rasterizer_state.cull_mode = gpu::CULLMODE_FRONT;
    info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
    info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
    info.target_info.color_target_descriptions = targets;
    info.target_info.num_color_targets = 2;
    volume = gpu::CreateGraphicsPipeline(device_, &info);
    if (!volume) fail("gpu::CreateGraphicsPipeline (light volumes)");
    info.vertex_shader = fullscreenVertex_;
    info.vertex_input_state = {};
    info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
    full = gpu::CreateGraphicsPipeline(device_, &info);
    if (!full) fail("gpu::CreateGraphicsPipeline (full-screen light volume)");
}

// The placed lights into gbuffer_[3] (light) and gbuffer_[4] (specular), cleared first: one volume per light of the list (the slot
// buffer's, uploadLocalShadows) - a sphere for point lights (the range) and plane lights (their half diagonal: listedLightOut's bound), a
// cone along a spot light's axis (length the range, base radius range x tan(penumbra / 2)); a spot of nearly 180 degrees or more gets a
// sphere of its bound (range / cos(penumbra / 2), far beyond the view when it has none). Legacy-only lights (render class 2) are not
// drawn - the deferred pass skips them.
void VulkanRenderer::recordLightVolumes(gpu::CommandBuffer* commands) {
    gpu::ColorTargetInfo targets[2] = {};
    for (int k = 0; k < 2; ++k) {
        targets[k].texture = gbuffer_[3 + k];
        targets[k].clear_color = SDL_FColor{0, 0, 0, 0};
        targets[k].load_op = gpu::LOADOP_CLEAR;
        targets[k].store_op = gpu::STOREOP_STORE;
        targets[k].cycle = true;
    }
    gpu::RenderPass* pass = beginPass(commands, targets, nullptr, 2);
    const int listCount = std::clamp(lighting_.localCount, 0, SceneLighting::maxLocalLights);
    // Ray-traced frames: rtvolume, whose placed-light shadows are rays (rtshadows.hlsli) - as the ray-traced composite had them.
    const bool ray = rayCompositeFrame_ && rayLightVolumePipeline_;
    gpu::GraphicsPipeline* const volumePipeline = ray ? rayLightVolumePipeline_ : lightVolumePipeline_;
    gpu::GraphicsPipeline* const fullPipeline = ray ? rayLightVolumeFullPipeline_ : lightVolumeFullPipeline_;
    if (listCount > 0 && volumePipeline) {
        gpu::BufferBinding vertexBinding = {lightVolumeMesh_, 0};
        gpu::GraphicsPipeline* bound = nullptr;
        const gpu::TextureSamplerBinding samplers[8] = {{gbuffer_[0], pointSampler_}, {gbuffer_[1], pointSampler_}, {gbuffer_[2], pointSampler_},
                                                        {depth_, pointSampler_}, {shadowMap_, shadowSampler_}, {globes_, clampSampler_},
                                                        {shadowAtlas_, pointSampler_}, {cookies_, clampSampler_}};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, 8);
        if (ray) {
            gpu::Buffer* buffers[3] = {localShadowBuffer_, rayInfoBuffer_, rayFrameBuffer_};
            gpu::BindFragmentStorageBuffers(pass, 0, buffers, 3);
            gpu::BindFragmentAccelerationStructure(pass, rayTop_);
            gpu::BindFragmentTextureTable(pass, rayTextures_.data(), uint32_t(rayTextures_.size()), linearSampler_);
        } else {
            gpu::BindFragmentStorageBuffers(pass, 0, &localShadowBuffer_, 1);
        }
        struct {
            Mat4 inverseViewProjection;
            Vec4f viewport, cameraPosition, lightIndex;
        } fragment{};
        fragment.inverseViewProjection = inverse(viewProjection_);
        fragment.viewport = Vec4f{1.0f / float(width_), 1.0f / float(height_), 0, 0};
        fragment.cameraPosition = Vec4f{cameraPosition_.x, cameraPosition_.y, cameraPosition_.z, lighting_.specular ? 0.0f : 1.0f};
        for (int k = 0; k < listCount; ++k) {
            if (lighting_.localBackColour[k].w > 1.5f) continue;   // legacy (forward) only
            const Vec4f& position = lighting_.localPosition[k];
            const Vec4f& spot = lighting_.localSpot[k];
            Mat4 model;
            bool cone = false;
            if (spot.w > -1.5f && spot.w > 0.1f) {
                // A spot: +z along its axis, the base circle at the range.
                tr::Vec3 axis{spot.x, spot.y, spot.z};
                const float length = std::sqrt(dot(axis, axis));
                if (length > 0.0f) {
                    axis = scaled(axis, 1.0f / length);
                    const tr::Vec3 up = std::fabs(axis.y) < 0.9f ? tr::Vec3{0, 1, 0} : tr::Vec3{1, 0, 0};
                    const tr::Vec3 x = normalized(cross(up, axis));
                    const tr::Vec3 y = cross(axis, x);
                    const float range = position.w;
                    const float base = range * std::sqrt(std::max(1.0f - spot.w * spot.w, 0.0f)) / spot.w;   // range x tan(half)
                    model.row0 = Vec4f{x.x * base, y.x * base, axis.x * range, position.x};
                    model.row1 = Vec4f{x.y * base, y.y * base, axis.y * range, position.y};
                    model.row2 = Vec4f{x.z * base, y.z * base, axis.z * range, position.z};
                    model.row3 = Vec4f{0, 0, 0, 1};
                    cone = true;
                }
            }
            if (!cone) {
                float radius = position.w;
                if (spot.w > -1.5f) radius = spot.w > 0.001f ? position.w / spot.w : 1.0e5f;
                model.row0 = Vec4f{radius, 0, 0, position.x};
                model.row1 = Vec4f{0, radius, 0, position.y};
                model.row2 = Vec4f{0, 0, radius, position.z};
                model.row3 = Vec4f{0, 0, 0, 1};
            }
            const Mat4 objectToClip = multiply(viewProjection_, model);
            gpu::PushVertexUniformData(commands, 0, &objectToClip, sizeof objectToClip);
            fragment.lightIndex = Vec4f{float(k), 0, 0, 0};
            gpu::PushFragmentUniformData(commands, 0, &fragment, sizeof fragment);
            const uint32_t count = cone ? lightVolumeConeVertices_ : lightVolumeSphereVertices_;
            countDraw(count);
            // The camera within the light's bound (+ 1 m: the near plane, the volumes' faces lying outside the bound): the volume would
            // cover the whole view - a full-screen triangle, which no near-plane clipping can cut.
            const float boundRadius = spot.w > -1.5f ? (spot.w > 0.001f ? position.w / spot.w : 1.0e5f) : position.w;
            const float dx = cameraPosition_.x - position.x, dy = cameraPosition_.y - position.y, dz = cameraPosition_.z - position.z;
            const bool inside = std::sqrt(dx * dx + dy * dy + dz * dz) < boundRadius * 1.15f + 1.0f;
            gpu::GraphicsPipeline* pipeline = inside ? fullPipeline : volumePipeline;
            if (pipeline != bound) {
                gpu::BindGraphicsPipeline(pass, pipeline);
                if (!inside) gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
                bound = pipeline;
            }
            if (inside) gpu::DrawPrimitives(pass, 3, 1, 0, 0);
            else gpu::DrawPrimitives(pass, count, 1, cone ? lightVolumeSphereVertices_ : 0, 0);

        }
    }
    gpu::EndRenderPass(pass);
}

void VulkanRenderer::recordComposite(gpu::CommandBuffer*& commands) {
    gpu::ColorTargetInfo colour = {};
    colour.texture = colour_;
    colour.clear_color = clearColour_;
    colour.load_op = gpu::LOADOP_CLEAR;
    colour.store_op = gpu::STOREOP_STORE;
    colour.cycle = true;
    gpu::RenderPass* pass = beginPass(commands, &colour, nullptr);
    gpu::BindGraphicsPipeline(pass, rayCompositeFrame_ ? rayCompositePipeline_ : compositePipeline_);
    bindRayLighting(commands, pass, rayAccumFrame_ ? rayAccum_[rayAccumCurrent_] : nullptr,
                    rayDenoised_ ? rayDenoised_ : rayAccumFrame_ ? rayBounceTarget_[rayAccumCurrent_] : nullptr, rayCompositeFrame_,
                    rayRestirFrame_ ? rayGlowTarget_[rayAccumCurrent_] : nullptr,
                    rayGlossyAccumFrame_ ? rayReservoirB_[rayAccumCurrent_] : nullptr);
    countDraw(3);
    gpu::DrawPrimitives(pass, 3, 1, 0, 0);
    gpu::EndRenderPass(pass);
}

void VulkanRenderer::releaseBloomTargets() {
    for (gpu::Texture** t : {&bloomBase_, &bloomMid_, &bloomHalf_, &bloomHalfBlur_, &bloomQuarter_[0], &bloomQuarter_[1], &bloomEighth_[0], &bloomEighth_[1]}) {
        if (*t) gpu::ReleaseTexture(device_, *t);
        *t = nullptr;
    }
}

void VulkanRenderer::ensureBloomTargets() {
    const uint32_t hw = std::max(1u, width_ / 2), hh = std::max(1u, height_ / 2);
    const uint32_t qw = std::max(1u, hw / 2), qh = std::max(1u, hh / 2);
    const uint32_t ew = std::max(1u, qw / 2), eh = std::max(1u, qh / 2);
    if (!bloomHalf_) {
        gpu::TextureCreateInfo info = {};
        info.type = gpu::TEXTURETYPE_2D;
        info.layer_count_or_depth = 1;
        info.num_levels = 1;
        info.sample_count = gpu::SAMPLECOUNT_1;
        info.format = gbufferFormat_;
        info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
        auto make = [&](uint32_t w, uint32_t h) {
            info.width = w;
            info.height = h;
            gpu::Texture* t = gpu::CreateTexture(device_, &info);
            if (!t) fail("gpu::CreateTexture (bloom)");
            return t;
        };
        bloomHalf_ = make(hw, hh);
        bloomHalfBlur_ = make(hw, hh);
        for (int k = 0; k < 2; ++k) {
            bloomQuarter_[k] = make(qw, qh);
            bloomEighth_[k] = make(ew, eh);
        }
        info.format = colourFormat_;
        info.usage = gpu::TEXTUREUSAGE_SAMPLER;
        bloomBase_ = make(width_, height_);
        bloomMid_ = make(width_, height_);
    }
}

void VulkanRenderer::recordBloom(gpu::CommandBuffer* commands) {
    const uint32_t hw = std::max(1u, width_ / 2), hh = std::max(1u, height_ / 2);
    const uint32_t qw = std::max(1u, hw / 2), qh = std::max(1u, hh / 2);
    const uint32_t ew = std::max(1u, qw / 2), eh = std::max(1u, qh / 2);
    struct BloomUniforms {
        Mat4 inverseViewProjection;
        Vec4f cameraPosition, fogColour, fogRange, params;
    } u{};
    u.inverseViewProjection = inverse(viewProjection_);
    u.cameraPosition = Vec4f{cameraPosition_.x, cameraPosition_.y, cameraPosition_.z, float(bloomView_)};
    u.fogColour = Vec4f{lighting_.fogColour.x, lighting_.fogColour.y, lighting_.fogColour.z, lighting_.fog ? 1.0f : 0.0f};
    u.fogRange = Vec4f{lighting_.fogStart, lighting_.fogDensity, 0, 0};
    // One full-screen triangle into target from the given textures (params: bloom.hlsl's).
    auto run = [&](gpu::Texture* target, gpu::GraphicsPipeline* pipeline, const gpu::TextureSamplerBinding* samplers, uint32_t count,
                   Vec4f params, bool load, bool clear = false) {
        gpu::ColorTargetInfo colour = {};
        colour.texture = target;
        colour.load_op = clear ? gpu::LOADOP_CLEAR : load ? gpu::LOADOP_LOAD : gpu::LOADOP_DONT_CARE;
        colour.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        colour.store_op = gpu::STOREOP_STORE;
        gpu::RenderPass* pass = beginPass(commands, &colour, nullptr);
        gpu::BindGraphicsPipeline(pass, pipeline);
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, count);
        u.params = params;
        gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        countDraw(3);
        gpu::DrawPrimitives(pass, 3, 1, 0, 0);
        gpu::EndRenderPass(pass);
    };
    // frameNow: the frame after the particles, before the refraction shells - the copy the refraction pass took (they are lenses, not
    // light: the hologram's tube draws the frame behind it x MatDiffuse x 2, and counted as added light it bloomed the hologram twice).
    const bool refracted = !refractDraws_.empty() && frameCopy_;
    const gpu::TextureSamplerBinding sources[5] = {{gbuffer_[2], pointSampler_}, {depth_, pointSampler_}, {bloomBase_, pointSampler_},
                                                   {bloomMid_, pointSampler_}, {refracted ? frameCopy_ : colour_, pointSampler_}};
    run(bloomHalf_, bloomExtractPipeline_, sources, 5, Vec4f{1.0f / float(hw), 1.0f / float(hh), 0, 0}, false);
    // Down a level, then blur it: horizontal into [1], vertical back into [0].
    auto level = [&](gpu::Texture* from, gpu::Texture** to, uint32_t w, uint32_t h) {
        const Vec4f texel{1.0f / float(w), 1.0f / float(h), 0, 0};
        gpu::TextureSamplerBinding one = {from, clampSampler_};
        run(to[0], bloomDownPipeline_, &one, 1, texel, false);
        one = {to[0], clampSampler_};
        run(to[1], bloomBlurPipeline_, &one, 1, Vec4f{texel.x, texel.y, texel.x, 0}, false);
        one = {to[1], clampSampler_};
        run(to[0], bloomBlurPipeline_, &one, 1, Vec4f{texel.x, texel.y, 0, texel.y}, false);
    };
    level(bloomHalf_, bloomQuarter_, qw, qh);
    level(bloomQuarter_[0], bloomEighth_, ew, eh);
    // The half level blurred in place (after the quarter was taken from it unblurred): the small scale. Not for /dl_showbloomsource,
    // which shows it as extracted.
    if (bloomView_ < 2) {
        const Vec4f texel{1.0f / float(hw), 1.0f / float(hh), 0, 0};
        gpu::TextureSamplerBinding one = {bloomHalf_, clampSampler_};
        run(bloomHalfBlur_, bloomBlurPipeline_, &one, 1, Vec4f{texel.x, texel.y, texel.x, 0}, false);
        one = {bloomHalfBlur_, clampSampler_};
        run(bloomHalf_, bloomBlurPipeline_, &one, 1, Vec4f{texel.x, texel.y, 0, texel.y}, false);
    }
    // The depth buffer fourth: the halos are held back from pixels in front of the glow they hold (bloom.hlsl psBloomAdd, params.w 1).
    const gpu::TextureSamplerBinding blurs[4] = {{bloomHalf_, clampSampler_}, {bloomQuarter_[0], clampSampler_}, {bloomEighth_[0], clampSampler_},
                                                 {depth_, pointSampler_}};
    // The debug views on black, x 4 to be seen (/dl_showbloom: the added light at 4 x the strength).
    run(colour_, bloomAddPipeline_, blurs, 4, Vec4f{1.0f / float(width_), 1.0f / float(height_), bloomView_ ? 4.0f * bloom_ : bloom_, 1.0f}, true,
        bloomView_ != 0);
}

// The overdraw / complexity pipelines (recordDebug): pass 0 overdraw (ONE / ONE, ZENABLE FALSE - no depth test or write), 1 complexity
// P0 (opaque, ZFUNC LESS, no depth write), 2 DrawWire (FILLMODE WIREFRAME, LESS, no depth write), 3 PerLight (ONE / ONE, LESS, depth
// write). stencil: 0 the terrain / opaque phase (writes 1), 1 the Sky phase (draws where it is still 0), 2 later phases, 3 later
// phases without back-face culling (particles).
gpu::GraphicsPipeline* VulkanRenderer::debugPipeline(bool terrain, int pass, int stencil) {
    gpu::GraphicsPipeline*& slot = debugPipelines_[terrain ? 1 : 0][pass][stencil];
    if (slot) return slot;
    gpu::VertexBufferDescription buffer = {};
    buffer.slot = 0;
    buffer.pitch = sizeof(MeshVertex);
    buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
    gpu::VertexAttribute attributes[8] = {};
    const gpu::VertexElementFormat formats[8] = {gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM,
                                                 gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT3,
                                                 gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT2};
    const uint32_t offsets[8] = {uint32_t(offsetof(MeshVertex, positionX)), uint32_t(offsetof(MeshVertex, normalX)), uint32_t(offsetof(MeshVertex, colour)),
                                 uint32_t(offsetof(MeshVertex, texU)), uint32_t(offsetof(MeshVertex, texU1)), uint32_t(offsetof(MeshVertex, tangentX)),
                                 uint32_t(offsetof(MeshVertex, binormalX)), uint32_t(offsetof(MeshVertex, texU2))};
    for (uint32_t k = 0; k < 8; ++k) {
        attributes[k].location = k;
        attributes[k].format = formats[k];
        attributes[k].offset = offsets[k];
    }
    gpu::ColorTargetDescription target = {};
    target.format = colourFormat_;
    if (pass == 0 || pass == 3) {
        target.blend_state.enable_blend = true;
        target.blend_state.src_color_blendfactor = target.blend_state.dst_color_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.src_alpha_blendfactor = target.blend_state.dst_alpha_blendfactor = gpu::BLENDFACTOR_ONE;
        target.blend_state.color_blend_op = target.blend_state.alpha_blend_op = gpu::BLENDOP_ADD;
    }
    gpu::GraphicsPipelineCreateInfo info = {};
    info.vertex_shader = terrain ? terrainVertex_ : sceneVertex_;
    info.fragment_shader = flatFragment_;
    info.vertex_input_state.vertex_buffer_descriptions = &buffer;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_attributes = attributes;
    info.vertex_input_state.num_vertex_attributes = 8;
    info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = pass == 2 ? gpu::FILLMODE_LINE : gpu::FILLMODE_FILL;
    info.rasterizer_state.cull_mode = stencil == 3 ? gpu::CULLMODE_NONE : gpu::CULLMODE_BACK;
    info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
    info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
    info.depth_stencil_state.compare_op = gpu::COMPAREOP_LESS;
    info.depth_stencil_state.enable_depth_test = pass != 0;
    info.depth_stencil_state.enable_depth_write = pass == 3;
    if (stencil <= 1) {
        gpu::StencilOpState op = {};
        op.fail_op = op.depth_fail_op = gpu::STENCILOP_KEEP;
        op.pass_op = stencil == 0 ? gpu::STENCILOP_REPLACE : gpu::STENCILOP_KEEP;
        op.compare_op = stencil == 0 ? gpu::COMPAREOP_ALWAYS : gpu::COMPAREOP_NOT_EQUAL;   // reference 1: the sky where it is 0
        info.depth_stencil_state.enable_stencil_test = true;
        info.depth_stencil_state.front_stencil_state = info.depth_stencil_state.back_stencil_state = op;
        info.depth_stencil_state.compare_mask = info.depth_stencil_state.write_mask = 0xff;
    }
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    info.target_info.depth_stencil_format = debugDepthFormat_;
    info.target_info.has_depth_stencil_target = true;
    slot = gpu::CreateGraphicsPipeline(device_, &info);
    if (!slot) fail("gpu::CreateGraphicsPipeline (debug view)");
    return slot;
}

// The game's overdraw / complexity views (VisualQuality::Apply FUN_007be550: view render mode 2 for /dl_overdraw and /dl_overdrawexpert,
// 3 for /dl_complexity; such a view is not deferred, FUN_007bfd10). Every piece, the terrain and the particles are drawn with their
// effect's _Overdraw / _Complexity technique - the same TROverdraw passes in every material effect (fx_2_0 parse of effects.glm,
// 2026-11-18):
//  overdraw - P0: ps_overdraw (0.166, 0.1, 0.01), ONE / ONE, ZENABLE FALSE;
//  complexity - P0: ps_complexity, a grey per effect (SceneView's table: 0.3 most TR / Pal, 0.5 the Pal parallax effects and TRHair, 0.6
//  TRDiffMapGlowMap* / TRDiffMapVertColorWave, 0.75 terrain, water, lava, refraction, TREloh), ZFUNC LESS, no depth write; DrawWire:
//  ps_red wireframe, LESS, no depth write; PerLight (annotations LightCount_Point 4, LightSupport_Point 0, PassFlags 1 = ePassRequired:
//  drawn for every piece, gfxLightTriage::SetCurrent): ps_lightcomplexity[gNumPointLights] = 0.1 x the point lights given (0: black,
//  but it still writes depth - what hides what is behind later pieces), ONE / ONE, LESS, depth write.
// The terrain draws only its technique's first pass (TerrainPhase::RenderOverdraw), so it writes no depth and gets no wireframe.
// A piece whose effect has no such technique is not drawn (GetTechniqueByRenderMode's empty list). No pass sets CULLMODE: the
// PalGlobalEffect baseline (CCW) culls back faces. The Sky phase still draws only on the background (Sky.fx: stencil EQUAL 255, the
// frame's stencil cleared to 255, PhaseOpaque / the terrain writing 0 / 1) - here the terrain and opaque pieces write stencil 1 and the
// sky draws where it is 0. Then PostRender_DisplayDebug: /dl_overdraw's PalUIDebug display (psOverdrawDisplay over a copy of the frame);
// /dl_complexity's (DisplayMode 1) shows the copy unchanged; /dl_overdrawexpert alone has none.
// The frame is cleared black (UNVERIFIED, see D3D9Renderer::record). Not the game's: the order of draws within a phase (OpenRasa's,
// sorted by material) - it decides what shows where no depth is written; particles drawn without culling (their quads are OpenRasa's
// own) and with the particle effect's grey (0.3); the point lights a piece counts are SceneView's forward triage mask (forwardLightMask);
// draws without a body (terrain, particles, water) count none, as the d3d9 renderer's terrain (gNumPointLights 0).
void VulkanRenderer::recordDebug(gpu::CommandBuffer* commands) {
    if (!debugDepth_ || debugDepthWidth_ != width_ || debugDepthHeight_ != height_) {
        if (debugDepth_) gpu::ReleaseTexture(device_, debugDepth_);
        gpu::TextureCreateInfo t = {};
        t.type = gpu::TEXTURETYPE_2D;
        t.width = width_;
        t.height = height_;
        t.layer_count_or_depth = 1;
        t.num_levels = 1;
        t.sample_count = gpu::SAMPLECOUNT_1;
        t.format = debugDepthFormat_;
        t.usage = gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        debugDepth_ = gpu::CreateTexture(device_, &t);
        if (!debugDepth_) fail("gpu::CreateTexture (debug depth / stencil)");
        debugDepthWidth_ = width_;
        debugDepthHeight_ = height_;
    }
    const bool overdraw = lighting_.debugRenderMode == 2;
    gpu::ColorTargetInfo colour = {};
    colour.texture = colour_;
    colour.clear_color = SDL_FColor{0, 0, 0, 1};
    colour.load_op = gpu::LOADOP_CLEAR;
    colour.store_op = gpu::STOREOP_STORE;
    colour.cycle = true;
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = debugDepth_;
    depth.clear_depth = 1.0f;
    depth.load_op = gpu::LOADOP_CLEAR;
    depth.store_op = gpu::STOREOP_DONT_CARE;
    depth.stencil_load_op = gpu::LOADOP_CLEAR;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    depth.clear_stencil = 0;
    depth.cycle = true;
    gpu::RenderPass* pass = beginPass(commands, &colour, &depth);
    gpu::SetStencilReference(pass, 1);
    resetBindCache();
    gpu::GraphicsPipeline* bound = nullptr;
    auto bind = [&](gpu::GraphicsPipeline* p) {
        if (p != bound) {
            gpu::BindGraphicsPipeline(pass, p);
            bound = p;
        }
    };
    // Point lights of a forward body's triage (forwardLightMask: two light-list indices + 1, only point lights; 0xffffffff = no body: none
    // counted).
    auto pointLights = [&](uint32_t mask) {
        if (mask == 0xffffffffu) return 0;
        return ((mask & 0xffffu) != 0 ? 1 : 0) + ((mask >> 16) != 0 ? 1 : 0);
    };
    auto drawMesh = [&](const GpuMesh* mesh, const Mat4& model, gpu::Buffer* skin, uint32_t boneBase, bool skinNormals, bool terrain,
                        int stencil, float grey, bool hasOverdraw, int points) {
        if (!mesh || !mesh->vertices || !mesh->indices || mesh->indexCount == 0 || mesh->lines) return;
        if (overdraw ? !hasOverdraw : grey < 0.0f) return;
        if (mesh != boundMesh_) {
            gpu::BufferBinding vertexBinding = {mesh->vertices, 0};
            gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
            gpu::BufferBinding indexBinding = {mesh->indices, 0};
            gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
            boundMesh_ = mesh;
        }
        VertexUniforms vertexUniforms{viewProjection_, model, skin ? 1u : 0u, boneBase, skinNormals ? 1u : 0u, 0};
        gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
        auto passDraw = [&](int p, const Vec4f& c) {
            bind(debugPipeline(terrain, p, stencil));
            if (!terrain) bindSkin(pass, skin);
            pushFragment(commands, &c, sizeof c);
            countDraw(mesh->indexCount);
            gpu::DrawIndexedPrimitives(pass, mesh->indexCount, 1, 0, 0, 0);
        };
        if (overdraw) {
            passDraw(0, Vec4f{0.166f, 0.1f, 0.01f, 1.0f});
            return;
        }
        passDraw(1, Vec4f{grey, grey, grey, 1.0f});
        if (terrain) return;                    // TerrainPhase draws its technique's first pass only (the d3d9 renderer's terrain)
        passDraw(2, Vec4f{1.0f, 0.0f, 0.0f, 1.0f});
        const float l = 0.1f * float(std::min(points, 4));
        passDraw(3, Vec4f{l, l, l, 1.0f});
    };
    auto drawItem = [&](const DrawItem& item, int stencil) {
        const bool terrain = item.terrain != nullptr;
        drawMesh(item.mesh, item.model, terrain ? nullptr : item.skinVertices, item.boneBase, item.skinNormals, terrain, stencil,
                 terrain ? 0.75f : item.complexity, terrain || item.overdraw, terrain ? 0 : pointLights(item.forwardLightMask));
    };
    auto drawParticleBatches = [&](bool sky) {
        if (!particleBuffer_) return;
        for (const ParticleBatch& b : particleBatches_) {
            if (b.sky != sky || b.count < 3) continue;
            gpu::BufferBinding vertexBinding = {particleBuffer_, 0};
            gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
            boundMesh_ = nullptr;
            VertexUniforms vertexUniforms{viewProjection_, identityMatrix()};
            gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
            for (int p = overdraw ? 0 : 1; p <= (overdraw ? 0 : 2); ++p) {
                bind(debugPipeline(false, p, sky ? 1 : 3));
                bindSkin(pass, nullptr);
                const Vec4f c = overdraw ? Vec4f{0.166f, 0.1f, 0.01f, 1.0f} : p == 1 ? Vec4f{0.3f, 0.3f, 0.3f, 1.0f} : Vec4f{1.0f, 0.0f, 0.0f, 1.0f};
                pushFragment(commands, &c, sizeof c);
                countDraw(b.count);
                gpu::DrawPrimitives(pass, b.count, 1, b.first, 0);
            }
        }
    };
    // The terrain and the opaque phase (stencil 1), the Sky phase (where nothing was), then the later phases.
    // /dl_overdraw(expert): the terrain marks no stencil, so the Sky phase counts over bare ground but not over models - retail's view
    // (2026-11-24, the user's screenshots at Alia Das): bare ground 7 layers in retail against 2 in OpenRasa, the player 3 in both, so the
    // extra layers stop at models and not at the terrain. TerrainGeoPieceClient::Draw (0x00844a20) draws only its first pass in render
    // modes 2 / 3; which state leaves the stencil unwritten there is NOT traced. /dl_complexity keeps the terrain's stencil (its view
    // matched retail with it).
    for (const DrawItem& item : draws_)
        if (item.terrain) drawItem(item, overdraw ? 2 : 0);
    for (const DrawItem& item : draws_)
        if (!item.terrain && !item.sky) drawItem(item, 0);
    for (const DrawItem& item : draws_)
        if (item.sky) drawItem(item, 1);
    for (const DrawItem& item : skyDraws_) drawItem(item, 1);
    drawParticleBatches(true);
    for (const WaterItem& item : waterDraws_)
        drawMesh(item.mesh, item.model, nullptr, 0, true, false, 2, 0.75f, true, 0);
    for (const DrawItem& item : translucentDraws_) drawItem(item, 2);
    for (const TransporterItem& item : transporterDraws_)
        drawMesh(item.mesh, item.model, item.skinVertices, item.boneBase, item.skinNormals, false, 2, 0.3f, true, 0);
    for (const DrawItem& item : additiveDraws_) drawItem(item, 2);
    drawParticleBatches(false);
    for (const RefractItem& item : refractDraws_)
        drawMesh(item.mesh, item.model, item.skinVertices, item.boneBase, item.skinNormals, false, 2, 0.75f, true, 0);
    for (const DrawItem& item : hudDraws_) drawItem(item, 2);
    gpu::EndRenderPass(pass);
    if (!overdraw || lighting_.debugDisplayMode != 0) return;
    // /dl_overdraw: the display over a copy of the frame.
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TextureLocation from = {}, to = {};
    from.texture = colour_;
    to.texture = frameCopy_;
    gpu::CopyTextureToTexture(copy, &from, &to, width_, height_, 1, false);
    gpu::EndCopyPass(copy);
    if (!overdrawDisplayPipeline_) {
        gpu::ColorTargetDescription target = {};
        target.format = colourFormat_;
        gpu::GraphicsPipelineCreateInfo info = {};
        info.vertex_shader = fullscreenVertex_;
        info.fragment_shader = overdrawDisplayFragment_;
        info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
        info.rasterizer_state.cull_mode = gpu::CULLMODE_NONE;
        info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &target;
        info.target_info.num_color_targets = 1;
        overdrawDisplayPipeline_ = gpu::CreateGraphicsPipeline(device_, &info);
        if (!overdrawDisplayPipeline_) fail("gpu::CreateGraphicsPipeline (overdraw display)");
    }
    gpu::ColorTargetInfo display = {};
    display.texture = colour_;
    display.load_op = gpu::LOADOP_DONT_CARE;
    display.store_op = gpu::STOREOP_STORE;
    gpu::RenderPass* displayPass = beginPass(commands, &display, nullptr);
    gpu::BindGraphicsPipeline(displayPass, overdrawDisplayPipeline_);
    const gpu::TextureSamplerBinding sampler = {frameCopy_, pointSampler_};
    countTextureBind();
    gpu::BindFragmentSamplers(displayPass, 0, &sampler, 1);
    countDraw(3);
    gpu::DrawPrimitives(displayPass, 3, 1, 0, 0);
    gpu::EndRenderPass(displayPass);
}

// OpenRasa's optional water reflections: the game's unused reflection scene (TRasa::WaterPhase::UpdateReflectionScene, retail
// FUN_007c9f90; read 2026-11-01). The plane = the water piece nearest the camera (the game: the first reflecting piece, the one
// closest to the camera last frame), through its position with its local +y as the normal (D3DXPlaneFromPointNormal of the world
// matrix's second row); the main camera mirrored in it (D3DXMatrixReflect) with its up axis negated, so the image is upside down and
// the water samples it at (ndc.x, ndc.y) x 0.5 + 0.5 (water.hlsl WATER_REFLECT). Drawn: the frame's opaque pieces, terrain and sky with
// the forward pipelines (the game's reflection view renders in Normal mode), then every water piece black with TRWaterReflectClip
// (ZFUNC GREATEREQUAL, no depth writes: blanks what lies nearer than the water in the mirrored view). NOT the game's: the draw list is
// the main view's (culled for the main camera, not the mirrored one), the projection is the main one (the game: near 1, far min(main
// far, 300)), no translucent / additive pieces or particles.
void VulkanRenderer::recordReflection(gpu::CommandBuffer*& commands) {
    const WaterItem* nearest = nullptr;
    float best = 0;
    for (const WaterItem& item : waterDraws_) {
        if (item.material.lava) continue;      // lava does not reflect (no WaterReflectivity: PieceWrapper::Initialize)
        const float dx = item.model.row0.w - cameraPosition_.x, dy = item.model.row1.w - cameraPosition_.y, dz = item.model.row2.w - cameraPosition_.z;
        const float d = dx * dx + dy * dy + dz * dz;
        if (!nearest || d < best) nearest = &item, best = d;
    }
    if (!nearest) return;
    const tr::Vec3 n = normalized(tr::Vec3{nearest->model.row0.y, nearest->model.row1.y, nearest->model.row2.y});
    const tr::Vec3 p{nearest->model.row0.w, nearest->model.row1.w, nearest->model.row2.w};
    const float d = -(n.x * p.x + n.y * p.y + n.z * p.z);
    // R = I - 2 n n^T, translation -2 d n (column-vector convention).
    Mat4 reflect;
    reflect.row0 = Vec4f{1 - 2 * n.x * n.x, -2 * n.x * n.y, -2 * n.x * n.z, -2 * d * n.x};
    reflect.row1 = Vec4f{-2 * n.y * n.x, 1 - 2 * n.y * n.y, -2 * n.y * n.z, -2 * d * n.y};
    reflect.row2 = Vec4f{-2 * n.z * n.x, -2 * n.z * n.y, 1 - 2 * n.z * n.z, -2 * d * n.z};
    reflect.row3 = Vec4f{0, 0, 0, 1};
    Mat4 mirrored = multiply(viewProjection_, reflect);
    mirrored.row1 = Vec4f{-mirrored.row1.x, -mirrored.row1.y, -mirrored.row1.z, -mirrored.row1.w};   // up negated: winding kept

    if (!reflectColour_ || reflectWidth_ != width_ || reflectHeight_ != height_) {
        if (reflectColour_) gpu::ReleaseTexture(device_, reflectColour_);
        if (reflectDepth_) gpu::ReleaseTexture(device_, reflectDepth_);
        gpu::TextureCreateInfo info = {};
        info.type = gpu::TEXTURETYPE_2D;
        info.width = width_;
        info.height = height_;
        info.layer_count_or_depth = 1;
        info.num_levels = 1;
        info.sample_count = gpu::SAMPLECOUNT_1;
        info.format = colourFormat_;
        info.usage = gpu::TEXTUREUSAGE_COLOR_TARGET | gpu::TEXTUREUSAGE_SAMPLER;
        reflectColour_ = gpu::CreateTexture(device_, &info);
        info.format = depthFormat_;
        info.usage = gpu::TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        reflectDepth_ = gpu::CreateTexture(device_, &info);
        if (!reflectColour_ || !reflectDepth_) fail("gpu::CreateTexture (water reflection)");
        reflectWidth_ = width_;
        reflectHeight_ = height_;
    }

    const Mat4 mainViewProjection = viewProjection_;
    const Vec4f mainCamera = cameraPosition_;
    const tr::Vec3 eye = transformPoint(reflect, tr::Vec3{cameraPosition_.x, cameraPosition_.y, cameraPosition_.z});
    viewProjection_ = mirrored;
    cameraPosition_ = Vec4f{eye.x, eye.y, eye.z, mainCamera.w};
    ++lightingCacheFrame;

    gpu::ColorTargetInfo colour = {};
    colour.texture = reflectColour_;
    colour.clear_color = clearColour_;
    colour.load_op = gpu::LOADOP_CLEAR;
    colour.store_op = gpu::STOREOP_STORE;
    colour.cycle = true;
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = reflectDepth_;
    depth.clear_depth = 1.0f;
    depth.load_op = gpu::LOADOP_CLEAR;
    depth.store_op = gpu::STOREOP_DONT_CARE;
    depth.stencil_load_op = gpu::LOADOP_DONT_CARE;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    depth.cycle = true;
    gpu::RenderPass* pass = beginPass(commands, &colour, &depth);
    resetBindCache();
    gpu::GraphicsPipeline* bound = nullptr;
    const bool gbuffer = gbufferPass_;
    gbufferPass_ = false;
    for (const DrawItem& item : draws_)
        if (!item.mesh->lines) recordItem(commands, pass, item, bound);
    for (const DrawItem& item : skyDraws_) recordItem(commands, pass, item, bound);
    gbufferPass_ = gbuffer;

    // TRWaterReflectClip: each water piece black where it lies behind (or at) what the mirrored view drew.
    gpu::BindGraphicsPipeline(pass, waterClipPipeline_);
    struct ClipVertexUniforms {
        Mat4 viewProjection, model, normalMatrix;
        Vec4f eyePosition, fog, transform[8];
    };
    struct ClipFragmentUniforms {
        Vec4f hemiTop, hemiBottom, dirColour, dirDirection, fogColour, matSpecular, matRefractColour, params, screen, eye;
        Mat4 inverseViewProjection;
        Vec4f matReflectColour, reflectParams;
    };
    for (const WaterItem& item : waterDraws_) {
        if (item.material.lava) continue;
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        ClipVertexUniforms v{};
        v.viewProjection = mirrored;
        v.model = item.model;
        v.normalMatrix = inverseTranspose3(item.model);
        v.eyePosition = cameraPosition_;
        for (int k = 0; k < 8; ++k) v.transform[k] = item.material.transform[k];
        gpu::PushVertexUniformData(commands, 0, &v, sizeof v);
        ClipFragmentUniforms u{};
        u.eye = Vec4f{0, 0, 0, 3.0f};
        gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        const gpu::TextureSamplerBinding samplers[8] = {{white_, linearSampler_}, {white_, linearSampler_}, {white_, clampSampler_},
                                                          {white_, linearSampler_}, {whiteVolume_, volumeSampler_}, {frameCopy_, pointSampler_},
                                                          {frameCopy_, clampSampler_}, {white_, clampSampler_}};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, 8);
        countDraw(item.mesh->indexCount);
        gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
    }
    gpu::EndRenderPass(pass);

    viewProjection_ = mainViewProjection;
    cameraPosition_ = mainCamera;
    ++lightingCacheFrame;
    resetBindCache();
    reflectionDrawn_ = true;
}

// Water: over a copy of the frame so far, sampling the scene depth (depth_ is not attached; the shader tests against it).
void VulkanRenderer::recordWater(gpu::CommandBuffer*& commands) {
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TextureLocation from = {}, to = {};
    from.texture = colour_;
    to.texture = frameCopy_;
    gpu::CopyTextureToTexture(copy, &from, &to, width_, height_, 1, false);
    gpu::EndCopyPass(copy);
    gpu::ColorTargetInfo colour = {};
    colour.texture = colour_;
    colour.load_op = gpu::LOADOP_LOAD;
    colour.store_op = gpu::STOREOP_STORE;
    if (multisampling_) {
        colour.texture = msColour_;
        colour.resolve_texture = colour_;
        colour.store_op = gpu::STOREOP_RESOLVE_AND_STORE;
    }
    gpu::RenderPass* pass = beginPass(commands, &colour, nullptr);
    const bool rayWater = rayReflectionsFrame_ && rayWaterPipeline_;
    gpu::GraphicsPipeline* waterPipeline = rayWater ? rayWaterPipeline_ : reflectionDrawn_ ? waterReflectPipeline_ : waterPipeline_;
    gpu::BindGraphicsPipeline(pass, waterPipeline);
    // The ray variant (rtwater): its water uniforms without WATER_REFLECT's two, then the sun's direction and the lighting pass's values
    // (rtreflect.hlsli shades a reflection's hit with them).
    struct RayWaterUniforms {
        Vec4f hemiTop, hemiBottom, dirColour, dirDirection, fogColour, matSpecular, matRefractColour, params, screen, eye;
        Mat4 inverseViewProjection;
        Vec4f towards;
        LightingUniforms lighting;
    };
    static_assert(sizeof(RayWaterUniforms) <= 4096, "ray water uniforms exceed one uniform push");
    if (rayWater) {
        const TerrainMaterial* t = rayTerrain_;
        const gpu::TextureSamplerBinding extra[7] = {{environment_ ? environment_ : blackCube_, clampSampler_},
                                                      {t && t->layers ? t->layers : cookies_, linearSampler_},
                                                      {t && t->layerIndices ? t->layerIndices : white_, pointSampler_},
                                                      {t && t->layerRelativeOpacities ? t->layerRelativeOpacities : white_, pointSampler_},
                                                      {globes_, clampSampler_}, {shadowAtlas_, pointSampler_}, {cookies_, clampSampler_}};
        gpu::BindFragmentSamplers(pass, 7, extra, 7);
        gpu::Buffer* buffers[3] = {localShadowBuffer_, rayInfoBuffer_, rayFrameBuffer_};
        gpu::BindFragmentStorageBuffers(pass, 0, buffers, 3);
        gpu::BindFragmentAccelerationStructure(pass, rayTop_);
        gpu::BindFragmentTextureTable(pass, rayTextures_.data(), uint32_t(rayTextures_.size()), linearSampler_);
    }
    const LightingUniforms rayLighting = rayWater ? lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, shadowsActive_, float(shadowSize))
                                                  : LightingUniforms{};
    struct WaterVertexUniforms {
        Mat4 viewProjection;
        Mat4 model;
        Mat4 normalMatrix;
        Vec4f eyePosition;
        Vec4f fog;
        Vec4f transform[8];
    };
    struct WaterFragmentUniforms {
        Vec4f hemiTop, hemiBottom, dirColour, dirDirection, fogColour, matSpecular, matRefractColour, params, screen, eye;
        Mat4 inverseViewProjection;   // the WaterFallback technique's thickness (water.hlsl)
        Vec4f matReflectColour, reflectParams;   // WATER_REFLECT only
    };
    const tr::Vec3 towards = normalized(lighting_.forwardTowards);
    const Mat4 inverseViewProjection = inverse(viewProjection_);
    for (const WaterItem& item : waterDraws_) {
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        const WaterMaterial& m = item.material;
        WaterVertexUniforms v{};
        v.viewProjection = viewProjection_;
        v.model = item.model;
        v.normalMatrix = inverseTranspose3(item.model);
        v.eyePosition = cameraPosition_;
        v.fog = Vec4f{lighting_.fogStart, lighting_.fogDensity, lighting_.fog ? 1.0f : 0.0f, 0};
        for (int k = 0; k < 8; ++k) v.transform[k] = m.transform[k];
        gpu::PushVertexUniformData(commands, 0, &v, sizeof v);
        WaterFragmentUniforms u{};
        // The forward lights (gHemiLight, gDirLight[0]): the sky's hemi light and the combined directional light (Color only).
        u.hemiTop = lighting_.hemiTop;
        u.hemiBottom = lighting_.hemiBottom;
        u.dirColour = lighting_.forwardColour;
        u.dirDirection = Vec4f{-towards.x, -towards.y, -towards.z, 0};
        u.fogColour = Vec4f{lighting_.fogColour.x, lighting_.fogColour.y, lighting_.fogColour.z, 1};
        u.matSpecular = m.matSpecular;
        u.matRefractColour = m.matRefractColour;
        u.params = Vec4f{m.matPower, m.clampDepth != 0 ? 1.0f / m.clampDepth : 0.0f, m.refractionDisplacement, m.volumeDisplacement};
        u.screen = Vec4f{1.0f / float(width_), 1.0f / float(height_), projection_.row2.z, projection_.row2.w};
        u.eye = cameraPosition_;
        u.eye.w = refractions_ ? 1.0f : 0.0f;   // 0: the game's WaterFallback technique (refraction off)
        if (reflectionDrawn_) u.eye.w = 2.0f;   // the unused reflective technique (setWaterReflections)
        // TRLava: PS_LavaCompiled[DeferredMode] - the water phase sets DeferredMode = (render mode 5) on each piece (PieceWrapper::Render):
        // -1 the deferred element (thickness from the scene depth), -2 the forward one.
        if (m.lava) u.eye.w = deferred_ ? -1.0f : -2.0f;
        u.inverseViewProjection = inverseViewProjection;
        u.matReflectColour = m.matReflectColour;
        u.reflectParams = Vec4f{m.waterReflectivity, 0, 0, 0};
        if (rayWater) {
            RayWaterUniforms r{u.hemiTop, u.hemiBottom, u.dirColour, u.dirDirection, u.fogColour, u.matSpecular, u.matRefractColour, u.params,
                               u.screen, u.eye, u.inverseViewProjection, towardsLight_, rayLighting};
            gpu::PushFragmentUniformData(commands, 0, &r, sizeof r);
        } else {
            gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        }
        const gpu::TextureSamplerBinding samplers[7] = {{m.diffuse ? m.diffuse : white_, linearSampler_},
                                                          {m.normalMap ? m.normalMap : white_, linearSampler_},
                                                          {m.modifier ? m.modifier : white_, m.modifierWrap ? linearSampler_ : clampSampler_},
                                                          {m.normalMap1 ? m.normalMap1 : white_, linearSampler_},
                                                          {m.volume ? m.volume : whiteVolume_, volumeSampler_},
                                                          {depth_, pointSampler_},
                                                          {frameCopy_, clampSampler_}};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, samplers, 7);
        if (reflectionDrawn_ && !rayWater) {
            const gpu::TextureSamplerBinding reflection = {reflectColour_, clampSampler_};
            gpu::BindFragmentSamplers(pass, 7, &reflection, 1);
        }
        countDraw(item.mesh->indexCount);
        gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
    }
    gpu::EndRenderPass(pass);
}

// Shadow casters: the opaque lit draws (models and terrain) into the sun's depth map.
void VulkanRenderer::recordShadows(gpu::CommandBuffer*& commands) {
    size_t shadowDraws = 0;
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = shadowMap_;
    depth.clear_depth = 1.0f;
    depth.load_op = gpu::LOADOP_CLEAR;
    depth.store_op = gpu::STOREOP_STORE;
    depth.stencil_load_op = gpu::LOADOP_DONT_CARE;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    gpu::RenderPass* pass = beginPass(commands, nullptr, &depth);
    gpu::BindGraphicsPipeline(pass, shadowPipeline_);
    for (const std::vector<DrawItem>* list : {&draws_, &shadowOnlyDraws_})
    for (const DrawItem& item : *list) {
        if (item.mesh->lines || !item.lit || !item.castsShadow) continue;
        // Ray-traced shadows: skinned pieces (characters) are in the ray scene too (skinForRays), so the map holds nothing.
        if (rayShadowsFrame_) continue;
        // A mesh whose bounding sphere lies outside the map's square casts nothing into it (the map covers +-shadowExtent about its
        // centre; a skinned piece's stored vertices are its bind pose, so its sphere gets 4 m more).
        if (item.mesh->radius > 0.0f) {
            const Mat4& m = item.model;
            const tr::Vec3 centre = transformPoint(m, tr::Vec3{item.mesh->centreX, item.mesh->centreY, item.mesh->centreZ});
            const float sx = std::sqrt(m.row0.x * m.row0.x + m.row1.x * m.row1.x + m.row2.x * m.row2.x);
            const float sy = std::sqrt(m.row0.y * m.row0.y + m.row1.y * m.row1.y + m.row2.y * m.row2.y);
            const float sz = std::sqrt(m.row0.z * m.row0.z + m.row1.z * m.row1.z + m.row2.z * m.row2.z);
            const float radius = item.mesh->radius * std::max(sx, std::max(sy, sz)) + (item.skinVertices ? 4.0f : 0.0f);
            const tr::Vec3 ndc = transformPoint(shadowMatrix_, centre);
            const float r = radius / shadowExtent;
            if (ndc.x < -1.0f - r || ndc.x > 1.0f + r || ndc.y < -1.0f - r || ndc.y > 1.0f + r) continue;
        }
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        VertexUniforms vertexUniforms{shadowMatrix_, item.model, item.skinVertices ? 1u : 0u, item.boneBase, item.skinNormals ? 1u : 0u, 0}; vertexUniforms.sway = item.sway;
        gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
        bindSkin(pass, item.skinVertices);
        const bool alphaTest = !item.terrain && item.shadowCut > 0.0f;
        const gpu::TextureSamplerBinding sampler = {alphaTest && item.texture ? item.texture : white_, linearSampler_};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, &sampler, 1);
        const Vec4f options{alphaTest ? item.shadowCut : 0.0f, item.terrain ? 1.0f : 0.0f, 0, 0};
        SceneFragmentUniforms u{Vec4f{1, 1, 1, 1}, towardsLight_, options, Vec4f{0, 0, 0, 0},
                                lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, false, float(shadowSize))};
        gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        countDraw(item.mesh->indexCount);
        ++shadowDraws;
        gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
    }
    lastShadowDraws = shadowDraws;
    gpu::EndRenderPass(pass);
}

void VulkanRenderer::recordItem(gpu::CommandBuffer*& commands, gpu::RenderPass*& pass, const DrawItem& item, gpu::GraphicsPipeline*& bound) {
    if (lightingCacheFrame != lightingCache.frame) {
        lightingCache.lit = lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, shadowsActive_, float(shadowSize));
        lightingCache.frame = lightingCacheFrame;
    }
    // Terrain: TRTerrainClient's deferred passes set no CULLMODE, so PalGlobalEffect's CCW baseline culls its back faces
    // (seen from below, e.g. from Manhattan's subway, the game shows no terrain).
    gpu::GraphicsPipeline* pipeline = gbufferPass_ ? (item.terrain ? (cullBackFaces ? gbufferCulledTerrainPipeline_ : gbufferTerrainPipeline_)
                                                        : item.mesh->lines ? gbufferLinePipeline_
                                                        : cullBackFaces && item.lit && !item.twoSided ? gbufferCulledTrianglePipeline_ : gbufferTrianglePipeline_)
                                      : item.ghost ? (cullBackFaces && item.cullBlended ? culledGhostPipeline_ : ghostPipeline_)
                                      : item.terrain ? (cullBackFaces ? culledTerrainPipeline_ : terrainPipeline_) : item.addedAlpha ? (cullBackFaces && item.cullBlended ? culledAddedAlphaPipeline_ : addedAlphaPipeline_)
                                        : item.additive ? (cullBackFaces && item.cullBlended ? culledAdditivePipeline_ : additivePipeline_) : item.translucent ? (item.depthWrite ? (cullBackFaces && item.cullBlended ? culledDepthTranslucentPipeline_ : depthTranslucentPipeline_)
                                                                             : (cullBackFaces && item.cullBlended ? culledTranslucentPipeline_ : translucentPipeline_))
                                        : item.mesh->lines ? linePipeline_ : cullBackFaces && (item.lit || item.sky || item.emissivePiece) && !item.twoSided ? culledTrianglePipeline_ : trianglePipeline_;
    // Reflections: translucent pieces (glass, display cases, crystals) with the ray-traced reflection (rtforward). Not in a multisampled
    // pass (the variant's pipelines are single-sampled; deferred frames are never multisampled).
    // Not HUD-phase draws (the scope overlays), and not draws whose alpha (tint.w = MatDiffuse.a x the body's opacity) is 0: the game's
    // forward passes multiply everything, the environment term included, by that alpha, so a hidden body shows nothing - but rtforward's
    // glass alpha 1 - (1 - a)(1 - w) kept the reflected share w. Through a scope (camera profile Alpha 0, the camera inside the hidden
    // player's head) the player's pieces covered the view with a mirror image of the scene (user report, rocket launcher scope).
    if (pipelineOverride_) pipeline = pipelineOverride_;
    const bool rayForward = rayReflectionsFrame_ && !gbufferPass_ && !multisampling_ && rayTranslucentPipeline_ && !item.hud &&
                            item.tint.w > 1.0f / 255.0f && (pipeline == translucentPipeline_ || pipeline == culledTranslucentPipeline_);
    if (rayForward) pipeline = pipeline == translucentPipeline_ ? rayTranslucentPipeline_ : rayCulledTranslucentPipeline_;
    if (pipeline != bound) {
        gpu::BindGraphicsPipeline(pass, pipeline);
        bound = pipeline;
    }
    if (item.mesh != boundMesh_) {
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        boundMesh_ = item.mesh;
    }
    VertexUniforms vertexUniforms{viewProjection_, item.model, item.skinVertices ? 1u : 0u, item.boneBase, item.skinNormals ? 1u : 0u, 0};
    vertexUniforms.sway = item.sway;
    vertexUniforms.extra.x = item.depthBias;
    if (item.aniso) {
        vertexUniforms.aniso = 1;
        vertexUniforms.anisoNormal = item.anisoNormal;
        vertexUniforms.eyePosition = cameraPosition_;
        vertexUniforms.anisoFog = Vec4f{lighting_.fogStart, lighting_.fogDensity, lighting_.fog ? 1.0f : 0.0f, 0};
    }
    // The Sky phase draws with fog off (FOGENABLE FALSE at every sky draw of tabula_rasa.17.trace): the sun quad, the sun glow and the
    // stars are not faded by the per-vertex fog (the glow, 90 - 300 m out, lost about half its light).
    if (item.sky) {
        vertexUniforms.anisoFog.w = 1.0f;                     // scene.hlsl: at the far plane
        vertexUniforms.anisoFog.z = 0.0f;
    }
    gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
    if (!item.terrain) bindSkin(pass, item.skinVertices);
    if (gbufferPass_ && item.terrain) {
        const TerrainMaterial& m = *item.terrain;
        const bool high = m.normalGlowSpec && m.normals && m.glows;
        const gpu::TextureSamplerBinding samplers[5] = {{m.layers, linearSampler_}, {m.layerIndices, pointSampler_}, {m.layerRelativeOpacities, pointSampler_},
                                                         {high ? m.normals : m.layers, linearSampler_}, {high ? m.glows : m.layers, linearSampler_}};
        bindSamplers(pass, samplers, 5, false);
        TerrainGBufferUniforms u = {};
        u.mode = Vec4f{high ? 1.0f : 0.0f, 0, 0, 0};
        u.grid = Vec4f{m.originX, m.originZ, m.inverseSpacing, 0};
        u.gridSize = Vec4f{float(m.columns), float(m.rows), 1.0f / float(m.columns), 1.0f / float(m.rows)};
        for (size_t k = 0; k < m.scales.size() && k < 128; ++k) {
            Vec4f& entry = u.scales[k >> 2];
            switch (k & 0x3) {
                case 0: entry.x = m.scales[k]; break;
                case 1: entry.y = m.scales[k]; break;
                case 2: entry.z = m.scales[k]; break;
                default: entry.w = m.scales[k]; break;
            }
        }
        pushFragment(commands, &u, sizeof u);
    } else if (gbufferPass_) {
        const gpu::TextureSamplerBinding samplers[7] = {{item.texture, linearSampler_}, {item.glow ? item.glow : black_, linearSampler_},
                                                         {item.detail ? item.detail : black_, linearSampler_},
                                                         {item.decal ? item.decal : black_, linearSampler_},
                                                         {item.normalMap ? item.normalMap : black_, linearSampler_},
                                                         {item.glossMap ? item.glossMap : black_, linearSampler_},
                                                         {environment_ ? environment_ : blackCube_, clampSampler_}};
        bindSamplers(pass, samplers, 7, false);
        GBufferFragmentUniforms u{item.tint, Vec4f{0, 0, 0, item.lit ? 1.0f : 0.0f}, Vec4f{item.alphaTest ? item.alphaReference : 0.0f, 0, 0, 0},
                                  item.hue, cameraPosition_, item.layers,
                                  Vec4f{item.normalMap ? 1.0f : 0.0f, item.glossMap ? 1.0f : 0.0f, item.environment && environment_ ? 1.0f : 0.0f,
                                        item.trHairCutout ? 1.0f : 0.0f},
                                  Vec4f{item.tr.flags.x, item.tr.flags.y, environment_ ? item.tr.flags.z : 0.0f,
                                        float(item.tr.active ? (uint32_t(item.tr.flags.w) | 0x1) : item.forwardUv ? (0x20u | (item.tr.emissive.x != 0.0f || item.tr.emissive.y != 0.0f || item.tr.emissive.z != 0.0f ? 0x200u : 0u)) : 0u)},
                                  item.tr.specular, item.tr.emissive, item.tr.transform0u, item.tr.transform0v, item.tr.transform1u,
                                  item.tr.transform1v, item.tr.transform2u, item.tr.transform2v};
        pushFragment(commands, &u, sizeof u);
    } else if (item.terrain) {
        const TerrainMaterial& m = *item.terrain;
        const gpu::TextureSamplerBinding samplers[7] = {{m.layers, linearSampler_}, {m.layerIndices, pointSampler_}, {m.layerRelativeOpacities, pointSampler_},
                                                          {shadowMap_, shadowSampler_}, {globes_, clampSampler_}, {shadowAtlas_, pointSampler_},
                                                          {cookies_, clampSampler_}};
        bindSamplers(pass, samplers, 7);
        TerrainFragmentUniforms u = {};
        u.grid = Vec4f{m.originX, m.originZ, m.inverseSpacing, 0};
        u.gridSize = Vec4f{float(m.columns), float(m.rows), 1.0f / float(m.columns), 1.0f / float(m.rows)};
        u.lightDirection = towardsLight_;
        u.lighting = lightingCache.lit;
        for (size_t k = 0; k < m.scales.size() && k < 128; ++k) {
            Vec4f& entry = u.scales[k >> 2];
            switch (k & 0x3) {
                case 0: entry.x = m.scales[k]; break;
                case 1: entry.y = m.scales[k]; break;
                case 2: entry.z = m.scales[k]; break;
                default: entry.w = m.scales[k]; break;
            }
        }
        pushFragment(commands, &u, sizeof u);
    } else {
        // Unused detail/decal slots are switched off by layers.z/w; the light ramp defaults to opaque white.
        const gpu::TextureSamplerBinding samplers[12] = {{item.texture, (item.clampMask & 0x1) ? clampSampler_ : linearSampler_}, {item.glow ? item.glow : black_, linearSampler_},
                                                          {item.detail ? item.detail : black_, (item.clampMask & 0x2) ? clampSampler_ : linearSampler_},
                                                          {item.decal ? item.decal : black_, (item.clampMask & 0x4) ? clampSampler_ : linearSampler_},
                                                          {item.light ? item.light : white_, clampSampler_},
                                                          {shadowMap_, shadowSampler_}, {globes_, clampSampler_},
                                                          {item.normalMap ? item.normalMap : black_, linearSampler_},
                                                          {item.glossMap ? item.glossMap : black_, linearSampler_},
                                                          {environment_ ? environment_ : blackCube_, clampSampler_},
                                                          {shadowAtlas_, pointSampler_}, {cookies_, clampSampler_}};
        bindSamplers(pass, samplers, 12);
        SceneFragmentUniforms u{item.tint, towardsLight_, Vec4f{item.alphaTest ? item.alphaReference : 0.0f, (item.sky && !item.aniso && !item.skyForward) || item.emissivePiece ? 3.0f : item.translucent ? 2.0f : 0.0f, item.additive ? (item.forwardLit ? 2.0f : 1.0f) : 0.0f, item.aniso ? (item.anisoPlain ? 2.0f : 1.0f) : 0.0f},
                                item.hue, lightingCache.lit, item.specular, item.layers,
                                Vec4f{item.normalMap ? 1.0f : 0.0f, item.glossMap ? 1.0f : 0.0f, item.environment && environment_ ? 1.0f : 0.0f,
                                      item.trHairCutout ? 1.0f : 0.0f},
                                Vec4f{item.tr.flags.x, item.tr.flags.y, environment_ ? item.tr.flags.z : 0.0f,
                                      float(item.tr.active ? (uint32_t(item.tr.flags.w) | 0x1) : item.forwardUv ? (0x20u | (item.tr.emissive.x != 0.0f || item.tr.emissive.y != 0.0f || item.tr.emissive.z != 0.0f ? 0x200u : 0u)) : 0u)},
                                item.tr.specular, item.tr.emissive, item.tr.transform0u, item.tr.transform0v, item.tr.transform1u,
                                item.tr.transform1v, item.tr.transform2u, item.tr.transform2v};
        u.lightDirection.w = item.lit ? 1.0f : 0.0f;
        if (item.skyForward) u.lighting.fogColour.w = 0.0f;   // Sky.fx: no fog in the Sky phase
        u.lighting.localCount.z = float(item.forwardLightMask & 0xffffu);
        u.lighting.localCount.w = float(item.forwardLightMask >> 16);
        pushFragment(commands, &u, sizeof u);
        if (rayForward) {
            // rtforward's own: rtreflect.hlsli's four samplers after the twelve, its storage buffers, the scene and the texture table.
            const TerrainMaterial* t = rayTerrain_;
            const gpu::TextureSamplerBinding extra[4] = {{environment_ ? environment_ : blackCube_, clampSampler_},
                                                          {t && t->layers ? t->layers : cookies_, linearSampler_},
                                                          {t && t->layerIndices ? t->layerIndices : white_, pointSampler_},
                                                          {t && t->layerRelativeOpacities ? t->layerRelativeOpacities : white_, pointSampler_}};
            gpu::BindFragmentSamplers(pass, 12, extra, 4);
            gpu::Buffer* buffers[3] = {localShadowBuffer_, rayInfoBuffer_, rayFrameBuffer_};
            gpu::BindFragmentStorageBuffers(pass, 0, buffers, 3);
            gpu::BindFragmentAccelerationStructure(pass, rayTop_);
            gpu::BindFragmentTextureTable(pass, rayTextures_.data(), uint32_t(rayTextures_.size()), linearSampler_);
        }
    }
    countDraw(item.mesh->indexCount);
    gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
}

// ------------------------------------------------------------------------------------------
// PVS builder views (see Renderer.h / PvsBuilder.h)
// ------------------------------------------------------------------------------------------
gpu::ComputePipeline* VulkanRenderer::createComputePipeline(const unsigned char* dxil, size_t dxilSize, const unsigned char* spirv, size_t spirvSize,
                                                        const char* entryPoint, uint32_t samplers, uint32_t readOnlyBuffers, uint32_t readWriteBuffers,
                                                        uint32_t threadsX, uint32_t threadsY) {
    const gpu::ShaderFormat formats = gpu::GetShaderFormats(device_);
    gpu::ComputePipelineCreateInfo info = {};
    if (formats & gpu::SHADERFORMAT_DXIL) {
        info.code = dxil;
        info.code_size = dxilSize;
        info.format = gpu::SHADERFORMAT_DXIL;
    } else {
        info.code = spirv;
        info.code_size = spirvSize;
        info.format = gpu::SHADERFORMAT_SPIRV;
    }
    info.entrypoint = entryPoint;
    info.num_samplers = samplers;
    info.num_readonly_storage_buffers = readOnlyBuffers;
    info.num_readwrite_storage_buffers = readWriteBuffers;
    info.num_uniform_buffers = 1;
    info.threadcount_x = threadsX;
    info.threadcount_y = threadsY;
    info.threadcount_z = 1;
    gpu::ComputePipeline* pipeline = gpu::CreateComputePipeline(device_, &info);
    if (!pipeline) fail("gpu::CreateComputePipeline");
    return pipeline;
}

void VulkanRenderer::createPvsPipelines() {
    if (pvsDepthPipeline_) return;
    // The shadow pipeline's layout (depth only, psShadow: alpha cut-outs and terrain holes discard) without its depth bias; back
    // faces culled as PalGlobalEffect's CCW baseline does in the game (two-sided pieces: the four CULLMODE NONE effects).
    gpu::VertexBufferDescription buffer = {};
    buffer.slot = 0;
    buffer.pitch = sizeof(MeshVertex);
    buffer.input_rate = gpu::VERTEXINPUTRATE_VERTEX;
    gpu::VertexAttribute attributes[8] = {};
    const uint32_t offsets[8] = {uint32_t(offsetof(MeshVertex, positionX)), uint32_t(offsetof(MeshVertex, normalX)), uint32_t(offsetof(MeshVertex, colour)),
                                 uint32_t(offsetof(MeshVertex, texU)), uint32_t(offsetof(MeshVertex, texU1)), uint32_t(offsetof(MeshVertex, tangentX)),
                                 uint32_t(offsetof(MeshVertex, binormalX)), uint32_t(offsetof(MeshVertex, texU2))};
    const gpu::VertexElementFormat formats[8] = {gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_UBYTE4_NORM,
                                                   gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT2, gpu::VERTEXELEMENTFORMAT_FLOAT3,
                                                   gpu::VERTEXELEMENTFORMAT_FLOAT3, gpu::VERTEXELEMENTFORMAT_FLOAT2};
    for (uint32_t k = 0; k < 8; ++k) {
        attributes[k].location = k;
        attributes[k].format = formats[k];
        attributes[k].offset = offsets[k];
    }
    for (int culled = 0; culled < 2; ++culled) {
        gpu::GraphicsPipelineCreateInfo info = {};
        info.vertex_shader = sceneVertex_;
        info.fragment_shader = shadowFragment_;
        info.vertex_input_state.vertex_buffer_descriptions = &buffer;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attributes;
        info.vertex_input_state.num_vertex_attributes = 8;
        info.primitive_type = gpu::PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = gpu::FILLMODE_FILL;
        info.rasterizer_state.cull_mode = culled ? gpu::CULLMODE_BACK : gpu::CULLMODE_NONE;
        info.rasterizer_state.front_face = gpu::FRONTFACE_CLOCKWISE;
        info.multisample_state.sample_count = gpu::SAMPLECOUNT_1;
        info.depth_stencil_state.compare_op = gpu::COMPAREOP_LESS_OR_EQUAL;
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write = true;
        info.target_info.num_color_targets = 0;
        info.target_info.depth_stencil_format = depthFormat_;
        info.target_info.has_depth_stencil_target = true;
        gpu::GraphicsPipeline* pipeline = gpu::CreateGraphicsPipeline(device_, &info);
        if (!pipeline) fail("gpu::CreateGraphicsPipeline (PVS depth)");
        (culled ? pvsDepthPipeline_ : pvsDepthTwoSidedPipeline_) = pipeline;
    }
    pvsCountPipeline_ = createComputePipeline(pvsCountDxil, sizeof pvsCountDxil, pvsCountSpirv, sizeof pvsCountSpirv, "csCount", 1, 1, 2, 8, 8);
    pvsMarkPipeline_ = createComputePipeline(pvsMarkDxil, sizeof pvsMarkDxil, pvsMarkSpirv, sizeof pvsMarkSpirv, "csMark", 0, 0, 2, 64, 1);
}

void VulkanRenderer::uploadBuffer(gpu::Buffer* buffer, const void* data, uint32_t size) {
    gpu::TransferBufferCreateInfo transferInfo = {};
    transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = size;
    gpu::TransferBuffer* transfer = gpu::CreateTransferBuffer(device_, &transferInfo);
    if (!transfer) fail("gpu::CreateTransferBuffer (PVS)");
    void* mapped = gpu::MapTransferBuffer(device_, transfer, false);
    if (data) std::memcpy(mapped, data, size);
    else std::memset(mapped, 0, size);
    gpu::UnmapTransferBuffer(device_, transfer);
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
    if (!commands) fail("gpu::AcquireCommandBuffer");
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::TransferBufferLocation source = {};
    source.transfer_buffer = transfer;
    gpu::BufferRegion destination = {};
    destination.buffer = buffer;
    destination.size = size;
    gpu::UploadToBuffer(copy, &source, &destination, false);
    gpu::EndCopyPass(copy);
    gpu::SubmitCommandBuffer(commands);
    gpu::ReleaseTransferBuffer(device_, transfer);
}

void VulkanRenderer::setPvsTree(const std::vector<PvsNodeGpu>& nodes, uint32_t leafCount) {
    createPvsPipelines();
    for (gpu::Buffer** b : {&pvsNodes_, &pvsCounts_, &pvsBits_})
        if (*b) { gpu::ReleaseBuffer(device_, *b); *b = nullptr; }
    if (pvsDownload_) { gpu::ReleaseTransferBuffer(device_, pvsDownload_); pvsDownload_ = nullptr; }
    pvsLeafCount_ = leafCount;
    const uint32_t nodeBytes = uint32_t(std::max<size_t>(nodes.size(), 1) * sizeof(PvsNodeGpu));
    const uint32_t countBytes = std::max<uint32_t>(leafCount, 1) * 4;
    const uint32_t wordBytes = ((std::max<uint32_t>(leafCount, 1) + 31) / 32) * 4;
    gpu::BufferCreateInfo info = {};
    info.usage = gpu::BUFFERUSAGE_COMPUTE_STORAGE_READ;
    info.size = nodeBytes;
    pvsNodes_ = gpu::CreateBuffer(device_, &info);
    info.usage = gpu::BUFFERUSAGE_COMPUTE_STORAGE_READ | gpu::BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
    info.size = countBytes;
    pvsCounts_ = gpu::CreateBuffer(device_, &info);
    info.size = wordBytes;
    pvsBits_ = gpu::CreateBuffer(device_, &info);
    gpu::TransferBufferCreateInfo transferInfo = {};
    transferInfo.usage = gpu::TRANSFERBUFFERUSAGE_DOWNLOAD;
    transferInfo.size = wordBytes;
    pvsDownload_ = gpu::CreateTransferBuffer(device_, &transferInfo);
    if (!pvsNodes_ || !pvsCounts_ || !pvsBits_ || !pvsDownload_) fail("PVS buffers");
    if (!nodes.empty()) uploadBuffer(pvsNodes_, nodes.data(), nodeBytes);
    uploadBuffer(pvsCounts_, nullptr, countBytes);
    uploadBuffer(pvsBits_, nullptr, wordBytes);
}

void VulkanRenderer::clearPvsRow() {
    if (pvsBits_) uploadBuffer(pvsBits_, nullptr, ((std::max<uint32_t>(pvsLeafCount_, 1) + 31) / 32) * 4);
}

namespace {
struct PvsUniforms {
    Mat4 inverseViewProjection;
    Vec4f eye;
    uint32_t width, height, leafCount, threshold;
};
}

void VulkanRenderer::recordPvsView(const Mat4& inverseViewProjection, const tr::Vec3& eye, uint32_t threshold) {
    if (!depth_ || !pvsCountPipeline_ || !pvsNodes_) return;
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
    if (!commands) fail("gpu::AcquireCommandBuffer");
    uploadBones(commands);
    uploadLocalShadows(commands);
    gpu::DepthStencilTargetInfo depth = {};
    depth.texture = depth_;
    depth.clear_depth = 1.0f;
    depth.load_op = gpu::LOADOP_CLEAR;
    depth.store_op = gpu::STOREOP_STORE;
    depth.stencil_load_op = gpu::LOADOP_DONT_CARE;
    depth.stencil_store_op = gpu::STOREOP_DONT_CARE;
    depth.cycle = true;
    gpu::RenderPass* pass = beginPass(commands, nullptr, &depth);
    gpu::GraphicsPipeline* bound = nullptr;
    for (const DrawItem& item : draws_) {
        if (item.mesh->lines || !item.lit) continue;
        gpu::GraphicsPipeline* pipeline = cullBackFaces && !item.twoSided ? pvsDepthPipeline_ : pvsDepthTwoSidedPipeline_;
        if (pipeline != bound) {
            gpu::BindGraphicsPipeline(pass, pipeline);
            bound = pipeline;
        }
        gpu::BufferBinding vertexBinding = {item.mesh->vertices, 0};
        gpu::BindVertexBuffers(pass, 0, &vertexBinding, 1);
        gpu::BufferBinding indexBinding = {item.mesh->indices, 0};
        gpu::BindIndexBuffer(pass, &indexBinding, gpu::INDEXELEMENTSIZE_32BIT);
        VertexUniforms vertexUniforms{viewProjection_, item.model, item.skinVertices ? 1u : 0u, item.boneBase, item.skinNormals ? 1u : 0u, 0}; vertexUniforms.sway = item.sway;
        gpu::PushVertexUniformData(commands, 0, &vertexUniforms, sizeof vertexUniforms);
        bindSkin(pass, item.skinVertices);
        const bool alphaTest = !item.terrain && item.alphaTest;
        const gpu::TextureSamplerBinding sampler = {alphaTest && item.texture ? item.texture : white_, linearSampler_};
        countTextureBind();
        gpu::BindFragmentSamplers(pass, 0, &sampler, 1);
        const Vec4f options{alphaTest ? std::fabs(item.alphaReference) : 0.0f, item.terrain ? 1.0f : 0.0f, 0, 0};
        SceneFragmentUniforms u{Vec4f{1, 1, 1, 1}, towardsLight_, options, Vec4f{0, 0, 0, 0},
                                lightingUniforms(lighting_, cameraPosition_, shadowMatrix_, false, float(shadowSize))};
        gpu::PushFragmentUniformData(commands, 0, &u, sizeof u);
        countDraw(item.mesh->indexCount);
        gpu::DrawIndexedPrimitives(pass, item.mesh->indexCount, 1, 0, 0, 0);
    }
    gpu::EndRenderPass(pass);

    const PvsUniforms uniforms{inverseViewProjection, Vec4f{eye.x, eye.y, eye.z, 1}, width_, height_, pvsLeafCount_, threshold};
    gpu::StorageBufferReadWriteBinding writable[2] = {};
    writable[0].buffer = pvsCounts_;
    writable[1].buffer = pvsBits_;
    gpu::ComputePass* compute = gpu::BeginComputePass(commands, nullptr, 0, writable, 2);
    gpu::BindComputePipeline(compute, pvsCountPipeline_);
    const gpu::TextureSamplerBinding depthBinding = {depth_, pointSampler_};
    gpu::BindComputeSamplers(compute, 0, &depthBinding, 1);
    gpu::BindComputeStorageBuffers(compute, 0, &pvsNodes_, 1);
    gpu::PushComputeUniformData(commands, 0, &uniforms, sizeof uniforms);
    gpu::DispatchCompute(compute, (width_ + 7) / 8, (height_ + 7) / 8, 1);
    gpu::EndComputePass(compute);
    // A second pass sees every count of the first (SDL synchronises read-write storage between compute passes).
    compute = gpu::BeginComputePass(commands, nullptr, 0, writable, 2);
    gpu::BindComputePipeline(compute, pvsMarkPipeline_);
    gpu::PushComputeUniformData(commands, 0, &uniforms, sizeof uniforms);
    gpu::DispatchCompute(compute, (pvsLeafCount_ + 63) / 64, 1, 1);
    gpu::EndComputePass(compute);
    gpu::SubmitCommandBuffer(commands);
}

std::vector<uint32_t> VulkanRenderer::downloadPvsRow() {
    const uint32_t words = (std::max<uint32_t>(pvsLeafCount_, 1) + 31) / 32;
    std::vector<uint32_t> out(words, 0);
    if (!pvsBits_ || !pvsDownload_) return out;
    gpu::CommandBuffer* commands = gpu::AcquireCommandBuffer(device_);
    if (!commands) fail("gpu::AcquireCommandBuffer");
    gpu::CopyPass* copy = gpu::BeginCopyPass(commands);
    gpu::BufferRegion source = {};
    source.buffer = pvsBits_;
    source.size = words * 4;
    gpu::TransferBufferLocation destination = {};
    destination.transfer_buffer = pvsDownload_;
    gpu::DownloadFromBuffer(copy, &source, &destination);
    gpu::EndCopyPass(copy);
    gpu::Fence* fence = gpu::SubmitCommandBufferAndAcquireFence(commands);
    if (fence) {
        gpu::WaitForFences(device_, true, &fence, 1);
        gpu::ReleaseFence(device_, fence);
    }
    const void* mapped = gpu::MapTransferBuffer(device_, pvsDownload_, false);
    if (mapped) std::memcpy(out.data(), mapped, words * 4);
    gpu::UnmapTransferBuffer(device_, pvsDownload_);
    return out;
}

void VulkanRenderer::recordAsync() {
    if (!worker_) worker_ = std::make_unique<std::thread>([this] { workerLoop(); });
    std::lock_guard<std::mutex> lock(workerMutex_);
    workerBusy_ = true;
    workerWake_.notify_one();
}

void VulkanRenderer::waitRecord() {
    if (!worker_) return;
    std::unique_lock<std::mutex> lock(workerMutex_);
    workerDone_.wait(lock, [this] { return !workerBusy_; });
    addFrameStats(workerStats_);
    workerStats_ = FrameStats();
    if (workerError_) std::rethrow_exception(std::exchange(workerError_, nullptr));
}

void VulkanRenderer::workerLoop() {
    setThreadFrameStats(&workerStats_);
    std::unique_lock<std::mutex> lock(workerMutex_);
    for (;;) {
        workerWake_.wait(lock, [this] { return workerBusy_ || workerStop_; });
        if (workerStop_) return;
        lock.unlock();
        std::exception_ptr error;
        try {
            record(nullptr);
        } catch (...) {
            error = std::current_exception();   // rethrown on the caller's thread by waitRecord
        }
        lock.lock();
        workerError_ = error;
        workerBusy_ = false;
        workerDone_.notify_all();
    }
}

std::unique_ptr<Renderer> createRenderer(gpu::Device* device) { return std::make_unique<VulkanRenderer>(device); }
std::vector<uint32_t> rendererSupportedSampleCounts(gpu::Device* device) { return VulkanRenderer::supportedSampleCounts(device); }
