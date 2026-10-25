// transporter.hlsl - the game's transporter overlays, drawn over a body's pieces with the scene vertex shader (scene.hlsl vsMain;
// VertexOutput below must stay identical to its output). Two effects, by projection.w:
//   0 TRTransporter2.fx (SfxTransporter2VFXEvent, TRN2) - verified 2026-10-25 against the effect bound in OpenRasa's tabula_rasa.10.trace
//     (character select, call 16741913): rgb = (diffuse(t0) + detail(t1) - 0.5) x TransporterColor.rgb, alpha = TransporterColor.a;
//   1 TRTransporter.fx (SfxTransporterVFXEvent, TRNS) - its PerVertexTransporter pixel shader (TRTransporterSP_2.fxc, disassembled
//     2026-10-25): rgb = lerp(diffuse + detail - 0.5, decal.rgb, decal.a), alpha 1.
// Both: texture coordinates from the skinned WORLD position minus Anchor, (x, y), (z, y) or (x, z) by the layer's projection (0, 1, 2;
// the effects' vertex shader tables vsTableSimple / vsTableSkinned), times the layer's UV transform's first two columns; the material's
// Phase is "Additive" (SRCALPHA / ONE), no depth writes, no fog.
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
    float4 decalU;
    float4 decalV;
    float4 anchor;          // xyz: the body's position
    float4 projection;      // x / y / z: the diffuse / detail / decal layer's projection (0 xy, 1 zy, 2 xz); w: 0 TRN2, 1 TRNS
    float4 colour;          // TransporterColor (TRN2)
};

[[vk::combinedImageSampler]] Texture2D diffuseTexture : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState diffuseSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D detailTexture : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState detailSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D decalTexture : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState decalSampler : register(s2, space2);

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
    float3 rgb = diffuseTexture.Sample(diffuseSampler, t0).rgb + detailTexture.Sample(detailSampler, t1).rgb - 0.5;
    float alpha;
    if (projection.w > 0.5)
    {
        const float4 p2 = projected(d, projection.z);
        const float4 decal = decalTexture.Sample(decalSampler, float2(dot(p2, decalU), dot(p2, decalV)));
        rgb = lerp(rgb, decal.rgb, decal.a);
        alpha = 1;
    }
    else
    {
        rgb *= colour.rgb;
        alpha = colour.a;
    }
    // SRCALPHA / ONE as ONE / ONE with the colour premultiplied (the 8-bit target clamps the shader's output); alpha 0 leaves the
    // target's alpha as it is.
    return float4(saturate(rgb) * saturate(alpha), 0);
}
