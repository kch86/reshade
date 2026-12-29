#include "FogShared.h"
#include "Color.h"
#include "Math.h"
#include "Sampling.h"
#include "HeightFog.h"

// filters the fog and adds it to the final image, which the height fog also dims. it's separate from the denoiser, because the fog is
// in front of the surface and doesn't move with it

// the shader is compiled for the height fog and for the volumes. the height fog has more noise, because it takes fewer samples for more
// lights, so it needs a wider filter
#ifndef HEIGHT_FOG
#define HEIGHT_FOG 0
#endif

Texture2D<float4> g_fog : register(t0); // from Fog_march.hlsl or Fog_height.hlsl, can be smaller than the others
Texture2D<float> g_hitDistance : register(t1);
Texture2D<float4> g_prevHistory : register(t2); // a: number of accumulated frames

Texture2D<float> g_prevSurface : register(t3); // the distances that g_prevHistory is for

RWTexture2D<float4> g_history : register(u0);
RWTexture2D<float4> g_target : register(u1);
RWTexture2D<float> g_surface : register(u2);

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

#define GROUP_SIZE 8

#if HEIGHT_FOG
#define FILTER_RADIUS 2

// the fog around the group, so that its pixels don't have to read the same texels over and over
#define MAX_FOG_TILE (GROUP_SIZE + 2 * FILTER_RADIUS)
groupshared float4 s_fog[MAX_FOG_TILE * MAX_FOG_TILE];
groupshared float s_fog_surface[MAX_FOG_TILE * MAX_FOG_TILE]; // distance of the surface behind it
#else
#define FILTER_RADIUS 1
#endif

// the fog that was at this distance in the last frame. a is 0 if there is no history
float4 sample_history(uint2 index, float fog_distance, float surface_distance, float2 size)
{
	if (g_constants.maxHistory == 0.0)
		return 0.0;

	const float2 pixel = float2(index) + 0.5;
	const float3 pos = g_constants.viewPos + get_camera_ray_dir(pixel, size) * fog_distance;

	const float4 clip = mul(float4(pos, 1.0), g_constants.prevViewProj);
	if (clip.w <= 0.0)
		return 0.0;
	float2 prev_pixel = (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * size;
	if (any(prev_pixel < 0.0) || any(prev_pixel >= size))
		return 0.0;

	// don't blur the image while the camera is still
	if (length(prev_pixel - pixel) < 0.05)
		prev_pixel = pixel;

	const int2 base = int2(floor(prev_pixel - 0.5));
	const float2 f = prev_pixel - 0.5 - base;
	float4 sum = 0.0;
	float weight_sum = 0.0;
	for (int i = 0; i < 4; i++)
	{
		const int2 offset = int2(i & 1, i >> 1);
		const float2 weights = lerp(1.0 - f, f, offset);
		if (weights.x * weights.y <= 0.0)
			continue;

		// the fog in front of a car is much darker than the one next to it, which goes on to the wall
		const int2 p = clamp(base + offset, 0, int2(size) - 1);
		const float prev_surface = g_prevSurface[p];
		const float difference = abs(prev_surface - surface_distance) / max(prev_surface, surface_distance);
		const float weight = weights.x * weights.y * saturate(2.0 - 8.0 * difference);

		sum += g_prevHistory[p] * weight;
		weight_sum += weight;
	}
	// it counts less if only some of it fits
	return weight_sum > 0.0 ? sum * float2(1.0 / weight_sum, 1.0).xxxy : 0.0;
}

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)]
void resolve(uint3 tid : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
	uint width, height;
	g_target.GetDimensions(width, height);
	uint2 fog_size;
	g_fog.GetDimensions(fog_size.x, fog_size.y);

	const int scale = int(g_constants.scale);
#if HEIGHT_FOG
	const int tile_size = GROUP_SIZE / scale + 2 * FILTER_RADIUS;
	const int2 tile_start = int2(group_id.xy) * (GROUP_SIZE / scale) - FILTER_RADIUS;
	for (int i = int(group_index); i < tile_size * tile_size; i += GROUP_SIZE * GROUP_SIZE)
	{
		const int2 p = clamp(tile_start + int2(i % tile_size, i / tile_size), 0, int2(fog_size) - 1);
		s_fog[i] = g_fog[p];
		s_fog_surface[i] = get_distance(get_fog_pixel(p, uint2(width, height)));
	}
	GroupMemoryBarrierWithGroupSync();
#endif

	if (tid.x >= width || tid.y >= height)
		return;

	const int2 index = int2(tid.xy);
	const float dist = get_distance(index);

	// neighbors can only have other fog if their surface is at another distance, everything else is noise
	float4 sum = 0.0;
	float4 wide_sum = 0.0;
	float3 square_sum = 0.0;
	float2 distance_sum = 0.0;
	const int2 center = index / scale;
	for (int y = -FILTER_RADIUS; y <= FILTER_RADIUS; y++)
	{
		for (int x = -FILTER_RADIUS; x <= FILTER_RADIUS; x++)
		{
#if HEIGHT_FOG
			const int2 tile_pos = center + int2(x, y) - tile_start;
			const int tile_index = tile_pos.y * tile_size + tile_pos.x;
			const float4 fog = s_fog[tile_index];
			const float fog_surface = s_fog_surface[tile_index];
#else
			const int2 p = clamp(center + int2(x, y), 0, int2(fog_size) - 1);
			const float4 fog = g_fog[p];
			const float fog_surface = get_distance(get_fog_pixel(p, uint2(width, height)));
#endif
			// with smaller fog, it can happen that no neighbor is at this distance. then all of them count the same
			const float weight = exp(-10.0 * abs(fog_surface - dist) / dist) + 1e-6;
			wide_sum += float4(fog.rgb, 1.0) * weight;
			square_sum += fog.rgb * fog.rgb * weight;
			distance_sum += float2(fog.a, 1.0) * get_luminance(fog.rgb) * weight;
			if (max(abs(x), abs(y)) <= 1)
				sum += float4(fog.rgb, 1.0) * weight;
		}
	}
	const float3 mean = sum.rgb / sum.a;
	const float3 wide_mean = wide_sum.rgb / wide_sum.a;
	const float3 deviation = sqrt(max(square_sum / wide_sum.a - wide_mean * wide_mean, 0.0));

	const float4 history = sample_history(tid.xy, distance_sum.y > 0.0 ? distance_sum.x / distance_sum.y : dist, dist, float2(width, height));
	const float3 range = g_constants.historyRange * deviation;
	const float3 clamped = clamp(history.rgb, wide_mean - range, wide_mean + range);

	const float count = clamp(history.a + 1.0, 1.0, max(g_constants.maxHistory, 1.0));
	// more blur while there isn't much history
	const float3 current = lerp(wide_mean, mean, saturate((count - 1.0) / 8.0));
	const float3 random = pcg4d_rng(uint4(tid.xy, g_constants.frameIndex, 0)).xyz;
	const float3 radiance = round_to_half(lerp(clamped, current, 1.0 / count), random);
	g_surface[index] = dist;
	g_history[index] = float4(radiance, count);

	// what is behind the fog gets darker
	float transmittance = 1.0;
	if (HEIGHT_FOG)
	{
		const float3 dir = get_camera_ray_dir(float2(index) + 0.5 + g_constants.jitter, float2(width, height));
		transmittance = exp(-get_optical_depth(g_constants.height, g_constants.viewPos.z, dir.z, dist));
	}
	g_target[index] = float4(g_target[index].rgb * transmittance + radiance, 1.0);
}
