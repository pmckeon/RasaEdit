// transporter.hlsl - the game's TRTransporter2.fx overlay (SfxTransporter2VFXEvent, TRN2), drawn over a body's pieces with the scene
// vertex shader (scene.hlsl vsMain; VertexOutput below must stay identical to its output).
//
// Verified 2026-10-25 against the effect bound in tabula_rasa.10.trace (character select, call 16741913): vs_2_x - the skinned WORLD
// position, p = (x - Anchor.x, y - Anchor.y, 1, 1), oT0 = (p . DiffMapUVTransform column 0, column 1), oT1 the same with
// DetMapUVTransform; ps_2_x - rgb = (diffuse(t0) + detail(t1) - 0.5) x TransporterColor.rgb, alpha = TransporterColor.a; blended
// SRCALPHA / ONE without depth writes or fog. That variant is ProjectionType 0 (x and y for both layers); the other projection types
// (1: z, y; 2: x, z - from the scale the product divides by the body's extent along those axes, FUN_00776ea0) are UNVERIFIED here.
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
    float2 aniso    : TEXCOORD8;
};

cbuffer TransporterUniforms : register(b0, space3)
{
    float4 diffuseU;        // the UV transforms' first two columns (u = p . diffuseU, v = p . diffuseV)
    float4 diffuseV;
    float4 detailU;
    float4 detailV;
    float4 anchor;          // xyz: the body's position
    float4 projection;      // x: diffuse layer's projection (0 xy, 1 zy, 2 xz), y: detail layer's
    float4 colour;          // TransporterColor
};

[[vk::combinedImageSampler]] Texture2D diffuseTexture : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState diffuseSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D detailTexture : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState detailSampler : register(s1, space2);

float4 projected(float3 d, float type)
{
    return type < 0.5 ? float4(d.x, d.y, 1, 1) : type < 1.5 ? float4(d.z, d.y, 1, 1) : float4(d.x, d.z, 1, 1);
}

float4 psMain(VertexOutput input) : SV_Target
{
    const float3 d = input.world - anchor.xyz;
    const float4 p0 = projected(d, projection.x), p1 = projected(d, projection.y);
    const float2 t0 = float2(dot(p0, diffuseU), dot(p0, diffuseV));
    const float2 t1 = float2(dot(p1, detailU), dot(p1, detailV));
    const float3 rgb = saturate((diffuseTexture.Sample(diffuseSampler, t0).rgb + detailTexture.Sample(detailSampler, t1).rgb - 0.5) * colour.rgb);
    // SRCALPHA / ONE as ONE / ONE with the colour premultiplied; alpha 0 leaves the target's alpha as it is.
    return float4(rgb * saturate(colour.a), 0);
}
