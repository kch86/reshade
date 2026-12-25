#ifndef LIGHT_TILES_HLSL
#define LIGHT_TILES_HLSL

// remembers which lights reached each 8x8 tile of the screen, so the next frame can pick them more often.
// the tiles only change how often a light gets picked, and its chance is divided out again. so old or wrong tiles, such as
// after the list of lights changed, only cost some noise for a frame
//
// the shader that includes this has to declare g_constants before

#include "RtShared.h"

// one bit for each of the first MAX_TILE_LIGHTS lights
Texture2D<uint4> g_prev_light_tiles : register(t6, space1);
RWTexture2D<uint4> g_light_tiles : register(u8);

// each thread group is a tile
groupshared uint s_tile_lights[MAX_TILE_LIGHTS / 32];

// call this before add_tile_light, outside of any branches
void begin_light_tile(uint group_index)
{
	if (group_index < MAX_TILE_LIGHTS / 32)
		s_tile_lights[group_index] = 0;
	GroupMemoryBarrierWithGroupSync();
}

void add_tile_light(uint light)
{
	if (light < MAX_TILE_LIGHTS)
		InterlockedOr(s_tile_lights[light / 32], 1u << (light % 32));
}

// call this after add_tile_light, outside of any branches
void end_light_tile(uint2 tile, uint group_index)
{
	GroupMemoryBarrierWithGroupSync();
	if (group_index == 0)
		g_light_tiles[tile] = uint4(s_tile_lights[0], s_tile_lights[1], s_tile_lights[2], s_tile_lights[3]);
}

// the lights that reached the surroundings of a surface in the last frame. prev_pos is where the surface was then.
// the random offset hides the borders of the tiles
uint4 get_prev_tile_lights(float3 prev_pos, float2 random, uint2 size)
{
	if ((g_constants.lightSampling & LightSampling_Tiles) == 0)
		return 0;

	const float4 clip = mul(float4(prev_pos, 1.0), g_constants.prevViewProj);
	if (clip.w <= 0.0)
		return 0;

	const float2 pixel = (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * size;
	if (any(pixel < 0.0) || any(pixel >= float2(size)))
		return 0;

	const float2 nearby = clamp(pixel + (random - 0.5) * LIGHT_TILE_SIZE, 0.0, float2(size) - 1.0);
	uint4 lights = g_prev_light_tiles[uint2(nearby) / LIGHT_TILE_SIZE];

	// the list can be shorter now
	for (uint i = 0; i < MAX_TILE_LIGHTS / 32; i++)
	{
		const uint first = i * 32;
		if (g_constants.lightCount <= first)
			lights[i] = 0;
		else if (g_constants.lightCount < first + 32)
			lights[i] &= (1u << (g_constants.lightCount - first)) - 1;
	}
	return lights;
}

#endif
