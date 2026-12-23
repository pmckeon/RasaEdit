// rtskin.hlsl - skinned vertices for the ray scene (OpenRasa's experimental ray tracing, VulkanRenderer::skinForRays): a GPU-skinned
// piece's vertices as its draw poses them (scene.hlsl vsMain's linear blend: the position averaged by the total weight, the normal
// summed when the draw skins normals, tangents summed), written in the mesh's own vertex layout (MeshVertex, 84 bytes) so the ray
// shaders read a posed copy exactly as they read a static mesh. Everything through buffer device addresses (one pass for all pieces,
// the addresses in each dispatch's uniforms); the bone rows are the frame's (Renderer::addBones: 3 rows a bone).

cbuffer SkinUniforms : register(b0, space2)
{
    uint4 sourceSkin;      // xy the mesh's vertex buffer, zw its SkinVertex buffer (low, high)
    uint4 targetBones;     // xy the posed copy, zw the bone rows
    uint4 params;          // x the draw's first bone row, y vertex count, z 1 = skin the normal, w rows in the bone buffer
};

static const uint kStride = 84u;

uint64_t address(uint2 a)
{
    return (uint64_t(a.y) << 32) | uint64_t(a.x);
}

[numthreads(64, 1, 1)]
void csSkin(uint3 id : SV_DispatchThreadID)
{
    const uint i = id.x;
    if (i >= params.y)
        return;
    const uint64_t source = address(sourceSkin.xy) + uint64_t(i) * kStride;
    const uint64_t target = address(targetBones.xy) + uint64_t(i) * kStride;
    // Everything but the position and normal as stored (colour, the UV sets, tangent frame).
    [unroll] for (uint k = 6; k < 21; ++k)
        vk::RawBufferStore<uint>(target + k * 4u, vk::RawBufferLoad<uint>(source + k * 4u, 4), 4);
    const float3 position = vk::RawBufferLoad<float3>(source, 4);
    const float3 normal = vk::RawBufferLoad<float3>(source + 12u, 4);
    const uint64_t skin = address(sourceSkin.zw) + uint64_t(i) * 32u;
    const uint4 bones = vk::RawBufferLoad<uint4>(skin, 4);
    const float4 weights = vk::RawBufferLoad<float4>(skin + 16u, 4);
    const uint64_t rows = address(targetBones.zw);
    float3 sp = 0, sn = 0;
    float total = 0;
    [unroll] for (uint b = 0; b < 4; ++b)
    {
        const float w = weights[b];
        if (w <= 0.0 || params.x + bones[b] * 3u + 2u >= params.w)
            continue;                            // no weight, or a bone row beyond the buffer (read through an address: never)
        const uint64_t row = rows + uint64_t(params.x + bones[b] * 3u) * 16u;
        const float4 r0 = vk::RawBufferLoad<float4>(row, 4), r1 = vk::RawBufferLoad<float4>(row + 16u, 4),
                     r2 = vk::RawBufferLoad<float4>(row + 32u, 4);
        const float4 p = float4(position, 1.0);
        sp += w * float3(dot(r0, p), dot(r1, p), dot(r2, p));
        sn += w * float3(dot(r0.xyz, normal), dot(r1.xyz, normal), dot(r2.xyz, normal));
        total += w;
    }
    vk::RawBufferStore<float3>(target, total > 0.0 ? sp / total : position, 4);
    vk::RawBufferStore<float3>(target + 12u, total > 0.0 && params.z != 0 ? sn : normal, 4);
}
