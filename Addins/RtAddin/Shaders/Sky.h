#ifndef SKY_HLSL
#define SKY_HLSL

#include "Math.h"

// the sky texture is a lat/long map of the upper half. u goes around z, v from the horizon to straight up

float2 get_sky_uv(float3 dir, float2 size)
{
	const float2 uv = float2(atan2(dir.y, dir.x) / (2.0 * M_PI), asin(clamp(dir.z, -1.0, 1.0)) / (0.5 * M_PI));
	// u wraps around, but the horizon must not blend with the top. everything below the horizon gets the color of the horizon
	return float2(uv.x, clamp(uv.y, 0.5 / size.y, 1.0 - 0.5 / size.y));
}

float3 get_sky_dir(float2 uv)
{
	const float azimuth = uv.x * 2.0 * M_PI;
	const float elevation = uv.y * 0.5 * M_PI;
	return float3(cos(azimuth) * cos(elevation), sin(azimuth) * cos(elevation), sin(elevation));
}

#endif
