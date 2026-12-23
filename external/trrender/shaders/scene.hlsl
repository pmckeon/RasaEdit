// scene.hlsl - textured lit meshes (models, placeholders) and unlit lines for the 3D viewport.
//
// Registers follow SDL_gpu's rules (SDL 3.4): vertex uniforms in space1; fragment textures and
// samplers in space2 (combined image samplers in SPIR-V); fragment uniforms in space3. DXC maps
// register spaces to SPIR-V descriptor sets, so one source serves DXIL and SPIR-V.
// Vertex attributes use TEXCOORD<location> semantics as SDL's Direct3D 12 backend requires.
// Matrices are row_major, used as mul(matrix, columnVector); world space is the game's
// left-handed space (+x right, +y up, +z forward).

#include "lighting.hlsli"

cbuffer VertexUniforms : register(b0, space1)
{
    row_major float4x4 viewProjection;
    row_major float4x4 model;
    uint4 skin;               // x: 1 = skinned (GPU skinning), y: first bone row in boneRows, z: 1 = skin the normal too (tangents always),
                              // w: 1 = TRAdditiveAnisoSpec* piece: facing term and fog per vertex as vs2x_AnisoDetDec[_Skinned]
    // vs2x_AnisoDetDec[_Skinned] (verified 2026-10-14 against an apitrace capture of the game): oT0.y = max(N . V, 0) per vertex with
    // N = (the mesh normal x gWorldMatrix) x gInvWorldScale, NOT normalised (skinned pieces: gWorldMatrix = palette entry 0's world
    // skin matrix, gInvWorldScale = 1 / the entity's scale, so |N| = that bone's scale, e.g. 5.228 for the hologram's body; static
    // pieces: the node's matrix and 1 / its scale, |N| = 1), V = normalize(eye - position); oFog = exp(-(density x max(d - start,
    // 0))^2), and the runtime state has FOGENABLE on with FOGCOLOR 0.
    row_major float4x4 anisoNormal;   // the 3 x 3 applied to the vertex normal
    float4 eyePosition;               // xyz
    float4 anisoFog;                  // x start, y density, z 1 = fog on; w 1 = sky layer: put at the far plane (z = w)
    // TRDiffMapVertColorWave's vertex sway (vsWaveDeferred / vsWave, disassembled 2026-10-20): x gSwayRate, y gSwayAmplitude, z gTime
    // (the editor's light clock - which clock the TIME semantic is fed is NOT traced), w 1 = on.
    float4 sway;
    // x: DepthBias (PalToolMaterialNoMap's vertex shader: oPos.z -= DepthBias, clip space), yzw unused.
    float4 extra;
};

// GPU skinning (Renderer::setSkin): per vertex up to 4 bones of the model's skeleton and their weights (SV_VertexID indexes it;
// weight 0 = unused), and the frame's bone matrices as 3 rows each (the affine part of skin = posed world x inverse bind).
// Vertex storage buffers are t[n] in space0 (SDL_gpu).
struct SkinVertex
{
    uint4 bones;
    float4 weights;
};
StructuredBuffer<SkinVertex> skinVertices : register(t0, space0);
StructuredBuffer<float4> boneRows : register(t1, space0);

#ifdef SCENE_GBUFFER
// SCENE_GBUFFER (psGBuffer, OpenRasa's deferred G-buffer pass): only the material inputs - the lighting is the composite's
// (deferred.hlsl), so the per-draw uniform push is 256 bytes instead of ~4 KiB. Names match the forward block, so the surface
// helpers below serve both.
cbuffer FragmentUniforms : register(b0, space3)
{
    float4 tint;
    float4 lightDirection;    // w: 1 = lit, 0 = unlit
    float4 options;           // x: > 0 = alpha test
    float4 hue;
    float4 cameraPosition;    // xyz
    float4 layers;
    float4 material;
    float4 trFlags;
    float4 trSpecular;
    float4 trEmissive;
    float4 trTransform[6];
};

[[vk::combinedImageSampler]] Texture2D diffuseTexture : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState diffuseSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D glowTexture : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState glowSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D detailTexture : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState detailSampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D decalTexture : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState decalSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D normalMapTexture : register(t4, space2);
[[vk::combinedImageSampler]] SamplerState normalMapSampler : register(s4, space2);
[[vk::combinedImageSampler]] Texture2D glossTexture : register(t5, space2);
[[vk::combinedImageSampler]] SamplerState glossSampler : register(s5, space2);
[[vk::combinedImageSampler]] TextureCube environmentTexture : register(t6, space2);
[[vk::combinedImageSampler]] SamplerState environmentSampler : register(s6, space2);
#else
cbuffer FragmentUniforms : register(b0, space3)
{
    float4 tint;              // multiplied with the vertex colour and the texture
    float4 lightDirection;    // xyz: towards the light (world space); w: 1 = lit, 0 = unlit
    float4 options;           // x: > 0 = alpha test, discard texture alpha below x; y: 1 = alpha-blended particle, 2 = translucent (lit, texture alpha),
                              // 3 = sky layer (TREmissive*, unlit, alpha x texture alpha);
                              // z: 1 = additive, 2 = lit additive (forward-phase pieces); w: 1 = aniso additive
    float4 hue;               // rgb - 0.5 added to the texel weighted by its alpha (the game's "Hue" effects); w: 1 = on, 2 = on and not
                              // weighted (alpha-tested Pal*Hue effects: their alpha is the cut-out)
    float4 sunFront;          // rgb: directional light on surfaces facing it
    float4 sunBack;           // rgb: directional light's back colour (surfaces facing away)
    float4 hemiTop;           // rgb: hemispheric light from above
    float4 hemiBottom;        // rgb: hemispheric light from below
    float4 fogColour;         // rgb; w: 1 = fog on
    float4 fogRange;          // x: start distance, y: density, z: 1 = light-buffer debug view, w: 2 normals / 3 spec intensity / 4 albedo view
    float4 cameraPosition;    // xyz
    float4 localCount;        // x: number of placed lights, y: 1 = specular lighting off (SceneLighting::specular)
                              // z / w: a forward body's light slots (low / high 16 bits; Renderer::setForwardLightMask)
    float4 localPosition[MAX_LOCAL_LIGHTS];
    float4 localColour[MAX_LOCAL_LIGHTS];
    float4 localSpot[MAX_LOCAL_LIGHTS];
    float4 localSpotInner[MAX_LOCAL_LIGHTS];
    float4 localRotation[MAX_LOCAL_LIGHTS];
    row_major float4x4 shadowMatrix;   // world -> sun shadow map clip space
    float4 shadowParams;              // x: 1 = sun shadows on, y: opacity, z: 1 / map size, w: g_ShadowSoftness
    float4 shadowExtra;               // xyz: camera forward (view depth for the bias), w: shadow-map depth units per metre
    float4 extraTowards[MAX_EXTRA_DIRECTIONAL];   // further directional sky lights: towards the light, w = 1 in use
    float4 extraFront[MAX_EXTRA_DIRECTIONAL];
    float4 extraBack[MAX_EXTRA_DIRECTIONAL];
    float4 localShadowBase[MAX_LOCAL_LIGHTS];   // x first shadow view + 1, y view count, z shadow-light index
    float4 forwardTowards;    // forward pieces' directional light (the engine's CombinedDirLight): towards it
    float4 forwardColour;
    float4 specular;          // aniso additive: MatSpecular
    float4 layers;            // x detail on UV set 1, y decal on UV set 1, z has detail, w has decal (aniso additive and
                              // forward-phase pieces; w = 2: a Pal*Dec* decal map in t3 on uv2, lerped into the deferred albedo)
                              // forward-phase pieces)
    float4 material;          // x: 1 = normal map (t7, tangent frame), y: 1 = gloss map (t8: r spec power, g spec intensity,
                              // b environment reflection), z: 1 = environment cube reflection (t9), w: 1 = cut-out by normal-map alpha
    // TR* deferred materials (TrMaterial in Renderer.h): slot 1 map in t2 on uv1, slot 2 map in t3 on uv2.
    float4 trFlags;           // x slot 1 kind, y slot 2 kind (1 modifier, 2 detail, 3 decal), z environment mode, w bits (1 active,
                              // 2 albedo x (2 vcol + emissive), 4 specular, 8 emissive glow, 0x10 fading forward,
                              // 0x20 forward piece: UV transforms only, 0x200 forward piece: + MatEmissive (trEmissive))
    float4 trSpecular;        // MatSpecular
    float4 trEmissive;        // MatEmissive x 0.5
    float4 trTransform[6];    // TexCoordTransform0..2: u row, v row
#ifdef SOFT_PARTICLES
    float4 softParticles;     // OpenRasa's soft particles (psSoftParticle): x / y the projection's depth = x + y / view depth,
                              // z the longest fade distance (m; a sprite fades over a tenth of its size), w the blend: 0 alpha,
                              // 1 added / subtracted (rgb), 2 multiply
#endif
};

[[vk::combinedImageSampler]] Texture2D diffuseTexture : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState diffuseSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D glowTexture : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState glowSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D detailTexture : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState detailSampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D decalTexture : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState decalSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D lightTexture : register(t4, space2);
[[vk::combinedImageSampler]] SamplerState lightSampler : register(s4, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowMap : register(t5, space2);
[[vk::combinedImageSampler]] TextureCubeArray globeMaps : register(t6, space2);
[[vk::combinedImageSampler]] SamplerState globeSampler : register(s6, space2);
[[vk::combinedImageSampler]] SamplerComparisonState shadowSampler : register(s5, space2);
[[vk::combinedImageSampler]] Texture2D normalMapTexture : register(t7, space2);
[[vk::combinedImageSampler]] SamplerState normalMapSampler : register(s7, space2);
[[vk::combinedImageSampler]] Texture2D glossTexture : register(t8, space2);
[[vk::combinedImageSampler]] SamplerState glossSampler : register(s8, space2);
[[vk::combinedImageSampler]] TextureCube environmentTexture : register(t9, space2);
[[vk::combinedImageSampler]] SamplerState environmentSampler : register(s9, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowAtlas : register(t10, space2);     // placed-light shadow maps (point, clamp)
[[vk::combinedImageSampler]] SamplerState shadowAtlasSampler : register(s10, space2);
[[vk::combinedImageSampler]] Texture2DArray cookieMaps : register(t11, space2);        // spot lights' 2D globe maps
[[vk::combinedImageSampler]] SamplerState cookieSampler : register(s11, space2);
#ifdef SOFT_PARTICLES
[[vk::combinedImageSampler]] Texture2D<float> sceneDepth : register(t12, space2);   // the frame's depth (psSoftParticle)
[[vk::combinedImageSampler]] SamplerState sceneDepthSampler : register(s12, space2);
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t13, space2);
#else
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t12, space2);   // placed-light shadow slots (after the 12 samplers)
#endif
#endif

struct VertexInput
{
    float3 position : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float4 colour   : TEXCOORD2;
    float2 uv       : TEXCOORD3;
    float2 uv1      : TEXCOORD4;
    float3 tangent  : TEXCOORD5;
    float3 binormal : TEXCOORD6;
    float2 uv2      : TEXCOORD7;
};

struct VertexOutput
{
    float4 position : SV_Position;
    float3 normal   : TEXCOORD0;
    float4 colour   : TEXCOORD1;
    float2 uv       : TEXCOORD2;
    float3 world    : TEXCOORD3;
    float2 uv1      : TEXCOORD4;
    float3 tangent  : TEXCOORD5;
    float3 binormal : TEXCOORD6;
    float2 uv2      : TEXCOORD7;
    float2 aniso    : TEXCOORD8;      // skin.w = 1: x facing (N . V, clamped at 0), y fog visibility
};

VertexOutput vsMain(VertexInput input, uint vertexId : SV_VertexID)
{
    VertexOutput output;
    float3 position = input.position, normal = input.normal, tangent = input.tangent, binormal = input.binormal;
    if (skin.x != 0)
    {
        // Linear blend as SceneView's CPU skinning did: the position averaged by the total weight, directions summed.
        const SkinVertex sv = skinVertices[vertexId];
        float3 sp = 0, sn = 0, st = 0, sb = 0;
        float total = 0;
        [unroll] for (uint k = 0; k < 4; ++k)
        {
            const float w = sv.weights[k];
            if (w <= 0.0) continue;
            const uint row = skin.y + sv.bones[k] * 3;
            const float4 r0 = boneRows[row], r1 = boneRows[row + 1], r2 = boneRows[row + 2];
            const float4 p = float4(input.position, 1.0);
            sp += w * float3(dot(r0, p), dot(r1, p), dot(r2, p));
            sn += w * float3(dot(r0.xyz, input.normal), dot(r1.xyz, input.normal), dot(r2.xyz, input.normal));
            st += w * float3(dot(r0.xyz, input.tangent), dot(r1.xyz, input.tangent), dot(r2.xyz, input.tangent));
            sb += w * float3(dot(r0.xyz, input.binormal), dot(r1.xyz, input.binormal), dot(r2.xyz, input.binormal));
            total += w;
        }
        if (total > 0.0)
        {
            position = sp / total;
            if (skin.z != 0) normal = sn;
            tangent = st;
            binormal = sb;
        }
    }
    float4 world = mul(model, float4(position, 1.0));
    if (sway.w > 0.5)
    {
        // t = vertex alpha x gSwayRate x gTime; phases frac(world.x / 7 + 0.15 t) and frac(world.z / 3 + 0.11 t); each a sine
        // (the shader's cosine polynomial a quarter turn on, the phase x 0.999493); s = 0.3 (sin + sin) x gSwayAmplitude x 0.5; the
        // vertex moves by (s u1, 0, s (1 - v1)) in world units - the shader adds it through the inverse world matrix before the
        // world transform. UV set 1 holds the sway weights.
        const float t = input.colour.a * sway.x * sway.z;
        const float2 phase = frac(float2(world.x * 0.142857149 + t * 0.15, world.z * 0.33333 + t * 0.11)) * 0.999493062;
        const float s = 0.3 * (sin(phase.x * 6.28318548) + sin(phase.y * 6.28318548)) * sway.y * 0.5;
        world.xyz += float3(s * input.uv1.x, 0.0, s * (1.0 - input.uv1.y));
    }
    output.position = mul(viewProjection, world);
    output.position.z -= extra.x;
    if (anisoFog.w > 0.5)
        output.position.z = output.position.w;      // sky layer: passes the LESS_OR_EQUAL test only on background pixels
    output.normal = mul((float3x3)model, normal);
    output.tangent = mul((float3x3)model, tangent);
    output.binormal = mul((float3x3)model, binormal);
    output.colour = input.colour;
    output.uv = input.uv;
    output.world = world.xyz;
    output.uv1 = input.uv1;
    output.uv2 = input.uv2;
    output.aniso = float2(0.0, 1.0);
    if (skin.w != 0)
    {
        const float3 n = mul((float3x3)anisoNormal, normal);
        const float3 toEye = eyePosition.xyz - world.xyz;
        const float d = length(toEye);
        const float f = max(d - anisoFog.x, 0.0) * anisoFog.y;
        output.aniso = float2(max(dot(n, toEye / max(d, 1e-6)), 0.0), anisoFog.z > 0.5 ? exp(-f * f) : 1.0);
    }
    return output;
}

// TexCoordTransform<slot> as the TR vertex shaders apply it: dp3 of (u, v, 1) with the matrix's first two columns (the
// shader constant is MATRIX_COLUMNS; SceneView passes (e0, e4, e8) and (e1, e5, e9) of the stored 16 floats).
float2 trTransformUv(float2 uv, uint slot)
{
    const float3 h = float3(uv, 1.0);
    return float2(dot(h, trTransform[slot * 2].xyz), dot(h, trTransform[slot * 2 + 1].xyz));
}

#ifndef SCENE_GBUFFER
// The game's TRAdditiveAnisoSpecMapDiffMap[DetMapDecMap]VertColor pixel shader (effects.glm, disassembled):
// a detail layer added around 0.5 grey, a decal blended by its alpha, and a specular term from LightTexture,
// an alpha ramp looked up by how directly the surface faces the camera (N.V, not two-sided).
float3 anisoAdditive(VertexOutput input)
{
    // vs2x_AnisoDetDec: diffuse = UV set 0 x TexCoordTransform0, detail = its UV set (uv1) x TexCoordTransform1, decal = its UV
    // set (uv2) x TexCoordTransform2.
    const float4 diffuse = diffuseTexture.Sample(diffuseSampler, trTransformUv(input.uv, 0));
    float3 albedo = diffuse.rgb;
    if (layers.z > 0.5)
        albedo += detailTexture.Sample(detailSampler, trTransformUv(input.uv1, 1)).rgb - 0.5;
    if (options.w > 1.5 && hue.w > 0.5 && hue.w < 1.5)
        albedo += hue.rgb - 0.5;                // PSAdditiveDetDetHueCompiled: + Hue (stored as colour - 0.5), not weighted
    if (options.w > 1.5 && hue.w > 1.5)
        albedo *= tint.rgb;                     // PSAdditiveMatDiffuseCompiled (TRSkyAdditiveDiffMapVertColor): x MatDiffuse.rgb
    if (layers.w > 0.5)
    {
        const float4 decal = decalTexture.Sample(decalSampler, trTransformUv(input.uv2, 2));
        albedo = lerp(albedo, decal.rgb, decal.a);
    }
    // Facing from the vertex shader (per vertex, unnormalised normal - see VertexUniforms); LightTexture is sampled clamped.
    const float alpha = diffuse.a * input.colour.a * tint.a;
    // options.w = 2: the plain TRAdditiveDiffMap[DetMapDecMap]VertColor[Hue] effects (PSAdditiveCompiled /
    // PSAdditiveDetDet[Hue]Compiled, disassembled 2026-10-14 and checked against an apitrace capture of a glowstick):
    // albedo x (2 x vertex colour)^2 x alpha, written with that alpha and blended SRCALPHA / ONE (alpha squared overall),
    // fogged to black per vertex like the aniso shader (vsAdditiveDiff / vsAdditive_Array).
    if (options.w > 1.5)
    {
        const float3 v2 = 2.0 * input.colour.rgb;
        return saturate(albedo * v2 * v2 * alpha) * alpha * input.aniso.y;
    }
    const float ramp = lightTexture.Sample(lightSampler, float2(0.5, input.aniso.x)).a;
    // The shader writes this alpha to oC0.w and its pass blends SRCALPHA / ONE, so the frame gets the colour x alpha
    // again (alpha squared overall); the editor's additive pipeline is ONE / ONE, so it is applied here.
    // Fog: FOGCOLOR 0, so the colour is scaled by the per-vertex visibility before the SRCALPHA / ONE blend.
    // hue.w 3: TRAdditiveAnisoSpecMapDiffMapVertColor's ps_1_1 (tabula_rasa.1.trace, 2026-12-06): r0 = t0.a MatSpecular, mad_x2
    // (t1 v0 + r0), mul_x2 t1 r0 - colour 4 albedo (albedo vertex + ramp MatSpecular) without alpha; alpha MatDiffuse.a vertex.a
    // diffuse.a, by the blend once.
    // The shader's colour (oC0) is clamped to 0 .. 1 before the blend multiplies it by alpha (the game's target is X8R8G8B8; an
    // over-bright core is capped there - tabula_rasa.1.trace, the Chaukas Robotics Facility spotlights' rays: game (70 75 20), unclamped
    // (63 96 18)); this pipeline is ONE / ONE, so the clamp comes before the alpha here. Fog (FOGCOLOR 0) scales the clamped colour.
    const float colourAlpha = hue.w > 2.5 ? 1.0 : alpha;
    return saturate(4.0 * colourAlpha * albedo * (albedo * input.colour.rgb + ramp * specular.rgb)) * alpha * input.aniso.y;
}

#endif

// One TR map slot applied to the albedo: 1 modifier (second diffuse, lerp by vertex alpha), 2 detail (+ map - 0.5),
// 3 decal (lerp by the map's alpha).
float3 trApplySlot(float3 albedo, uint kind, float4 map, float vertexAlpha)
{
    if (kind == 1) return lerp(albedo, map.rgb, vertexAlpha);
    if (kind == 2) return albedo + map.rgb - 0.5;
    if (kind == 3) return lerp(albedo, map.rgb, map.a);
    return albedo;
}

// The surface's albedo before lighting, shared by every pixel path (forward psMain and the G-buffer pass): the diffuse texel and
// its cut-outs, the hue, the forward detail layer, x vertex colour x tint.
struct SurfaceBase
{
    uint trBits;
    float4 texel;
    float3 albedo;
    float4 base;
};

SurfaceBase surfaceBase(VertexOutput input)
{
    SurfaceBase p;
    const uint trBits = (uint)trFlags.w;
    p.trBits = trBits;
    const float2 uv0 = (trBits & 0x21) ? trTransformUv(input.uv, 0) : input.uv;
    const float4 texel = diffuseTexture.Sample(diffuseSampler, uv0);
    // options.x < 0: the cut is on texture alpha x vertex alpha (TRDiffMapVertColor's psDiffMapVertColorArry[1]: 2 x diffuse.a x vertex.a x
    // MatDiffuse.a - 0.9; MatDiffuse.a is 1 on every alpha-tested piece).
    if (options.x != 0.0 && (options.x < 0.0 ? texel.a * input.colour.a : texel.a) < abs(options.x))
        discard;
    if (material.w > 0.5 && normalMapTexture.Sample(normalMapSampler, input.uv).a < 0.5)
        discard;                                // TRHair (ps2x_BaseDeferredAlphaTestNoParallaxHue: texkill(normal.a - 0.5))
    // Hued textures (avatar skin, hair, clothing) are grey with the hue mask in alpha; the game's fallback
    // shader computes diffuse.rgb + Hue.rgb * diffuse.a (decal maps not applied here).
    // The engine stores a HueColor-annotated parameter as colour - 0.5 (effect parameter setter FUN_005bd040), so grey 0.5
    // is neutral.
    float3 albedo = hue.w > 1.5 ? saturate(texel.rgb + hue.rgb - 0.5) : hue.w > 0.5 ? saturate(texel.rgb + (hue.rgb - 0.5) * texel.a) : texel.rgb;
    // Detail layer, added around 0.5 grey (the forward TRDiffMapDetMapVertColor pixel shader psPixelShader:
    // (diffuse + detail - 0.5) x lit vertex colour x 2). Set only for forward-phase pieces.
    if (layers.z > 0.5)
    {
        // layers.x: the detail map's UV set; trBits 0x20: x TexCoordTransform<set> (vsBasicStatic2TexVertColor).
        const uint detailSet = (uint)(layers.x + 0.5);
        const float2 detailUv = detailSet == 2 ? input.uv2 : detailSet == 1 ? input.uv1 : input.uv;
        albedo += detailTexture.Sample(detailSampler, (trBits & 0x20) ? trTransformUv(detailUv, detailSet) : detailUv).rgb - 0.5;
    }
    float4 base = input.colour * tint * float4(albedo, 1.0);
    p.texel = texel;
    p.albedo = albedo;
    p.base = base;
    return p;
}

// What the game's G-buffer pass writes for a lit opaque piece: the albedo (after the reflection, decal and TR maps), the normal
// (turned towards the camera, normal-mapped), the glow, and the specular power / intensity; plus values the forward paths use.
struct LitSurface
{
    float4 base;
    float3 n;
    float3 view;             // camera - world
    float3 glow;
    float specPower;         // Pal gloss r / TR saturate(MatSpecular.x) / 0
    float specIntensity;     // Pal gloss g / TR MatSpecular.y x the gloss map / 0 (no specular)
    float fadeAlpha;
};

LitSurface litSurface(VertexOutput input, SurfaceBase p, bool frontFace)
{
    const uint trBits = p.trBits;
    const float4 texel = p.texel;
    const float3 albedo = p.albedo;
    float4 base = p.base;
    // The interpolated vertex normal as stored; only a face seen from behind (two-sided pieces, CULLMODE NONE) turns it round.
    // The game's G-buffer shaders do not turn normals towards the camera: smoothed normals on faces seen edge-on may lean away
    // from the camera (e.g. the corner faces of arch_forean_village_junction_straight_v02's pedestal at Alia Das - turning them
    // round lit them from the light behind; retail and OpenRasa /dl_shownormals and /dl_showlight compared 2026-11-04).
    const float3 view = cameraPosition.xyz - input.world;
    float3 n = safeNormalize(input.normal);
    if (!frontFace)
        n = -n;
    // Normal map (Pal* materials, ps2x_BaseDeferred*: N = TBN x (map x 2 - 1), the vertex shader's TBN from TANGENT0,
    // TANGENT1 and NORMAL through the world matrix).
    if (material.x > 0.5)
    {
        const float3 m = normalMapTexture.Sample(normalMapSampler, input.uv).rgb * 2.0 - 1.0;
        // A zero tangent or binormal (pieces whose UVs are all one texel: the sniper scope's tube, camera_scope_sniper_v01) adds nothing,
        // as in the game's shader (it normalizes only the sum); normalizing it alone gave NaN - a black piece.
        const float3 t = dot(input.tangent, input.tangent) > 1e-12 ? normalize(input.tangent) : float3(0, 0, 0);
        const float3 b = dot(input.binormal, input.binormal) > 1e-12 ? normalize(input.binormal) : float3(0, 0, 0);
        n = safeNormalize(t * m.x + b * m.y + n * m.z);
    }
    // Environment reflection (Pal*Env* materials, ps2x_BaseDeferred* / ps2x_DeferredDec*, disassembled 2026-10-11): the
    // G-buffer albedo is lerp(2 x (diffuse + Hue) x vertex colour, envCube(reflect(-V, N)) with LOD bias 3 - 4 sqrt(gloss.r),
    // gloss.b), V = normalize(gWorldEyePos - world position), world space; the cube is gGlobalEnvTexture (the region's).
    if (material.z > 0.5 && material.y > 0.5)
    {
        const float4 gloss = glossTexture.Sample(glossSampler, input.uv);
        const float3 r = reflect(-normalize(view), n);
        const float3 env = environmentTexture.SampleBias(environmentSampler, r, 3.0 - 4.0 * sqrt(gloss.r)).rgb;
        base.rgb = lerp(base.rgb, env, gloss.b);
    }
    // Decal map (every Pal*Dec* deferred pixel shader - ps2x_DeferredDec*, ps2x_DeferredNoEnvDecAlphaTestHue, disassembled
    // 2026-10-14): albedo = lerp(albedo after the reflection, decal.rgb, decal.a); the decal is on UV set DecalTexCoord (the
    // vertex shader array element is DecalTexCoord itself), untransformed, and is not scaled by the vertex colour. tint carries
    // the x2 of the Pal albedo, so the decal gets tint / 2 (the selection highlight only).
    if (layers.w > 1.5)
    {
        const float4 decal = decalTexture.Sample(decalSampler, input.uv2);
        base.rgb = lerp(base.rgb, decal.rgb * tint.rgb * 0.5, decal.a);
    }
    // TR* deferred materials (effects.glm G-buffer pixel shaders): diffuse, then a modifier (slot 1), detail and decal maps in
    // slot order, the environment cube (EnvMapSampler = gGlobalEnvTexture, reflect(-V, N) per vertex, no bias) by
    // detail.a or diffuse.a x MatSpecular.z, then x vertex colour x 2 (+ MatEmissive x 0.5 for DetMapDecMap).
    float trGloss = 1.0;
    float fadeAlpha = 1.0;               // trBits 0x10 (fading forward TRDiffMapDiffMap*): lerp(diffuse.a, modifier.a, vertex alpha)
    if (trBits & 0x1)
    {
        const float4 map1 = detailTexture.Sample(detailSampler, trTransformUv(input.uv1, 1));
        fadeAlpha = trFlags.x == 1 ? lerp(texel.a, map1.a, input.colour.a) : texel.a;
        const float4 map2 = decalTexture.Sample(decalSampler, trTransformUv(input.uv2, 2));
        const uint kind1 = (uint)trFlags.x, kind2 = (uint)trFlags.y, envMode = (uint)trFlags.z;
        const float4 detail = kind1 == 2 ? map1 : map2;
        float3 a = trApplySlot(albedo, kind1 == 3 ? 0 : kind1, map1, input.colour.a);
        a = trApplySlot(a, kind2 == 3 ? 0 : kind2, map2, input.colour.a);
        const float3 env = envMode != 0 ? environmentTexture.Sample(environmentSampler, reflect(-normalize(view), n)).rgb : float3(0, 0, 0);
        if (envMode == 1) a = lerp(a, env, detail.a * trSpecular.z);
        if (kind1 == 3) a = trApplySlot(a, 3, map1, input.colour.a);
        if (kind2 == 3) a = trApplySlot(a, 3, map2, input.colour.a);
        if (envMode == 2) a = lerp(a, env, detail.a * trSpecular.z);
        if (envMode == 3) a = lerp(a, env, texel.a * trSpecular.z);
        trGloss = envMode == 1 || envMode == 2 ? detail.a : envMode == 3 ? texel.a : 1.0;
        const float3 scale = (trBits & 0x2) ? input.colour.rgb * tint.rgb + trEmissive.rgb * tint.rgb * 0.5 : input.colour.rgb * tint.rgb;
        base.rgb = a * scale;
    }
    // Glow maps add after lighting (the game's glow buffer, added in trhdrcomposite before fog).
    const float3 glow = glowTexture.Sample(glowSampler, input.uv1).rgb + ((trBits & 0x8) && !(trBits & 0x10) ? trEmissive.rgb : float3(0, 0, 0));
    // The pixel's specular power as the G-buffer holds it (Pal: gloss map r; TR: saturate(MatSpecular.x); else 0) - it picks
    // TRPlaneLight's diffuse branch.
    const float specPower = material.y > 0.5 ? glossTexture.Sample(glossSampler, input.uv).r : (trBits & 0x4) ? saturate(trSpecular.x) : 0.0;
    const float specIntensity = material.y > 0.5 ? glossTexture.Sample(glossSampler, input.uv).g : (trBits & 0x4) ? trSpecular.y * trGloss : (trBits & 0x400) ? 1.0 : 0.0;
    LitSurface s;
    s.base = base;
    s.n = n;
    s.view = view;
    s.glow = glow;
    s.specPower = specPower;
    s.specIntensity = specIntensity;
    s.fadeAlpha = fadeAlpha;
    return s;
}

#ifndef SCENE_GBUFFER
// The alpha a forward TR / Pal piece's preferred forward technique writes (trBits 0x10), mode in bits 0x1c0 (SceneView
// ModelPiece::fadeAlphaMode); tint.a carries MatDiffuse.a (x the distance fade for fading pieces).
float forwardAlpha(uint trBits, float4 texel, float4 colour, float fadeAlpha)
{
    // 0x800: OpenRasa's fade band (Renderer::setNextFadeBand) - an opaque piece faded by its body's opacity: that opacity alone.
    if (trBits & 0x800) return tint.a;
    const uint mode = (trBits >> 6) & 0x7;
    return mode == 2 ? texel.a * colour.a * tint.a
         : mode == 3 ? texel.a * tint.a
         : mode == 4 ? colour.a * tint.a
         : mode == 5 ? 2.0 * texel.a * colour.a * tint.a
         : mode == 6 ? tint.a                // Pal* forward: MatDiffuse.a x gBlendFade (1)
         : mode == 7 ? tint.a                // untextured materials (SceneView ModelPiece::noMapKind): MatDiffuse.a / GhostAlpha
         : fadeAlpha;
}

float4 psMain(VertexOutput input, bool frontFace : SV_IsFrontFace) : SV_Target0
{
    const bool particle = options.y > 0.5 && options.y < 1.5;
    if ((fogRange.z > 0.5 || fogRange.w > 1.5) && (options.w > 0.5 || options.z > 0.5 || particle || options.y > 2.5))
        return float4(0, 0, 0, options.y > 0.5 ? 0 : 1);   // debug views: additive / forward effects are not in the G-buffer
    if (options.w > 0.5)
    {
        // Fog per vertex (anisoAdditive): the passes set FOGENABLE 0, but the device state at the game's draw has it on (apitrace
        // replay, 2026-10-14) and the vertex shader writes oFog.
        return float4(anisoAdditive(input), 1.0);
    }
    const SurfaceBase sb = surfaceBase(input);
    const uint trBits = sb.trBits;
    const float4 texel = sb.texel;
    float4 base = sb.base;
    if (options.z > 0.5)
    {
        // Additive (TRAdditive* effects: glows, light cones, mist): unlit, blended one/one, scaled by texture alpha x
        // vertex alpha (as the game's TRAdditiveAnisoSpec* shader does; the plain additive shader is not stored -
        // UNVERIFIED); fog fades it out. options.z = 2: a forward-phase piece in the Additive phase, lit per vertex like
        // the game's forward technique - vertex colour x (hemi + directional N.L + point lights), no shadow term -
        // alpha = diffuse.a x vertex.a x MatDiffuse.a (tint.a), blended SRCALPHA / ONE (PhaseAdditive.fx).
        float3 rgb = base.rgb;
        if (options.z > 1.5 && (trBits & 0x10))
        {
            // An Additive-phase TR piece with its material maps (the forward technique's pixel shader: diffuse with its detail /
            // decal / environment maps, x the forward-lit vertex colour x 2 [+ MatEmissive]; alpha by the effect, trBits 0x1c0) -
            // drawn by SceneView like a fading forward piece but blended SRCALPHA / ONE (PhaseAdditive.fx).
            const LitSurface ls = litSurface(input, sb, frontFace);
            SkyLighting sf;
            sf.towardsLight = forwardTowards.xyz;
            sf.sunFront = forwardColour.rgb;
            sf.sunBack = float3(0, 0, 0);
            sf.hemiTop = hemiTop.rgb;
            sf.hemiBottom = hemiBottom.rgb;
            sf.sunVisibility = 1.0;
            const uint forwardMask = (uint)localCount.z | ((uint)localCount.w << 16);
            const float3 points = ((trBits >> 6) & 7) == 1 ? float3(0, 0, 0)
                : localLights(input.world, ls.n, (int)localCount.x, localPosition, localColour, localSpot, localSpotInner, localRotation, globeMaps, globeSampler,
                              cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, localShadowBase, 0.0, true, forwardMask);
            float3 lit = ls.base.rgb * (skyLight(ls.n, sf) + points) + ((trBits & 0x200) ? trEmissive.rgb : float3(0, 0, 0));
            const float a = saturate(forwardAlpha(trBits, texel, input.colour, ls.fadeAlpha));
            return float4(applyFog(lit * a, length(cameraPosition.xyz - input.world), float4(0, 0, 0, fogColour.w), fogRange), 1.0);
        }
        if (options.z > 1.5)
        {
            const float3 nf = safeNormalize(input.normal);
            SkyLighting sf;
            sf.towardsLight = forwardTowards.xyz;   // forward gDirLight[0]: the combined directional light, Color only
            sf.sunFront = forwardColour.rgb;
            sf.sunBack = float3(0, 0, 0);
            sf.hemiTop = hemiTop.rgb;
            sf.hemiBottom = hemiBottom.rgb;
            sf.sunVisibility = 1.0;
            rgb = rgb * (skyLight(nf, sf) + localLights(input.world, nf, (int)localCount.x, localPosition, localColour, localSpot, localSpotInner, localRotation, globeMaps, globeSampler, cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, localShadowBase, 0.0, true, (uint)localCount.z | ((uint)localCount.w << 16)))
                + ((trBits & 0x200) ? trEmissive.rgb : float3(0, 0, 0));   // the TR forward pixel shaders: ... x 2 + MatEmissive
        }
        const float3 added = rgb * texel.a * input.colour.a * (options.z > 1.5 ? tint.a : 1.0);
        const float3 black = applyFog(added, length(cameraPosition.xyz - input.world), float4(0, 0, 0, fogColour.w), fogRange);
        return float4(black, 1.0);
    }
    if (particle)
    {
        // Alpha-blended particles (the game's PalParticleSystem pixel shader: texture x vertex colour, alpha x fog).
        const float visibility = applyFog(float3(1, 1, 1), length(cameraPosition.xyz - input.world), float4(0, 0, 0, fogColour.w), fogRange).x;
        return float4(base.rgb, base.a * texel.a * visibility);
    }
    if (options.y > 2.5)
    {
        // Sky layer, TREmissive* psNormal: texture x vertex colour x MatDiffuse x 4 (tint). TREmissiveDiffMapDetMapDecMapVertColor's
        // psPixelShader (disassembled 2026-11-04): lerp(diffuse + detail - 0.5, decal, decal.a) x vertex colour x MatDiffuse x 4 (the
        // detail is in sb.albedo; layers.w 3 = the decal on texU2, untransformed - TexCoordTransform2 is identity on every shipped piece).
        if (layers.w > 2.5)
        {
            const float4 decal = decalTexture.Sample(decalSampler, input.uv2);
            return float4(max(input.colour.rgb * tint.rgb * lerp(sb.albedo, decal.rgb, decal.a) + specular.rgb, 0.0), base.a * texel.a);
        }
        // + (MatEmissive - 0.5) x 2 (specular.rgb; 0 for sky layers, whose MatEmissive is 1 x gModulateScale; Renderer::drawEmissive).
        return float4(max(base.rgb + specular.rgb, 0.0), base.a * texel.a);
    }
    if (lightDirection.w < 0.5)
        return base;
    const LitSurface ls = litSurface(input, sb, frontFace);
    base = ls.base;
    const float3 view = ls.view;
    const float3 n = ls.n;
    const float fadeAlpha = ls.fadeAlpha;
    // Translucent and fading pieces are forward pieces: lit by the combined directional light (gDirLight[0], Color only).
    const bool forwardPiece = options.y > 1.5 || (trBits & 0x10);
    SkyLighting s;
    s.towardsLight = forwardPiece ? forwardTowards.xyz : normalize(lightDirection.xyz);
    s.sunFront = forwardPiece ? forwardColour.rgb : sunFront.rgb;
    s.sunBack = forwardPiece ? float3(0, 0, 0) : sunBack.rgb;
    s.hemiTop = hemiTop.rgb;
    s.hemiBottom = hemiBottom.rgb;
    const float3 glow = ls.glow;
    // Translucent draws are forward pieces: the game's forward vertex shader has no shadow term.
    s.sunVisibility = options.y > 1.5 ? 1.0 : sunShadow(shadowMap, shadowSampler, shadowMatrix, shadowParams, shadowExtra, cameraPosition.xyz, input.world, n);
    // Forward pieces with their material maps (trBits 0x10): the preferred forward vertex shaders (vsStaticHemiDirPntArray) add the
    // triaged point lights (forwardMask) - except TRDiffMapDiffMap*'s (fade mode 1), which lights with the hemi and directional sky light
    // only (verified in the fountain trace). Per pixel here; the game's are per vertex.
    const int localLightCount = ((trBits & 0x10) && ((trBits >> 6) & 7) == 1) ? 0 : (int)localCount.x;
    const float specPower = ls.specPower;
    const float3 light = skyLight(n, s) + (forwardPiece ? float3(0, 0, 0) : extraSkyLight(n, extraTowards, extraFront, extraBack, false)) + localLights(input.world, n, localLightCount, localPosition, localColour, localSpot, localSpotInner, localRotation, globeMaps, globeSampler, cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, localShadowBase, specPower, forwardPiece, (uint)localCount.z | ((uint)localCount.w << 16));
    if (fogRange.z > 0.5)
    {
        // The game's light buffer holds deferred lights only: translucent (forward) pieces - the goo pool's distortion and other
        // Translucent-phase surfaces - are not in it (their forward pass is after the composite), so they add no light here.
        if (options.y > 1.5)
            return float4(0, 0, 0, 0);
        return float4(light * 0.2, 1.0);       // the game's light buffer (x OO_LIGHT_MULTIPLIER), as /dl_showlight shows it
    }
    if (fogRange.w > 1.5)
    {
        if (options.y > 1.5)
            return float4(0, 0, 0, 0);         // translucent (forward) pieces are not in the G-buffer
        if (fogRange.w < 2.5)
            return float4(n * 0.5 + 0.5, 1.0);
        if (fogRange.w > 4.5)
            return float4(specPower.xxx, 1.0);        // G-buffer spec power (Pal gloss r / TR saturate(MatSpecular.x)): debug view 5
        if (fogRange.w > 3.5)
            return float4(saturate(base.rgb), 1.0);   // G-buffer albedo (8-bit target: clamped - UNVERIFIED format)
        return float4(ls.specIntensity.xxx, 1.0);
    }
    float3 lit = base.rgb * light + glow;
    // Forward-phase TR pieces (trBits 0x200): their forward pixel shaders add MatEmissive (x gModulateScale) after the lighting.
    // Fading / material forward pieces (0x10) get it only where their forward pixel shader adds it (SceneView sets 0x200 then).
    if ((trBits & 0x200) && options.y > 1.5)
        lit += trEmissive.rgb;
    // Untextured materials' forward vertex shader (vsVertHemiDirPntArrayNoMap / PalToolMaterialNoMap's, mode 7; SceneView
    // ModelPiece::noMapKind): oD0 = D V sat(N . towards) dir colour + A V lerp(hemi bottom, top, (N.y + 1) / 2) + E, the pixel shader x K -
    // base = V x D x K (tint), trSpecular = A x K, trEmissive = E x K.
    if ((trBits & 0x10) && ((trBits >> 6) & 0x7) == 7)
        lit = base.rgb * s.sunFront * saturate(dot(n, s.towardsLight)) +
              trSpecular.rgb * input.colour.rgb * lerp(hemiBottom.rgb, hemiTop.rgb, n.y * 0.5 + 0.5) + trEmissive.rgb;
    // Specular (gloss map r = power, g = intensity), added untinted as trhdrcomposite adds its specular buffer.
    // TR materials: spec power = saturate(MatSpecular.x), intensity = MatSpecular.y (x detail.a / diffuse.a for the gloss
    // variants), from their vertex shaders (oT5 / oT7 = MatSpecular.x x 255, MatSpecular.y; the pixel shader clamps and / 255).
    // Pal* forward (fading, mode 6; ps2x_BaseHemiDir*, disassembled 2026-10-20): its own specular - the forward directional light
    // only, H = normalize(V + towards), exponent 255 x gloss.r (none when gloss.r is 0), x gloss.g x the light colour, where N.L > 0.
    if ((trBits & 0x10) && ((trBits >> 6) & 0x7) == 6 && material.y > 0.5)
    {
        const float4 gloss = glossTexture.Sample(glossSampler, input.uv);
        const float exponent = gloss.r * 255.0;
        const float ndl = dot(n, s.towardsLight);
        const float ndh = dot(n, normalize(normalize(view) + s.towardsLight));
        if (exponent > 0.0 && ndl > 0.0 && ndh > 0.0)
            lit += pow(ndh, exponent) * gloss.g * s.sunFront;
    }
    // Not for fading (forward) pieces: the forward vertex-lit shaders add no specular (oT5 = 0). Nor with the Specular Lighting option
    // off (localCount.y): the light passes then bind no specular buffer.
    if ((material.y > 0.5 || (trBits & 0x4)) && !(trBits & 0x10) && localCount.y < 0.5)
    {
        const float4 gloss = float4(ls.specPower, ls.specIntensity, 0, 0);   // Pal: the gloss map r, g; TR: MatSpecular
        const float3 v = normalize(view);
        [unroll] for (int k = 0; k < MAX_EXTRA_DIRECTIONAL; ++k)
            if (extraTowards[k].w > 0.5)
                lit += extraFront[k].rgb * specularFactor(n, v, extraTowards[k].xyz, gloss.r, gloss.g);
        lit += hemiSpecular(n, v, gloss.r, gloss.g, hemiTop.rgb);
        lit += sunFront.rgb * specularFactor(n, v, s.towardsLight, gloss.r, gloss.g) * s.sunVisibility +
               localSpecular(input.world, n, v, gloss.r, gloss.g, (int)localCount.x, localPosition, localColour, localSpot, localSpotInner, localRotation, globeMaps, globeSampler, cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, localShadowBase);
    }
    // Alpha: only translucent draws blend with it. Opaque draws keep it 1 - the viewport image is composited with alpha.
    // Fading forward pieces (trBits 0x10): the alpha the effect's preferred forward technique writes, mode in bits 0x1c0
    // (SceneView ModelPiece::fadeAlphaMode); tint.a carries MatDiffuse.a = the fade x the material's alpha.
    const float blendAlpha = (trBits & 0x10) ? saturate(forwardAlpha(trBits, texel, input.colour, fadeAlpha)) : base.a * texel.a;
    return float4(applyFog(lit, length(view), fogColour, fogRange), options.y > 1.5 ? blendAlpha : 1.0);
}


#ifdef SOFT_PARTICLES
// OpenRasa's soft particles (not the game's: Client.Graphics.SoftParticles, /cl_softparticles): a sprite fades out over the last
// softParticles.z metres before the geometry behind it, so it no longer cuts a hard line where it meets the ground or a wall. Drawn
// without a depth attachment (the depth is sampled), so the depth test is done here.
float4 psSoftParticle(VertexOutput input, bool frontFace : SV_IsFrontFace) : SV_Target0
{
    // The sprite's size in metres: its uv covers it once (ParticleInstance::buildQuads), so the world area per uv area is its area.
    // The fade distance is a tenth of it, at least 2 cm and at most softParticles.z: a small flame lying just above the coals keeps
    // its body, a large mist sprite fades softly where it cuts into the floor.
    const float3 wx = ddx(input.world), wy = ddy(input.world);
    const float2 ux = ddx(input.uv), uy = ddy(input.uv);
    const float size = sqrt(length(cross(wx, wy)) / max(abs(ux.x * uy.y - ux.y * uy.x), 1e-12));
    const float fadeDistance = clamp(0.1 * size, 0.02, softParticles.z);
    const float scene = sceneDepth.Load(int3(int2(input.position.xy), 0));
    if (input.position.z > scene)
        discard;
    const float4 c = psMain(input, frontFace);
    const float sceneView = softParticles.y / min(scene - softParticles.x, -1e-7);   // d - x < 0, y < 0
    const float spriteView = softParticles.y / min(input.position.z - softParticles.x, -1e-7);
    const float fade = saturate((sceneView - spriteView) / fadeDistance);
    if (softParticles.w > 1.5)
        return float4(lerp(float3(1.0, 1.0, 1.0), c.rgb, fade), c.a);
    if (softParticles.w > 0.5)
        return float4(c.rgb * fade, c.a);
    return float4(c.rgb, c.a * fade);
}
#endif
#else

// OpenRasa's deferred G-buffer pass (the game's structure: G-buffer, light passes, composite - deferred.hlsl). Targets as the game's
// G-buffer carries them, in float formats: 0 albedo rgb + specular power, 1 normal (world, unit) + specular intensity, 2 glow rgb +
// w 1 = lit (lighting and fog applied) / 0 = unlit (shown as is).
struct GBufferOutput
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 glow   : SV_Target2;
};

GBufferOutput psGBuffer(VertexOutput input, bool frontFace : SV_IsFrontFace)
{
    const SurfaceBase sb = surfaceBase(input);
    GBufferOutput o;
    if (lightDirection.w < 0.5)
    {
        o.albedo = float4(0, 0, 0, 0);
        o.normal = float4(0, 1, 0, 0);
        o.glow = float4(sb.base.rgb, 0.0);
        return o;
    }
    const LitSurface ls = litSurface(input, sb, frontFace);
    o.albedo = float4(ls.base.rgb, ls.specPower);
    o.normal = float4(ls.n, ls.specIntensity);
    o.glow = float4(ls.glow, 1.0);
    return o;
}
#endif

// Shadow pass: depth only; alpha-tested pieces (foliage) discard like the colour pass.
void psShadow(VertexOutput input)
{
    if (options.x > 0.0 && diffuseTexture.Sample(diffuseSampler, input.uv).a < options.x)
        discard;
    if (options.y > 0.5 && input.colour.a < 0.5)
        discard;                           // terrain holes (vertex alpha = flag 0) cast no shadow (UNVERIFIED)
}
