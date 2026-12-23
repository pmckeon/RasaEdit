// debug.hlsl - OpenRasa's overdraw / complexity views (/dl_overdraw, /dl_overdrawexpert, /dl_complexity: the game's view render modes
// 2 / 3, VisualQuality::Apply FUN_007be550). Every effect's _Overdraw / _Complexity techniques (TROverdraw, shared by all material
// effects; disassembled 2026-11-18) draw constant colours: ps_overdraw (0.166, 0.1, 0.01), ps_complexity a grey per effect,
// ps_red, ps_lightcomplexity[gNumPointLights] (0, 0.1, 0.2, 0.3, 0.4). psFlat writes the push's colour; the pass states are the
// pipelines' (VulkanRenderer::debugPipeline).
//
// Registers as scene.hlsl (SDL_gpu: fragment textures / samplers space2, fragment uniforms space3).

cbuffer FragmentUniforms : register(b0, space3)
{
    float4 colour;
};

float4 psFlat(float4 position : SV_Position) : SV_Target0
{
    return colour;
}

[[vk::combinedImageSampler]] Texture2D frameCopy : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState frameSampler : register(s0, space2);

// PostRender_DisplayDebug with mode 0 (FUN_00802f10, "PostRender_DisplayOverdraw"): the frame copied, then PalUIDebug.fx with
// DisplayMode 0 drawn over it (PalUIDebugSP_2b.fxc ps2x_Debug, disassembled 2026-11-18): b = the copy's blue, the overdraw count
// x 0.01; rgb = (floor(min(33 b, 1)), floor(min(33 b, 1)) - floor(min(20 b, 1)), b) - dark blue below 1/33, yellow below 1/20,
// else red (b kept in blue). Mode 1 (/dl_complexity) shows the copy as it is: no pass needed.
float4 psOverdrawDisplay(float4 position : SV_Position) : SV_Target0
{
    const float b = frameCopy.Load(int3(int2(position.xy), 0)).b;
    const float2 f = floor(min(b * float2(20.0, 33.0), 1.0));
    return float4(f.y, f.y - f.x, b, 1.0);
}
