#pragma once

#include "GpuMath.h"
#include "Gpu.h"
#include "dds.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Vertex used by every viewport mesh. colour is RGBA8 with red in the low byte (UBYTE4_NORM).
// Per-frame drawing statistics, the stand-ins for the counters the exe's root window shows with UIManager.ToggleDisplayStats (the
// Palantir renderer's + 0x2dc triangles, + 0x2e8 draw calls, + 0x2d0 texture changes, + 0x2d8 texture working set): OpenRasa counts
// its GPU draw calls and their triangles, fragment sampler bindings as texture changes, and the texture bytes uploaded so far.
struct FrameStats {
    int drawCalls = 0, triangles = 0, textureChanges = 0;
    uint64_t textureBytes = 0;
};
FrameStats& frameStats();               // the frame being drawn (on a thread that set one, its own counts: setThreadFrameStats)
const FrameStats& lastFrameStats();     // the last finished frame
void endFrameStats();                   // at the end of each frame
void setThreadFrameStats(FrameStats* stats);   // this thread's counts go to *stats (nullptr: the shared ones again)
void addFrameStats(const FrameStats& counts);  // adds a thread's counts to the frame being drawn
inline void countDraw(uint32_t vertices) {
    ++frameStats().drawCalls;
    frameStats().triangles += int(vertices / 3);
}
inline void countTextureBind() { ++frameStats().textureChanges; }

struct MeshVertex {
    float positionX = 0, positionY = 0, positionZ = 0;
    float normalX = 0, normalY = 0, normalZ = 0;
    uint32_t colour = 0xFFFFFFFF;
    float texU = 0, texV = 0;
    float texU1 = 0, texV1 = 0;        // second UV set (glow maps; TR materials: the UV set of their second map)
    float texU2 = 0, texV2 = 0;        // TR materials: the UV set of their third map
    float texU3 = 0, texV3 = 0;        // UV set 3 (water: VolMapTexCoord; read only by the water pipeline)
    float tangentX = 0, tangentY = 0, tangentZ = 0;     // normal maps: tangent frame (model space, like the normal)
    float binormalX = 0, binormalY = 0, binormalZ = 0;
};

inline uint32_t packColour(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha) {
    return uint32_t(red) | (uint32_t(green) << 8) | (uint32_t(blue) << 16) | (uint32_t(alpha) << 24);
}

// TR* deferred materials (effects.glm G-buffer shaders, disassembled 2026-10-11; see CLAUDE.md "Material maps, stage 3").
// Map slots: 0 = DiffuseTexture on UV set 0, 1 = the second map (UV set from its *TexCoord parameter, baked into MeshVertex
// texU1/V1), 2 = the third map (texU2/V2); each slot's UV goes through TexCoordTransform<slot>:
// u' = dot((u, v, 1), transform<slot>u.xyz), v' = dot((u, v, 1), transform<slot>v.xyz), u = (e0, e4, e8), v = (e1, e5, e9).
struct TrMaterial {
    bool active = false;
    gpu::Texture* slot1 = nullptr;
    gpu::Texture* slot2 = nullptr;
    // x: slot 1 kind, y: slot 2 kind (1 modifier: lerp by vertex alpha, 2 detail: + map - 0.5, 3 decal: lerp by map alpha);
    // z: environment (1 = by detail.a before the decal, 2 = by detail.a after the decal, 3 = by diffuse.a);
    // w: bits - 2 = albedo x (2 x vertex colour + emissive) (DetMapDecMap), 4 = specular, 8 = emissive is glow (DiffMapDiffMap*)
    Vec4f flags = Vec4f{0, 0, 0, 0};
    Vec4f specular = Vec4f{0, 0, 0, 0};   // MatSpecular: x spec power, y intensity, z environment amount
    Vec4f emissive = Vec4f{0, 0, 0, 0};   // MatEmissive x gModulateScale (0.5)
    Vec4f transform0u = Vec4f{1, 0, 0, 0}, transform0v = Vec4f{0, 1, 0, 0};
    Vec4f transform1u = Vec4f{1, 0, 0, 0}, transform1v = Vec4f{0, 1, 0, 0};
    Vec4f transform2u = Vec4f{1, 0, 0, 0}, transform2v = Vec4f{0, 1, 0, 0};
};

// TRRefract (screen-space distortion shells; shaders/refract.hlsl): the frame after opaque geometry, offset by the normal map.
struct RefractMaterial {
    gpu::Texture* diffuse = nullptr;     // UV set 0 x transform 0
    gpu::Texture* normalMap = nullptr;   // UV set 1 x transform 1
    gpu::Texture* fade = nullptr;        // ModifierTexture: edge fade ramp (alpha)
    float displacement = 0;                // RefractionDisplacement
    Vec4f matDiffuse = Vec4f{0.5f, 0.5f, 0.5f, 0.5f};   // MatDiffuse x gModulateScale 0.5
    Vec4f transform0u = Vec4f{1, 0, 0, 0}, transform0v = Vec4f{0, 1, 0, 0};
    Vec4f transform1u = Vec4f{1, 0, 0, 0}, transform1v = Vec4f{0, 1, 0, 0};
    // A GSKN piece: the game draws it with the skinned vertex shader, which passes world-space normals (refract.hlsl params.w),
    // also when it is drawn rigidly on its bone here (the Bootcamp hologram's refraction tube, seen from inside).
    bool worldNormals = false;
};

// TRWaterReflectRefract (shaders/water.hlsl; the shaders bound at a water draw in an apitrace capture, 2026-10-14): textures
// and parameters as the .geo material names them. UV sets: diffuse 0, normal map 1, normal map 1 2, volume 3 (the
// NormalMap0TexCoord / NormalMap1TexCoord / VolMapTexCoord of the traced piece; other assignments are not decoded).
struct WaterMaterial {
    gpu::Texture* diffuse = nullptr;
    gpu::Texture* normalMap = nullptr;
    gpu::Texture* normalMap1 = nullptr;
    gpu::Texture* modifier = nullptr;    // ModifierTexture: alpha by thickness
    gpu::Texture* volume = nullptr;      // VolumeMapTexture (3D): colour by (UV, thickness)
    float matPower = 0;
    float clampDepth = 1;
    float refractionDisplacement = 0;
    float volumeDisplacement = 0;
    Vec4f matSpecular = Vec4f{0, 0, 0, 0};
    Vec4f matRefractColour = Vec4f{1, 1, 1, 1};
    Vec4f matReflectColour = Vec4f{1, 1, 1, 1};   // MatReflectColor / WaterReflectivity: the unused reflective technique's (effect
    float waterReflectivity = 0.2f;              // defaults 1 and 0.2; Renderer::setWaterReflections)
    bool modifierWrap = false;                   // ModifierAddressU / V 1 (wrap); else clamp (3, the default and the traced basin)
    bool lava = false;                           // TRLava: diffuse / emissive (normalMap) / decal (normalMap1) / alpha ramp (modifier) / volume
    Vec4f transform[8] = {Vec4f{1, 0, 0, 0}, Vec4f{0, 1, 0, 0}, Vec4f{1, 0, 0, 0}, Vec4f{0, 1, 0, 0},
                          Vec4f{1, 0, 0, 0}, Vec4f{0, 1, 0, 0}, Vec4f{1, 0, 0, 0}, Vec4f{0, 1, 0, 0}};   // TexCoordTransform0..3 u, v rows
};

// Material of the game's TRAdditiveAnisoSpecMapDiffMap[DetMapDecMap]VertColor effects (shader in effects.glm, verified by disassembly):
//   albedo = lerp(diffuse + detail - 0.5, decal, decal.a);  alpha = diffuse.a * vertex.a * MatDiffuse.a
//   colour = 4 * alpha * albedo * (albedo * vertex.rgb + LightTexture(0.5, max(N.V, 0)).a * MatSpecular)
//   (N.V per vertex in the game's vertex shader: oT0 = (0.5, max(N.V, 0)))
struct AnisoMaterial {
    gpu::Texture* diffuse = nullptr;     // UV set 0
    gpu::Texture* detail = nullptr;      // null: no detail layer (diffuse used as is)
    gpu::Texture* decal = nullptr;       // null: no decal
    gpu::Texture* light = nullptr;       // LightTexture: alpha ramp indexed by N.V
    Vec4f specular = Vec4f{0, 0, 0, 0};    // MatSpecular
    Vec4f diffuseAlpha = Vec4f{1, 1, 1, 1};  // MatDiffuse
    // TexCoordTransform0..2 (u row, v row as in TrMaterial): diffuse on UV set 0, detail on UV set DetailTexCoord (baked into
    // MeshVertex texU1/V1), decal on UV set DecalTexCoord (texU2/V2) - vs2x_AnisoDetDec[DetailTexCoord x 3 + DecalTexCoord],
    // disassembled 2026-10-13 (element layout; the index expression itself is not decoded).
    Vec4f transform0u = Vec4f{1, 0, 0, 0}, transform0v = Vec4f{0, 1, 0, 0};
    Vec4f transform1u = Vec4f{1, 0, 0, 0}, transform1v = Vec4f{0, 1, 0, 0};
    Vec4f transform2u = Vec4f{1, 0, 0, 0}, transform2v = Vec4f{0, 1, 0, 0};
    // The facing term's normal matrix (scene.hlsl VertexUniforms::anisoNormal): 3 x 3 applied to the vertex normal, not normalised.
    Mat4 normalMatrix = identityMatrix();
    // plain: the TRAdditiveDiffMap[DetMapDecMap]VertColor[Hue] effects (forward pixel shaders PSAdditiveCompiled /
    // PSAdditiveDetDet[Hue]Compiled, disassembled 2026-10-14; the same vertex shader layout and per-vertex fog):
    //   albedo = lerp(diffuse + detail - 0.5 [+ Hue - 0.5], decal, decal.a);  alpha = diffuse.a * vertex.a * MatDiffuse.a
    //   colour = albedo * (2 * vertex.rgb)^2 * alpha, written with that alpha and blended SRCALPHA / ONE (no specular / facing term).
    bool plain = false;
    // Texture addressing from the material's Diffuse / Detail / DecalAddressU / V (D3DTADDRESS 3 = CLAMP on either axis -> clamped,
    // both axes - UNVERIFIED for a piece with only one axis clamped): bit 0 diffuse, 1 detail, 2 decal; 0 = repeat (the default 1).
    uint32_t clampMask = 0;
    Vec4f hue = Vec4f{0, 0, 0, 0};           // plain + Hue effect: w = 1, rgb = the material's Hue colour (added unweighted, - 0.5)
};

// GPU skinning: per vertex, up to 4 bones of the model's skeleton (index into the bone palette given by setSkin) and their
// weights; matches shaders/scene.hlsl SkinVertex (uint4 + float4).
struct SkinVertex {
    uint32_t bone0 = 0, bone1 = 0, bone2 = 0, bone3 = 0;
    float weight0 = 0, weight1 = 0, weight2 = 0, weight3 = 0;
};

// A model piece as the game stores it, for a renderer that draws with the game's own effects (Renderer::drawsGamePieces - the d3d9
// renderer): its effect, material parameters, vertex layout and bytes, indices. A static piece's vertices are in its bone's space;
// boneWorld places them in the model (the engine draws a static piece with its bone node's matrix, see "Static pieces on bones").
struct GamePiece {
    std::string effect;                         // "TRDiffMapVertColor.fx"
    std::vector<tr::GeoParameter> parameters;
    std::vector<tr::VertexElement> layout;
    uint32_t stride = 0;
    uint32_t vertexCount = 0;
    // The stored geometry, until the renderer has made its buffers from it: the d3d9 build's are managed (D3DPOOL_MANAGED), so the
    // runtime keeps its own system-memory copy, and this one is released then (D3D9Renderer::objectsOf).
    mutable std::vector<uint8_t> vertices;
    mutable std::vector<uint32_t> indices;
    Mat4 boneWorld = identityMatrix();
    // Skinned pieces (the effects' TransformMode 1 techniques, gWorldMatrixArray): palette slot -> bone of the skeleton whose skin
    // matrices setSkin names (-1: not in it), and per slot the skin matrix at load, used when no skin is set (an unanimated model).
    std::vector<int> palette;
    std::vector<Mat4> restPalette;
    // A posed model's static piece (SceneView's staticSkinBone): drawn with world x skin[skinBone] x skinBack x boneWorld - its bone's
    // current matrix (skinBack = the inverse of that bone's skin matrix at load).
    int skinBone = -1;
    Mat4 skinBack = identityMatrix();
    // Its render phase (the material's Phase parameter, else the effect's own; TRAdditive* passes blend additively whatever it says):
    // 0 Opaque, 1 Translucent (drawn back to front), 2 Additive, 3 Water, 4 Refraction (TRRefract).
    int phase = 0;
    mutable std::shared_ptr<void> gpu;          // the renderer's objects for it, made on first draw
};

// A game piece's animated texture transforms (SceneView::animatedUvTransforms): for each slot whose bit is in mask, u' = u.x u +
// u.y v + u.z and v' = v.x u + v.y v + v.z.
struct GameUv {
    uint32_t mask = 0;
    Vec4f u[4], v[4];
};

struct GpuMesh {
    gpu::Buffer* vertices = nullptr;
    gpu::Buffer* indices = nullptr;
    uint32_t indexCount = 0;
    uint32_t vertexCount = 0;           // stored vertices (the ray tracer's bottom-level structures)
    bool lines = false;                 // line list (two indices per segment) instead of triangles
    bool holes = false;                 // a vertex's alpha is below 128 (terrain: holes; the ray tracer's shadow rays pass through them)
    float centreX = 0, centreY = 0, centreZ = 0, radius = 0;   // the stored vertices' bounding sphere (mesh space; the sun shadow cull)
    float halfX = 0, halfZ = 0;         // half the vertices' extent in x / z about the centre (0: not known; the d3d9 terrain's layer scan)
    // The vertices' mean of (2 x vertex colour)^2 x alpha - what the additive shaders multiply the texture by (the ray tracer's glow
    // colour for a projectile's light; 1 when not known).
    float additiveR = 1, additiveG = 1, additiveB = 1;
    float surfaceArea = 0;              // the triangles' summed area, mesh space (the ray tracer's glow power; 0 when not known)
};

// Inputs of the terrain shader (see shaders/terrain.hlsl).
struct TerrainMaterial {
    gpu::Texture* layers = nullptr;           // 2D array, one RGBA layer per texture layer, mipmapped
    gpu::Texture* layerIndices = nullptr;     // one texel per terrain sample: its four layer indices
    gpu::Texture* layerRelativeOpacities = nullptr;     // one texel per terrain sample: its four slots' relative opacities (tr::slotRelativeOpacity)
    float originX = 0;                          // world x of sample column 0
    float originZ = 0;                          // world z of sample row 0
    float inverseSpacing = 1;
    uint32_t columns = 1;
    uint32_t rows = 1;
    std::vector<float> scales;                  // TextureLayer::m_fScale: metres per repeat, per layer (up to 128)
    // Terrain_Deferred_NormalGlowSpec (G-buffer pass only): each layer's normal map (alpha = spec power) and extra map (rgb glow,
    // alpha = spec intensity), in the layer array's order; built on first use (SceneView::prepareTerrainNormalGlowSpec).
    gpu::Texture* normals = nullptr;
    gpu::Texture* glows = nullptr;
    bool normalGlowSpec = false;
};

// Frame lighting (see shaders/lighting.hlsli): hemispheric light + one directional light, linear fog.
// The defaults are the plain editor lighting used when sky lighting is off.
struct SceneLighting {
    float sunShadowLimit = 75.0f;   // the shadow-distance limit, 25 + 50 x ShadowDistance (DeferredLightingPhase + 0x248)
    tr::Vec3 towardsLight{-0.35f, 0.85f, -0.4f};
    Vec4f sunFront{0.65f, 0.65f, 0.65f, 1};
    Vec4f sunBack{0, 0, 0, 1};
    Vec4f hemiTop{0.4f, 0.4f, 0.4f, 1};
    Vec4f hemiBottom{0.3f, 0.3f, 0.3f, 1};
    bool fog = false;
    Vec4f fogColour{0.55f, 0.66f, 0.78f, 1};
    float fogStart = 0;
    float fogDensity = 0;                        // exp-squared fog, see shaders/lighting.hlsli
    float viewFar = 500.0f;                      // the game's main view far plane (SceneView::gameFarPlane)
    bool showLight = false;                      // debug view like the game's /dl_showlight: 0.2 x light, no albedo
    int debugRenderMode = 0;                     // 2 overdraw, 3 complexity (WorldGraphics::debugRenderMode)
    int debugDisplayMode = -1;                   // PalUIDebug.fx DisplayMode after the frame (-1 none)
    int displayDebug = 0;                        // the game's debug display: 3 .. 12 (WorldGraphics::displayDebug)
    int debugView = 0;                           // 2: G-buffer normals (N x 0.5 + 0.5, /dl_shownormals), 3: specular intensity
                                                 // (/dl_showspecintensity), 4: albedo (/dl_showdiffuse)
    // Sun shadows: a shadow map from the sun over the area around the camera; visibility = 1 - shadowOpacity x occlusion
    // (TRDirLight's shadowed pass, g_ShadowOpacity), shadowOpacity = the sun key track's ShadowOpacity at the time of day
    // (tr::skyLightShadowOpacity; e.g. 0.75 at 12:00 in sky_foreas_wilderness_default_tranz.sky).
    bool sunShadows = false;
    float shadowOpacity = 1.0f;
    // g_ShadowSoftness: the PCF taps' offset in half texels (TRDirLight ps3dir[1]); its runtime value is NOT traced (1 assumed).
    float shadowSoftness = 1.0f;
    tr::Vec3 cameraForward{0, 0, 1};    // the shadow bias grows with the camera view depth
    // Further directional sky lights (every enabled layer light applies, not only the sun: e.g. the second "Light" of
    // sky_foreas_wilderness_default_tranz.sky, orange at dawn / dusk, ShadowOpacity 0). Drawn without the shadow map
    // (exact for ShadowOpacity 0; UNVERIFIED for others).
    static constexpr int maxExtraDirectional = 3;
    // The forward light (gDirLight[0] of forward-drawn pieces: water, forward-phase pieces, billboards): the engine combines every
    // directional light into one TRasa::CombinedDirLight (FUN_00883040 / FUN_00883120) - colour = their sum, direction =
    // normalize((0, -1, 0) + sum of each light's travel direction x the luminance of the colour summed so far). See SceneView::lighting.
    tr::Vec3 forwardTowards{-0.35f, 0.85f, -0.4f};
    Vec4f forwardColour{0.65f, 0.65f, 0.65f, 1};
    int extraDirectionalCount = 0;
    tr::Vec3 extraTowards[maxExtraDirectional];
    Vec4f extraFront[maxExtraDirectional] = {};
    Vec4f extraBack[maxExtraDirectional] = {};
    SDL_FColor clearColour{0.55f, 0.66f, 0.78f, 1.0f};   // background (the sky colour with sky lighting)
    // Placed lights, laid out as the shaders' arrays (shaders/lighting.hlsli): position xyz + range; colour rgb *
    // intensity + fade share; spot direction + cos(outer half angle) (-2 = point); x = cos(inner half angle).
    // Every light in view, nearest first: the game draws a light pass for each (~185 in a Chaukas Robotics Facility frame - tabula_rasa.1.trace,
    // 2026-12-06; 32 lost the corridor's ceiling lights). The shaders' uniform arrays hold the nearest 32 (the per-fragment forward path);
    // the deferred composite and forward pieces read the whole list from the slot buffer, the Direct3D 9 renderer draws a volume for each.
    static constexpr int maxLocalLights = 512;
    int localCount = 0;
    // The game's Specular Lighting option (client.cfg Client.Graphics.SpecularLighting, render settings bit 24): off, the light passes
    // bind only the light buffer, not the specular one (tabula_rasa.exe FUN_00807640: render target count = specular flag + 1), so no
    // specular reaches the composite. scene.hlsl then adds no deferred specular (sun, sky, extra directional, placed lights).
    bool specular = true;
    Vec4f localPosition[maxLocalLights] = {};
    Vec4f localColour[maxLocalLights] = {};
    Vec4f localSpot[maxLocalLights] = {};
    Vec4f localSpotInner[maxLocalLights] = {};    // x: cos(inner half angle), y: globe cube index (0 = none)
    Vec4f localRotation[maxLocalLights] = {};     // light orientation quaternion x y z w (for the globe lookup)
    // Placed-light shadows (lights with CastsShadows the game's selection keeps; see SceneView::lighting): each shadow VIEW is a
    // square of the shadow atlas (Renderer::shadowAtlasSize) holding one depth map - a spot light has one (perspective), a plane
    // light one (orthographic), a point light six (the cube faces +x, -x, +y, -y, +z, -z). localShadowBase[light]: x = its first view
    // + 1 (0 = no shadow), y = its view count, z = its shadow-light index (the casters' mask bit), w = 1 when its map holds
    // characters (a non-static light: tr::PlacedLight::isStatic).
    static constexpr int maxLocalShadows = 72;      // views: at most 12 shadow lights (the game's cap) x 6 faces
    int localShadowCount = 0;
    Vec4f localShadowBase[maxLocalLights] = {};
    Vec4f localBackColour[maxLocalLights] = {};     // placed light i's LightBackColor x intensity (plane lights; in the slot buffer)
    // Shadow lights (bit = shadow-light index) whose views are drawn this frame; the others keep what the atlas holds (a static
    // light's map is drawn once, as the game does - see SceneView::lighting).
    uint32_t localShadowRedraw = 0xFFFFFFFFu;
    Mat4 localShadowMatrix[maxLocalShadows];      // world -> the view's clip space
    Vec4f localShadowView[maxLocalShadows] = {};  // xyz: the view's axis, w: -dot(axis, eye) - linear depth = dot(axis, p) + w
    Vec4f localShadowRect[maxLocalShadows] = {};  // x, y: the square's first texel in the atlas, z: its size in texels, w: shadow-light index
    Vec4f localShadowParams[maxLocalShadows] = {};   // x near, y far, z ShadowOpacity, w ShadowSoftness
    Vec4f localShadowBias[maxLocalShadows] = {};     // x scale, y min, z max of the depth bias; w: 1 = orthographic (camera-depth bias)
    Vec4f localShadowCamera[maxLocalShadows] = {};   // orthographic views: the camera's forward, w -dot(forward, eye)
};

// Creates the GPU device: OpenRasa's own Vulkan layer (src/gpu, SPIR-V shaders); null when Vulkan 1.1 is unavailable.
gpu::Device* createGpuDevice(gpu::ShaderFormat formats, bool debug);

// The scene renderer: the frame's draws queued by SceneView and recorded by a backend (VulkanRenderer: src/scene/VulkanRenderer.h).
// Every backend draws the same game phases from the same calls; createRenderer picks the one this build has.
class Renderer {
public:
    virtual ~Renderer() = default;

    virtual gpu::Device* device() const = 0;
    // (Re)creates the render targets when the size changes. Call before the frame's draw lists
    // reference colourTarget().
    virtual void resize(uint32_t width, uint32_t height) = 0;
    virtual gpu::Texture* colourTarget() const = 0;
    // Deferred shading - the game's structure (G-buffer, lighting / composite, then the forward phases) - while the DeferredLighting
    // option is on (render settings bit 19 clear); off, every opaque piece is lit per fragment as RasaEdit's viewport does (not the
    // game's fallback renderer, which lights with the RenderMode 0 sky lights).
    virtual void setDeferred(bool on) = 0;
    virtual bool deferred() const = 0;
    // HardwareFSAA without deferred lighting: the device's multisample count (device + 0x2f0). Applied to the forward path only (the
    // deferred path supersamples instead); a count the device lacks for the colour and depth formats falls to the next lower one.
    virtual void setMultisample(uint32_t samples) = 0;
    // The multisample counts (2 / 4 / 8 - SDL GPU's) the device supports for the forward pass's colour AND depth formats: OpenRasa's
    // stand-in for gfxAdapter::FillModeInfo's CheckDeviceMultiSampleType loop (see GetFSAAList in Engine.cpp).
    // (backend function: rendererSupportedSampleCounts, below)
    // The Refractions option (render settings bit 18 clear): off, TRRefract shells are not drawn (TRasa::RefractionPhase::AddPieceInstance
    // takes nothing) and water uses the game's WaterFallback technique (water.hlsl waterFallback).
    virtual void setRefractions(bool on) = 0;
    // OpenRasa's optional extra (client.cfg Client.Graphics.Reflections; every Video Quality level turns it off): the game's unused reflective water
    // technique - retail never selects it (the water piece's reflect flag is only ever cleared), so the default stays the game's look.
    // Used only with refractions on, as the game's technique choice would require.
    virtual void setWaterReflections(bool on) = 0;
    // OpenRasa: anisotropic filtering of the trilinear samplers (material and terrain textures), level 2 / 4 / 8 / 16, 0 or 1 = off
    // (retail: trilinear only). Takes effect at the next frame recorded.
    virtual void setAnisotropy(int /*level*/) {}
    // OpenRasa: bloom - the lit pieces' glow (the G-buffer's glow target), blurred and added over the finished scene at this strength
    // (0 = off, retail; 1 = the default strength). Deferred frames only.
    virtual void setBloom(float /*strength*/) {}
    // OpenRasa: the bloom's debug views - 1 only the light it adds, on black (/dl_showbloom); 2 what it takes as glow before the blur,
    // on black (/dl_showbloomsource); 3 its sources colour-coded (/dl_showbloomkinds); 0 off.
    virtual void setBloomView(int /*view*/) {}
    // OpenRasa: soft particles - the scene's particle sprites fade out over this many metres before the geometry behind them
    // (0 = off, retail: hard edges where they meet the ground or a wall). Not the Sky phase's particles.
    virtual void setSoftParticles(float /*fadeMetres*/) {}

    // OpenRasa's experimental ray tracing (devices with ray queries; ignored otherwise): ray-traced shadows in the deferred lighting
    // pass, and the debug view comparing the ray scene with the drawn depth.
    virtual void setRayShadows(bool /*on*/) {}
    virtual void setRayReflections(bool /*on*/) {}
    virtual void setRayGlow(bool /*on*/) {}      // glow as light (rtglow.hlsli): glowing pieces and additive particles light their surroundings
    virtual void setRayBounce(bool /*on*/) {}    // one-bounce light (rtaccum.hlsli): light the surroundings send back
    // The ray-traced light alone in the composite: 1 the glow light (/dl_showglowlight), 2 the bounced light (/dl_showbouncelight), 0 off.
    // Also OPENRASA_RTGLOWDEBUG / OPENRASA_RTBOUNCEDEBUG.
    virtual void setRayLightView(int /*view*/) {}
    // Ray tracing quality: 2 high (everything at full size), 1 medium (the bounce traced at half size and scaled up), 0 low (the sky
    // occlusion and the bounce at half size). 4 sun rays and 2 sky rays a pixel at every level.
    virtual void setRayQuality(int /*level*/) {}
    // The ray-traced glow lights' strength, 1 = as tuned (/rt_glowpower <percent> / 100).
    virtual void setRayGlowPower(float /*power*/) {}
    // Glow as light: the additive pieces drawn between begin and end are one projectile in flight - they light their surroundings as
    // one strong light in their colour (rtglow.hlsli), not by their small area.
    // key: draws begun with the same non-zero key this frame are one group (a projectile's mesh, particles and tracers).
    // lights false: the group's quads join the ray scene (reflections) but light as ordinary glow (an object's beam: a crafting station's
    // lightning lit its chamber white at projectile strength).
    virtual void beginProjectileGlow(uint64_t key = 0, bool lights = true) { (void)key; (void)lights; }
    virtual void endProjectileGlow() {}
    virtual void setRaySky(bool /*on*/) {}       // ray-traced sky occlusion (rtaccum.hlsl): the hemisphere light dimmed near walls and under canopies
    virtual void setRayGlossy(bool /*on*/) {}    // reflections: grazing-angle boost on every shiny surface and rough blur (off: the game's own weights)
    virtual void setRayView(bool /*on*/) {}
    // The G-buffer debug views (/dl_shownormals, showdiffuse, showspecpower, showspecintensity): the game's PostRender_DisplayDebug draws
    // the G-buffer over the finished frame, so nothing drawn after the composite (sky, water, translucent, additive, particles, refraction)
    // shows; deferred.hlsl gives the background the G-buffer's clear.
    virtual bool gbufferView() const = 0;
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;

    virtual GpuMesh createMesh(const std::vector<MeshVertex>& vertices, const std::vector<uint32_t>& indices, bool lines) = 0;
    virtual void destroyMesh(GpuMesh& mesh) = 0;
    // How many placed-light shadow passes this renderer has recorded: SceneView counts a cached map as drawn once this moves on.
    virtual uint64_t localShadowPassesRecorded() const = 0;
    // GPU skinning: a storage buffer of SkinVertex per mesh vertex; the frame's bone palettes (addBones, per frame, returns the
    // palette's first row); setSkin applies to every draw call until clearSkin (skinNormals false: the normal stays as stored,
    // e.g. TRAdditiveAnisoSpec pieces, whose game shader skins only the position).
    virtual gpu::Buffer* createSkinBuffer(const std::vector<SkinVertex>& vertices) = 0;
    virtual void destroyBuffer(gpu::Buffer*& buffer) = 0;
    virtual uint32_t addBones(const std::vector<Mat4>& skinMatrices) = 0;
    virtual void setSkin(gpu::Buffer* skinVertices, uint32_t boneBase, bool skinNormals) = 0;
    virtual void clearSkin() = 0;
    // Foliage sway (TRDiffMapVertColorWave's vertex shader) for the following draws: x gSwayRate, y gSwayAmplitude, z gTime (s),
    // w 1 = on. Applied to the colour and sun-shadow passes (scene.hlsl vsMain).
    virtual void setSway(const Vec4f& sway) = 0;
    // Clutter distance fade for the following draws (TribbleGeoContainer::Submit: gStartFadeDist = 0.8 x the container's fade
    // distance, gFadeRate = 1 / (fade - start), gReferencePoint = the camera; read only by TRDiffMapVertColorWave's forward
    // vertex shaders). 0 = off (the effect's own values). Only the D3D9 renderer, which runs the game's effects, takes it.
    virtual void setClutterFade(float fadeDistance) { (void)fadeDistance; }
    // The next draw() is a fading forward piece (SceneView ModelPiece::fadeAlphaMode, e.g. 6 = Pal* forward): drawn translucent with
    // its full material, trFlags.w 0x10 | mode << 6, no shadow.
    virtual void setNextFading(int alphaMode) = 0;
    // The next setNextFading draw also writes depth: the Pal effects' forward passes take ZWRITEENABLE from their ZWriteEnable parameter
    // (semantic ZWriteEnable, true in every shipped material that sets it), which GraphicsUtil::SetOpacity (0x007ffb90) sets to
    // opacity > 0.7 (0x00bc79a8). VERIFIED 2026-11-21 in tabula_rasa.24.trace: Field Officer Oceana's staff (Translucent phase,
    // PalDiffAlpha_NorHeight_Gloss_Env_Glow_Parallax) is drawn with ZWRITEENABLE 1, ALPHATESTENABLE 1 (ref 96, GREATEREQUAL), SRCALPHA /
    // INVSRCALPHA, CULLMODE CCW, ZFUNC LESSEQUAL - so it hides its own back setting and the particle column drawn after it.
    virtual void setNextFadingDepthWrite(bool) {}
    // OpenRasa's fade-band fix: the next fading draw (drawFadingForward / setNextFading) is an OPAQUE piece faded by its body's
    // opacity (the distance band, a fade-in): its depth is written first, so only its front surface blends (no back faces or inner
    // pieces seen through it), and its alpha is the opacity alone (the game's forward shaders used the texture's alpha, which on
    // these opaque materials is a gloss / blend mask - the object showed holes, then vanished). The Direct3D 9 renderer does the
    // same from its own queue (a fading Opaque-phase piece).
    virtual void setNextFadeBand() {}
    // The next draw() with setNextFading, or drawFadingForward, belongs to a sky layer drawn with its forward technique (the Sky phase is
    // a legacy forward subphase): recorded with the sky draws, at the far plane, unfogged.
    // The HUD phase (PhaseHUD.fx, key 9.9: after every other phase, before the UI): ZENABLE 0, ZWRITEENABLE 0, SRCALPHA / INVSRCALPHA, no
    // fog. Everything queued between beginHudPhase and endHudPhase is recorded last with the depth test off (the viewport's depth range
    // collapsed to 0, which passes every comparison).
    virtual void beginHudPhase() = 0;
    virtual void endHudPhase() = 0;
    virtual void setNextSky() = 0;
    // The next draw() casts no sun / placed-light shadow (its effect has no RenderMode 1 technique).
    virtual void setNextCastsNoShadow() = 0;
    // While set, blended pieces (fading forward, translucent) go to the Additive phase instead (SRCALPHA / ONE, after the translucent
    // pieces): GraphicsUtil::SetOpacity(body, alpha, "Additive") - the motion blur ghosts (MotionBlurManager::UpdateInstance).
    virtual void setAddedBlend(bool on) = 0;

    // Frame: begin, queue draws, then record everything into a command buffer.
    virtual void beginFrame(const Mat4& viewProjection, const tr::Vec3& cameraPosition, const SceneLighting& lighting) = 0;
    // The view's axes in world space (refraction works in view space); call after beginFrame.
    virtual void setCameraAxes(const tr::Vec3& right, const tr::Vec3& up, const tr::Vec3& forward) = 0;
    // A refraction shell, drawn after the opaque geometry over a copy of the frame (alpha blended, depth written, two-sided).
    virtual void drawRefract(const GpuMesh& mesh, const Mat4& model, const RefractMaterial& material) = 0;
    // A water surface (TRWaterReflectRefract), drawn after the opaque geometry over a copy of the frame, sampling the scene depth.
    virtual void drawWater(const GpuMesh& mesh, const Mat4& model, const WaterMaterial& material) = 0;
    // The view's projection (for view depths from the depth buffer); call after beginFrame.
    virtual void setProjection(const Mat4& projection) = 0;
    // texture nullptr draws untextured (white); alphaTest discards texels with alpha below alphaReference.
    // hue (w = 1) adds hue.rgb weighted by the texture alpha, as the game's "Hue" effects do (avatar skin, hair, clothing).
    // glow (sampled with the second UV set) is added after lighting, as the game's glow buffer is.
    // twoSided: no back-face culling for this draw (effects whose passes set CULLMODE = NONE, see SceneView).
    // Whether later draw() calls go into the sun shadow map (default on).
    virtual void setShadowCasting(bool on) = 0;
    // Whether the next draws' glow lights the scene (the ray tracer's glow lights; on by default). Off for bodies that carry placed
    // lights of their own (lamps, glowsticks, torches): their glow is the lit bulb, their light is the placed one.
    virtual void setGlowLights(bool on) { (void)on; }
    // Shadow-only queuing: while set, draw() / drawTerrain() put casting opaque items into the sun shadow pass only and every other
    // draw call is dropped - bodies outside the camera's view whose shadow can still fall into it (the game gathers the sun map's
    // casters with the shadow view, DeferredLightingPhase::RenderGlobalShadowMap, not the main view's list).
    virtual void setShadowOnly(bool on) = 0;
    // TRasa::LightTriage (2007 PDB, traced 2026-11-04): a forward-lit body's placed lights for the draws until the next call - at most two
    // light indices + 1, the first in bits 0 - 15, the second in 16 - 31 (0 = none; 0xffffffff = no body: every point light of the nearest
    // 32). See SceneView::forwardLightMask.
    virtual void setForwardLightMask(uint32_t mask) = 0;
    // The overdraw / complexity views (SceneLighting::debugRenderMode 2 / 3): the next draws' effect's _Complexity grey (ps_complexity;
    // < 0: the effect has no _Complexity technique, not drawn) and whether it has an _Overdraw technique. See SceneView::ModelPiece.
    virtual void setPieceDebug(float /*complexity*/, bool /*overdraw*/) {}
    virtual bool shadowOnly() const = 0;
    // Whether a casting body with this bounding sphere goes into this frame's sun shadow map (after beginFrame; the shadow pass's own
    // square test - see record's shadow pass).
    virtual bool sunMapCovers(const tr::Vec3& centre, float radius) const = 0;
    // Whether a body there is shadowed from the sun this frame (the fake blob shadows are left out for it): by default the sun map's cover.
    // Not the same as sunMapCovers with ray tracing on, which keeps every caster within 400 m in the scene even where no sun shines.
    virtual bool sunShadowsBody(const tr::Vec3& centre, float radius) const { return sunMapCovers(centre, radius); }
    // Whether bodies out of view within this sphere are wanted for their light alone (ray-traced glow lights from every glowing piece within
    // reach, in view or not): queued with setShadowOnly(true) like casters, kept only as light sources, never drawn.
    virtual bool wantsOffscreenGlow(const tr::Vec3& centre, float radius) const { (void)centre; (void)radius; return false; }
    // Whether ray tracing keeps a body there in its scene though the view leaves it out - out of view, or culled / faded by the game's
    // distance rules (culling layers): within 400 m of the camera while any ray-traced effect is on. Its shadows and glow then do not
    // come and go as the camera moves (user report: cap glow at Torden Incline changed with the third-person camera's distance).
    virtual bool rayKeepsBody(const tr::Vec3& centre, float radius) const { (void)centre; (void)radius; return false; }
    virtual void draw(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, bool lit, gpu::Texture* texture = nullptr, bool alphaTest = false,
              const Vec4f& hue = Vec4f{0, 0, 0, 0}, gpu::Texture* glow = nullptr, bool twoSided = false, float alphaReference = 0.5f,
              gpu::Texture* normalMap = nullptr, gpu::Texture* glossMap = nullptr, bool environment = false,
              const TrMaterial* trMaterial = nullptr, bool hairCutout = false, gpu::Texture* palDecal = nullptr) = 0;
    // Back faces of opaque lit draws are culled when true, as in the game: PalGlobalEffect.fx sets CULLMODE = CCW and
    // is begun without state saving (D3DXFX_DONOTSAVESTATE), so it is the baseline; material effects leave it alone
    // except the few that set NONE. false draws everything two-sided (comparison / debugging).
    bool cullBackFaces = true;
    // Alpha-blended (opacity = tint.w x vertex alpha x texture alpha), lit, drawn after all opaque draws, without depth
    // writes: water, and pieces in the game's Translucent phase (SRCALPHA / INVSRCALPHA, PhaseTranslucent.fx).
    // detail: the forward pieces' detail layer (added around 0.5), sampled with UV set detailSet (0 / 1 / 2).
    // uvTransforms (forward pieces): diffuse = UV set 0 x transform 0, detail = UV set detailSet x transform detailSet
    // (vsBasicStatic2TexVertColor); only its transform fields are read. Null: the UVs as stored.
    // cullBack (translucent, additive, aniso): back faces culled when cullBackFaces is on - every phase and TRAdditive*
    // effect sets no CULLMODE, so PalGlobalEffect's CCW applies (fxcull.py, 2026-10-13); water (TRWaterReflectRefract) and
    // the four NONE effects are two-sided.
    virtual void drawTranslucent(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture = nullptr,
                         gpu::Texture* detail = nullptr, int detailSet = 0, bool cullBack = false,
                         const TrMaterial* uvTransforms = nullptr) = 0;
    // A TR piece drawn with its forward technique while its body is in the distance fade band (SceneView, "fading" in
    // drawModelPieces): the translucent pipeline (SRCALPHA / INVSRCALPHA, no depth writes), sky lights only (no placed lights),
    // alpha = lerp(diffuse.a, modifier.a, vertex alpha) - TrMaterial flags.w bit 0x10.
    virtual void drawFadingForward(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, const TrMaterial& material, bool cullBack,
                           int alphaMode = 1, float alphaReference = 0.0f, bool emissive = false, bool ghost = false, float depthBias = 0.0f) = 0;
    // An Additive-phase TR piece with its material maps (SceneView ModelPiece::forwardMaterial): the fading-forward material and
    // alpha (trBits 0x10 | mode << 6), blended SRCALPHA / ONE. emissive: + MatEmissive (trBits 0x200).
    virtual void drawAdditiveForward(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, const TrMaterial& material,
                             bool cullBack, int alphaMode, bool emissive) = 0;
    // Additive (one, one), unlit, faded by fog, drawn last without depth writes: the game's TRAdditive* effects.
    // lit: a forward-phase piece in the Additive phase (lit per vertex, opacity x tint.w = MatDiffuse alpha).
    virtual void drawAdditive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, bool lit = false,
                      gpu::Texture* detail = nullptr, int detailSet = 0, bool cullBack = false,
                      const TrMaterial* uvTransforms = nullptr) = 0;
    // The game's transporter overlays (a special-FX package's TRN2 / TRNS event, e.g. the character select's fade-in glow): drawn over a
    // body piece after the translucent pieces, see shaders/transporter.hlsl. UV transforms: the first two columns of each layer's
    // D3D texture matrix (S x T x R, FUN_00776ea0 / FUN_00773c50). projection.w: 0 TRTransporter2.fx, 1 TRTransporter.fx (decal layer).
    struct TransporterOverlay {
        gpu::Texture* diffuse = nullptr;
        gpu::Texture* detail = nullptr;
        gpu::Texture* decal = nullptr;
        Vec4f diffuseU{1, 0, 0, 0}, diffuseV{0, 1, 0, 0}, detailU{1, 0, 0, 0}, detailV{0, 1, 0, 0}, decalU{1, 0, 0, 0}, decalV{0, 1, 0, 0};
        Vec4f anchor{0, 0, 0, 0};
        Vec4f projection{0, 0, 0, 0};
        Vec4f colour{1, 1, 1, 1};
    };
    virtual void drawTransporter(const GpuMesh& mesh, const Mat4& model, const TransporterOverlay& overlay, bool cullBack) = 0;
    // The game's TRAdditiveAnisoSpec* effects (holograms): additive, with detail/decal layers and a view-angle light ramp.
    virtual void drawAnisoAdditive(const GpuMesh& mesh, const Mat4& model, const AnisoMaterial& material, bool cullBack = false, bool sky = false) = 0;
    // Sky layers (TRasa::SkyLayer bodies in the Sky phase, see SceneView::queueSky): drawn after the opaque geometry and before
    // water / translucent / additive pieces, only on background pixels - the game's Sky.fx pass tests stencil EQUAL 255; here
    // the vertex shader puts the sky at the far plane (z = w) and the LESS_OR_EQUAL depth test passes only where the depth
    // buffer still holds its clear value. drawSkyEmissive: the TREmissive* forward shader (psNormal): rgb = texture x vertex colour x
    // tint.rgb (= MatDiffuse x 4; MatEmissive's term is 0), alpha = texture alpha x vertex alpha x tint.a (MatDiffuse.a), unlit, no
    // fog, blended SRCALPHA / INVSRCALPHA without alpha test (the device state at the game's dome draw, fountain trace call 37333047).
    // detail / decal: TREmissiveDiffMapDetMapDecMapVertColor's psPixelShader (lerp(diffuse + detail - 0.5, decal, decal.a) x vertex
    // colour x MatDiffuse x 4; detail on texU1, decal on texU2).
    virtual void drawSkyEmissive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, gpu::Texture* texture, bool cullBack,
                         gpu::Texture* detail = nullptr, gpu::Texture* decal = nullptr, uint32_t clampMask = 0) = 0;
    // A TREmissive* piece outside the sky: its default phase Emissive (PhasePriorityKey 2.015) is a forward phase, the effect has no
    // deferred technique, so it draws with psNormal - unlit, opaque (the pass: ALPHABLENDENABLE 0), depth written, no fog (PhaseEmissive:
    // FOGENABLE 0), in no shadow map: rgb = texture x vertex colour x tint (MatDiffuse x 4, gModulateScale applied) + offset ((MatEmissive
    // - 0.5) x 2), alpha texture.a x vertex.a x MatDiffuse.a (tint.a).
    virtual void drawEmissive(const GpuMesh& mesh, const Mat4& model, const Vec4f& tint, const Vec4f& offset, gpu::Texture* texture, bool cullBack,
                      gpu::Texture* detail = nullptr, gpu::Texture* decal = nullptr, uint32_t clampMask = 0) = 0;
    virtual void drawTerrain(const GpuMesh& mesh, const TerrainMaterial& material) = 0;
    // A terrain block about to replace the drawn ones: true once whatever the renderer keeps per block is made (a renderer may make a
    // few a frame - the caller keeps drawing the old blocks meanwhile). Renderers that keep nothing per block are always ready.
    virtual bool prepareTerrain(const GpuMesh& mesh) {
        (void)mesh;
        return true;
    }
    // Whether this renderer draws model pieces with the game's own effects (drawGamePiece) rather than the materials above.
    virtual bool drawsGamePieces() const { return false; }
    // A piece not drawn this frame that may come into view soon (a body beside or behind the camera): a renderer that makes a piece's
    // objects at its first draw (d3d9) may make them now, a few a frame, nearest first as asked, so turning round does not make them all
    // in one frame.
    virtual void prepareGamePiece(const GamePiece& /*piece*/) {}
    // The frame is the game's legacy (fallback, non-deferred) renderer's: LightMaster takes the sky's global lights whose RenderMode
    // is 0 or 2 (FUN_00812880), not 1 or 2 as in a deferred frame - see SceneView::skyLightingAt.
    virtual bool legacyLightFrame() const { return false; }
    // A piece with its effect's technique for the frame. world = the body's placement (x the animated bone's motion for a rigid piece of
    // an object animation); the renderer adds the piece's boneWorld / palette. A skinned piece takes the skin set by setSkin. fade = the
    // body's opacity; hue.w > 0.5: the piece's Hue (HueColor) is hue.rgb, else the material's own.
    // uv: the piece's animated TexCoordTransform<slot> this frame (its material animation track, effUVAnimTarget), null = none.
    virtual void drawGamePiece(const GamePiece& /*piece*/, const Mat4& /*world*/, float /*fade*/, const Vec4f& /*hue*/,
                               const GameUv* /*uv*/ = nullptr) {}
    // A sky layer's piece (the Sky phase): matDiffuse = MatDiffuse as SkyLayer::UpdateColor sets it (rgb already x gModulateScale,
    // alpha the key's alpha x the sky cross-fade).
    virtual void drawGameSkyPiece(const GamePiece& /*piece*/, const Mat4& /*world*/, const Vec4f& /*matDiffuse*/,
                                  const GameUv* /*uv*/ = nullptr) {}
    // A transporter overlay (drawTransporter) over a game piece: the piece's own geometry drawn with TRTransporter.fx / TRTransporter2.fx
    // (overlay.projection.w 1 / 0) in the Additive phase. world as for drawGamePiece; a skinned piece takes the skin set by setSkin.
    virtual void drawGameTransporter(const GamePiece& /*piece*/, const Mat4& /*world*/, const TransporterOverlay& /*overlay*/) {}
    // A piece whose MatDiffuse the caller sets (UserController's targeting decals: effEffect::SetColor - matDiffuse is what the effect
    // gets, rgb already x gModulateScale); otherwise as drawGamePiece, in the piece's own phase.
    virtual void drawGameDecal(const GamePiece& /*piece*/, const Mat4& /*world*/, const Vec4f& /*matDiffuse*/, const GameUv* /*uv*/ = nullptr) {}
    // The map's terrain samples and texture layers for a renderer that draws terrain with the game's terrain effect (the d3d9 one: it
    // builds the client's per-layer alpha masks from them); valid until the next call, null when the map goes.
    virtual void setGameTerrain(const tr::Terrain* /*terrain*/, const std::vector<tr::TextureLayer>* /*layers*/) {}
    // A terrain block's triangles, given right after createMesh made its mesh (the d3d9 renderer: each texture layer's pass then draws
    // only the triangles whose ground has that layer, as the game's per-node layer draws do); kept until destroyMesh.
    virtual void setTerrainTriangles(const GpuMesh& /*mesh*/, const std::vector<MeshVertex>& /*vertices*/, const std::vector<uint32_t>& /*indices*/) {}
    // Particle quads (world-space triangle list, see ParticleSim.h). blendType as tr::particleBlendType: 0 additive (the
    // game's SRCALPHA/ONE/ADD), 3 subtractive (reverse subtract); 1 multiply and 2 diffuse are alpha blended. Unlit,
    // faded by fog, drawn last in queue order without depth writes.
    // fog false: drawn without fog (TRSphBillboard sprites: their pass sets FOGENABLE 0).
    // sky: a sky layer body's own systems - GraphicsUtil::SetPhase(body, "Sky", true) also puts the particle systems connected to the layer
    // body in the Sky phase (2007 0x0086db20: 'PSYS' and every active connection), so they draw only on the background, at the far plane.
    virtual void drawParticles(const std::vector<MeshVertex>& vertices, gpu::Texture* texture, uint32_t blendType, bool fog = true, bool sky = false) = 0;
    // Placed lights' globe maps (GlobeMapFile cube maps), cube k at index k + 1 (index 0 = white = no globe); 6 faces
    // per cube. Call between frames (releases the previous texture).
    virtual void setGlobeMaps(const std::vector<std::vector<tr::Rgba8>>& faces, uint32_t size) = 0;
    // Spot lights' 2D globe maps (a GlobeMapFile that is a plain 2D texture, e.g. globemap_human_flashlight.dds: the TRSpotLight globe
    // variants project it - uv = (x / z, -y / z) x LightProjDistance + 0.5 in the light's frame), layer k at index k + 1 (0 = white).
    virtual void setCookieMaps(const std::vector<std::vector<tr::Rgba8>>& layers, uint32_t size) = 0;
    // A shadow caster for placed lights this frame (the map's bodies within a shadowed light's range; SceneView chooses them):
    // lightMask bit s = drawn into slot s. The GPU skin set by setSkin applies. alphaTexture non-null: texels below alphaReference cut.
    // Back faces are culled (the game's shadow pass has CULLMODE CCW, as its main pass: the replayed device state at a flashlight's map,
    // tabula_rasa.trace 2026-10-17) except for two-sided pieces and terrain (Terrain_ShadowMap sets NONE).
    virtual void drawLocalShadowCaster(const GpuMesh& mesh, const Mat4& model, gpu::Texture* alphaTexture, float alphaReference, bool terrain, bool twoSided,
                               uint32_t lightMask) = 0;
    // A game piece as a placed-light shadow caster (the d3d9 renderer: drawn with its effect's RenderMode 1 technique); lightMask as above.
    virtual void drawGameLocalShadowCaster(const GamePiece& /*piece*/, const Mat4& /*world*/, uint32_t /*lightMask*/) {}
    static constexpr uint32_t shadowAtlasSize = 4096;     // shadow views packed in 128-texel units (SceneView::lighting)
    // The global environment cube (the game's gGlobalEnvTexture) that Pal*Env* pieces reflect; null = a black cube.
    // Not owned (SceneView keeps its region cubes); set each frame before record().
    virtual void setEnvironmentMap(gpu::Texture* cube) = 0;
    // Sun shadow map (depth from the sun, orthographic, centred on the camera, texel-snapped).
    // Its size follows the shadow-distance limit (see sunShadowLimit): 2048 at Client.Graphics.ShadowDistance 100.
    uint32_t shadowSize = 2048;
    // The game's sun shadow map (fitted to 3,868 frames of an apitrace capture at Alia Das, tabula_rasa.3.trace, 2026-10-14, with
    // Client.Graphics.ShadowDistance 100): orthographic, 2048 x 2048, half width 35.84 m (constant in every frame), depth range
    // 400 m (|row 2| = 0.0025), centred in the light's plane on the camera + 27.7 m along its HORIZONTAL view direction (pitch
    // ignored: fitted over both Alia Das captures, a level camera and one pitched up 39 degrees - median residual 0.34 m, max 0.89
    // as the stepped sun direction changes; the projected 3D view direction leaves 6 - 8 m), not texel-snapped.
    // DeferredLightingPhase (traced 2026-11-05): BuildShadowMaps (0x00808390) keeps the shadow-distance limit (FUN_008475b0: 25 +
    // 50 x ShadowDistance) at + 0x248 and releases the depth buffers when it changes; the sun's map size (FUN_00808b70, a directional
    // light) = trunc(limit / 0.035) rounded to a multiple of 128 (at least 128), at most 2048; ComputeGlobalShadowMapParams
    // (0x00808d30): width = size x 0.035 (half width 35.84 m at 2048), centre ahead = 28 x clamp((width - 15) / 58, 0, 1) (27.37 m at
    // 2048 - the trace fit gave 27.4 - 28.4). A lower Shadow Distance shrinks the area sun shadows cover (they fade out within 15 % of
    // the map's edge).
    float shadowExtent = 35.84f;   // half width in metres
    static constexpr float shadowDepth = 400.0f;
    static constexpr float shadowUpSun = 300.0f;   // the sun map's near plane, toward the sun from the point ahead (0x00c2bb60)
    float shadowAhead = 27.37f;    // centre: metres ahead of the camera, horizontally
    virtual void record(gpu::CommandBuffer* commands) = 0;
    // record() on the renderer's own thread (OpenRasa: retail's NVIDIA driver does the equivalent work on its own worker thread - the
    // WPR profile of 2026-10-29). The queued lists, lighting and GPU objects must stay untouched until waitRecord(), which the caller
    // runs before anything changes them and before submitting a command buffer that uses colourTarget(). The GPU layer allows it: the
    // command buffer is acquired, recorded and submitted on that thread (SDL_gpu.h); submission order = the call order, as
    // waitRecord comes before the caller's submit.
    virtual void recordAsync() = 0;
    virtual void waitRecord() = 0;

    // PVS builder (PvsBuilder.h, shaders/pvs.hlsl): one view of the game's BuildPVS. setPvsTree uploads the .vis BSP and sizes the
    // per-leaf buffers; recordPvsView draws the queued opaque draws (the shadow pass's set: lit, triangles - terrain holes and
    // alpha cut-outs discard) depth-only into the depth target, back faces culled except two-sided pieces, then counts per leaf the
    // pixels whose ray enters its box in front of the scene and sets the row bit of every leaf over the threshold (26, the game's
    // occlusion query test). The row accumulates over views until clearPvsRow; downloadPvsRow waits for the GPU.
    struct PvsNodeGpu {
        float minX, minY, minZ, split;
        float maxX, maxY, maxZ, pad;
        int32_t axis, child0, child1, leaf;
    };
    virtual void setPvsTree(const std::vector<PvsNodeGpu>& nodes, uint32_t leafCount) = 0;
    virtual void recordPvsView(const Mat4& inverseViewProjection, const tr::Vec3& eye, uint32_t threshold) = 0;
    virtual void clearPvsRow() = 0;
    virtual std::vector<uint32_t> downloadPvsRow() = 0;

    virtual size_t queuedDraws() const = 0;
    // OPENRASA_FRAMETIME diagnostics: the last record()'s phases in ms (uploads + sun shadows, placed-light shadows, opaque + sky,
    // water + translucent + additive + particles, refraction + submit) and its list sizes (opaque, sky, translucent, additive, particle batches).
    double recordMs[5] = {};
    size_t recordCounts[5] = {};
    size_t lastShadowDraws = 0;           // casters drawn into the sun shadow map by the last recordShadows
    // storage: the shader reads the placed-light shadow slots (bound once per pass); the G-buffer shaders do not.
    virtual size_t queuedParticleVertices() const = 0;

};

// The backend's renderer for this device.
std::unique_ptr<Renderer> createRenderer(gpu::Device* device);
// The multisample counts (2 / 4 / 8) the device supports for the forward pass (GetFSAAList's forward list).
std::vector<uint32_t> rendererSupportedSampleCounts(gpu::Device* device);
