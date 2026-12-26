#include "FogShared.h"
#include "Color.h"
#include "Math.h"
#include "Sampling.h"

// filters the fog and adds it to the final image. it's separate from the denoiser, because the fog is in front of the surface and
// doesn't move with it

Texture2D<float4> g_fog : register(t0); // from Fog_march.hlsl
Texture2D<float> g_hitDistance : register(t1);
Texture2D<float4> g_prevHistory : register(t2); // a: number of accumulated frames

RWTexture2D<float4> g_history : register(u0);
RWTexture2D<float4> g_target : register(u1);

cbuffer constants : register(b0)
{
	FogConstants g_constants;
}

#define BACKGROUND_DISTANCE 1e4

float get_distance(int2 index)
{
	const float hit_distance = g_hitDistance[index];
	return hit_distance < 0.0 ? BACKGROUND_DISTANCE : hit_distance;
}

// the fog that was at this distance in the last frame. a is 0 if there is no history
float4 sample_history(uint2 index, float dist, float2 size)
{
	if (g_constants.reset)
		return 0.0;

	const float2 pixel = float2(index) + 0.5;
	const float2 d = (pixel / size) * 2.0 - 1.0;
	const float4 far_pos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.invViewProj);
	const float3 pos = g_constants.viewPos + normalize(far_pos.xyz / far_pos.w - g_constants.viewPos) * dist;

	const float4 clip = mul(float4(pos, 1.0), g_constants.prevViewProj);
	if (clip.w <= 0.0)
		return 0.0;
	const float2 prev_pixel = (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * size;
	if (any(prev_pixel < 0.0) || any(prev_pixel >= size))
		return 0.0;

	// don't blur the image while the camera is still
	if (length(prev_pixel - pixel) < 0.05)
		return g_prevHistory[index];

	const float2 base = floor(prev_pixel - 0.5);
	const float2 f = prev_pixel - 0.5 - base;
	const int2 p0 = clamp(int2(base), 0, int2(size) - 1);
	const int2 p1 = clamp(int2(base) + 1, 0, int2(size) - 1);
	return lerp(
		lerp(g_prevHistory[p0], g_prevHistory[int2(p1.x, p0.y)], f.x),
		lerp(g_prevHistory[int2(p0.x, p1.y)], g_prevHistory[p1], f.x), f.y);
}

[numthreads(8, 8, 1)]
void resolve(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_target.GetDimensions(width, height);
	if (tid.x >= width || tid.y >= height)
		return;

	const int2 index = int2(tid.xy);
	const float dist = get_distance(index);

	// neighbors can only have other fog if their surface is at another distance, everything else is noise
	float4 sum = 0.0;
	float3 square_sum = 0.0;
	float weight_sum = 0.0;
	float fog_distance = 0.0;
	float fog_distance_weight = 0.0;
	for (int y = -1; y <= 1; y++)
	{
		for (int x = -1; x <= 1; x++)
		{
			const int2 p = clamp(index + int2(x, y), 0, int2(width, height) - 1);
			const float4 fog = g_fog[p];
			const float weight = exp(-10.0 * abs(get_distance(p) - dist) / dist);
			sum.rgb += fog.rgb * weight;
			square_sum += fog.rgb * fog.rgb * weight;
			weight_sum += weight;

			const float light = get_luminance(fog.rgb) * weight;
			fog_distance += fog.a * light;
			fog_distance_weight += light;
		}
	}
	const float3 mean = sum.rgb / weight_sum;
	const float3 deviation = sqrt(max(square_sum / weight_sum - mean * mean, 0.0));

	const float4 history = sample_history(tid.xy, fog_distance_weight > 0.0 ? fog_distance / fog_distance_weight : dist, float2(width, height));

	// drops old light, such as where a car just drove into the fog
	const float3 clamped = clamp(history.rgb, mean - deviation, mean + deviation);

	const float count = min(history.a + 1.0, g_constants.maxHistory);
	const float3 random = pcg4d_rng(uint4(tid.xy, g_constants.frameIndex, 0)).xyz;
	const float3 radiance = round_to_half(lerp(clamped, mean, 1.0 / count), random);
	g_history[index] = float4(radiance, count);

	g_target[index] = float4(g_target[index].rgb + radiance, 1.0);
}
