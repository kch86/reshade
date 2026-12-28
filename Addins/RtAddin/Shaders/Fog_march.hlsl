#include "FogShared.h"
#include "Color.h"
#include "Material.h"
#include "Sampling.h"
#include "Raytracing.h"

// light that the fog around the lights scatters towards the camera, in front of the first surface. 4 samples are shared by all
// cones and boxes that a pixel looks through. they have a shadow ray each if the light has fog_shadows, see lightdb.json

RaytracingAccelerationStructure g_rtScene : register(t0, space0);

StructuredBuffer<RtFogVolume> g_volumes : register(t0, space1);
Texture2D<float> g_hitDistance : register(t1, space1); // see TraceOutput_HitDistance
Texture2DArray<float> g_light_profiles : register(t2, space1);

SamplerState g_texture_sampler : register(s0);

RWTexture2D<float4> g_fog : register(u0); // a: average distance of the light from the camera, 0 if there is none

cbuffer constants : register(b0)
{
	FogConstants g_constants;
}

#include "LightIes.h"

#define FOG_SAMPLES 4

float3 get_camera_ray_dir(float2 pixel, float2 size)
{
	const float2 d = (pixel / size) * 2.0 - 1.0;
	const float4 worldpos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.invViewProj);
	return normalize(worldpos.xyz / worldpos.w);
}

// the part of a ray that is inside of the fog of a light. most of the samples are close to the light, which cancels out its
// falloff with the distance. that would be very noisy there.
// for a cone, they are spaced by the angle that they are seen at from the apex, because the falloff is the inverse square:
// "Importance Sampling Techniques for Path Tracing in Participating Media", Kulla and Fajardo 2012
// the light of a tube falls off with the inverse distance, so the angle becomes a hyperbolic one
struct FogSegment
{
	float closest_t; // where the ray is closest to the light
	float scale; // distance at that point. for a tube, it's divided by the sine between the tube and the ray
	float2 angles; // from the closest point to both ends
	float weight; // light of the segment if it was equally bright in all directions, 0 if the ray misses the fog
	bool is_tube;

	float get_t(float random)
	{
		const float angle = lerp(angles.x, angles.y, random);
		return closest_t + scale * (is_tube ? sinh(angle) : tan(angle));
	}
};

FogSegment intersect_cone(RtFogVolume cone, float3 dir, float max_t)
{
	FogSegment segment = (FogSegment)0;

	const float3 from_apex = g_constants.viewPos - cone.apex;
	const float along = dot(from_apex, cone.light.dir);
	const float slope = dot(dir, cone.light.dir);

	// between the lamp and the end of the fog
	const float safe_slope = abs(slope) > 1e-6 ? slope : 1e-6;
	const float2 planes = (float2(cone.lamp_distance, cone.end_distance) - along) / safe_slope;
	float2 range = float2(max(min(planes.x, planes.y), 0.0), min(max(planes.x, planes.y), max_t));
	if (range.x >= range.y)
		return segment;

	// inside of the cone where a * t^2 + 2 * b * t + c >= 0. the planes already cut off its mirror image behind the apex
	const float cos2 = cone.light.cos_outer * cone.light.cos_outer;
	const float b_closest = dot(from_apex, dir);
	const float distance2 = dot(from_apex, from_apex);
	float a = slope * slope - cos2;
	const float b = slope * along - cos2 * b_closest;
	const float c = along * along - cos2 * distance2;
	const float discriminant = b * b - a * c;
	if (abs(a) < 1e-6)
		a = a < 0.0 ? -1e-6 : 1e-6;
	if (discriminant <= 0.0)
	{
		if (a < 0.0)
			return segment;
	}
	else
	{
		const float q = -(b + (b < 0.0 ? -1.0 : 1.0) * sqrt(discriminant));
		const float2 roots = float2(q / a, c / (q != 0.0 ? q : 1e-12));
		const float first = min(roots.x, roots.y);
		const float last = max(roots.x, roots.y);
		if (a < 0.0)
			range = float2(max(range.x, first), min(range.y, last)); // goes in and out through the side
		else if (slope > 0.0)
			range.x = max(range.x, last); // follows the light and never leaves through the side
		else
			range.y = min(range.y, first);
		if (range.x >= range.y)
			return segment;
	}

	segment.closest_t = -b_closest;
	segment.scale = sqrt(max(distance2 - b_closest * b_closest, 1e-4));
	segment.angles = atan((range - segment.closest_t) / segment.scale);
	segment.weight = get_luminance(cone.scattering) * (segment.angles.y - segment.angles.x) / segment.scale;
	return segment;
}

// x is along the tube
float3 to_tube_space(RtLight light, float3 v)
{
	return float3(dot(v, light.axis), dot(v, light.dir), dot(v, cross(light.dir, light.axis)));
}

float2 asinh2(float2 x)
{
	return sign(x) * log(abs(x) + sqrt(x * x + 1.0));
}

FogSegment intersect_box(RtFogVolume box, float3 world_dir, float max_t)
{
	FogSegment segment = (FogSegment)0;
	segment.is_tube = true;

	const float3 pos = to_tube_space(box.light, g_constants.viewPos - box.light.pos);
	const float3 dir = to_tube_space(box.light, world_dir);

	const float3 size = box.end_distance + float3(box.light.half_length, 0.0, 0.0);
	const float3 inv_dir = 1.0 / select(abs(dir) > 1e-6, dir, 1e-6);
	const float3 t0 = (-size - pos) * inv_dir;
	const float3 t1 = (size - pos) * inv_dir;
	const float3 near = min(t0, t1);
	const float3 far = max(t0, t1);
	const float2 range = float2(max(max(near.x, near.y), max(near.z, 0.0)), min(min(far.x, far.y), min(far.z, max_t)));
	if (range.x >= range.y)
		return segment;

	// seen along the tube, it's a point, and the ray gets shorter by this
	const float sine = sqrt(max(dot(dir.yz, dir.yz), 1e-6));
	segment.closest_t = -dot(pos.yz, dir.yz) / pow2(sine);
	segment.scale = max(length(pos.yz + dir.yz * segment.closest_t), box.light.half_width) / sine;
	segment.angles = asinh2((range - segment.closest_t) / segment.scale);
	// 2 is the most that get_tube_sines can give
	segment.weight = get_luminance(box.scattering) * 2.0 * (segment.angles.y - segment.angles.x) / sine;
	return segment;
}

FogSegment intersect_fog(RtFogVolume volume, float3 dir, float max_t)
{
	if (volume.light.type == Light_Rect)
		return intersect_box(volume, dir, max_t);
	return intersect_cone(volume, dir, max_t);
}

// how bright the light is at a point in the cone, without shadows and the inverse square falloff
float get_cone_falloff(RtFogVolume cone, float3 from_apex)
{
	const float along = dot(from_apex, cone.light.dir);
	const float3 dir = from_apex / max(length(from_apex), 1e-6);
	const float side = get_spot_falloff(cone.light, dir) * saturate(dot(dir, cone.light.dir));
	const float end = pow2(1.0 - pow2(saturate((along - cone.lamp_distance) / (cone.end_distance - cone.lamp_distance))));
	return side * end;
}

// sines of the angles that both ends of the tube are seen at from a point. their difference is the light of the whole tube,
// relative to an endless one that has 2. each part of the tube shines with the cosine to its side
float2 get_tube_sines(RtLight light, float3 tube_pos)
{
	const float2 ends = float2(-light.half_length, light.half_length) - tube_pos.x;
	const float distance2 = max(dot(tube_pos.yz, tube_pos.yz), pow2(light.half_width));
	return ends / sqrt(ends * ends + distance2);
}

// how bright the light of the tube is at a point in the box, without shadows and the inverse distance falloff
float get_box_falloff(RtFogVolume box, float3 tube_pos)
{
	const float2 sines = get_tube_sines(box.light, tube_pos);
	// round, so that the box doesn't show
	const float outside = length(float3(max(abs(tube_pos.x) - box.light.half_length, 0.0), tube_pos.yz));
	const float end = pow2(1.0 - pow2(saturate(outside / box.end_distance)));
	return 0.5 * (sines.y - sines.x) * end;
}

float get_fog_falloff(RtFogVolume volume, float3 pos)
{
	if (volume.light.type == Light_Rect)
		return get_box_falloff(volume, to_tube_space(volume.light, pos - volume.light.pos));
	return get_cone_falloff(volume, pos - volume.apex);
}

// a random point on the light
float3 get_lamp_point(RtLight light, float3 pos, float2 random)
{
	if (light.type == Light_Rect)
	{
		// the parts of the tube that give more light to this point get more of the rays
		const float3 tube_pos = to_tube_space(light, pos - light.pos);
		const float2 sines = get_tube_sines(light, tube_pos);
		const float sine = lerp(sines.x, sines.y, random.x);
		const float x = tube_pos.x + max(length(tube_pos.yz), light.half_width) * sine / sqrt(max(1.0 - sine * sine, 1e-6));
		return light.pos + light.axis * clamp(x, -light.half_length, light.half_length);
	}

	const float2 xy = sample_disk(random) * light.radius;
	const float3x3 basis = create_basis_fast(light.dir);
	return light.pos + basis[0] * xy.x + basis[1] * xy.y;
}

bool sees_lamp(float3 pos, RtLight light, float2 random)
{
	const float3 to_lamp = get_lamp_point(light, pos, random) - pos;

	RayDesc ray;
	ray.Origin = pos;
	ray.TMin = 1e-3;
	ray.TMax = max(length(to_lamp), 2e-3);
	ray.Direction = to_lamp / ray.TMax;

	// only solid objects. cutouts would need their textures, and shadows of a fence wouldn't show up in the fog anyway
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline(g_rtScene, 0, InstanceMask_opaque, ray);
	query.Proceed();
	return query.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

// noise that differs as much as possible between neighbors, which makes the 3x3 filter of Fog_resolve.hlsl work well.
// "Next Generation Post Processing in Call of Duty: Advanced Warfare", Jimenez 2014
float get_jitter(uint2 index)
{
	const float2 pixel = float2(index) + 5.588238 * float(g_constants.frameIndex % 64);
	return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

[numthreads(8, 8, 1)]
void march(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_fog.GetDimensions(width, height);
	if (tid.x >= width || tid.y >= height)
		return;

	const float3 dir = get_camera_ray_dir(float2(tid.xy) + 0.5 + g_constants.jitter, float2(width, height));
	const float hit_distance = g_hitDistance[tid.xy];
	const float max_t = hit_distance < 0.0 ? 1e6 : hit_distance;

	float total_weight = 0.0;
	for (uint i = 0; i < g_constants.volumeCount; i++)
		total_weight += intersect_fog(g_volumes[i], dir, max_t).weight;
	if (!(total_weight > 0.0))
	{
		g_fog[tid.xy] = 0.0;
		return;
	}

	// lay the segments of all lights end to end, as long as their weight, and march over all of it in even steps.
	// so a brighter light gets more of the samples, and a single one gets all of them
	const float step = total_weight / FOG_SAMPLES;
	const float jitter = get_jitter(tid.xy);
	uint2 seed = tid.xy + uint2(0, g_constants.frameIndex * 8192);

	float3 radiance = 0.0;
	float distance_sum = 0.0;
	float start = 0.0;
	uint sample_index = 0;
	for (uint i = 0; i < g_constants.volumeCount && sample_index < FOG_SAMPLES; i++)
	{
		const RtFogVolume volume = g_volumes[i];
		const FogSegment segment = intersect_fog(volume, dir, max_t);
		if (!(segment.weight > 0.0))
			continue;

		for (; sample_index < FOG_SAMPLES; sample_index++)
		{
			const float position = (sample_index + jitter) * step - start;
			if (position >= segment.weight)
				break;

			const float t = segment.get_t(position / segment.weight);
			const float3 pos = g_constants.viewPos + dir * t;
			const float falloff = get_fog_falloff(volume, pos);
			if (falloff > 0.0 && (!volume.shadows || sees_lamp(pos, volume.light, pcg2d_rng(seed))))
			{
				const float3 light = volume.scattering * (falloff * step / get_luminance(volume.scattering));
				radiance += light;
				distance_sum += get_luminance(light) * t;
			}
		}
		start += segment.weight;
	}

	const float luminance = get_luminance(radiance);
	g_fog[tid.xy] = float4(radiance * g_constants.strength, luminance > 0.0 ? distance_sum / luminance : 0.0);
}
