#include "FogShared.h"
#include "Color.h"
#include "Material.h"
#include "Sampling.h"
#include "Raytracing.h"
#include "HeightFog.h"
#include "Sky.h"

// light that the height fog scatters towards the camera, in front of the first surface. all lights that the path tracer samples
// shine on it, and so do the sky and some emissive meshes that only glow there.
// light that is scattered more than once is missing

RaytracingAccelerationStructure g_rtScene : register(t0, space0);

StructuredBuffer<RtLight> g_lights : register(t0, space1);
StructuredBuffer<RtMeshLight> g_mesh_lights : register(t1, space1);
StructuredBuffer<RtLightTriangle> g_light_triangles : register(t2, space1);
Texture2DArray<float> g_light_profiles : register(t3, space1);
Texture2D<float> g_hitDistance : register(t4, space1); // see TraceOutput_HitDistance
Texture2D<float3> g_sky : register(t5, space1);

SamplerState g_texture_sampler : register(s0);

RWTexture2D<float4> g_fog : register(u0); // a: average distance of the light from the camera, 0 if there is none

cbuffer constants : register(b0)
{
	FogConstants g_constants;
}

#include "LightIes.h"
#include "LightPoint.h"
#include "FogMarch.h"

// each candidate is a random light and a random position on the camera ray
#define FOG_CANDIDATES 12
// how many of them are kept, by how much light they add without shadows. they get a shadow ray each
#define FOG_SAMPLES 2

#define GROUP_SIZE 8

// how much light each light adds to the group, more or less. it only decides how often a light gets picked.
// turned into the sum of all lights up to this one, so that a light can be found with a binary search. the sky comes last
groupshared float s_light_sums[MAX_FOG_LIGHTS + 1];
groupshared uint s_max_distance; // bits of the float. positive floats have the same order as their bits

uint get_light_count()
{
	return min(g_constants.lightCount, MAX_FOG_LIGHTS);
}

float3 get_sky(float3 dir)
{
	// the ground is usually only drawn close to the camera, so don't let any light through where it is missing
	if (dir.z < 0.0)
		return 0.0;
	if (!g_constants.hasSky)
		return g_constants.skyColor;

	float2 size;
	g_sky.GetDimensions(size.x, size.y);
	return g_sky.SampleLevel(g_texture_sampler, get_sky_uv(dir, size), 0.0) * g_constants.skyColor;
}

// light that gets through the fog
float get_transmittance(float3 pos, float3 dir, float t)
{
	return exp(-get_optical_depth(g_constants.height, pos.z, dir.z, t));
}

// picks distances by the angle that they are seen at from a point next to the ray, so most of them are close to the point.
// that cancels out the inverse square falloff of its light, which would be very noisy.
// "Importance Sampling Techniques for Path Tracing in Participating Media", Kulla and Fajardo 2012
struct AngularSegment
{
	float closest_t; // where the ray is closest to the point
	float scale; // distance at that point
	float2 range; // part of the ray that the light shines on
	float2 angles; // from the point to both ends of it

	void init(float3 point_pos, float3 dir, float2 lit_range, float min_scale)
	{
		const float3 from_point = g_constants.viewPos - point_pos;
		closest_t = -dot(from_point, dir);
		// more precise than subtracting the squares, for points that are far away
		scale = max(length(from_point + dir * closest_t), min_scale);
		range = lit_range;
		angles = atan((range - closest_t) / scale);
	}

	float get_t(float random)
	{
		return clamp(closest_t + scale * tan(lerp(angles.x, angles.y, random)), range.x, range.y);
	}

	// what the inverse square of the distance to the point is divided by after picking a distance: 1 / (chance * distance^2)
	float get_weight()
	{
		return (angles.y - angles.x) / scale;
	}
};

// part of a camera ray that is in front of a light, as distances from the camera. y isn't larger than x if there is none
float2 get_range_in_front(RtLight light, float3 dir, float max_t)
{
	float2 range = float2(0.0, max_t);
	if (light.type != Light_Disc && light.type != Light_Rect)
		return range;

	const float start = dot(g_constants.viewPos - light.pos, light.dir);
	const float slope = dot(dir, light.dir);
	if (abs(slope) < 1e-5)
		return start > 0.0 ? range : 0.0;

	const float t = -start / slope;
	if (slope > 0.0)
		range.x = max(t, 0.0);
	else
		range.y = min(t, max_t);
	return range;
}

// see s_light_sums. dir is in the middle of the group, and max_t is the most of all of its pixels
float estimate_light(RtLight light, float3 dir, float max_t)
{
	const float scattered = 1.0 - get_transmittance(g_constants.viewPos, dir, max_t);
	if (light.type == Light_Sun)
		return get_luminance(light.color * light.fog_scale) * get_phase(g_constants.height, dot(light.dir, dir)) * scattered;

	float2 range = get_range_in_front(light, dir, max_t);
	if (range.x >= range.y)
		range = float2(0.0, max_t); // other pixels can still have a part in front of it

	AngularSegment segment;
	segment.init(light.pos, dir, range, 0.05 + 0.5 * max(light.radius, light.half_length));

	// a wrong estimate makes the fog noisy, because the lights that it favors take the samples of the others.
	// the beam of a headlight is so narrow that fewer steps can miss it
	uint steps = 8;
	if (light.type == Light_Disc && light.profile != 0)
		steps = 16;
	float sum = 0.0;
	for (uint i = 0; i < steps; i++)
	{
		const float t = segment.get_t((i + 0.5) / steps);
		const float3 pos = g_constants.viewPos + dir * t;
		const float3 to_light = normalize(light.pos - pos);

		float brightness = 0.5; // of a mesh, the other half is the back of it
		if (light.type != Light_Mesh)
			brightness = saturate(-dot(to_light, light.dir)) * get_spot_falloff(light, -to_light);
		// other pixels or steps can be inside of the light when this one isn't. more than this takes too many samples from other lights
		sum += (brightness + 0.02) * get_phase(g_constants.height, dot(to_light, dir)) *
			get_fog_density(g_constants.height, pos.z) * get_transmittance(g_constants.viewPos, dir, t);
	}

	// the brightness of the texture isn't known here
	const float intensity = get_luminance(light.color * light.fog_scale) * (light.type == Light_Mesh ? 0.5 * light.area : 1.0);
	return intensity * segment.get_weight() * sum / steps;
}

float estimate_sky(float3 dir, float max_t)
{
	const float scattered = 1.0 - get_transmittance(g_constants.viewPos, dir, max_t);
	return get_luminance(get_sky(normalize(float3(dir.xy, 0.5)))) * scattered;
}

struct FogCandidate
{
	float3 radiance; // without shadows, already divided by the chance of the distance
	float t; // from the camera
	float3 light_dir;
	float light_t;
};

FogCandidate get_candidate(uint index, float distance_random, float2 light_random, float3 dir, float max_t)
{
	const HeightFog fog = g_constants.height;
	FogCandidate candidate = (FogCandidate)0;

	const bool is_sky = index >= get_light_count();
	RtLight light = (RtLight)0;
	if (!is_sky)
		light = g_lights[index];

	if (is_sky || light.type == Light_Sun)
	{
		// the light is the same everywhere, so pick the distance by how much the fog scatters there. that cancels out
		const float scattered = 1.0 - get_transmittance(g_constants.viewPos, dir, max_t);
		const float depth = -log(1.0 - min(distance_random, 0.9999) * scattered);
		candidate.t = clamp(get_distance_at_depth(fog, g_constants.viewPos.z, dir.z, depth), 0.0, max_t);
		candidate.light_t = FOG_BACKGROUND_DISTANCE;
		if (is_sky)
		{
			candidate.light_dir = sample_phase(fog, dir, light_random);
			candidate.radiance = get_sky(candidate.light_dir) * scattered;
		}
		else
		{
			candidate.light_dir = normalize(light.dir + sample_disc(light, light_random));
			candidate.radiance = light.color * light.fog_scale * get_phase(fog, dot(light.dir, dir)) * scattered;
		}
	}
	else
	{
		// pick the point on the light first, then a distance around that point
		LightPoint light_point = (LightPoint)0;
		float3 color = light.color;
		if (light.type == Light_Mesh)
		{
			light_point = sample_mesh(light, light_random);
			color *= light_point.emission * light_point.triangle_area;
		}
		else if (light.type == Light_Rect)
		{
			light_point.pos = sample_rect(light, light_random);
			color = get_rect_color(light, light_point.pos);
		}
		else
		{
			light_point.pos = light.pos + sample_disc(light, light_random);
		}

		const float2 range = get_range_in_front(light, dir, max_t);
		if (range.x >= range.y)
			return candidate; // no light

		AngularSegment segment;
		segment.init(light_point.pos, dir, range, 0.01);
		candidate.t = segment.get_t(distance_random);
		const float3 pos = g_constants.viewPos + dir * candidate.t;

		const float3 to_light = light_point.pos - pos;
		candidate.light_t = max(length(to_light), 1e-3);
		candidate.light_dir = to_light / candidate.light_t;

		float brightness;
		if (light.type == Light_Mesh)
		{
			// same as in get_light: the winding isn't known, the shadow ray sorts it out. it stops right in front of the mesh
			brightness = abs(dot(candidate.light_dir, light_point.normal));
			candidate.light_t *= 0.998;
		}
		else
		{
			// a profile is for the lamp as a whole
			const float3 shape_dir = light.type == Light_Disc && light.profile != 0 ? normalize(pos - light.pos) : -candidate.light_dir;
			brightness = saturate(-dot(candidate.light_dir, light.dir)) * get_spot_falloff(light, shape_dir);
		}
		candidate.radiance = color * light.fog_scale * brightness * segment.get_weight() * get_phase(fog, dot(candidate.light_dir, dir)) *
			get_fog_density(fog, pos.z) * get_transmittance(g_constants.viewPos, dir, candidate.t);
	}

	// the light goes through the fog on its way there too
	candidate.radiance *= fog.color * get_transmittance(g_constants.viewPos + dir * candidate.t, candidate.light_dir, candidate.light_t);
	return candidate;
}

bool light_ray_is_free(float3 pos, float3 dir, float t)
{
	RayDesc ray;
	ray.Origin = pos;
	ray.TMin = 1e-3;
	ray.TMax = max(t, 2e-3);
	ray.Direction = dir;

	// only solid objects. cutouts would need their textures, and shadows of a fence wouldn't show up in the fog anyway
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline(g_rtScene, 0, InstanceMask_opaque, ray);
	query.Proceed();
	return query.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

float4 march_ray(uint2 index, float3 dir, float max_t)
{
	const uint light_count = get_light_count();
	const float total_weight = s_light_sums[light_count];
	if (!(total_weight > 0.0))
		return 0.0;

	const float jitter = get_jitter(index);
	uint2 seed = index + uint2(0, g_constants.frameIndex * 8192);

	float3 radiance = 0.0;
	float distance_sum = 0.0;
	for (uint s = 0; s < FOG_SAMPLES; s++)
	{
		// resampled importance sampling, same as LightReservoir in SceneLights.h
		FogCandidate kept = (FogCandidate)0;
		float kept_target = 0.0;
		float weight_sum = 0.0;
		float pick_random = pcg2d_rng(seed).x;

		for (uint c = s; c < FOG_CANDIDATES; c += FOG_SAMPLES)
		{
			// evenly spaced over the sum of all weights
			const float position = (c + jitter) / FOG_CANDIDATES * total_weight;
			uint light = 0;
			uint end = light_count;
			while (light < end)
			{
				const uint middle = (light + end) / 2;
				if (s_light_sums[middle] > position)
					end = middle;
				else
					light = middle + 1;
			}
			const float start = light > 0 ? s_light_sums[light - 1] : 0.0;
			const float weight = s_light_sums[light] - start;
			if (!(weight > 0.0))
				continue;

			// what is left of the random number is even again. it spreads the distances of a single light
			const float2 light_random = pcg2d_rng(seed);
			const FogCandidate candidate = get_candidate(light, saturate((position - start) / weight), light_random, dir, max_t);
			const float target = get_luminance(candidate.radiance);
			if (!(target > 0.0))
				continue;

			const float candidate_weight = target * total_weight / weight;
			weight_sum += candidate_weight;
			const float probability = candidate_weight / weight_sum;
			if (pick_random < probability)
			{
				kept = candidate;
				kept_target = target;
				pick_random /= probability;
			}
			else
			{
				pick_random = (pick_random - probability) / (1.0 - probability);
			}
		}

		if (kept_target > 0.0 && (!g_constants.shadows || light_ray_is_free(g_constants.viewPos + dir * kept.t, kept.light_dir, kept.light_t)))
		{
			// each sample only has its own candidates, and together they cover everything
			const float luminance = weight_sum / FOG_CANDIDATES;
			radiance += kept.radiance * (luminance / kept_target);
			distance_sum += luminance * kept.t;
		}
	}

	const float luminance = get_luminance(radiance);
	return float4(radiance, luminance > 0.0 ? distance_sum / luminance : 0.0);
}

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)]
void march(uint3 tid : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
	uint width, height;
	g_hitDistance.GetDimensions(width, height);
	const float2 size = float2(width, height);

	// a different pixel of each block in every frame
	const uint2 index = get_fog_pixel(tid.xy, uint2(width, height));
	const float hit_distance = g_hitDistance[index];
	const float max_t = hit_distance < 0.0 ? FOG_BACKGROUND_DISTANCE : hit_distance;

	if (group_index == 0)
		s_max_distance = 0;
	GroupMemoryBarrierWithGroupSync();
	InterlockedMax(s_max_distance, asuint(max_t));
	GroupMemoryBarrierWithGroupSync();

	// the lights of the group, so that their number hardly matters for the cost of a pixel
	const uint light_count = get_light_count();
	const float group_max_t = asfloat(s_max_distance);
	const float3 group_dir = get_camera_ray_dir(min((float2(group_id.xy) + 0.5) * GROUP_SIZE * g_constants.scale, size), size);
	for (uint i = group_index; i <= light_count; i += GROUP_SIZE * GROUP_SIZE)
	{
		if (i < light_count)
			s_light_sums[i] = estimate_light(g_lights[i], group_dir, group_max_t);
		else
			s_light_sums[i] = estimate_sky(group_dir, group_max_t);
	}
	GroupMemoryBarrierWithGroupSync();
	if (group_index == 0)
	{
		for (uint light = 1; light <= light_count; light++)
			s_light_sums[light] += s_light_sums[light - 1];
	}
	GroupMemoryBarrierWithGroupSync();

	uint2 fog_size;
	g_fog.GetDimensions(fog_size.x, fog_size.y);
	if (any(tid.xy >= fog_size))
		return;

	const float3 dir = get_camera_ray_dir(float2(index) + 0.5 + g_constants.jitter, size);
	g_fog[tid.xy] = march_ray(tid.xy, dir, max_t);
}
