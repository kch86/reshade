#include "FogShared.h"
#include "Color.h"
#include "Math.h"
#include "Sampling.h"
#include "HeightFog.h"

// filters the fog and adds it to the final image, which the height fog also dims. it's separate from the denoiser, because the fog is
// in front of the surface and doesn't move with it

Texture2D<float4> g_fog : register(t0); // from Fog_march.hlsl or Fog_height.hlsl, can be smaller than the others
Texture2D<float> g_hitDistance : register(t1);
Texture2D<float4> g_prevHistory : register(t2); // a: number of accumulated frames

RWTexture2D<float4> g_history : register(u0);
RWTexture2D<float4> g_target : register(u1);

cbuffer constants : register(b0)
{
	FogConstants g_constants;
}

#include "FogMarch.h"

float get_distance(int2 index)
{
	const float hit_distance = g_hitDistance[index];
	return hit_distance < 0.0 ? FOG_BACKGROUND_DISTANCE : hit_distance;
}

// the fog around the group, so that its pixels don't have to read the same texels over and over
#define GROUP_SIZE 8
#define FOG_BORDER 2
#define MAX_FOG_TILE (GROUP_SIZE + 2 * FOG_BORDER)
groupshared float4 s_fog[MAX_FOG_TILE * MAX_FOG_TILE];
groupshared float s_fog_surface[MAX_FOG_TILE * MAX_FOG_TILE]; // distance of the surface behind it
groupshared float3 s_tile_mean;
groupshared float3 s_tile_deviation;

// the fog that was at this distance in the last frame. a is 0 if there is no history
float4 sample_history(uint2 index, float dist, float2 size)
{
	if (g_constants.reset)
		return 0.0;

	const float2 pixel = float2(index) + 0.5;
	const float3 pos = g_constants.viewPos + get_camera_ray_dir(pixel, size) * dist;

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

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)]
void resolve(uint3 tid : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
	uint width, height;
	g_target.GetDimensions(width, height);
	uint2 fog_size;
	g_fog.GetDimensions(fog_size.x, fog_size.y);

	const int scale = int(g_constants.scale);
	const int tile_size = GROUP_SIZE / scale + 2 * FOG_BORDER;
	const int2 tile_start = int2(group_id.xy) * (GROUP_SIZE / scale) - FOG_BORDER;
	for (int i = int(group_index); i < tile_size * tile_size; i += GROUP_SIZE * GROUP_SIZE)
	{
		const int2 p = clamp(tile_start + int2(i % tile_size, i / tile_size), 0, int2(fog_size) - 1);
		s_fog[i] = g_fog[p];
		s_fog_surface[i] = get_distance(get_fog_pixel(p, uint2(width, height)));
	}
	GroupMemoryBarrierWithGroupSync();

	// most pixels of a frame get little light and a few get a lot, so it takes many of them to tell old light from noise
	if (group_index == 0)
	{
		const int count = tile_size * tile_size;
		float3 tile_sum = 0.0;
		float3 tile_square_sum = 0.0;
		for (int j = 0; j < count; j++)
		{
			tile_sum += s_fog[j].rgb;
			tile_square_sum += s_fog[j].rgb * s_fog[j].rgb;
		}
		s_tile_mean = tile_sum / count;
		s_tile_deviation = sqrt(max(tile_square_sum / count - s_tile_mean * s_tile_mean, 0.0));
	}
	GroupMemoryBarrierWithGroupSync();

	if (tid.x >= width || tid.y >= height)
		return;

	const int2 index = int2(tid.xy);
	const float dist = get_distance(index);

	// neighbors can only have other fog if their surface is at another distance, everything else is noise
	float4 sum = 0.0;
	float fog_distance = 0.0;
	float fog_distance_weight = 0.0;
	const int2 center = index / scale - tile_start;
	for (int y = -1; y <= 1; y++)
	{
		for (int x = -1; x <= 1; x++)
		{
			const int p = (center.y + y) * tile_size + center.x + x;
			const float4 fog = s_fog[p];
			// with smaller fog, it can happen that no neighbor is at this distance. then all of them count the same
			const float weight = exp(-10.0 * abs(s_fog_surface[p] - dist) / dist) + 1e-6;
			sum += float4(fog.rgb, 1.0) * weight;

			const float light = get_luminance(fog.rgb) * weight;
			fog_distance += fog.a * light;
			fog_distance_weight += light;
		}
	}
	const float3 mean = sum.rgb / sum.a;

	const float4 history = sample_history(tid.xy, fog_distance_weight > 0.0 ? fog_distance / fog_distance_weight : dist, float2(width, height));

	// drops old light, such as where a car just drove into the fog. a wider range leaves trails, a narrower one also drops noise,
	// which makes the fog darker and blotchy
	const float3 range = 0.5 * s_tile_deviation;
	const float3 clamped = clamp(history.rgb, min(mean, s_tile_mean) - range, max(mean, s_tile_mean) + range);

	const float count = min(history.a + 1.0, g_constants.maxHistory);
	const float3 random = pcg4d_rng(uint4(tid.xy, g_constants.frameIndex, 0)).xyz;
	const float3 radiance = round_to_half(lerp(clamped, mean, 1.0 / count), random);
	g_history[index] = float4(radiance, count);

	// what is behind the fog gets darker
	float transmittance = 1.0;
	if (g_constants.height.density > 0.0)
	{
		const float3 dir = get_camera_ray_dir(float2(index) + 0.5 + g_constants.jitter, float2(width, height));
		transmittance = exp(-get_optical_depth(g_constants.height, g_constants.viewPos.z, dir.z, dist));
	}
	g_target[index] = float4(g_target[index].rgb * transmittance + radiance, 1.0);
}
