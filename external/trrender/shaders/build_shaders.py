#!/usr/bin/env python3
"""Compile trrender's shaders with DXC to SPIR-V (Vulkan) and write src/ShaderBytecode.h (the scene shaders; DXIL too, as before) and
src/RayShaders.h (the ray-query variants) as byte arrays. Only needed after editing a .hlsl / .hlsli file here.

Usage: python build_shaders.py [path/to/dxc]
DXC with SPIR-V: github.com/microsoft/DirectXShaderCompiler/releases (the Windows SDK's dxc has no SPIR-V backend; DXIL needs
dxil.dll next to dxc to be signed).
"""
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
OUTPUT = os.path.join(HERE, '..', 'src', 'ShaderBytecode.h')
SHADERS = [   # (array name prefix, source, entry point, profile[, defines])
    ('sceneVertex', 'scene.hlsl', 'vsMain', 'vs_6_0'),
    ('sceneFragment', 'scene.hlsl', 'psMain', 'ps_6_0'),
    ('shadowFragment', 'scene.hlsl', 'psShadow', 'ps_6_0'),
    ('terrainVertex', 'terrain.hlsl', 'vsMain', 'vs_6_0'),
    ('terrainFragment', 'terrain.hlsl', 'psMain', 'ps_6_0'),
    ('refractFragment', 'refract.hlsl', 'psRefract', 'ps_6_0'),
    ('waterVertex', 'water.hlsl', 'vsWater', 'vs_6_0'),
    ('waterFragment', 'water.hlsl', 'psWater', 'ps_6_0'),
    ('pvsCount', 'pvs.hlsl', 'csCount', 'cs_6_0'),
    ('pvsMark', 'pvs.hlsl', 'csMark', 'cs_6_0'),
    ('transporterFragment', 'transporter.hlsl', 'psMain', 'ps_6_0'),
    # OpenRasa's deferred path (G-buffer, then one lighting / composite pass); RasaEdit's viewport stays forward.
    ('sceneGBufferFragment', 'scene.hlsl', 'psGBuffer', 'ps_6_0', ['SCENE_GBUFFER']),
    ('terrainGBufferFragment', 'terrain.hlsl', 'psGBuffer', 'ps_6_0', ['TERRAIN_GBUFFER']),
    ('fullscreenVertex', 'deferred.hlsl', 'vsFullscreen', 'vs_6_0'),
    ('compositeFragment', 'deferred.hlsl', 'psComposite', 'ps_6_0'),
    ('lightVolumeVertex', 'lightvolume.hlsl', 'vsVolume', 'vs_6_0'),
    ('lightVolumeFragment', 'lightvolume.hlsl', 'psVolume', 'ps_6_0'),
    # OpenRasa's optional water reflections (the game's unused reflective technique); RasaEdit draws water without.
    ('waterReflectFragment', 'water.hlsl', 'psWater', 'ps_6_0', ['WATER_REFLECT']),
    # OpenRasa's overdraw / complexity views (the game's view render modes 2 / 3).
    ('flatFragment', 'debug.hlsl', 'psFlat', 'ps_6_0'),
    ('overdrawDisplayFragment', 'debug.hlsl', 'psOverdrawDisplay', 'ps_6_0'),
    # OpenRasa's bloom (deferred frames): the lit pieces' glow, blurred and added over the scene.
    ('bloomExtractFragment', 'bloom.hlsl', 'psBloomExtract', 'ps_6_0'),
    # OpenRasa's soft particles: the scene shader with the frame's depth sampled (psSoftParticle).
    ('softParticleFragment', 'scene.hlsl', 'psSoftParticle', 'ps_6_0', ['SOFT_PARTICLES']),
    ('bloomDownFragment', 'bloom.hlsl', 'psBloomDown', 'ps_6_0'),
    ('bloomBlurFragment', 'bloom.hlsl', 'psBloomBlur', 'ps_6_0'),
    ('bloomAddFragment', 'bloom.hlsl', 'psBloomAdd', 'ps_6_0'),
]

# Ray-query shaders: SPIR-V only (Vulkan with VK_KHR_ray_query), SPIR-V 1.4 on a Vulkan 1.1 target; written to src/scene/RayShaders.h.
RAY_OUTPUT = os.path.join(HERE, '..', 'src', 'RayShaders.h')
RAY_SHADERS = [
    ('rayViewFragment', 'rtview.hlsl', 'psRayView', 'ps_6_5'),
    ('raySkinCompute', 'rtskin.hlsl', 'csSkin', 'cs_6_0'),
    ('rayCompositeFragment', 'rtcomposite', 'psComposite', 'ps_6_5'),   # generated: the patched deferred lighting pass
    ('rayAccumFragment', 'rtcomposite', 'psAccumulate', 'ps_6_5'),      # its second entry (rtaccum.hlsli): sun, sky, bounce over frames
    ('rayDenoiseFragment', 'rtcomposite', 'psDenoise', 'ps_6_5'),       # its third (rtdenoise.hlsli): the bounced light denoised (SVGF)
    ('rayLightVolumeFragment', 'rtvolume', 'psVolume', 'ps_6_5'),       # generated: the light volumes, placed-light shadows traced
    ('rayGBufferFragment', 'rtgbuffer', 'psGBuffer', 'ps_6_0'),         # generated: the patched scene G-buffer pass
    ('rayWaterFragment', 'rtwater', 'psWater', 'ps_6_5'),               # generated: the patched water pass
    ('rayForwardFragment', 'rtforward', 'psMain', 'ps_6_5'),            # generated: the patched forward scene pass (translucent pieces)
]
# The ray-traced lighting pass is deferred.hlsl and the reflections' G-buffer variant scene.hlsl (and water / the forward pass), all
# patched here from temporary copies so the plain shaders stay as they are; a patch that no longer applies (the shader changed) stops
# the build.
RASAEDIT_SHADERS = HERE
RAY_PATCHES = {
    'deferred.hlsl': [
        # The sun and the sky from rtaccum.hlsli's blended result (rayFrameData: [0].x ray shadows, [35].z sky occlusion, [170].w bounce
        # light): the sun's occlusion x the sky's shadow opacity (the sun map holds nothing in this mode), the sky's visibility scales the
        # hemisphere - fully with the bounce traced, else with a floor standing in for it.
        ('    s.sunVisibility = sunShadow(shadowMap, shadowSampler, shadowMatrix, shadowParams, shadowExtra, cameraPosition.xyz, world, n);',
         '    s.sunVisibility = sunShadow(shadowMap, shadowSampler, shadowMatrix, shadowParams, shadowExtra, cameraPosition.xyz, world, n);\n'
         '    // rtfilter.hlsli: the blended result smoothed over the pixel\'s neighbours on the same surface.\n'
         '    const RayFiltered rayLight = rayFilteredLight(int2(position.xy), n);\n'
         '    if (rayShadowsOn() && shadowParams.x > 0.5)\n'
         '        s.sunVisibility = min(1.0 - shadowParams.y * rayLight.sun, s.sunVisibility);\n'
         '    if (rayFrameData[35].z > 0.5)\n'
         '    {\n'
         '        // Without the bounce traced, blocked sky keeps 30 %: a stand-in for light bounced off the surroundings.\n'
         '        const float skyLight = rayFrameData[170].w > 0.5 ? rayLight.sky : 0.3 + 0.7 * rayLight.sky;\n'
         '        s.hemiTop *= skyLight;\n'
         '        s.hemiBottom *= skyLight;\n'
         '    }'),
        # rtaccum.hlsli's targets: this frame's result in the composite, the history in psAccumulate.
        ('float4 psComposite(float4 position : SV_Position) : SV_Target0',
         '#include "rtreflect.hlsli"\n'
         '#include "rtglow.hlsli"\n'
         '[[vk::combinedImageSampler]] Texture2D rayAccumulation : register(t12, space2);   // x sun occlusion, y sky visibility, z distance, w frames\n'
         '[[vk::combinedImageSampler]] SamplerState rayAccumulationSampler : register(s12, space2);\n'
         '[[vk::combinedImageSampler]] Texture2D rayBounce : register(t13, space2);         // rgb the bounced light\n'
         '[[vk::combinedImageSampler]] SamplerState rayBounceSampler : register(s13, space2);\n'
         '// Two more slots (16 samplers a stage at most): psAccumulate reads the history - extra0 the ReSTIR reservoirs, extra1 the\n'
         '// blurred reflections; the composite reads this frame\'s - extra0 the glow light, extra1 the blurred reflections.\n'
         '[[vk::combinedImageSampler]] Texture2D rayExtra0 : register(t14, space2);\n'
         '[[vk::combinedImageSampler]] SamplerState rayExtra0Sampler : register(s14, space2);\n'
         '[[vk::combinedImageSampler]] Texture2D rayExtra1 : register(t15, space2);\n'
         '[[vk::combinedImageSampler]] SamplerState rayExtra1Sampler : register(s15, space2);\n'
         '// psAccumulate at medium / low quality: the half-size pass\'s result (rgb the bounce, w the sky), scaled up.\n'
         '[[vk::combinedImageSampler]] Texture2D rayExtra2 : register(t16, space2);\n'
         '[[vk::combinedImageSampler]] SamplerState rayExtra2Sampler : register(s16, space2);\n'
         '#include "rtfilter.hlsli"\n'
         '\nfloat4 psComposite(float4 position : SV_Position) : SV_Target0'),
        # The reflection, by the G-buffer's environment weight (glow alpha 1 + weight; 1 = lit, none).
        ('    const float3 lit = a.rgb * light + g.rgb + spec;',
         '    // Reflection debug view (OPENRASA_RTREFLECTDEBUG=1, rayFrameData[0].y = 2): only the reflected image, on every pixel - full\n'
         '    // where the material reflects, a quarter elsewhere.\n'
         '    // Blurred reflections blended over frames (rtaccum.hlsli) and filtered, where the accumulation traced them ([172].w).\n'
         '    const float4 rayGlossy = rayFrameData[172].w > 0.5 ? rayFilteredReflection(int2(position.xy), n) : float4(0.0, 0.0, 0.0, 0.0);\n'
         '    const RayReflectResult reflection = rayReflect(world, n, saturate(g.w - 1.0), specPower, specIntensity, position.xy, rayFrameData[0].y > 1.5, false, rayGlossy);\n'
         '    if (rayFrameData[0].y > 1.5)\n'
         '        return float4(reflection.colour, 1.0);\n'
         '    // Glow as light (rtglow.hlsli): diffuse light from what glows on screen. OPENRASA_RTGLOWDEBUG=1 ([36].y): that light alone.\n'
         '    // With ReSTIR ([172].x) the glow light is inside the bounced light (rtaccum.hlsli) but for the projectiles, which the per-frame\n'
         '    // list holds (summed here, unblended); else the 64 strongest emitters summed here.\n'
         '    const bool rayRestir = rayFrameData[172].x > 0.5;\n'
         '    const float3 rayGlow = rayGlowLight(world, n, position.xy);\n'
         '    // /dl_showglowlight (OPENRASA_RTGLOWDEBUG): that light alone - with ReSTIR the light the scene gets: the accumulation pass keeps\n'
         '    // only the glow in the bounced light while this view is on (rtaccum.hlsli), blended over frames and filtered as it is lit.\n'
         '    if (abs(rayFrameData[36].y - 1.0) < 0.5)\n'
         '        return float4(saturate((rayGlow + (rayRestir ? rayLight.bounce : float3(0.0, 0.0, 0.0))) * 0.5), 1.0);\n'
         '    // One-bounce light (rtaccum.hlsli, [170].w): the light the surroundings send back, blended over frames.\n'
         '    const float3 rayBounced = rayFrameData[170].w > 0.5 || rayRestir ? rayLight.bounce : float3(0.0, 0.0, 0.0);\n'
         '    if (rayFrameData[36].y > 1.5)\n'
         '        return float4(saturate(rayBounced * 0.5), 1.0);   // OPENRASA_RTBOUNCEDEBUG=1: the bounced light alone\n'
         '    const float3 lit = a.rgb * (light + rayGlow + rayBounced) * reflection.diffuseScale + g.rgb + spec + reflection.colour;'),
    ],
    'lighting.hlsli': [
        ('''    if (shadowBase.x < 0.5)
        return 1.0;
    const int first = int(shadowBase.x + 0.5) - 1;''',
         '''    if (shadowBase.x < 0.5)
        return 1.0;
    const int first = int(shadowBase.x + 0.5) - 1;
#ifdef RAY_SHADOWS
    if (rayShadowsOn())
    {
        if (!rayLocalShadowRays)
            return 1.0;                 // a bounce hit (rtaccum.hlsli): placed lights unshadowed
        const LocalShadowSlot s0 = slots[first];
        // One ray a light a pixel: the specular loop asks again for the same light at the same point (rect.w = the shadow light's
        // index, below 12); another point (another surface in the same invocation) starts the cache afresh.
        const uint light = min(uint(s0.rect.w + 0.5), 15u);
        if (any(world != rayShadowCacheWorld))
        {
            rayShadowCacheWorld = world;
            rayShadowCacheValid = 0u;
        }
        if ((rayShadowCacheValid >> light) & 1u)
            return rayShadowCache[light];
        const float v = rayLocalShadow(world, lightPosition, s0.view, s0.params, s0.bias, s0.camera, shadowBase.y > 1.5, s0.bias.w > 0.5);
        rayShadowCache[light] = v;
        rayShadowCacheValid |= 1u << light;
        return v;
    }
#endif'''),
        ('''float localShadowOf(float3 world, float3 lightPosition, float4 shadowBase, StructuredBuffer<LocalShadowSlot> slots, Texture2D<float> atlas)''',
         '''#ifdef RAY_SHADOWS
static float rayShadowCache[16];
static uint rayShadowCacheValid = 0u;
static float3 rayShadowCacheWorld = float3(1e30, 1e30, 1e30);
#endif
float localShadowOf(float3 world, float3 lightPosition, float4 shadowBase, StructuredBuffer<LocalShadowSlot> slots, Texture2D<float> atlas)'''),
        # Shadows only where the light adds something (a ray per shadowed light per pixel was traced even facing away or outside the
        # cone: Purgas Station's control room lost 17 ms to them).
        ('''    const float shadow = localShadowOf(world, position.xyz, shadowBase, slots, atlas);
    return colour.rgb * globe * saturate(dot(n, l)) * fade * cone * shadow;''',
         '''    const float3 unshadowed = colour.rgb * globe * saturate(dot(n, l)) * fade * cone;
    return any(unshadowed > 0.0) ? unshadowed * localShadowOf(world, position.xyz, shadowBase, slots, atlas) : unshadowed;'''),
        ('''    const float shadow = localShadowOf(world, position.xyz, shadowBase, slots, atlas);
    return colour.rgb * globe * specularFactor(n, v, toLight / max(d, 0.0001), sp, i) * fade * cone * shadow;''',
         '''    const float3 unshadowed = colour.rgb * globe * specularFactor(n, v, toLight / max(d, 0.0001), sp, i) * fade * cone;
    return any(unshadowed > 0.0) ? unshadowed * localShadowOf(world, position.xyz, shadowBase, slots, atlas) : unshadowed;'''),
    ],
    # The G-buffer variant (RAY_REFLECTIONS): the environment cube's term left out of the albedo; its weight - what the cube colour was
    # multiplied by in the final albedo - goes to the glow target's alpha as 1 + weight (deferred.hlsl reads < 0.5 as unlit).
    'scene.hlsl': [
        ('''    float specIntensity;     // Pal gloss g / TR MatSpecular.y x the gloss map / 0 (no specular)
    float fadeAlpha;
};''', '''    float specIntensity;     // Pal gloss g / TR MatSpecular.y x the gloss map / 0 (no specular)
    float fadeAlpha;
    float envWeight;         // RAY_REFLECTIONS: the environment cube's weight in the albedo (left out of it)
};'''),
        ('''    const float3 view = cameraPosition.xyz - input.world;
    float3 n = safeNormalize(input.normal);''', '''    const float3 view = cameraPosition.xyz - input.world;
    float envWeight = 0.0;
    float3 n = safeNormalize(input.normal);'''),
        ('''        base.rgb = lerp(base.rgb, env, gloss.b);''', '''#ifdef RAY_REFLECTIONS
        base.rgb *= 1.0 - gloss.b;
        envWeight = gloss.b;
#else
        base.rgb = lerp(base.rgb, env, gloss.b);
#endif'''),
        ('''        base.rgb = lerp(base.rgb, decal.rgb * tint.rgb * 0.5, decal.a);''', '''        base.rgb = lerp(base.rgb, decal.rgb * tint.rgb * 0.5, decal.a);
        envWeight *= 1.0 - decal.a;'''),
        ('''        const float3 env = envMode != 0 ? environmentTexture.Sample(environmentSampler, reflect(-normalize(view), n)).rgb : float3(0, 0, 0);''',
         '''#ifdef RAY_REFLECTIONS
        const float3 env = float3(0, 0, 0);
#else
        const float3 env = envMode != 0 ? environmentTexture.Sample(environmentSampler, reflect(-normalize(view), n)).rgb : float3(0, 0, 0);
#endif'''),
        ('''        if (envMode == 3) a = lerp(a, env, texel.a * trSpecular.z);''', '''        if (envMode == 3) a = lerp(a, env, texel.a * trSpecular.z);
        envWeight = envMode == 1 ? detail.a * trSpecular.z * (kind1 == 3 ? 1.0 - map1.a : 1.0) * (kind2 == 3 ? 1.0 - map2.a : 1.0)
                  : envMode == 2 ? detail.a * trSpecular.z : envMode == 3 ? texel.a * trSpecular.z : 0.0;'''),
        ('''        base.rgb = a * scale;''', '''        base.rgb = a * scale;
        envWeight *= dot(scale, float3(0.299, 0.587, 0.114));   // the game's cube term is x vertex colour x 2 too'''),
        ('''    s.fadeAlpha = fadeAlpha;
    return s;''', '''    s.fadeAlpha = fadeAlpha;
    s.envWeight = envWeight;
    return s;'''),
        # The forward variant (FORWARD_RAY, rtforward - translucent pieces: glass, display cases, crystals): rtreflect.hlsli's four
        # samplers after the forward block's twelve (the local shadow slots move after them), and the reflection. A blended piece
        # (glass) shows dst (1 - a) + src a; with the reflection it should show dst (1 - a)(1 - w) + lit a + R (w the reflected share,
        # R = w x radiance): written as alpha a' = 1 - (1 - a)(1 - w) and colour (lit a + R) / a' - at most the radiance, since a' >= w
        # (before, R / a blew up on nearly clear panes seen at grazing angles).
        ('''StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t12, space2);''',
         '''#ifdef FORWARD_RAY
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t16, space2);
#include "rtreflect.hlsli"
#else
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t12, space2);
#endif'''),
        ('''    return float4(applyFog(lit, length(view), fogColour, fogRange), options.y > 1.5 ? blendAlpha : 1.0);''',
         '''#ifdef FORWARD_RAY
    {
        // Blended pieces (glass, display cases) reflect as glass (rtreflect.hlsli rayReflect's glass mode) - the game's environment
        // weight on them (often 0.5 or more) made the panes half mirrors, milky white over what is behind them.
        // Only panes the game makes shiny (an environment weight or specular light): every other blended piece - smoke, haze and fog
        // sheets, many layers deep in places - traced a reflection per layer and took Purgas Station's control room to 30 fps.
        // A forward TR piece (trBits 0x10, alpha modes 1 - 5): the game's forward TR pixel shaders have no specular term (only the
        // gloss-env effects' environment lerp), so MatSpecular does not make it shiny - waterfall sheets (TRDiffMapDetMapVertColor,
        // MatSpecular 0.9) reflected like glass.
        const uint trForwardMode = (trBits & 0x10) ? ((trBits >> 6) & 7) : 0;
        const float specIntensity = trForwardMode >= 1 && trForwardMode <= 5 ? 0.0 : ls.specIntensity;
        const bool glass = options.y > 1.5 && (ls.envWeight > 0.001 || specIntensity > 0.001);
        const RayReflectResult reflection = rayReflect(input.world, n, options.y > 1.5 ? 0.0 : ls.envWeight,
                                                       ls.specPower, options.y > 1.5 && !glass ? 0.0 : specIntensity, input.position.xy,
                                                       false, glass);
        if (options.y > 1.5)
        {
            const float rayAlpha = 1.0 - (1.0 - blendAlpha) * (1.0 - reflection.weight);
            lit = (lit * reflection.diffuseScale * blendAlpha + reflection.colour) / max(rayAlpha, 1e-3);
            return float4(applyFog(lit, length(view), fogColour, fogRange), rayAlpha);
        }
        lit = lit * reflection.diffuseScale + reflection.colour;
    }
#endif
    return float4(applyFog(lit, length(view), fogColour, fogRange), options.y > 1.5 ? blendAlpha : 1.0);'''),
        ('''    o.glow = float4(ls.glow, 1.0);''', '''#ifdef RAY_REFLECTIONS
    o.glow = float4(ls.glow, 1.0 + saturate(ls.envWeight));
#else
    o.glow = float4(ls.glow, 1.0);
#endif'''),
    ],
    # The water variant (WATER_RAY, rtwater): the lighting values a reflection's hit is shaded with, as rl_ copies after the water's
    # own uniforms (VulkanRenderer: RayWaterUniforms), the placed lights' resources after rtreflect.hlsli's samplers, and the reflection
    # in the refracting path: one ray off the rippled surface, mixed in by water's Fresnel (Schlick, F0 0.02).
    'water.hlsl': [
        ('''    row_major float4x4 inverseViewProjection;   // the fallback's thickness: world positions from depth
''', '''    row_major float4x4 inverseViewProjection;   // the fallback's thickness: world positions from depth
#ifdef WATER_RAY
    float4 rl_lightDirection;             // towards the sun; then deferred.hlsl's lighting values in their order
    float4 rl_sunFront;
    float4 rl_sunBack;
    float4 rl_hemiTop;
    float4 rl_hemiBottom;
    float4 rl_fogColour;
    float4 rl_fogRange;
    float4 rl_cameraPosition;
    float4 rl_localCount;
    float4 rl_localPosition[MAX_LOCAL_LIGHTS];
    float4 rl_localColour[MAX_LOCAL_LIGHTS];
    float4 rl_localSpot[MAX_LOCAL_LIGHTS];
    float4 rl_localSpotInner[MAX_LOCAL_LIGHTS];
    float4 rl_localRotation[MAX_LOCAL_LIGHTS];
    row_major float4x4 rl_shadowMatrix;
    float4 rl_shadowParams;
    float4 rl_shadowExtra;
    float4 rl_extraTowards[MAX_EXTRA_DIRECTIONAL];
    float4 rl_extraFront[MAX_EXTRA_DIRECTIONAL];
    float4 rl_extraBack[MAX_EXTRA_DIRECTIONAL];
    float4 rl_localShadowBase[MAX_LOCAL_LIGHTS];
    float4 rl_forwardTowards;
    float4 rl_forwardColour;
#endif
'''),
        ('''[[vk::combinedImageSampler]] SamplerState frameSampler : register(s6, space2);
''', '''[[vk::combinedImageSampler]] SamplerState frameSampler : register(s6, space2);
#ifdef WATER_RAY
[[vk::combinedImageSampler]] TextureCubeArray rl_globeMaps : register(t11, space2);
[[vk::combinedImageSampler]] SamplerState rl_globeSampler : register(s11, space2);
[[vk::combinedImageSampler]] Texture2D<float> rl_shadowAtlas : register(t12, space2);
[[vk::combinedImageSampler]] SamplerState rl_shadowAtlasSampler : register(s12, space2);
[[vk::combinedImageSampler]] Texture2DArray rl_cookieMaps : register(t13, space2);
[[vk::combinedImageSampler]] SamplerState rl_cookieSampler : register(s13, space2);
StructuredBuffer<LocalShadowSlot> rl_localShadowSlots : register(t14, space2);
#include "rtreflect.hlsli"
#endif
'''),
        ('''    float3 colour = lerp(behind, 2.0 * body.rgb * light, body.a);
''', '''    float3 colour = lerp(behind, 2.0 * body.rgb * light, body.a);
#ifdef WATER_RAY
    // OpenRasa's ray-traced reflection (not the game's: retail water reflects nothing): the surface's rippled normal turned towards
    // the camera, one mirror ray, mixed in by Schlick's Fresnel with water's F0 0.02 - little from above, most at grazing angles.
    // Only where the game gives the surface specular light (MatSpecular > 0), as the other ray-traced surfaces: the Eloh glass floors
    // (TRWaterReflectRefract with force-field textures, MatSpecular 0, MatPower 1) and two infected-water models have none - every
    // other shipped water piece has 0.17 - 0.9.
    if (rayReflectionsOn() && max(matSpecular.r, max(matSpecular.g, matSpecular.b)) > 0.0)
    {
        const float3 world = worldAt(uv, input.position.z);
        const float3 toPixel = world - eye.xyz;
        const float distance = length(toPixel);
        const float3 toward = toPixel / max(distance, 1e-6);
        // The ripples tilt the reflection half as much as the normal maps say (at full tilt the troughs sent rays into the pond bed:
        // dark flecks), and a ray still pointing below the water plane takes the flat surface's reflection.
        float3 ng = normalize(input.normal);
        ng = dot(ng, toward) > 0.0 ? -ng : ng;
        float3 nw = dot(n, toward) > 0.0 ? -n : n;
        nw = normalize(ng + (nw - ng * dot(nw, ng)) * 0.5);
        float3 r = reflect(toward, nw);
        if (dot(r, ng) < 0.02)
            r = reflect(toward, ng);
        // The share reflected follows the FLAT surface and the view angle: with the rippled normal it swung 8 - 75 % between
        // neighbouring ripples near the camera (twice flat water's 16 - 25 %), and dark reflections greyed murky water's colour.
        const float fresnel = 0.02 + 0.98 * pow(1.0 - saturate(dot(ng, -toward)), 5.0);
        const float3 radiance = rayReflectedRadiance(world + nw * (0.02 + 0.001 * distance), r, distance * rayFrameData[0].z, 0.0);
        // OPENRASA_RTWATERDEBUG (diagnostic): 1 the share, 2 the reflected radiance, 3 the water without it - written as they are,
        // without the specular or the water's fog, so they can be read off the screen.
        const float waterDebug = rayFrameData[177].w;
        if (waterDebug > 2.5) return float4(colour, 1.0);
        if (waterDebug > 1.5) return float4(radiance, 1.0);
        if (waterDebug > 0.5) return float4(fresnel.xxx, 1.0);
        colour = lerp(colour, radiance, fresnel);
    }
#endif
'''),
    ],
}

def ray_sources(tmp):
    for name in ('deferred.hlsl', 'lighting.hlsli', 'scene.hlsl', 'water.hlsl', 'lightvolume.hlsl'):
        text = open(os.path.join(RASAEDIT_SHADERS, name), encoding='utf-8').read().replace('\r\n', '\n')
        for a, b in RAY_PATCHES.get(name, []):
            if text.count(a) != 1:
                sys.exit('build_shaders.py: %s changed - a ray tracing patch no longer applies:\n%s' % (name, a))
            text = text.replace(a, b)
        open(os.path.join(tmp, name), 'w', encoding='utf-8').write(text)
    for name in ('rtshadows.hlsli', 'rtreflect.hlsli', 'rtglow.hlsli', 'rtaccum.hlsli', 'rtfilter.hlsli', 'rtdenoise.hlsli'):
        open(os.path.join(tmp, name), 'w', encoding='utf-8').write(open(os.path.join(HERE, name), encoding='utf-8').read())
    sources = {name: os.path.join(tmp, name + '.hlsl') for name in ('rtcomposite', 'rtgbuffer', 'rtwater', 'rtforward', 'rtvolume')}
    # The composite's slots: its eight samplers, rtreflect.hlsli's four (8 - 11), the accumulation targets 12 and 13, the extras 14 - 16,
    # the placed lights' light and specular 17 and 18; storage buffers 19 the local shadow slots, 20 the ray instances, 21 the frame data;
    # the scene 22. rtaccum.hlsli adds the second entry point, rtdenoise.hlsli the third.
    open(sources['rtcomposite'], 'w').write('#define RAY_SHADOWS 1\n#define RAY_INSTANCES_REGISTER t20\n#define RAY_FRAME_REGISTER t21\n'
                                            '#define RAY_SCENE_REGISTER t22\n#define PLACED_LIGHT_T t17\n#define PLACED_LIGHT_S s17\n'
                                            '#define PLACED_SPECULAR_T t18\n#define PLACED_SPECULAR_S s18\n#define LOCAL_SLOTS_T t19\n'
                                            '#include "rtshadows.hlsli"\n#include "deferred.hlsl"\n#include "rtaccum.hlsli"\n#include "rtdenoise.hlsli"\n')
    # The light volumes with traced placed-light shadows: the eight samplers; storage buffers 8 the slots, 9 the ray instances, 10 the
    # frame data; the scene 11.
    open(sources['rtvolume'], 'w').write('#define RAY_SHADOWS 1\n#define RAY_INSTANCES_REGISTER t9\n#define RAY_FRAME_REGISTER t10\n'
                                         '#define RAY_SCENE_REGISTER t11\n#include "rtshadows.hlsli"\n#include "lightvolume.hlsl"\n')
    open(sources['rtgbuffer'], 'w').write('#define SCENE_GBUFFER 1\n#define RAY_REFLECTIONS 1\n#include "scene.hlsl"\n')
    # The water variant's slots: its seven samplers, rtreflect.hlsli's four (7 - 10), the placed lights' three (11 - 13); storage buffers
    # 14 the local shadow slots, 15 the ray instances, 16 the frame data; the scene 17.
    open(sources['rtwater'], 'w').write('#define WATER_RAY 1\n#define RAY_SHADOWS 1\n#define RAY_INSTANCES_REGISTER t15\n'
                                        '#define RAY_FRAME_REGISTER t16\n#define RAY_SCENE_REGISTER t17\n#define RAY_SLOT_ENV 7\n'
                                        '#define RAY_SLOT_LAYERS 8\n#define RAY_SLOT_INDICES 9\n#define RAY_SLOT_RELATIVE_OPACITIES 10\n'
                                        '#define RAYL(name) rl_##name\n#include "rtshadows.hlsli"\n#include "lighting.hlsli"\n'
                                        '#include "water.hlsl"\n')
    # The forward variant's slots: twelve samplers, rtreflect.hlsli's four (12 - 15); storage buffers 16 the local shadow slots,
    # 17 the ray instances, 18 the frame data; the scene 19.
    open(sources['rtforward'], 'w').write('#define FORWARD_RAY 1\n#define RAY_REFLECTIONS 1\n#define RAY_SHADOWS 1\n'
                                          '#define RAY_INSTANCES_REGISTER t17\n#define RAY_FRAME_REGISTER t18\n#define RAY_SCENE_REGISTER t19\n'
                                          '#define RAY_SLOT_ENV 12\n#define RAY_SLOT_LAYERS 13\n#define RAY_SLOT_INDICES 14\n#define RAY_SLOT_RELATIVE_OPACITIES 15\n'
                                          '#include "rtshadows.hlsli"\n#include "scene.hlsl"\n')
    return sources

def compile(dxc, source, entry, profile, spirv, defines=(), target='vulkan1.0'):
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, 'out.bin')
        cmd = [dxc, '-T', profile, '-E', entry, '-O3', '-Fo', out, os.path.join(HERE, source)]
        for d in defines:
            cmd[1:1] = ['-D', d]
        if spirv:
            cmd[1:1] = ['-spirv', '-fspv-target-env=' + target]
        subprocess.run(cmd, check=True)
        return open(out, 'rb').read()

def array(name, data):
    lines = ['static const unsigned char %s[%d] = {' % (name, len(data))]
    for k in range(0, len(data), 16):
        lines.append('    ' + ', '.join('0x%02x' % b for b in data[k:k + 16]) + ',')
    lines.append('};')
    return '\n'.join(lines)

def main():
    dxc = sys.argv[1] if len(sys.argv) > 1 else 'dxc'
    parts = ['// Generated by shaders/build_shaders.py - do not edit.', '#pragma once', '']
    for name, source, entry, profile, *defines in SHADERS:
        defines = defines[0] if defines else ()
        parts.append(array(name + 'Dxil', compile(dxc, source, entry, profile, False, defines)))
        parts.append(array(name + 'Spirv', compile(dxc, source, entry, profile, True, defines)))
        parts.append('')
    open(OUTPUT, 'w', newline='\n').write('\n'.join(parts) + '\n')
    print('wrote', os.path.normpath(OUTPUT))
    parts = ['// Generated by shaders/build_shaders.py - do not edit.', '#pragma once', '']
    with tempfile.TemporaryDirectory() as tmp:
        generated = ray_sources(tmp)
        for name, source, entry, profile in RAY_SHADERS:
            source = generated.get(source, source)
            parts.append(array(name + 'Spirv', compile(dxc, source, entry, profile, True, (), 'vulkan1.1spirv1.4')))
            parts.append('')
    open(RAY_OUTPUT, 'w', newline='\n').write('\n'.join(parts) + '\n')
    print('wrote', os.path.normpath(RAY_OUTPUT))

if __name__ == '__main__':
    main()
