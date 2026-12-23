// bloom.hlsl - OpenRasa's bloom (not the game's: Client.Graphics.Bloom, /cl_bloom): glow spreads a soft halo over the finished scene -
// the lit pieces' glow (the G-buffer's glow target: glow maps, emissive parameters) and the additive light. Deferred frames only:
//  psBloomExtract  full size -> half: the 2 x 2 pixels' glow, lit pieces only (w 1), fogged as the composite fogs it (applyFog's
//                  visibility; the background, depth 1, has none), plus what the additive pieces (with TRN2 overlays) and then
//                  the particles brightened the frame by (copies taken after the translucent pieces and after the additive pieces)
//                  - most glowing things (screens, crystals, holograms, glowsticks, fires) are additive, not glow maps. Pieces count
//                  by how far their light stands out from its surroundings - its strongest channel over the mean of a ring of 8
//                  samples 2 % of the target's height away (at least 0.1; samples on something nearer the camera left out), from 0.05 above it, fully at 0.3; against a dark
//                  background that is from 0.15, fully at 0.4 (a screen's bars and glyphs), while a big soft source - the Luna
//                  Cavern hologram, two thirds of it between 0.15 and 0.7 - blooms only its brighter strands and its edges, not
//                  its whole area (which washed its detail out) (counting additive light by its own brightness
//                  instead, 2026-12-12 / 13, either lost most displays' bloom - from 0.65 - or, from 0.15, blew a lit window pane and
//                  the hologram out into solid haze; a large even pane blooms along its rim here) - and not where the frame they leave
//                  clips (from 0.7 in its strongest channel, none at 0.95): the art was made for a game without bloom, and its
//                  bright lights - the consoles' indicator buttons, which clip - have their glow painted round them already, so
//                  blooming them doubled it, while the screens' dimmer light has none painted. Particles from 0.5 in the light they
//                  added (fully at 1: cave mist sprites overlap into broad light that would haze the view, sparks and flames
//                  saturate);
//  psBloomDown     half -> quarter, quarter -> eighth: one bilinear tap at the centre of each 2 x 2 block (their mean);
//  psBloomBlur     a 9-tap Gaussian (sigma ~2 texels) along params.zw in five bilinear taps, horizontal then vertical;
//  psBloomAdd      three scales, scaled up bilinearly, weighted 1 : 0.35 : 0.10 - the half-size blur (the tight diffusion right
//                  round a source), the quarter (the soft halo) and the eighth (a faint wide glow) - x BLOOM_GAIN x the strength,
//                  added (ONE / ONE) over the colour target. A small source holds little light, so blurred wide its large
//                  scales stay faint: an indicator light keeps a tight glow and a big screen gets the wide halo too, from its size
//                  alone. Occlusion: every level carries in alpha its light's distance from the camera, weighted by the light (the
//                  mean of its channels, which blurs linearly), so a level's alpha / mean is the distance of the glow it holds there;
//                  a pixel clearly nearer than that (more than 0.3 m, fully at 1.3 m) takes none of the quarter and eighth halos -
//                  only the tight half-size blur, a thin rim - as a camera sees a figure against a bright window or headlights
//                  (a sharp thin outline, the figure itself dark), not a broad band of glow laid over its edge (user report,
//                  Magma Caverns, 2026-12-12). params.w 0 (the D3D9 renderer's 8-bit levels) leaves it out.
// Registers as scene.hlsl (SDL_gpu: fragment textures / samplers space2, fragment uniforms space3).

// The three scales' sum is scaled so a screen-sized source gets about the light the earlier two-scale bloom gave it (quarter +
// eighth, both 1); the D3D9 renderer's kBloomEffect uses the same value.
#define BLOOM_GAIN 1.0
// The distance the background (depth 1) counts at.
#define BLOOM_FAR 4000.0

cbuffer FragmentUniforms : register(b0, space3)
{
    row_major float4x4 inverseViewProjection;   // clip -> world (psBloomExtract)
    float4 cameraPosition;    // xyz; w: the debug view (psBloomAdd: 2 the half level alone, unweighted, x 4; 3 its colour code)
    float4 fogColour;         // w: 1 = fog on
    float4 fogRange;          // x: start distance, y: density
    float4 params;            // xy: 1 / the target's size; zw: the blur step in source texels (psBloomBlur); z: strength (psBloomAdd)
};

[[vk::combinedImageSampler]] Texture2D source : register(t0, space2);      // the glow target / the level below / the half blur (add)
[[vk::combinedImageSampler]] SamplerState sourceSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D second : register(t1, space2);      // the depth buffer (extract) / the quarter blur (add)
[[vk::combinedImageSampler]] SamplerState secondSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D frameBase : register(t2, space2);   // the frame before the additive pieces (extract) / the eighth blur (add)
[[vk::combinedImageSampler]] SamplerState frameBaseSampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D frameMid : register(t3, space2);    // after them, before the particles (extract) / the depth buffer (add)
[[vk::combinedImageSampler]] SamplerState frameMidSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D frameNow : register(t4, space2);    // the finished scene (extract)
[[vk::combinedImageSampler]] SamplerState frameNowSampler : register(s4, space2);

// The bright part of the light a phase added: from `from` in its strongest channel, fully at `full`.
float3 bright(float3 added, float from, float full)
{
    added = max(added, 0.0);
    return added * saturate((max(added.r, max(added.g, added.b)) - from) / (full - from));
}

// The additive pieces' light that stands out: its strongest channel from `over` (the surroundings' level) + 0.05, fully at + 0.3;
// less where the frame after them clips (from 0.7 in the result's strongest channel, none at 0.95).
float3 standingOut(float3 added, float3 result, float over)
{
    added = max(added, 0.0);
    const float c = max(added.r, max(added.g, added.b)) - max(over, 0.1);
    return added * saturate((c - 0.05) / 0.25) * (1.0 - saturate((max(result.r, max(result.g, result.b)) - 0.7) / 0.25));
}

// The distance from the camera of the depth buffer's surface at pixel q (BLOOM_FAR for the background).
float surfaceDistance(int2 q, int2 size)
{
    const float depth = second.Load(int3(q, 0)).r;
    if (depth >= 1.0)
        return BLOOM_FAR;
    const float2 uv = (float2(q) + 0.5) / float2(size);
    const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    return length(cameraPosition.xyz - world.xyz / world.w);
}

// The mean of the additive pieces' light (strongest channel) on a ring of 8 samples `r` pixels round `p`, leaving out samples on
// something clearly nearer the camera than the surface at p (more than 0.3 m + 5 %): a figure in front of a lit pane is not the
// pane's surroundings - counted, its dark silhouette made the pane's light beside it stand out, and the pane bloomed in an outline
// round the figure (user report, Magma Caverns, 2026-12-12). Additive pieces write no depth, so the surface at p is what lies behind
// the light. All left out: the light at p itself (it does not stand out from what is hidden).
float additiveRing(int2 p, int r, int2 size, float own)
{
    const float centre = surfaceDistance(p, size);
    float sum = 0.0, count = 0.0;
    [unroll] for (int k = 0; k < 8; ++k)
    {
        const float a = k * 0.785398163;
        const int2 q = clamp(p + int2(round(float2(cos(a), sin(a)) * r)), int2(0, 0), size - 1);
        if (surfaceDistance(q, size) < centre * 0.95 - 0.3)
            continue;
        const float3 d = max(frameMid.Load(int3(q, 0)).rgb - frameBase.Load(int3(q, 0)).rgb, 0.0);
        sum += max(d.r, max(d.g, d.b));
        count += 1.0;
    }
    return count > 0.0 ? sum / count : own;
}

// How much of a halo level reaches a pixel at `distance`: none where the glow it holds lies more than 0.3 m behind the pixel (fully
// gone at 1.3 m) - the pixel is something in front of the light.
float haloShown(float4 level, float distance)
{
    const float light = (level.r + level.g + level.b) * (1.0 / 3.0);
    if (light < 1e-4)
        return 1.0;
    return 1.0 - saturate((level.a / light - distance - 0.3) / 1.0);
}

float4 psBloomExtract(float4 position : SV_Position) : SV_Target0
{
    uint w, h;
    source.GetDimensions(w, h);
    const int2 p = int2(position.xy) * 2;
    const float3 ownLight = max(frameMid.Load(int3(p, 0)).rgb - frameBase.Load(int3(p, 0)).rgb, 0.0);
    const float ring = additiveRing(p, max(int(h * 0.02), 2), int2(w, h), max(ownLight.r, max(ownLight.g, ownLight.b)));
    float3 sum = float3(0.0, 0.0, 0.0);
    float weightedDistance = 0.0;   // each sample's light (the mean of its channels) x its distance
    [unroll] for (int k = 0; k < 4; ++k)
    {
        const int2 q = min(p + int2(k & 1, k >> 1), int2(w - 1, h - 1));
        const float depth = second.Load(int3(q, 0)).r;
        float distance = BLOOM_FAR;
        if (depth < 1.0)
        {
            const float2 uv = (float2(q) + 0.5) / float2(w, h);
            const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
            distance = length(cameraPosition.xyz - world.xyz / world.w);
        }
        // What the additive pieces and the particles added here (already fogged by their own shaders).
        const float3 base = frameBase.Load(int3(q, 0)).rgb, mid = frameMid.Load(int3(q, 0)).rgb;
        const float3 now = frameNow.Load(int3(q, 0)).rgb;
        const float3 additive = standingOut(mid - base, mid, ring), particles = bright(now - mid, 0.5, 1.0);
        float3 light = additive + particles;
        float3 glow = float3(0.0, 0.0, 0.0);
        const float4 g = source.Load(int3(q, 0));
        if (depth < 1.0 && g.w >= 0.5)
        {
            float visibility = 1.0;
            if (fogColour.w > 0.5)
            {
                const float x = max(distance - fogRange.x, 0.0) * fogRange.y;
                visibility = exp(-x * x);
            }
            glow = max(g.rgb, 0.0) * visibility;
            light += glow;
        }
        if (cameraPosition.w > 2.5)
        {
            // /dl_showbloomkinds: each source of the bloom in its own colour over the scene in dim grey - glow textures / glow
            // colours green, additive pieces that bloom magenta, additive light that does not (too even or too bright) dark red,
            // particles blue.
            const float strongest = max(max(additive.r, additive.g), additive.b);
            const float3 d = max(mid - base, 0.0);
            const float raw = max(max(d.r, d.g), d.b);
            light = dot(now, float3(0.3, 0.59, 0.11)) * 0.2 + float3(0.0, 1.0, 0.0) * max(max(glow.r, glow.g), glow.b) +
                    float3(1.0, 0.0, 1.0) * strongest + float3(0.5, 0.0, 0.0) * saturate(raw - strongest) +
                    float3(0.2, 0.4, 1.0) * max(max(particles.r, particles.g), particles.b);
        }
        sum += light;
        weightedDistance += (light.r + light.g + light.b) * (1.0 / 3.0) * distance;
    }
    return float4(sum * 0.25, weightedDistance * 0.25);
}

float4 psBloomDown(float4 position : SV_Position) : SV_Target0
{
    return source.SampleLevel(sourceSampler, position.xy * params.xy, 0);
}

float4 psBloomBlur(float4 position : SV_Position) : SV_Target0
{
    const float2 uv = position.xy * params.xy;
    float4 c = source.SampleLevel(sourceSampler, uv, 0) * 0.2270270270;
    c += (source.SampleLevel(sourceSampler, uv + params.zw * 1.3846153846, 0) +
          source.SampleLevel(sourceSampler, uv - params.zw * 1.3846153846, 0)) * 0.3162162162;
    c += (source.SampleLevel(sourceSampler, uv + params.zw * 3.2307692308, 0) +
          source.SampleLevel(sourceSampler, uv - params.zw * 3.2307692308, 0)) * 0.0702702703;
    return c;
}

float4 psBloomAdd(float4 position : SV_Position) : SV_Target0
{
    const float2 uv = position.xy * params.xy;
    const float3 half = source.SampleLevel(sourceSampler, uv, 0).rgb;
    if (cameraPosition.w > 2.5)
        return float4(saturate(half), 0.0);   // /dl_showbloomkinds: the extract's colour code, unblurred
    if (cameraPosition.w > 1.5)
        return float4(half * 4.0, 0.0);   // /dl_showbloomsource: the extract, unblurred, x 4 to be seen
    const float4 quarter = second.SampleLevel(secondSampler, uv, 0);
    const float4 eighth = frameBase.SampleLevel(frameBaseSampler, uv, 0);
    float quarterShown = 1.0, eighthShown = 1.0;
    if (params.w > 0.5)
    {
        uint w, h;
        frameMid.GetDimensions(w, h);
        const float depth = frameMid.Load(int3(min(uint2(position.xy), uint2(w - 1, h - 1)), 0)).r;
        if (depth < 1.0)
        {
            const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
            const float distance = length(cameraPosition.xyz - world.xyz / world.w);
            quarterShown = haloShown(quarter, distance);
            eighthShown = haloShown(eighth, distance);
        }
    }
    return float4((half + quarter.rgb * (0.35 * quarterShown) + eighth.rgb * (0.10 * eighthShown)) * (BLOOM_GAIN * params.z), 0.0);
}
