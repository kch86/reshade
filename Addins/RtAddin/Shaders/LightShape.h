#ifndef LIGHT_SHAPE_HLSL
#define LIGHT_SHAPE_HLSL

// how bright a light is in each direction. the shader that includes this has to declare these before:
//   g_light_profiles: Texture2DArray<float> with all profiles of the light db
//   g_texture_sampler: bilinear, any address mode

#include "RtShared.h"

// light from a profile, relative to its brightest direction. it is divided by the cosine to light.dir, because the light of a
// flat surface already has that. see get_texels in ies_profile.cpp
float get_light_profile(RtLight light, float3 dir)
{
	// nothing shines backwards
	if (dot(dir, light.dir) <= 0.0)
		return 0.0;

	// the square root gives most of the texels to the center, where headlights have a sharp edge
	const float2 sines = float2(dot(dir, light.axis), dot(dir, cross(light.dir, light.axis)));
	const float2 pos = sign(sines) * sqrt(abs(sines));
	// from the center of the first texel to the center of the last one
	const float2 uv = 0.5 + pos * (0.5 - 0.5 / LIGHT_PROFILE_SIZE);
	return g_light_profiles.SampleLevel(g_texture_sampler, float3(uv, light.profile - 1), 0.0);
}

// brightness in a direction, relative to a flat surface that shines evenly. the caller still has to add the cosine to light.dir.
// a spot light is 1 inside of the inner angle, and 0 outside of the outer angle
float get_spot_falloff(RtLight light, float3 dir)
{
	if (light.profile != 0)
		return get_light_profile(light, dir);
	return pow2(smoothstep(light.cos_outer, light.cos_inner, dot(dir, light.dir)));
}

#endif
