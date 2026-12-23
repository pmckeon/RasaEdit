// rtdenoise.hlsli - the denoiser of the bounced light (OpenRasa's experimental ray tracing): spatiotemporal variance-guided filtering
// (SVGF, Schied et al. 2017) over rtaccum.hlsli's result. The lighting pass's third entry point, drawn by
// VulkanRenderer::recordRayDenoise after the accumulation pass and before the composite (which then reads its result as the bounce).
//
// The bounced light (the glow lights' with ReSTIR, the one-bounce light) is one ray a pixel blended over up to kMaxFrames frames; where a
// pixel's history is short - a swaying strand, a moving camera, a surface just uncovered - it is close to one sample, and a sample
// far brighter than its neighbours (a "firefly") or a speckle of seen / hidden stays as it is. rtfilter.hlsli's fixed filter (every
// second pixel over 9 x 9) spread such a sample into a checkered square and the rest into a dot grid (user report, Torden Incline). Here
// the blur follows the noise each pixel has:
//   pass 10 - its variance: the temporal second moment rtaccum.hlsli keeps in the bounce target's w (the luminance squared, blended as
//             the light is) less the mean squared, where the pixel has 4 frames or more; else the moments of its 5 x 5 neighbours on
//             the same surface, boosted by 4 / frames, and their mean light in place of its own (the first frames are one sample);
//   passes 11 .. 14 - four a-trous rounds of a 3 x 3 kernel (1/4 1/2 1/4 each way; the paper's 5 x 5 B3 spline cost 5 ms a frame at
//             1080p on an RTX 2070 Super, this a third of the reads), taps 1, 2, 4, 8 pixels apart: a neighbour counts by the
//             kernel x how near its distance from the eye is to this pixel's (allowing the surface's slope) x how closely its normal agrees x how close its light is,
//             relative to 4 x the standard deviation of this pixel's (3 x 3 smoothed) variance - a noisy pixel takes in what is around
//             it, a settled one keeps its own detail; the variance is carried on through the rounds (weights squared).
// Output: rgb the light, w its variance.

static const float kDenoiseLuminanceSigma = 4.0;    // the light's edge: how many standard deviations a neighbour's may be away
static const float kDenoiseNormalPower = 64.0;      // the normal's edge: cos^64 (about 0.5 at 12 degrees)
static const float kDenoiseHistoryFrames = 4.0;     // below this many frames the variance comes from the neighbours

float denoiseLuminance(float3 c)
{
    return dot(c, float3(0.299, 0.587, 0.114));
}

// A pixel's distance from the eye (rtaccum.hlsli's accumulation z) and normal; false for the background (no accumulation there).
bool denoisePoint(int2 q, out float z, out float3 n)
{
    const float4 a = rayAccumulation.Load(int3(q, 0));
    z = a.z;
    n = float3(0.0, 0.0, 0.0);
    if (a.w <= 0.0)
        return false;
    n = safeNormalize(normalBuffer.Load(int3(q, 0)).xyz);
    return true;
}

// How much a neighbour belongs to this pixel's surface: its distance from the eye against this one's, allowing the slope the distance
// has across the screen here (`gradient` metres a pixel) over the tap's `pixels`, and its normal.
float denoiseSurfaceWeight(float3 n, float z, float3 qn, float qz, float gradient, float pixels)
{
    const float tolerance = gradient * pixels * 1.5 + 0.005 * z + 0.02;
    const bool zero = dot(n, n) == 0.0, zeroNeighbour = dot(qn, qn) == 0.0;
    const float facing = zero || zeroNeighbour ? (zero == zeroNeighbour ? 1.0 : 0.0) : pow(saturate(dot(n, qn)), kDenoiseNormalPower);
    return facing * exp(-abs(qz - z) / tolerance);
}

float4 psDenoise(float4 position : SV_Position) : SV_Target0
{
    const int2 p = int2(position.xy);
    const int2 size = int2(round(1.0 / viewport.xy));
    const float4 own = rayBounce.Load(int3(p, 0));
    float z;
    float3 n;
    if (!denoisePoint(p, z, n))
        return float4(own.rgb, 0.0);
    // The distance's slope across the screen here (metres a pixel): the larger of its steps to the right and down neighbours, taken
    // only where they are on this surface (a step across an edge would open the tolerance).
    float gradient = 0.0;
    [unroll] for (int g = 0; g < 2; ++g)
    {
        const int2 q = min(p + (g == 0 ? int2(1, 0) : int2(0, 1)), size - 1);
        const float qz = rayAccumulation.Load(int3(q, 0)).z;
        const float step = abs(qz - z);
        if (step < 0.05 * z + 0.1)
            gradient = max(gradient, step);
    }
    const float mode = viewport.w;

    if (mode < 10.5)
    {
        // The variance.
        const float frames = rayAccumulation.Load(int3(p, 0)).w;
        const float l = denoiseLuminance(own.rgb);
        if (frames >= kDenoiseHistoryFrames)
            return float4(own.rgb, max(own.w - l * l, 0.0));
        float3 light = float3(0.0, 0.0, 0.0);
        float m1 = 0.0, m2 = 0.0, total = 0.0;
        [loop] for (int y = -2; y <= 2; ++y)
            [loop] for (int x = -2; x <= 2; ++x)
            {
                const int2 q = p + int2(x, y);
                if (any(q < 0) || any(q >= size))
                    continue;
                float qz;
                float3 qn;
                if (!denoisePoint(q, qz, qn))
                    continue;
                const float w = (x == 0 && y == 0) ? 1.0 : denoiseSurfaceWeight(n, z, qn, qz, gradient, length(float2(x, y)));
                if (w <= 0.0)
                    continue;
                const float4 c = rayBounce.Load(int3(q, 0));
                const float lq = denoiseLuminance(c.rgb);
                light += c.rgb * w;
                m1 += lq * w;
                m2 += c.w * w;
                total += w;
            }
        m1 /= total;
        m2 /= total;
        return float4(light / total, max(m2 - m1 * m1, 0.0) * (kDenoiseHistoryFrames / max(frames, 1.0)));
    }

    // An a-trous round: taps 2^(mode - 11) pixels apart.
    const int step = 1 << clamp(int(mode - 10.5), 0, 3);
    // The variance smoothed over 3 x 3 (a Gaussian) for the light's edge.
    float variance = 0.0;
    [unroll] for (int vy = -1; vy <= 1; ++vy)
        [unroll] for (int vx = -1; vx <= 1; ++vx)
        {
            const int2 q = clamp(p + int2(vx, vy), int2(0, 0), size - 1);
            variance += rayBounce.Load(int3(q, 0)).w * (vx == 0 ? 0.5 : 0.25) * (vy == 0 ? 0.5 : 0.25);
        }
    const float sigma = kDenoiseLuminanceSigma * sqrt(max(variance, 0.0)) + 1e-4;
    const float l = denoiseLuminance(own.rgb);
    const float kernel[2] = {0.5, 0.25};
    float3 light = own.rgb * (kernel[0] * kernel[0]);
    float varianceSum = own.w * (kernel[0] * kernel[0]) * (kernel[0] * kernel[0]);
    float total = kernel[0] * kernel[0];
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            const int2 q = p + int2(x, y) * step;
            if (any(q < 0) || any(q >= size))
                continue;
            float qz;
            float3 qn;
            if (!denoisePoint(q, qz, qn))
                continue;
            const float4 c = rayBounce.Load(int3(q, 0));
            const float w = kernel[abs(x)] * kernel[abs(y)] * denoiseSurfaceWeight(n, z, qn, qz, gradient, float(step) * length(float2(x, y)))
                          * exp(-abs(denoiseLuminance(c.rgb) - l) / sigma);
            if (w <= 0.0)
                continue;
            light += c.rgb * w;
            varianceSum += c.w * w * w;
            total += w;
        }
    return float4(light / total, varianceSum / (total * total));
}
