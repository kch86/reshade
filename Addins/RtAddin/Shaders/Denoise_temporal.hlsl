#include "TemporalShared.h"
#include "Color.h"
#include "Math.h"
#include "ReflectionMotion.h"
#include "Sampling.h"
#include "SwitchedLamps.h"

// raw path tracer outputs, see TraceOutput
Texture2D<float4> g_diffuse : register(t0);
Texture2D<float4> g_specular : register(t1);
Texture2D<float4> g_normalRoughness : register(t2);
Texture2D<float3> g_emission : register(t3);
Texture2D<float4> g_motion : register(t4);
Texture2D<float> g_hitDistance : register(t5);
Texture2D<float4> g_reflectionMotion : register(t6);

// reflections move in a different way than the surface, so the specular light has its own history. radiance is everything else
Texture2D<float4> g_prevRadiance : register(t7);	// a: number of accumulated frames
Texture2D<float> g_prevDistance : register(t8);		// has HistoryFlags, see pack_distance
Texture2D<float4> g_prevSpecular : register(t9);	// same as g_prevRadiance

RWTexture2D<float4> g_target : register(u0);
RWTexture2D<float4> g_historyRadiance : register(u1);
RWTexture2D<float> g_historyDistance : register(u2);
RWTexture2D<float4> g_historySpecular : register(u3);

cbuffer constants : register(b0)
{
	TemporalConstants g_constants;
}

// stands in for the distance of pixels where nothing was hit
#define BACKGROUND_DISTANCE 1e6

// the firefly filter never limits pixels that are darker than this. where only a few paths find any light at all, its limit
// would be close to 0 and turn the surface black
#define FIREFLY_MIN_LUMINANCE 0.2

// what the history was made from
#define HistoryFlag_Moving 1
#define HistoryFlag_SeeThrough 2	// at least in some of the frames
#define HistoryFlag_Shared 4		// has the color of both sides of an edge
#define HistoryFlag_Mask 7

// the flags replace the lowest bits of the distance, which are far below its precision
float pack_distance(float dist, uint flags)
{
	return asfloat((asuint(dist) & ~HistoryFlag_Mask) | flags);
}

float unpack_distance(float packed, out uint flags)
{
	flags = asuint(packed) & HistoryFlag_Mask;
	return asfloat(asuint(packed) & ~HistoryFlag_Mask);
}

float3 get_ray_dir(float2 pixel, float2 size)
{
	const float2 d = (pixel / size) * 2.0 - 1.0;
	float4 worldpos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.invViewProj);
	return normalize(worldpos.xyz / worldpos.w);
}

// solid objects without a valid motion are new, and are most likely moving too
bool is_moving(float4 motion, bool see_through)
{
	return motion.a > 0.0 ? dot(motion.xyz, motion.xyz) > 1e-6 : !see_through;
}

// finds this surface in last frame's history. a is the number of accumulated frames, 0 if there is no history.
// if there is an image_offset, finds the reflection instead. that is the position of its mirror image, relative to the surface, and
// image_motion is how it moved since the last frame
float4 sample_history(Texture2D<float4> prev_radiance, uint2 index, float2 size, float dist, float2 dist_range, float3 normal, bool see_through, bool moving, bool share_edges, float4 motion, float3 image_offset, float3 image_motion, out float2 screen_motion, out uint history_flags)
{
	screen_motion = 0.0;
	history_flags = 0;

	if (g_constants.reset)
		return 0.0;

	// see-through surfaces such as smoke have no motion, and can be a different surface every frame.
	// use the history at this position anyway, or they would never converge
	if (motion.a == 0.0 && !see_through)
		return 0.0;

	const float2 pixel = float2(index) + 0.5;
	const float3 dir = get_ray_dir(pixel + g_constants.jitter, size);
	const float3 prev_pos = g_constants.viewPos.xyz + dir * dist - motion.xyz;

	const bool is_image = any(image_offset != 0.0);
	const float3 prev_target = is_image ? prev_pos + motion.xyz + image_offset - image_motion : prev_pos;

	const float4 clip = mul(float4(prev_target, 1.0), g_constants.prevViewProj);
	if (clip.w <= 0.0)
		return 0.0;

	// the history is the average over the whole pixel, so take the jitter out again
	float2 prev_pixel = (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * size - g_constants.jitter;
	screen_motion = pixel - prev_pixel;

	// ignore rounding errors, or static pixels would slowly blur. slow camera moves still have to be followed,
	// or they would add up to a blur too
	const bool still = length(screen_motion) < (g_constants.cameraMoved ? 0.005 : 0.05);
	if (still)
		prev_pixel = pixel;

	// allow the depth change between neighboring pixels on this surface, which is large at grazing angles
	const float pixel_angle = length(get_ray_dir(pixel + g_constants.jitter + float2(1.0, 0.0), size) - dir);
	const float NoV = max(abs(dot(normal, dir)), 0.05);
	float expected_dist = length(prev_pos - g_constants.prevViewPos.xyz);
	if (is_image)
	{
		// the reflection was on another part of the surface, where the line to its image went through the plane of the mirror
		const float3 to_image = prev_target - g_constants.prevViewPos.xyz;
		const float NoI = dot(normal, to_image);
		const float plane = dot(normal, prev_pos - g_constants.prevViewPos.xyz);
		if (plane * NoI <= 0.0)
			return 0.0;
		expected_dist = length(to_image) * plane / NoI;
	}
	const float max_error = expected_dist * (0.01 + 2.0 * pixel_angle / NoV);

	// is there another surface in or next to this pixel? the error allows two pixels of slope and the neighbors are only
	// one away, so half of it is enough. it differs between both sides of an edge, and they should agree on this
	const bool on_edge = max(dist_range.y - dist, dist - dist_range.x) > max_error * 0.5;

	const float2 base = floor(prev_pixel - 0.5);
	const float2 f = prev_pixel - 0.5 - base;

	// the weights of the 4x4 pixels around the sample. each frame resamples the result of the last one, so the
	// blur of a bilinear filter would add up while the camera moves. the negative weights of catmull-rom prevent that
	const float2 f2 = f * f;
	const float2 f3 = f2 * f;
	const float2 weights[4] = {
		-0.5 * f + f2 - 0.5 * f3,
		1.0 - 2.5 * f2 + 1.5 * f3,
		0.5 * f + 2.0 * f2 - 1.5 * f3,
		-0.5 * f2 + 0.5 * f3,
	};

	float4 sharp_sum = 0.0;
	bool use_sharp = !still;

	// bilinear filter over the inner 2x2 history samples that belong to the same surface
	float4 sum = 0.0;
	float weight_sum = 0.0;

	// still pixels are exactly on top of their history
	const int first = still ? 1 : 0;
	const int last = still ? 1 : 3;
	for (int y = first; y <= last; y++)
	{
		for (int x = first; x <= last; x++)
		{
			const int2 p = int2(base) + int2(x, y) - 1;
			bool same_surface = all(p >= 0) && all(p < int2(size));
			uint flags = 0;
			if (same_surface)
			{
				const float prev_dist = unpack_distance(g_prevDistance[p], flags);
				const bool in_range = prev_dist >= dist_range.x - max_error && prev_dist <= dist_range.y + max_error;

				if (see_through)
				{
					// the distance of see-through surfaces is random, so it can't be compared directly.
					// at least don't take over solid objects that were in front, or a car would stay visible in the smoke
					// after it is gone
					same_surface = moving || ((flags & HistoryFlag_Moving) == 0 && ((flags & HistoryFlag_SeeThrough) != 0 || in_range));
				}
				else
				{
					same_surface = abs(prev_dist - expected_dist) < max_error;

					// the edge moved away, so the color of the other surface doesn't belong here anymore
					if ((flags & HistoryFlag_Shared) != 0 && !on_edge)
						same_surface = false;
				}

				// the jitter makes the pixels on an edge switch between the surfaces on both sides. they have to share the history,
				// or edges would never converge. only do this while nothing moves, or the edges would leave trails
				if (!same_surface && still && share_edges && on_edge && in_range && (flags & HistoryFlag_Moving) == 0)
				{
					same_surface = true;
					flags |= HistoryFlag_Shared;
				}
			}

			if (!same_surface)
			{
				// the sharp filter needs all of its samples
				use_sharp = false;
				continue;
			}

			const float4 history = prev_radiance[p];
			sharp_sum += history * weights[x].x * weights[y].y;

			if (x >= 1 && x <= 2 && y >= 1 && y <= 2)
			{
				const float2 w = lerp(1.0 - f, f, float2(x - 1, y - 1));
				sum += history * w.x * w.y;
				weight_sum += w.x * w.y;

				if (w.x * w.y > 0.0)
					history_flags |= flags;
			}
		}
	}

	if (weight_sum <= 0.01)
		return 0.0;

	sum /= weight_sum;
	if (use_sharp)
		sum.rgb = max(0.0, sharp_sum.rgb);
	return sum;
}

// what a pixel reflects
struct Reflection
{
	// where the mirror image is, relative to the surface. 0 if nothing is reflected
	float3 offset;
	float3 motion; // of the image, since the last frame

	// range of the noisy light around the pixel
	float3 min_radiance;
	float3 max_radiance;
};

Reflection get_reflection(int2 index, int2 size, float3 dir, float dist, float3 normal, float3 motion)
{
	float3 sum = 0.0;
	float3 square_sum = 0.0;

	// only some of the pixels have a distance, and each one can be from another object. follow the closest
	float closest = 1e30;
	int2 closest_pixel = index;
	for (int y = -2; y <= 2; y++)
	{
		for (int x = -2; x <= 2; x++)
		{
			const int2 p = clamp(index + int2(x, y), 0, size - 1);
			const float4 specular = g_specular[p];
			sum += specular.rgb;
			square_sum += specular.rgb * specular.rgb;

			if (max(abs(x), abs(y)) <= 1 && specular.a > 0.0 && specular.a < closest)
			{
				closest = specular.a;
				closest_pixel = p;
			}
		}
	}

	const float3 average = sum / 25.0;
	const float3 deviation = sqrt(max(0.0, square_sum / 25.0 - average * average));

	Reflection reflection;
	reflection.offset = 0.0;
	reflection.motion = 0.0;
	reflection.min_radiance = average - deviation;
	reflection.max_radiance = average + deviation;
	if (closest == 1e30)
		return reflection;

	const float4 hit_motion = g_reflectionMotion[closest_pixel];
	reflection.motion = get_image_motion(hit_motion, normal, motion);

	if (is_mirror_image(hit_motion.a))
	{
		// a curved mirror such as the body of a car makes the image smaller, and moves it closer to the surface
		float curvature = 0.0;
		for (uint i = 0; i < 2; i++)
		{
			const int2 p = index + (i == 0 ? int2(1, 0) : int2(0, 1));
			if (any(p >= size))
				continue;

			const float neighbor_dist = g_hitDistance[p];
			if (abs(neighbor_dist - dist) > dist * 0.05)
				continue;

			const float3 edge = get_ray_dir(float2(p) + 0.5 + g_constants.jitter, float2(size)) * neighbor_dist - dir * dist;
			const float3 neighbor_normal = decode_normal(g_normalRoughness[p].xy);
			curvature = max(curvature, dot(neighbor_normal - normal, edge) / max(dot(edge, edge), 1e-8));
		}
		closest /= 1.0 + 2.0 * curvature * closest;
	}

	reflection.offset = dir * closest;
	return reflection;
}

// paths that find a small bright light by chance show up as single bright pixels, and take a long time to average out.
// limits them relative to the noisy pixels around it and to the history. a surface that is really this bright either has bright
// neighbors, or its history gets brighter with each frame until it is over the limit
float get_firefly_scale(float3 noisy, float neighbor_luminance, float history_luminance)
{
	if (g_constants.fireflyLimit <= 0.0)
		return 1.0;

	const float limit = max(g_constants.fireflyLimit * max(neighbor_luminance, history_luminance), FIREFLY_MIN_LUMINANCE);
	return min(1.0, limit / max(get_luminance(noisy), 1e-6));
}

// the hue is the direction on the screen, the brightness is the speed. full brightness is 16 pixels per frame
float3 get_motion_color(float2 screen_motion)
{
	const float hue = atan2(screen_motion.y, screen_motion.x + 1e-9) / (2.0 * 3.14159265) + 1.0;
	const float3 color = saturate(abs(frac(hue + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
	return color * saturate(sqrt(length(screen_motion) / 16.0));
}

[numthreads(8, 8, 1)]
void temporal(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_target.GetDimensions(width, height);
	if (tid.x >= width || tid.y >= height)
		return;

	const uint2 index = tid.xy;
	const float4 normal_roughness = g_normalRoughness[index];
	const float3 normal = decode_normal(normal_roughness.xy);
	const float roughness = normal_roughness.z;
	const bool see_through = is_see_through(normal_roughness.a);

	const float hit_distance = g_hitDistance[index];
	const float dist = hit_distance < 0.0 ? BACKGROUND_DISTANCE : hit_distance;

	// this denoiser doesn't filter between pixels, so there is no need to divide out the surface color
	float3 noisy = g_diffuse[index].rgb;
	float3 noisy_specular = g_specular[index].rgb;

	// emission has no noise. leave it out of the history so that flashing lights stay sharp,
	// unless it is only visible part of the time
	float3 emission = 0.0;
	if (see_through)
		noisy += g_emission[index];

	// look at the neighbors for the range of distances on this pixel's edges.
	// also filter the emission back to the pixel center, or the jitter would make lamps shimmer
	float2 dist_range = dist;
	float emission_weight = 0.0;
	// and for the brightness around this pixel
	float neighbor_sum = 0.0;
	float neighbor_max = 0.0;
	for (int y = -1; y <= 1; y++)
	{
		for (int x = -1; x <= 1; x++)
		{
			const int2 p = clamp(int2(index) + int2(x, y), 0, int2(width, height) - 1);

			const float d = g_hitDistance[p];
			const float neighbor_dist = d < 0.0 ? BACKGROUND_DISTANCE : d;
			dist_range = float2(min(dist_range.x, neighbor_dist), max(dist_range.y, neighbor_dist));

			if (x != 0 || y != 0)
			{
				const float luminance = get_luminance(g_diffuse[p].rgb + g_specular[p].rgb);
				neighbor_sum += luminance;
				neighbor_max = max(neighbor_max, luminance);
			}

			const float2 w = saturate(1.0 - abs(float2(x, y) + g_constants.jitter));
			if (!see_through && w.x * w.y > 0.0)
			{
				emission += g_emission[p] * w.x * w.y;
				emission_weight += w.x * w.y;
			}
		}
	}
	emission /= max(emission_weight, 1e-3);

	const float4 motion = g_motion[index];
	const bool moving = is_moving(motion, see_through);

	// an edge next to something that moves can't share its history
	bool share_edges = !moving;
	if (share_edges && dist_range.y - dist_range.x > dist * 0.01)
	{
		for (uint i = 0; i < 9; i++)
		{
			const int2 p = clamp(int2(index) + int2(i % 3, i / 3) - 1, 0, int2(width, height) - 1);
			share_edges = share_edges && !is_moving(g_motion[p], is_see_through(g_normalRoughness[p].a));
		}
	}

	const float2 size = float2(width, height);
	float2 screen_motion;
	uint history_flags;
	float4 history = sample_history(g_prevRadiance, index, size, dist, dist_range, normal, see_through, moving, share_edges, motion, 0.0, 0.0, screen_motion, history_flags);

	const float3 dir = get_ray_dir(float2(index) + 0.5 + g_constants.jitter, size);
	float2 specular_motion = 0.0;
	uint specular_flags = 0;
	float4 specular_history = 0.0;
	float max_specular_history = g_constants.maxHistory;

	Reflection reflection = (Reflection)0;
	if (!see_through && hit_distance >= 0.0)
		reflection = get_reflection(index, int2(size), dir, dist, normal, motion.xyz);

	const bool has_reflection = any(reflection.offset != 0.0);
	if (has_reflection)
		specular_history = sample_history(g_prevSpecular, index, size, dist, dist_range, normal, see_through, moving, share_edges, motion, reflection.offset, reflection.motion, specular_motion, specular_flags);

	// there is none, or it wasn't on the screen
	if (specular_history.a == 0.0)
	{
		const float2 reflection_motion = specular_motion;
		specular_history = sample_history(g_prevSpecular, index, size, dist, dist_range, normal, see_through, moving, share_edges, motion, 0.0, 0.0, specular_motion, specular_flags);

		// this moves with the surface instead, so only keep a few frames
		if (has_reflection && length(reflection_motion - specular_motion) >= 0.05)
			max_specular_history = lerp(4.0, g_constants.maxMovingHistory, saturate(roughness * 2.0 - 1.0));
	}

	// a pixel can only follow one of the objects that it reflects. the others would leave trails, so take out what isn't there anymore
	if (has_reflection && length(specular_motion) >= 0.05)
		specular_history.rgb = clamp(specular_history.rgb, reflection.min_radiance, reflection.max_radiance);

	if (is_glass(normal_roughness.a) && is_switched_lamp(g_constants.switchedLamps, g_constants.viewPos.xyz + dir * dist))
	{
		history = 0.0;
		specular_history = 0.0;
	}

	// resampling still loses a bit of detail every frame
	const float max_history = length(screen_motion) >= 0.05 ? min(g_constants.maxHistory, g_constants.maxMovingHistory) : g_constants.maxHistory;
	if (length(specular_motion) >= 0.05)
		max_specular_history = min(max_specular_history, g_constants.maxMovingHistory);

	// without the brightest neighbor, it could be a firefly too
	const float neighbor_luminance = (neighbor_sum - neighbor_max) / 7.0;
	const float history_luminance = history.a > 0.0 ? get_luminance(history.rgb + specular_history.rgb) : 0.0;
	const float firefly_scale = get_firefly_scale(noisy + noisy_specular, neighbor_luminance, history_luminance);

	const float3 random = pcg4d_rng(uint4(index, g_constants.frameIndex, 0)).xyz;
	const float count = min(history.a + 1.0, max_history);
	const float3 radiance = round_to_half(lerp(history.rgb, noisy * firefly_scale, 1.0 / count), random);
	const float specular_count = min(specular_history.a + 1.0, max_specular_history);
	const float3 specular = round_to_half(lerp(specular_history.rgb, noisy_specular * firefly_scale, 1.0 / specular_count), random);

	g_historyRadiance[index] = float4(radiance, count);
	g_historySpecular[index] = float4(specular, specular_count);

	// these stay as long as the history does. thin wires for example are only hit in some of the frames
	uint flags = history_flags & (HistoryFlag_SeeThrough | HistoryFlag_Shared);
	flags |= moving ? HistoryFlag_Moving : 0;
	flags |= see_through ? HistoryFlag_SeeThrough : 0;
	g_historyDistance[index] = pack_distance(dist, flags);

	g_target[index] = float4(radiance + specular + emission, 1.0);

	if (g_constants.showMotion)
		g_target[index] = float4(history.a > 0.0 ? get_motion_color(screen_motion) : 1.0, 1.0);
}
