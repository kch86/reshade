#ifndef HEIGHT_FOG_HLSL
#define HEIGHT_FOG_HLSL

// math of the height fog. the density is density * exp(-(z - height) / falloff)

#include "FogShared.h"
#include "Math.h"

#define FOG_BACKGROUND_DISTANCE 1e4 // of pixels where nothing was hit

float get_fog_density(HeightFog fog, float z)
{
	return fog.density * exp(min((fog.height - z) / fog.falloff, 20.0));
}

// density summed up along a ray, from z at its start. the light that is left after it is exp(-depth)
float get_optical_depth(HeightFog fog, float z, float dir_z, float t)
{
	const float start = get_fog_density(fog, z);
	const float slope = dir_z / fog.falloff;
	const float x = slope * t;
	// the exact version loses its precision for flat rays
	if (abs(x) < 1e-2)
		return start * t * (1.0 - 0.5 * x);
	return start * (1.0 - exp(min(-x, 60.0))) / slope;
}

// the inverse: how far the ray gets until it has this optical depth
float get_distance_at_depth(HeightFog fog, float z, float dir_z, float depth)
{
	const float straight = depth / max(get_fog_density(fog, z), 1e-20);
	const float x = straight * dir_z / fog.falloff;
	if (abs(x) < 1e-2)
		return straight * (1.0 + 0.5 * x);
	return -straight * log(max(1.0 - x, 1e-20)) / x;
}

// "Diffuse radiation in the galaxy", Henyey and Greenstein 1941. g is the average cosine: 1 is straight on, 0 is the same in all
// directions, -1 is straight back
float get_henyey_greenstein(float g, float cos_angle)
{
	const float base = max(1.0 + g * g - 2.0 * g * cos_angle, 1e-4);
	return (1.0 - g * g) / (4.0 * M_PI * base * sqrt(base));
}

// how much of the scattered light goes into a direction, per steradian. cos_angle is between the ways of the light before and after.
// drops of water scatter most of it forward, and a bit back
float get_phase(HeightFog fog, float cos_angle)
{
	return lerp(get_henyey_greenstein(fog.forward, cos_angle), get_henyey_greenstein(fog.back, cos_angle), fog.back_share);
}

// a random direction, picked by the phase function
float3 sample_phase(HeightFog fog, float3 dir, float2 random)
{
	const bool is_back = random.x < fog.back_share;
	random.x = saturate(is_back ? random.x / fog.back_share : (random.x - fog.back_share) / max(1.0 - fog.back_share, 1e-6));
	const float g = is_back ? fog.back : fog.forward;

	float cos_angle = 1.0 - 2.0 * random.x;
	if (abs(g) > 1e-3)
	{
		const float s = (1.0 - g * g) / (1.0 - g + 2.0 * g * random.x);
		cos_angle = clamp((1.0 + g * g - s * s) / (2.0 * g), -1.0, 1.0);
	}

	const float2 circle = sample_disk(float2(1.0, random.y)) * sqrt(1.0 - cos_angle * cos_angle);
	const float3x3 basis = create_basis_fast(dir);
	return basis[0] * circle.x + basis[1] * circle.y + dir * cos_angle;
}

#endif
