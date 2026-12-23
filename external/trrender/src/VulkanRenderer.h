#pragma once

#include "Renderer.h"
#include "GpuPipeline.h"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The Vulkan backend of Renderer (src/gpu: OpenRasa's Vulkan layer; shaders/ *.hlsl compiled to SPIR-V).
class VulkanRenderer final : public Renderer {
public:
    explicit VulkanRenderer(gpu::Device* device);
    ~VulkanRenderer() override;
    VulkanRenderer(const VulkanRenderer&) = delete;
    VulkanRenderer& operator=(const VulkanRenderer&) = delete;

    gpu::Device* device() const override { return device_; }
    void resize(uint32_t width, uint32_t height) override;
    gpu::Texture* colourTarget() const override { return colour_; }
    void setDeferred(bool on) override;
    // Deferred lighting off (Client.Graphics.DeferredLighting): the game's fallback renderer, which takes the fallback's lights.
    bool legacyLightFrame() const override { return !requestedDeferred_; }
    bool deferred() const override { return deferred_; }
    void setMultisample(uint32_t samples) override { requestedSamples_ = samples; }
    static std::vector<uint32_t> supportedSampleCounts(gpu::Device* device);
    void setRefractions(bool on) override { refractions_ = on; }
    void setWaterReflections(bool on) override { waterReflections_ = on; }
    void setRayShadows(bool on) override { rayShadows_ = on && rayQueries_; }
    void setRayReflections(bool on) override { rayReflections_ = on && rayQueries_; }
    void setRayGlossy(bool on) override { rayGlossy_ = on; }
    void setRaySky(bool on) override { raySky_ = on && rayQueries_; }
    void setRayGlow(bool on) override { rayGlow_ = on && rayQueries_; }
    void setRayBounce(bool on) override { rayBounce_ = on && rayQueries_; }
    void setRayLightView(int view) override { rayLightView_ = view; }
    void setRayQuality(int level) override { rayQuality_ = level < 0 ? 0 : level > 2 ? 2 : level; }
    void setRayGlowPower(float power) override { rayGlowPower_ = power < 0.0f ? 0.0f : power; }
    void setAnisotropy(int level) override { anisotropyWanted_ = level; }
    void setBloom(float strength) override { bloom_ = strength; }
    void setBloomView(int view) override { bloomView_ = view; }
    void setSoftParticles(float fadeMetres) override { softParticles_ = fadeMetres; }
    // A projectile's or beam's draws (SceneView): its additive pieces light the world as one light, its particle / strip quads (tagged
    // with the group, glowGroup_) as lights along them, and those quads join the ray scene (reflections) - OpenRasa's ray tracing.
    void beginProjectileGlow(uint64_t key = 0, bool lights = true) override {
        projectileGlowStart_ = additiveDraws_.size();
        if (key != 0) {
            auto it = glowGroupKeys_.find(key);
            glowGroup_ = it != glowGroupKeys_.end() ? it->second : (glowGroupKeys_[key] = ++glowGroupCount_);
        } else {
            glowGroup_ = ++glowGroupCount_;
        }
        if (!lights) glowGroupsReflectOnly_.insert(glowGroup_);
    }
    void endProjectileGlow() override {
        if (projectileGlowStart_ < additiveDraws_.size()) projectileGlows_.push_back({projectileGlowStart_, additiveDraws_.size(), glowGroup_});
        glowGroup_ = 0;
    }
    void setRayView(bool on) override { rayView_ = on && rayQueries_ && rayViewPipeline_; }
    // The game's debug display (/dl_show..., SceneLighting::displayDebug 3 .. 12): drawn by the composite over the whole frame; the
    // phases after it are not recorded.
    bool gbufferView() const override { return deferred_ && lighting_.displayDebug >= 3; }
    uint32_t width() const override { return width_; }
    uint32_t height() const override { return height_; }
    GpuMesh createMesh(const std::vector<MeshVertex>& vertices, const std::vector<uint32_t>& indices, bool lines) override;
    void destroyMesh(GpuMesh& mesh) override;
    uint64_t localShadowPassesRecorded() const override { return localShadowPasses_; }
    gpu::Buffer* createSkinBuffer(const std::vector<SkinVertex>& vertices) override;
    void destroyBuffer(gpu::Buffer*& buffer) override;
    uint32_t addBones(const std::vector<Mat4>& skinMatrices) override;
    void setSkin(gpu::Buffer* skinVertices, uint32_t boneBase, bool skinNormals) override;
    void clearSkin() override { currentSkin_ = nullptr; currentSway_ = Vec4f{0, 0, 0, 0}; }
    void setSway(const Vec4f& sway) override { currentSway_ = sway; }
    void setNextFading(int alphaMode) override { nextFading_ = alphaMode; }
    void setNextFadingDepthWrite(bool on) override { nextFadingDepth_ = on; }
    void setNextFadeBand() override { nextFadeBand_ = true; }
    void beginHudPhase() override;
    void endHudPhase() override;
    void setNextSky() override { nextSky_ = true; }
    void setNextCastsNoShadow() override { nextNoShadow_ = true; }
    void setAddedBlend(bool on) override { addedBlend_ = on; }
    void beginFrame(const Mat4& viewProjection, const tr::Vec3& cameraPosition, const SceneLighting& lighting) override;
    void setCameraAxes(const tr::Vec3& right, const tr::Vec3& up, const tr::Vec3& forward) override { cameraRight_ = right; cameraUp_ = up; cameraForward_ = forward; }
    void drawRefract(const GpuMesh& mesh, const Mat4& model, const RefractMaterial& material) override;
    void drawWater(const GpuMesh& mesh, const Mat4& model, const WaterMaterial& material) override;
    void setProjection(const Mat4& projection) override { projection_ = projection; }
    void setShadowCasting(bool on) override { shadowCasting_ = on; }
    void setGlowLights(bool on) override { glowLights_ = on; }
    void setShadowOnly(bool on) override { shadowOnly_ = on; }
    void setForwardLightMask(uint32_t mask) override { forwardLightMask_ = mask; }
    void setPieceDebug(float complexity, bool overdraw) override { pieceComplexity_ = complexity; pieceOverdraw_ = overdraw; }
    bool shadowOnly() const override { return shadowOnly_; }
    bool sunMapCovers(const tr::Vec3& centre, float radius) const override;
    bool wantsOffscreenGlow(const tr::Vec3& centre, float radius) const override;
    bool rayKeepsBody(const tr::Vec3& centre, float radius) const override;
    bool offscreenGlow() const { return rayGlow_ && deferred_ && glowLights_; }   // keep this out-of-view piece as a glow light
    bool sunShadowsBody(const tr::Vec3& centre, float radius) const override;
    void draw(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, bool lit, gpu::Texture* texture = nullptr, bool alphaTest = false,
              const Vec4f& hue = Vec4f{0, 0, 0, 0}, gpu::Texture* glow = nullptr, bool twoSided = false, float alphaReference = 0.5f,
              gpu::Texture* normalMap = nullptr, gpu::Texture* glossMap = nullptr, bool environment = false,
              const TrMaterial* trMaterial = nullptr, bool hairCutout = false, gpu::Texture* palDecal = nullptr) override;
    void drawTranslucent(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture = nullptr,
                         gpu::Texture* detail = nullptr, int detailSet = 0, bool cullBack = false,
                         const TrMaterial* uvTransforms = nullptr) override;
    void drawFadingForward(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, const TrMaterial& material, bool cullBack,
                           int alphaMode = 1, float alphaReference = 0.0f, bool emissive = false, bool ghost = false, float depthBias = 0.0f) override;
    void drawAdditiveForward(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, const TrMaterial& material,
                             bool cullBack, int alphaMode, bool emissive) override;
    void drawAdditive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, bool lit = false,
                      gpu::Texture* detail = nullptr, int detailSet = 0, bool cullBack = false,
                      const TrMaterial* uvTransforms = nullptr) override;
    void drawTransporter(const GpuMesh& mesh, const Mat4& model, const TransporterOverlay& overlay, bool cullBack) override;
    void drawAnisoAdditive(const GpuMesh& mesh, const Mat4& model, const AnisoMaterial& material, bool cullBack = false, bool sky = false) override;
    void drawSkyEmissive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, bool cullBack,
                         gpu::Texture* detail = nullptr, gpu::Texture* decal = nullptr, uint32_t clampMask = 0) override;
    void drawEmissive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, const Vec4f& offset, gpu::Texture* texture, bool cullBack,
                      gpu::Texture* detail = nullptr, gpu::Texture* decal = nullptr, uint32_t clampMask = 0) override;
    void drawTerrain(const GpuMesh& mesh, const TerrainMaterial& material) override;
    void drawParticles(const std::vector<MeshVertex>& vertices, gpu::Texture* texture, uint32_t blendType, bool fog = true, bool sky = false) override;
    void setGlobeMaps(const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size) override;
    void setCookieMaps(const std::vector<std::vector<tr::Rgba8>>& layers, uint32_t size) override;
    void drawLocalShadowCaster(const GpuMesh& mesh, const Mat4& model, gpu::Texture* alphaTexture, float alphaReference, bool terrain, bool twoSided,
                               uint32_t lightMask) override;
    void setEnvironmentMap(gpu::Texture* cube) override { environment_ = cube; }
    void record(gpu::CommandBuffer* commands) override;
    void recordAsync() override;
    void waitRecord() override;
    void setPvsTree(const std::vector<PvsNodeGpu>& nodes, uint32_t leafCount) override;
    void recordPvsView(const Mat4& inverseViewProjection, const tr::Vec3& eye, uint32_t threshold) override;
    void clearPvsRow() override;
    std::vector<uint32_t> downloadPvsRow() override;
    size_t queuedDraws() const override { return draws_.size() + translucentDraws_.size() + additiveDraws_.size() + particleBatches_.size(); }
    void resetBindCache();
    void bindSamplers(gpu::RenderPass* pass, const gpu::TextureSamplerBinding* samplers, uint32_t count, bool storage = true);
    void pushFragment(gpu::CommandBuffer* commands, const void* data, size_t size);
    const GpuMesh* boundMesh_ = nullptr;
    gpu::Texture* boundSamplers_[12] = {};
    uint32_t boundSamplerCount_ = 0;
    bool boundStorage_ = false;
    gpu::Buffer* boundSkin_ = reinterpret_cast<gpu::Buffer*>(1);
    std::vector<uint8_t> boundFragment_;
    size_t queuedParticleVertices() const override { return particleVertices_.size(); }

private:
    void workerLoop();
    std::unique_ptr<std::thread> worker_;
    std::mutex workerMutex_;
    std::condition_variable workerWake_, workerDone_;
    bool workerBusy_ = false, workerStop_ = false;
    FrameStats workerStats_;
    std::exception_ptr workerError_;
    // GPU pass times (OPENRASA_GPUTIME=1): timestamps at the frame's pass boundaries, a pool per frame in a ring (read back a few frames
    // later without waiting), averaged and printed every 2 s as "[gputime]". Marks in frame order; every mark is written each frame
    // (gpuMark also writes the ones a frame skipped, so a skipped pass reads 0).
    enum GpuMark { kGpuStart, kGpuRaySkin, kGpuRayBottom, kGpuRayTop, kGpuShadowMaps, kGpuOpaque, kGpuRayAccum, kGpuComposite, kGpuSky,
                   kGpuEnd, kGpuMarkCount };
    static constexpr uint32_t kGpuTimeRing = 4;
    void gpuMark(gpu::CommandBuffer* commands, uint32_t mark);
    void gpuTimeFrame(gpu::CommandBuffer* commands);
    bool gpuTimeOn_ = false;
    gpu::TimestampQueries* gpuTimes_[kGpuTimeRing] = {};
    bool gpuTimeRecorded_[kGpuTimeRing] = {};
    uint32_t gpuTimeSlot_ = 0, gpuNextMark_ = kGpuMarkCount;
    double gpuTimeSums_[kGpuMarkCount] = {};
    std::vector<double> gpuFrameTotals_;
    uint64_t gpuTimeReportAt_ = 0;
    struct DrawItem {
        const GpuMesh* mesh;
        Mat4 model;
        Vec4f tint;
        bool lit;
        gpu::Texture* texture;
        bool alphaTest;
        const TerrainMaterial* terrain;          // non-null: terrain draw
        bool translucent;
        Vec4f hue;
        gpu::Texture* glow;                    // never null for scene draws (black_ when none)
        bool additive = false;
        gpu::Texture* detail = nullptr;        // aniso additive layers (null: defaults bound)
        gpu::Texture* decal = nullptr;
        gpu::Texture* light = nullptr;
        Vec4f specular = Vec4f{0, 0, 0, 0};
        Vec4f layers = Vec4f{0, 0, 0, 0};
        bool aniso = false;
        bool anisoPlain = false;                 // aniso: AnisoMaterial::plain
        uint32_t clampMask = 0;                  // texture (bit 0), detail (1), decal (2) sampled clamped (AnisoMaterial::clampMask)
        bool forwardLit = false;                 // lit additive (forward-phase piece)
        bool twoSided = false;
        gpu::Buffer* skinVertices = nullptr;   // GPU skinning (setSkin); null = as stored
        Vec4f sway = Vec4f{0, 0, 0, 0};           // setSway at the time of the draw
        Mat4 anisoNormal = identityMatrix();     // aniso: AnisoMaterial::normalMatrix
        uint32_t boneBase = 0;
        bool skinNormals = true;
        bool addedAlpha = false;                 // drawn with addedAlphaPipeline_ (setAddedBlend)
        bool depthWrite = false;                 // translucent draw that writes depth (setNextFadingDepthWrite)
        bool fadeBand = false;                   // setNextFadeBand: depth first (depthOnlyPipeline_), alpha = tint.w (trFlags.w 0x800)
        bool cullBlended = false;                // translucent / additive draw with back faces culled (see drawTranslucent)
        float alphaReference = 0.5f;             // alpha test: texels below it are discarded
        gpu::Texture* normalMap = nullptr;     // Pal* materials: normal map (tangent space) and gloss map
        gpu::Texture* glossMap = nullptr;
        bool environment = false;                // Pal*Env* material: reflects the environment cube by gloss.b
        TrMaterial tr;                           // TR* deferred material (tr.active)
        bool trHairCutout = false;               // TRHair: kill where the normal map's alpha < 0.5
        // The sun shadow pass's cut-out on the diffuse alpha (0: none): psShadowArray[1] / psShadowArrayDiffNorHeight[1] kill below
        // 0.8 for every alpha-tested piece and always for TRHair / PalDiffAlpha*, psShadowVCW[1] (swaying foliage) below 0.25 (2026-11-04).
        float shadowCut = 0.0f;
        bool castsShadow = true;                 // drawn into the sun shadow map (see setShadowCasting)
        bool glowLight = true;                   // its glow may light the scene (setGlowLights)
        bool sky = false;                        // sky layer: at the far plane (drawSkyEmissive / drawAnisoAdditive(..., sky))
        bool skyForward = false;                 // a sky layer piece drawn with its forward technique (setNextSky): at the far plane, no fog
        bool emissivePiece = false;              // drawEmissive: the sky emissive shader branch at the piece's own depth
        bool ghost = false;                      // drawn where hidden (ghostPipeline_), see drawFadingForward(..., ghost)
        bool hud = false;                        // a HUD-phase draw (endHudPhase): never the ray-traced forward variant
        float depthBias = 0.0f;                  // clip-space z subtracted in the vertex shader (scene.hlsl `extra.x`)
        bool forwardUv = false;                  // forward piece with TexCoordTransforms in tr (trFlags.w bit 0x20)
        uint32_t forwardLightMask = 0xffffffffu;   // setForwardLightMask at the draw: the placed-light slots a forward body may use
        float complexity = 0.3f;                 // setPieceDebug at the draw
        bool overdraw = true;
    };
    gpu::Shader* createShader(const unsigned char* dxil, size_t dxilSize, const unsigned char* spirv, size_t spirvSize,
                                const char* entryPoint, gpu::ShaderStage stage, uint32_t samplers, uint32_t storageBuffers = 0);
    gpu::GraphicsPipeline* createPipeline(gpu::Shader* vertexShader, gpu::Shader* fragmentShader, gpu::PrimitiveType primitive,
                                            int blend = 0, bool cullBack = false, bool cullFront = false, bool depthTarget = true,
                                            bool gbuffer = false);
    void createForwardPipelines();                       // the colour pass's pipelines, at pipelineSamples_
    gpu::GraphicsPipeline* createWaterPipeline(gpu::Shader* fragment = nullptr, bool clip = false);
    void recordReflection(gpu::CommandBuffer*& commands);
    gpu::GraphicsPipeline** forwardPipelineSlot(int i);
    static constexpr int forwardPipelineCount = 24;
    void createDeferredTargets();                         // the G-buffer and ray targets (only while deferred)
    void updateMultisample();                             // record(): the multisample targets and pipelines for this frame
    void swapForwardPipelines();
    void recordDepthPrepass(gpu::CommandBuffer*& commands);
    void recordItem(gpu::CommandBuffer*& commands, gpu::RenderPass*& pass, const DrawItem& item, gpu::GraphicsPipeline*& bound);
    gpu::RenderPass* beginPass(gpu::CommandBuffer* commands, const gpu::ColorTargetInfo* colour, gpu::DepthStencilTargetInfo* depth,
                                 uint32_t colourCount = 1);

    gpu::Device* device_;
    gpu::Shader* sceneVertex_ = nullptr;
    gpu::Shader* sceneFragment_ = nullptr;
    gpu::Shader* terrainVertex_ = nullptr;
    gpu::Shader* terrainFragment_ = nullptr;
    // Deferred shading (the game's structure, see record()): G-buffer fragment shaders, the full-screen lighting / composite pass.
    gpu::Shader* sceneGBufferFragment_ = nullptr;
    gpu::Shader* terrainGBufferFragment_ = nullptr;
    gpu::Shader* fullscreenVertex_ = nullptr;
    gpu::Shader* compositeFragment_ = nullptr;
    gpu::GraphicsPipeline* gbufferTrianglePipeline_ = nullptr;
    gpu::GraphicsPipeline* gbufferCulledTrianglePipeline_ = nullptr;
    gpu::GraphicsPipeline* gbufferLinePipeline_ = nullptr;
    gpu::GraphicsPipeline* gbufferTerrainPipeline_ = nullptr;
    gpu::GraphicsPipeline* gbufferCulledTerrainPipeline_ = nullptr;
    gpu::GraphicsPipeline* compositePipeline_ = nullptr;
    gpu::Shader* lightVolumeVertex_ = nullptr;          // lightvolume.hlsl: one volume per placed light (recordLightVolumes)
    gpu::Shader* lightVolumeFragment_ = nullptr;
    gpu::GraphicsPipeline* lightVolumePipeline_ = nullptr;
    gpu::GraphicsPipeline* lightVolumeFullPipeline_ = nullptr;   // a light whose bound holds the camera: a full-screen triangle
    gpu::Shader* rayLightVolumeFragment_ = nullptr;     // rtvolume: the same with the placed lights' shadows traced (ray tracing on)
    gpu::GraphicsPipeline* rayLightVolumePipeline_ = nullptr;
    gpu::GraphicsPipeline* rayLightVolumeFullPipeline_ = nullptr;
    gpu::Buffer* lightVolumeMesh_ = nullptr;            // a unit sphere's triangles, then a unit cone's (float3 positions)
    uint32_t lightVolumeSphereVertices_ = 0, lightVolumeConeVertices_ = 0;
    // G-buffer targets: 0 albedo + specular power, 1 normal + specular intensity, 2 glow + lit flag (scene.hlsl psGBuffer).
    gpu::Texture* gbuffer_[5] = {};   // albedo, normal, glow; [3] / [4] the placed lights' light and specular (lightvolume.hlsl)
    static constexpr gpu::TextureFormat gbufferFormat_ = gpu::TEXTUREFORMAT_R16G16B16A16_FLOAT;
    bool refractions_ = true;                  // setRefractions
    bool waterReflections_ = false;            // setWaterReflections
    bool reflectionDrawn_ = false;             // this frame's reflection target holds the mirrored view
    gpu::Shader* waterReflectFragment_ = nullptr;
    gpu::GraphicsPipeline* waterReflectPipeline_ = nullptr;
    gpu::GraphicsPipeline* waterClipPipeline_ = nullptr;      // TRWaterReflectClip into the reflection view
    gpu::Texture* reflectColour_ = nullptr;
    gpu::Texture* reflectDepth_ = nullptr;
    uint32_t reflectWidth_ = 0, reflectHeight_ = 0;
    bool requestedDeferred_ = true;
    bool deferred_ = true;                     // deferred shading (setDeferred); off: the forward path (every opaque piece lit per fragment)
    bool gbufferPass_ = false;                 // recordItem draws into the G-buffer
    void recordComposite(gpu::CommandBuffer*& commands);
    // Bloom (bloom.hlsl, setBloom): the glow target's lit glow, fogged, plus what the additive pieces, TRN2 overlays and particles
    // brightened (colour_ against bloomBase_ / bloomMid_, its copies after the translucent and the additive pieces), at half size;
    // blurred at a quarter and an
    // eighth; added over colour_ (ONE / ONE) after the forward phases, before the HUD phase. Targets made on first use.
    void ensureBloomTargets();
    void recordBloom(gpu::CommandBuffer* commands);
    void releaseBloomTargets();
    float bloom_ = 0.0f;
    int bloomView_ = 0;                  // setBloomView
    gpu::Texture* bloomBase_ = nullptr;    // colour_ before the additive pieces (full size, the colour format)
    gpu::Texture* bloomMid_ = nullptr;     // colour_ after them, before the particles
    gpu::Texture* bloomHalf_ = nullptr;
    gpu::Texture* bloomHalfBlur_ = nullptr;   // the half level's horizontal blur (then back into bloomHalf_)
    gpu::Texture* bloomQuarter_[2] = {};
    gpu::Texture* bloomEighth_[2] = {};
    gpu::Shader* bloomExtractFragment_ = nullptr;
    gpu::Shader* bloomDownFragment_ = nullptr;
    gpu::Shader* bloomBlurFragment_ = nullptr;
    gpu::Shader* bloomAddFragment_ = nullptr;
    gpu::GraphicsPipeline* bloomExtractPipeline_ = nullptr;   // extract / down / blur: RGBA16F, no blending
    gpu::GraphicsPipeline* bloomDownPipeline_ = nullptr;
    gpu::GraphicsPipeline* bloomBlurPipeline_ = nullptr;
    gpu::GraphicsPipeline* bloomAddPipeline_ = nullptr;       // into colour_, ONE / ONE (alpha kept)
    void createLightVolumes();
    void createLightVolumePipelines(gpu::Shader* fragment, gpu::GraphicsPipeline*& volume, gpu::GraphicsPipeline*& full);
    void recordLightVolumes(gpu::CommandBuffer* commands);
    gpu::GraphicsPipeline* trianglePipeline_ = nullptr;
    gpu::GraphicsPipeline* culledTrianglePipeline_ = nullptr;   // back faces culled
    gpu::GraphicsPipeline* linePipeline_ = nullptr;
    gpu::GraphicsPipeline* terrainPipeline_ = nullptr;
    gpu::GraphicsPipeline* culledTerrainPipeline_ = nullptr;   // back faces culled
    gpu::GraphicsPipeline* translucentPipeline_ = nullptr;
    gpu::GraphicsPipeline* refractPipeline_ = nullptr;
    gpu::Shader* refractFragment_ = nullptr;
    gpu::Shader* transporterFragment_ = nullptr;
    gpu::GraphicsPipeline* transporterPipeline_ = nullptr;
    gpu::GraphicsPipeline* culledTransporterPipeline_ = nullptr;
    struct TransporterItem {
        const GpuMesh* mesh;
        Mat4 model;
        TransporterOverlay overlay;
        gpu::Buffer* skinVertices;
        uint32_t boneBase;
        bool skinNormals;
        bool cullBack;
    };
    std::vector<TransporterItem> transporterDraws_;
    gpu::Texture* frameCopy_ = nullptr;      // the colour target after opaque geometry, sampled by refraction
    struct RefractItem {
        const GpuMesh* mesh;
        Mat4 model;
        RefractMaterial material;
        gpu::Buffer* skinVertices = nullptr;
        uint32_t boneBase = 0;
        bool skinNormals = true;
    };
    void uploadBones(gpu::CommandBuffer* commands);
    void uploadLocalShadows(gpu::CommandBuffer* commands);
    gpu::Buffer* localShadowBuffer_ = nullptr;           // placed-light shadow slots (fragment storage buffer)
    gpu::TransferBuffer* localShadowTransfer_ = nullptr;
    void bindSkin(gpu::RenderPass* pass, gpu::Buffer* skinVertices);
    std::vector<Vec4f> bones_;                 // this frame's bone palettes, 3 rows per bone
    gpu::Buffer* boneBuffer_ = nullptr;
    gpu::TransferBuffer* boneTransfer_ = nullptr;
    uint32_t boneCapacity_ = 0;                // rows
    gpu::Buffer* skinDummy_ = nullptr;       // bound for draws that are not skinned
    gpu::Buffer* currentSkin_ = nullptr;
    Vec4f currentSway_ = Vec4f{0, 0, 0, 0};
    int nextFading_ = 0;
    bool nextFadeBand_ = false;
    bool nextFadingDepth_ = false;
    bool nextSky_ = false;
    bool nextNoShadow_ = false;
    bool addedBlend_ = false;
    uint32_t currentBoneBase_ = 0;
    bool currentSkinNormals_ = true;
    std::vector<RefractItem> refractDraws_;
    struct WaterItem {
        const GpuMesh* mesh;
        Mat4 model;
        WaterMaterial material;
    };
    std::vector<WaterItem> waterDraws_;
    gpu::GraphicsPipeline* waterPipeline_ = nullptr;
    gpu::Shader* waterVertex_ = nullptr;
    gpu::Shader* waterFragment_ = nullptr;
    gpu::Sampler* volumeSampler_ = nullptr;
    gpu::Texture* whiteVolume_ = nullptr;  // linear, wrap u / v, clamp w (the water's volume map)
    Mat4 projection_ = identityMatrix();
    void recordWater(gpu::CommandBuffer*& commands);
    tr::Vec3 cameraRight_{1, 0, 0}, cameraUp_{0, 1, 0}, cameraForward_{0, 0, 1};
    gpu::GraphicsPipeline* additivePipeline_ = nullptr;
    gpu::GraphicsPipeline* culledAdditivePipeline_ = nullptr;
    gpu::GraphicsPipeline* addedAlphaPipeline_ = nullptr;          // blend 5: SRCALPHA / ONE (PhaseAdditive)
    gpu::GraphicsPipeline* culledAddedAlphaPipeline_ = nullptr;
    gpu::GraphicsPipeline* culledTranslucentPipeline_ = nullptr;
    gpu::GraphicsPipeline* depthTranslucentPipeline_ = nullptr;        // alpha blend with depth writes (setNextFadingDepthWrite)
    gpu::GraphicsPipeline* culledDepthTranslucentPipeline_ = nullptr;
    gpu::GraphicsPipeline* depthOnlyPipeline_ = nullptr;               // the fade band's depth pre-pass: no colour, depth written
    gpu::GraphicsPipeline* culledDepthOnlyPipeline_ = nullptr;
    gpu::GraphicsPipeline* pipelineOverride_ = nullptr;                // recordItem: this pipeline instead of the item's own
    gpu::GraphicsPipeline* subtractivePipeline_ = nullptr;   // particles: destination - source
    gpu::GraphicsPipeline* multiplyPipeline_ = nullptr;      // particles: destination x source colour (blend type 1)
    gpu::GraphicsPipeline* ghostPipeline_ = nullptr;         // alpha blend where hidden: depth GREATER (PalToolMaterialNoMap's Ghost pass)
    gpu::GraphicsPipeline* culledGhostPipeline_ = nullptr;
    // Particles: this frame's vertices (uploaded in record()) and their draws.
    struct ParticleBatch {
        uint32_t first = 0;
        uint32_t count = 0;
        gpu::Texture* texture = nullptr;
        uint32_t blendType = 0;
        bool fog = true;
        bool sky = false;
        size_t skyIndex = 0;                   // a sky batch draws before skyDraws_[skyIndex] (after the layer queued before it)
        uint32_t glowGroup = 0;                // drawn between beginProjectileGlow / endProjectileGlow (0: not)
    };
    uint32_t glowGroup_ = 0, glowGroupCount_ = 0;
    std::unordered_map<uint64_t, uint32_t> glowGroupKeys_;   // this frame's keyed groups
    std::unordered_map<uint64_t, tr::Vec3> glowGroupPrevious_;   // keyed groups' light centres last frame (gatherGlowEmitters)
    std::unordered_set<uint32_t> glowGroupsReflectOnly_;     // this frame's groups begun with lights false
    // The particle quads of glow groups in the ray scene: a sequential index buffer over the particle vertex buffer, and this frame's
    // bottom levels (released, deferred, at the next build).
    gpu::Buffer* rayParticleIndices_ = nullptr;
    uint32_t rayParticleIndexCapacity_ = 0;
    std::vector<gpu::AccelerationStructure*> rayParticleBottoms_;
    std::vector<MeshVertex> particleVertices_;
    std::vector<ParticleBatch> particleBatches_;
    gpu::Buffer* particleBuffer_ = nullptr;
    gpu::TransferBuffer* particleTransfer_ = nullptr;
    uint32_t particleCapacity_ = 0;            // vertices
    void uploadParticles(gpu::CommandBuffer* commands);
    // soft: the scene's particles with psSoftParticle (softPipelines_) in a pass without the depth attachment (setSoftParticles).
    void recordParticles(gpu::CommandBuffer*& commands, gpu::RenderPass*& pass, bool sky, size_t skyIndex = SIZE_MAX, bool soft = false);
    float softParticles_ = 0.0f;
    gpu::Shader* softParticleFragment_ = nullptr;
    gpu::GraphicsPipeline* softPipelines_[4] = {};   // blend 1 alpha, 2 additive, 3 reverse subtract, 6 multiply; single-sampled
    gpu::Shader* shadowFragment_ = nullptr;
    gpu::GraphicsPipeline* shadowPipeline_ = nullptr;
    gpu::Texture* shadowMap_ = nullptr;
    gpu::Texture* globes_ = nullptr;            // cube map array; cube 0 white
    gpu::Texture* cookies_ = nullptr;           // 2D array; layer 0 white
    gpu::Texture* shadowAtlas_ = nullptr;       // placed-light shadow maps (depth)
    gpu::GraphicsPipeline* localShadowPipeline_ = nullptr;           // back faces culled
    gpu::GraphicsPipeline* localShadowTwoSidedPipeline_ = nullptr;
    gpu::GraphicsPipeline* localShadowClearPipeline_ = nullptr;      // depth 1 over a view's square (ALWAYS, depth clamped)
    GpuMesh localShadowClearQuad_;
    bool localShadowAtlasCleared_ = false;      // the atlas starts undefined: cleared by the first shadow pass
    uint64_t localShadowPasses_ = 0;            // shadow passes recorded (localShadowPassesRecorded)
    struct LocalCaster {
        const GpuMesh* mesh;
        Mat4 model;
        gpu::Texture* alphaTexture;
        float alphaReference;
        bool terrain;
        bool twoSided;
        uint32_t lightMask;
        gpu::Buffer* skinVertices;
        uint32_t boneBase;
    };
    std::vector<LocalCaster> localCasters_;
    void recordLocalShadows(gpu::CommandBuffer*& commands);
    gpu::Texture* environment_ = nullptr;       // not owned
    gpu::Texture* blackCube_ = nullptr;         // stand-in when there is no environment cube
    gpu::Sampler* shadowSampler_ = nullptr;     // comparison sampler
    Mat4 shadowMatrix_;
    bool shadowsActive_ = false;
    void recordShadows(gpu::CommandBuffer*& commands);
    gpu::Sampler* linearSampler_ = nullptr;   // trilinear, repeat
    gpu::Sampler* pointSampler_ = nullptr;    // nearest, clamp (terrain data textures)
    gpu::Sampler* clampSampler_ = nullptr;    // trilinear, clamp (lookup ramps)
    // Anisotropic filtering (setAnisotropy): the trilinear repeat / clamp samplers at each level, made up front and kept until the
    // renderer goes (a frame being recorded may still use the old pair); record() puts the wanted pair into linearSampler_ /
    // clampSampler_. Index 0 = trilinear (the pair above), 1..4 = 2x, 4x, 8x, 16x.
    gpu::Sampler* linearSamplers_[5] = {};
    gpu::Sampler* clampSamplers_[5] = {};
    std::atomic<int> anisotropyWanted_{0};
    int anisotropyIndex_ = 0;
    gpu::Texture* white_ = nullptr;
    gpu::Texture* black_ = nullptr;          // default glow
    gpu::Texture* grey_ = nullptr;           // 0.5: a neutral detail map
    gpu::Texture* clear_ = nullptr;          // transparent black: no decal
    gpu::TextureFormat colourFormat_ = gpu::TEXTUREFORMAT_R8G8B8A8_UNORM;
    gpu::TextureFormat depthFormat_ = gpu::TEXTUREFORMAT_D32_FLOAT;
    gpu::Texture* colour_ = nullptr;
    gpu::Texture* depth_ = nullptr;
    // Multisampling (setMultisample): the forward colour pass draws into msColour_ / msDepth_ and resolves into colour_ at every pass
    // end; water and refraction sample depth_, which a depth-only prepass of the opaque draws fills.
    uint32_t requestedSamples_ = 0;
    gpu::SampleCount pipelineSamples_ = gpu::SAMPLECOUNT_1;   // read by createPipeline / createWaterPipeline
    gpu::SampleCount msSamples_ = gpu::SAMPLECOUNT_1;         // the multisample set's count (1: none made)
    gpu::GraphicsPipeline* msPipelines_[forwardPipelineCount] = {};
    gpu::Texture* msColour_ = nullptr;
    gpu::Texture* msDepth_ = nullptr;
    uint32_t msWidth_ = 0, msHeight_ = 0;
    bool multisampling_ = false;                                   // this frame's forward pass is multisampled
    gpu::GraphicsPipeline* depthPrepassPipeline_ = nullptr;      // back faces culled
    gpu::GraphicsPipeline* depthPrepassTwoSidedPipeline_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;

    Mat4 viewProjection_;
    Vec4f towardsLight_;
    SDL_FColor clearColour_ = {0, 0, 0, 1};
    SceneLighting lighting_;
    Vec4f cameraPosition_;
    std::vector<DrawItem> draws_;
    // Ray tracing (ray queries, buildRayScene): a bottom-level structure per mesh, keyed by its vertex buffer, built a batch a frame
    // on the recording thread; the frame's top level from the opaque draws, the terrain and the sun shadow casters. Meshes destroyed
    // on the main thread are queued (rayDead_) and dropped at the next record.
    bool rayQueries_ = false;                  // the device has them
    bool rayView_ = false;                     // setRayView (/rt_view, OPENRASA_RTVIEW=1): the debug view replaces the frame
    bool rayShadows_ = false;                  // setRayShadows (/rt_shadows, OPENRASA_RTSHADOWS=1): ray-traced shadows
    bool rayReflections_ = false;              // setRayReflections (/rt_reflections, OPENRASA_RTREFLECTIONS=1): ray-traced reflections
    bool rayStats_ = false;                    // OPENRASA_RTSTATS=1: counts and memory every 300 frames
    gpu::AccelerationStructure* rayTop_ = nullptr;
    // Bottom levels by the mesh's vertex and index buffers (a structure's primitive indices are only valid for the index list it was
    // built from - the shaders read that list with them), with the counts it was built with, checked on every use.
    struct RayMeshKey {
        gpu::Buffer* vertices;
        gpu::Buffer* indices;
        bool operator==(const RayMeshKey& o) const { return vertices == o.vertices && indices == o.indices; }
    };
    struct RayMeshKeyHash {
        size_t operator()(const RayMeshKey& k) const { return std::hash<const void*>()(k.vertices) ^ (std::hash<const void*>()(k.indices) << 1); }
    };
    struct RayMesh {
        gpu::AccelerationStructure* bottom = nullptr;
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
    };
    std::unordered_map<RayMeshKey, RayMesh, RayMeshKeyHash> rayMeshes_;
    uint32_t rayMismatchReports_ = 0;          // lines logged about a mesh whose counts changed under a cached structure (at most 20)
    std::mutex rayDeadMutex_;
    std::vector<gpu::Buffer*> rayDead_;
    std::vector<gpu::AccelerationInstance> rayInstances_;
    std::vector<gpu::AccelerationStructure*> rayPending_;
    uint64_t rayBottomBytes_ = 0;
    uint64_t rayFrame_ = 0;
    gpu::Shader* rayViewFragment_ = nullptr;
    gpu::GraphicsPipeline* rayViewPipeline_ = nullptr;
    gpu::Shader* rayCompositeFragment_ = nullptr;
    gpu::GraphicsPipeline* rayCompositePipeline_ = nullptr;
    // Per instance of the top level (its custom index): what a shadow ray's candidate hit needs (shaders/rtshadows.hlsli RayInstance).
    struct RayInstanceInfo {
        uint32_t vertices[2];
        uint32_t indices[2];
        uint32_t texture;
        float cut;
        uint32_t flags;
        uint32_t hue;           // the draw's hue (rtreflect.hlsli rayShadeHit): r, g, b bytes, top byte the mode (0 none, 1 weighted by the
                                // texel's alpha, 2 not weighted - DrawItem::hue.w)
        uint32_t vertexCount;   // the vertex and index buffers' sizes: the shaders check every index read against them
        uint32_t indexCount;
        uint32_t glow;          // the glow map's index in rayTextures + 1 (0: none) - a bounce hit's emitted light (rtreflect rayShadeHit)
        uint32_t pad;
    };
    static constexpr uint32_t kRayTextureTable = 4096;   // the alpha-test textures one frame may use
    std::vector<RayInstanceInfo> rayInfos_;
    std::vector<gpu::Texture*> rayTextures_;
    std::unordered_map<gpu::Texture*, uint32_t> rayTextureIndex_;
    gpu::Buffer* rayInfoBuffer_ = nullptr;
    gpu::TransferBuffer* rayInfoTransfer_ = nullptr;
    uint32_t rayInfoCapacity_ = 0;
    double rayTimes_[4] = {};                  // OPENRASA_RTSTATS: ms summed - instances, bottom builds, top build, info upload
    uint64_t rayTimedFrames_ = 0;
    bool rayShadowsFrame_ = false;             // this frame's shadows are traced (the sun map keeps skinned pieces only)
    bool rayReflectionsFrame_ = false;         // this frame's G-buffer is rayGBuffer*Pipeline_ (environment weight in glow alpha)
    bool rayCompositeFrame_ = false;           // this frame lights with rayCompositePipeline_ (any of the above or below)
    // Sun shadow and sky occlusion blended over frames (rtaccum.hlsl, recordRayAccumulation): two targets used in turn, the one
    // written last frame being this frame's history.
    bool raySky_ = false;                      // setRaySky (/rt_sky, OPENRASA_RTSKY=1)
    bool rayGlow_ = false;                     // setRayGlow (/rt_glow, OPENRASA_RTGLOW=1)
    bool rayBounce_ = false;                   // setRayBounce (/rt_bounce, OPENRASA_RTBOUNCE=1)
    int rayLightView_ = 0;                     // setRayLightView (/dl_showglowlight 1, /dl_showbouncelight 2)
    bool rayBounceFrame_ = false;
    bool rayGlowFrame_ = false;
    uint32_t rayGlowEmitters_ = 0;             // OPENRASA_RTSTATS: emitters uploaded this frame
    bool raySkyFrame_ = false;
    bool rayAccumFrame_ = false;               // this frame runs the accumulation pass (ray shadows, sky occlusion or bounce)
    gpu::Shader* rayAccumFragment_ = nullptr;
    gpu::GraphicsPipeline* rayAccumPipeline_ = nullptr;
    gpu::Texture* rayAccum_[2] = {};
    gpu::Texture* rayBounceTarget_[2] = {};    // the bounced light, alongside rayAccum_
    // ReSTIR glow lights (rtaccum.hlsli): each pixel's kept emitter - A centre minus the pixel's position, radius; B power, weight W -
    // and the shaded result (rgb; read by the composite only), alongside rayAccum_.
    gpu::Texture* rayReservoirA_[2] = {};
    gpu::Texture* rayReservoirB_[2] = {};
    gpu::Texture* rayGlowTarget_[2] = {};
    // The bounced light denoised (rtdenoise.hlsli, recordRayDenoise): two targets the passes write in turn; rayDenoised_ = the one
    // holding this frame's result (the composite's bounce), null when the denoiser did not run.
    gpu::Shader* rayDenoiseFragment_ = nullptr;
    gpu::GraphicsPipeline* rayDenoisePipeline_ = nullptr;
    gpu::Texture* rayDenoise_[2] = {};
    gpu::Texture* rayDenoised_ = nullptr;
    // Medium / low quality (setRayQuality 1 / 0): the half-size pass's targets - an accumulation / bounce history pair and the other
    // three attachments the pipeline writes (not read). Made when low quality first runs (cleared: no history), released otherwise.
    int rayQuality_ = 2;
    float rayGlowPower_ = 1.0f;               // setRayGlowPower
    std::vector<float> rayEmitterArea_;       // gatherGlowEmitters: area records and triangles, uploaded after the remap table
    gpu::Texture* rayHalfAccum_[2] = {};
    gpu::Texture* rayHalfBounce_[2] = {};
    gpu::Texture* rayHalfScratch_[3] = {};
    bool rayHalfCleared_ = false;
    bool rayRestirFrame_ = false;
    bool rayGlossyAccumFrame_ = false;   // blurred reflections traced and blended by the accumulation pass
    std::vector<float> rayEmitterList_;        // gatherGlowEmitters: every emitter, 12 floats each (centre, radius; power, reach; cdf, pdf)
    std::vector<uint64_t> rayEmitterKeys_;     // each emitter's identity (position to 1/8 m, radius to 1/16 m), this frame's
    std::vector<uint32_t> rayEmitterRemap_;    // last frame's emitter numbers to this frame's (0xFFFFFFFF = gone), uploaded after the list
    gpu::Buffer* rayEmitterBuffer_ = nullptr;
    gpu::TransferBuffer* rayEmitterTransfer_ = nullptr;
    uint32_t rayEmitterCapacity_ = 0;
    uint32_t rayAccumCurrent_ = 0;             // the target written this frame
    uint64_t rayAccumFrameNumber_ = 0;         // frames accumulated (the shader's noise moves on with it)
    uint64_t rayAccumLastFrame_ = 0;           // rayFrame_ when the targets were last written (a gap drops the history)
    bool rayAccumValid_ = false;               // the other target holds last frame's result at this size
    Mat4 rayPreviousViewProjection_{};
    Vec4f rayPreviousCamera_{};
    void recordRayAccumulation(gpu::CommandBuffer* commands);
    void recordRayDenoise(gpu::CommandBuffer* commands);
    // The lighting pass's resources (the composite and the accumulation pass share them): accumulation = slots 12 / 13.
    // extra0 / extra1: the accumulation pass's ReSTIR history (reservoirs A, B); the composite's ReSTIR glow result (extra0).
    // accumulationPass: the accumulation pass's mode (rtaccum.hlsli, the uniforms' viewport.w): 0 full, 1 half-size sky and bounce, 2 the
    // sun with them scaled up.
    void bindRayLighting(gpu::CommandBuffer* commands, gpu::RenderPass* pass, gpu::Texture* accumulation, gpu::Texture* bounce, bool ray,
                         gpu::Texture* extra0 = nullptr, gpu::Texture* extra1 = nullptr, float accumulationPass = 0.0f,
                         gpu::Texture* extra2 = nullptr);   // slot 16: the half-size pass's result (accumulation passes 2 / 3)
    void releaseRayHalfTargets();
    uint32_t gatherGlowEmitters(Vec4f* out, uint32_t capacity);
    // The glow light's shape of a piece (gatherGlowEmitters): its triangles' glow as the texture shows it where they map it (area x the
    // sampled colour), gathered in clusters (mesh space) - each a light at the glowing triangles, not the piece's bounding sphere with
    // its whole texture's average (small bright screens on a dark atlas came out at nothing - user report, Luna Cavern's console).
    struct GlowVertex {
        float x, y, z;
        float u0, v0, u1, v1, u2, v2;
        uint32_t colour;
    };
    struct GlowMeshData {
        std::vector<GlowVertex> vertices;
        std::vector<uint32_t> indices;
    };
    struct GlowCluster {
        float r, g, b;          // sum of area x colour (mesh units)
        float x, y, z;          // centre (mesh space)
        float radius;           // mesh space
        float area;             // the lit triangles' area (mesh units)
        // Which way it faces, for the ReSTIR weight (rtaccum.hlsli restirAreaProxy): its triangles' normals (mesh space) weighted by
        // their light, each turned to the running sum (two-sided), and how flat it is - that sum's length over the weights (1: one
        // plane, 0: facing every way).
        float nx = 0, ny = 1, nz = 0, flatness = 0;
        // Its lit triangles as area lights: mesh space corner and edges, the colour it shows (per unit area), its area and the running
        // share of the cluster's luminance x area (the last 1).
        struct AreaTri {
            float p0[3], e1[3], e2[3];
            float r, g, b, area, cdf;
        };
        std::vector<AreaTri> tris;
    };
    struct GlowShape {
        std::vector<GlowCluster> clusters;
    };
    // mode 0: glow map on UV set 1; 1: additive, texture rgb x alpha on UV set 0 x (2 x vertex rgb)^2 x vertex alpha; 2: aniso additive,
    // texture rgb x alpha on UV set 0.
    // An additive piece's layers as its shader combines them (detail on UV set 1, decal on UV set 2, each through its
    // TexCoordTransform: u' = dot((u, v, 1), t.xyz)); null layers are left out. Glow maps (mode 0) use texture alone.
    struct GlowLayers {
        const gpu::Texture* detail = nullptr;
        const gpu::Texture* decal = nullptr;
        Vec4f t0u{1, 0, 0, 0}, t0v{0, 1, 0, 0}, t1u{1, 0, 0, 0}, t1v{0, 1, 0, 0}, t2u{1, 0, 0, 0}, t2v{0, 1, 0, 0};
    };
    std::shared_ptr<const GlowShape> glowShape(const GpuMesh& mesh, const gpu::Texture* texture, int mode, const GlowLayers& layers);
    // Without layers. (Not a "= {}" default: GCC refuses a nested struct's member initialisers in a default argument of its own class.)
    std::shared_ptr<const GlowShape> glowShape(const GpuMesh& mesh, const gpu::Texture* texture, int mode) {
        return glowShape(mesh, texture, mode, GlowLayers{});
    }
    std::mutex glowShapeMutex_;
    std::unordered_map<const gpu::Buffer*, std::shared_ptr<const GlowMeshData>> glowMeshes_;   // by the mesh's vertex buffer
    struct GlowShapeKey {
        const gpu::Buffer* buffer;
        uint64_t serial, detailSerial, decalSerial;
        int mode;
        bool operator==(const GlowShapeKey& o) const {
            return buffer == o.buffer && serial == o.serial && detailSerial == o.detailSerial && decalSerial == o.decalSerial && mode == o.mode;
        }
    };
    struct GlowShapeKeyHash {
        size_t operator()(const GlowShapeKey& k) const {
            return std::hash<const void*>()(k.buffer) ^ (std::hash<uint64_t>()(k.serial) * 31u) ^ (std::hash<uint64_t>()(k.detailSerial) * 131u) ^
                   (std::hash<uint64_t>()(k.decalSerial) * 1031u) ^ size_t(k.mode) * 0x9E3779B9u;
        }
    };
    std::unordered_map<GlowShapeKey, std::shared_ptr<const GlowShape>, GlowShapeKeyHash> glowShapes_;
    bool rayGlowPieceSpheres_ = true;      // glowing pieces gathered as direct lights (gatherGlowEmitters)
    gpu::Shader* rayGBufferFragment_ = nullptr;
    gpu::Shader* rayWaterFragment_ = nullptr;          // water.hlsl with the ray-traced reflection (rtwater)
    gpu::Shader* rayForwardFragment_ = nullptr;        // scene.hlsl psMain with the ray-traced reflection (rtforward): translucent pieces
    gpu::GraphicsPipeline* rayTranslucentPipeline_ = nullptr;
    gpu::GraphicsPipeline* rayCulledTranslucentPipeline_ = nullptr;
    gpu::GraphicsPipeline* rayWaterPipeline_ = nullptr;
    gpu::GraphicsPipeline* rayGBufferTrianglePipeline_ = nullptr;
    gpu::GraphicsPipeline* rayGBufferCulledTrianglePipeline_ = nullptr;
    gpu::GraphicsPipeline* rayGBufferLinePipeline_ = nullptr;
    void swapRayGBufferPipelines();
    // The lighting pass's per-frame data (rtshadows.hlsli rayFrameData): switches, the terrain's grid and layer scales.
    // [35] x: glossy reflections (setRayGlossy), z sky occlusion, w glow as light; [36] x the glow emitters' count, then two each.
    static constexpr uint32_t kRayGlowEmitters = 64;
    // [165 .. 170]: the accumulation pass's previous view-projection, previous eye, frame number and switches (rtaccum.hlsli).
    static constexpr uint32_t kRayAccumEntries = 3 + 32 + 1 + 1 + 2 * kRayGlowEmitters;
    // [kRayAccumEntries + 6]: ReSTIR glow lights (rtaccum.hlsli) - x / y / z the emitter buffer's address in 24-bit pieces (low first;
    // whole numbers a float holds exactly - an address's raw bits passed as a float can come back changed: NaN / denormal patterns),
    // w its count; [kRayAccumEntries + 7].x 1 = on, y entries in the remap table (rayEmitterRemap_); [kRayAccumEntries + 8 .. + 11] the previous frame's inverse view-projection rows
    // (ReSTIR's neighbours: their surface points from the history's distances).
    // [kRayAccumEntries + 12]: x sun rays (4; OPENRASA_RTSUNRAYS), y sky rays a pixel (2), z the quality's reductions (0 high, 1 medium,
    // 2 low; rtshadows.hlsli rayReduction).
    static constexpr uint32_t kRayFrameEntries = kRayAccumEntries + 13;
    bool rayGlossy_ = true;
    gpu::Buffer* rayFrameBuffer_ = nullptr;
    gpu::TransferBuffer* rayFrameTransfer_ = nullptr;
    const TerrainMaterial* rayTerrain_ = nullptr;   // this frame's terrain (its first terrain draw)
    void uploadRayInfos(gpu::CommandBuffer* commands);
    // Skinned pieces in the ray scene (skinForRays): each skinned draw gets a slot - a posed copy of its vertices (rtskin.hlsl) and a
    // dynamic bottom level over it, refitted every frame. Slots are matched to the frame's draws by mesh, skin buffer and nearest
    // position (a refit from a nearby pose keeps the tree good); one unused for 300 frames is released.
    struct RaySkinSlot {
        gpu::Buffer* vertices = nullptr;
        gpu::Buffer* indices = nullptr;
        gpu::Buffer* skin = nullptr;
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
        gpu::Buffer* posed = nullptr;
        gpu::AccelerationStructure* bottom = nullptr;
        float x = 0, y = 0, z = 0;
        uint64_t usedFrame = 0;
    };
    std::vector<RaySkinSlot> raySkins_;
    std::unordered_map<const DrawItem*, size_t> raySkinOf_;
    gpu::ComputePipeline* raySkinPipeline_ = nullptr;
    uint32_t raySkinJobs_ = 0;                 // OPENRASA_RTSTATS: pieces posed this frame
    void skinForRays(gpu::CommandBuffer* commands);
    void dropRaySkinSlot(RaySkinSlot& slot);
    void buildRayScene(gpu::CommandBuffer* commands);
    void recordRayView(gpu::CommandBuffer* commands);
    bool shadowCasting_ = true;
    bool glowLights_ = true;                   // setGlowLights
    bool shadowOnly_ = false;
    uint32_t forwardLightMask_ = 0xffffffffu;
    float pieceComplexity_ = 0.3f;
    bool pieceOverdraw_ = true;
    // The overdraw / complexity views (recordDebug): a depth / stencil target of their own (the stencil stands in for the game's
    // background stencil the Sky phase tests), pipelines made on first use.
    void recordDebug(gpu::CommandBuffer* commands);
    gpu::GraphicsPipeline* debugPipeline(bool terrain, int pass, int stencil);
    // [terrain][pass 0..3][stencil mode 0..3] (debugPipeline): four stencil modes - with three, mode 3 (particles) wrote past the
    // pass's row into the next pass's mode 0, so /dl_overdraw's particle pipeline (additive, no depth) became /dl_complexity's opaque one
    // and the complexity view came out white after an overdraw view (2026-11-24).
    gpu::GraphicsPipeline* debugPipelines_[2][4][4] = {};
    gpu::GraphicsPipeline* overdrawDisplayPipeline_ = nullptr;
    gpu::Shader* flatFragment_ = nullptr;
    gpu::Shader* overdrawDisplayFragment_ = nullptr;
    gpu::Texture* debugDepth_ = nullptr;
    gpu::TextureFormat debugDepthFormat_ = gpu::TEXTUREFORMAT_D24_UNORM_S8_UINT;
    uint32_t debugDepthWidth_ = 0, debugDepthHeight_ = 0;
    std::vector<DrawItem> shadowOnlyDraws_;   // casters for the sun shadow pass alone (setShadowOnly)
    std::vector<DrawItem> glowOnlyDraws_;     // out of view, not casting: glowing pieces kept as ray-traced glow lights alone
    std::vector<DrawItem> translucentDraws_;
    std::vector<DrawItem> additiveDraws_;
    // Projectiles' additive draws this frame (beginProjectileGlow / endProjectileGlow): [first, end) of additiveDraws_ each.
    struct ProjectileGlow {
        size_t first = 0, end = 0;
        uint32_t group = 0;
    };
    std::vector<ProjectileGlow> projectileGlows_;
    size_t projectileGlowStart_ = 0;
    std::vector<DrawItem> skyDraws_;
    std::vector<DrawItem> hudDraws_;
    size_t hudMarks_[5] = {};
    bool hudOpen_ = false;

    // PVS builder state (created by setPvsTree).
    gpu::GraphicsPipeline* pvsDepthPipeline_ = nullptr;          // back faces culled
    gpu::GraphicsPipeline* pvsDepthTwoSidedPipeline_ = nullptr;
    gpu::ComputePipeline* pvsCountPipeline_ = nullptr;
    gpu::ComputePipeline* pvsMarkPipeline_ = nullptr;
    gpu::Buffer* pvsNodes_ = nullptr;
    gpu::Buffer* pvsCounts_ = nullptr;
    gpu::Buffer* pvsBits_ = nullptr;
    gpu::TransferBuffer* pvsDownload_ = nullptr;
    uint32_t pvsLeafCount_ = 0;
    void createPvsPipelines();
    gpu::ComputePipeline* createComputePipeline(const unsigned char* dxil, size_t dxilSize, const unsigned char* spirv, size_t spirvSize,
                                                  const char* entryPoint, uint32_t samplers, uint32_t readOnlyBuffers, uint32_t readWriteBuffers,
                                                  uint32_t threadsX, uint32_t threadsY);
    void uploadBuffer(gpu::Buffer* buffer, const void* data, uint32_t size);
};
