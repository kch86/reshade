#ifndef FOG_MARCH_HLSL
#define FOG_MARCH_HLSL

// for the shaders of the fog. they have to declare g_constants before

float3 get_camera_ray_dir(float2 pixel, float2 size)
{
	const float2 d = (pixel / size) * 2.0 - 1.0;
	const float4 worldpos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.invViewProj);
	return normalize(worldpos.xyz / worldpos.w);
}

// noise that differs as much as possible between neighbors, which makes the 3x3 filter of Fog_resolve.hlsl work well.
// "Next Generation Post Processing in Call of Duty: Advanced Warfare", Jimenez 2014
float get_jitter(uint2 index)
{
	const float2 pixel = float2(index) + 5.588238 * float(g_constants.frameIndex % 64);
	return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// the pixel of the screen that a pixel of the marched fog belongs to. it takes turns if there are several
uint2 get_fog_pixel(uint2 fog_index, uint2 size)
{
	const uint turn = g_constants.frameIndex % 4;
	const uint2 offset = uint2(turn & 1, (turn & 1) ^ (turn >> 1));
	return min(fog_index * g_constants.scale + min(offset, g_constants.scale - 1), size - 1);
}

#endif
