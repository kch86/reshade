#include "Nrd.h"
#include "ReflectionMotion.h"
#include "Sampling.h"
#include "SwitchedLamps.h"

// inputs of NRD, see nrd::ResourceType
RWTexture2D<float> g_viewZ : register(u0);
RWTexture2D<unorm float4> g_nrdNormalRoughness : register(u1);
RWTexture2D<float4> g_nrdMotion : register(u2);
RWTexture2D<float4> g_nrdDiffuse : register(u3);
RWTexture2D<float4> g_nrdSpecular : register(u4);
RWTexture2D<unorm float> g_thresholdMix : register(u5);

RWTexture2D<float4> g_newAverageEmission : register(u6);

RWTexture2D<float4> g_nrdReflectionMotion : register(u7); // for nrd/Shaders/RELAX_TemporalAccumulation.cs.hlsl

// longest history while the picture moves, because resampling loses a bit of detail every frame
#define MAX_MOVING_HISTORY 8.0

// surfaces with different ids don't share their light
#define MATERIAL_ID_SOLID 0
#define MATERIAL_ID_SEE_THROUGH 1
#define MATERIAL_ID_GLASS 2

float4 pack_radiance(float3 radiance, float hit_distance, float view_z, float roughness)
{
	if (g_constants.relax)
		return RELAX_FrontEnd_PackRadianceAndHitDist(radiance, hit_distance, true);

	// 0 means that the lobe was not sampled, and stays 0
	const float compressed = REBLUR_FrontEnd_CompressHitDist(hit_distance, view_z, g_constants.hitDistParams, roughness);
	return REBLUR_FrontEnd_PackRadianceAndCompressedHitDist(radiance, compressed, true);
}

// see-through surfaces are only visible part of the time, so their emission is noisy too. NRD would blur the textures of glowing
// surfaces such as the city, so only average it over time. a is the number of accumulated frames
float4 accumulate_emission(uint2 index, float2 size, NrdPixel pixel, float3 motion)
{
	const float3 emission = g_emission[index];
	if (g_constants.reset)
		return float4(emission, 1.0);

	const float3 prev_pos = g_constants.viewPos.xyz + pixel.dir * pixel.dist - motion;
	const float4 clip = mul(float4(prev_pos, 1.0), g_constants.prevViewProj);
	if (clip.w <= 0.0)
		return float4(emission, 1.0);

	// rounding errors would add up to a blur
	const float2 center = float2(index) + 0.5;
	float2 prev_pixel = (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * size;
	const bool still = length(center - prev_pixel) < g_constants.stillDistance;
	if (still)
		prev_pixel = center;

	// catmull-rom, because the blur of a bilinear filter would add up while the camera moves. see Denoise_temporal.hlsl
	const float2 base = floor(prev_pixel - 0.5);
	const float2 f = prev_pixel - 0.5 - base;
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
	// bilinear, for when some of the pixels have no history
	float4 sum = 0.0;
	float weight_sum = 0.0;

	const int first = still ? 1 : 0;
	const int last = still ? 1 : 3;
	for (int y = first; y <= last; y++)
	{
		for (int x = first; x <= last; x++)
		{
			const int2 p = int2(base) + int2(x, y) - 1;
			const bool on_screen = all(p >= 0) && all(p < int2(size));
			const float4 history = on_screen ? g_averageEmission[p] : 0.0;
			if (history.a == 0.0)
			{
				use_sharp = false;
				continue;
			}

			sharp_sum += history * weights[x].x * weights[y].y;
			if (x >= 1 && x <= 2 && y >= 1 && y <= 2)
			{
				const float2 w = lerp(1.0 - f, f, float2(x - 1, y - 1));
				sum += history * w.x * w.y;
				weight_sum += w.x * w.y;
			}
		}
	}

	if (weight_sum <= 0.01)
		return float4(emission, 1.0);

	sum /= weight_sum;
	if (use_sharp)
		sum.rgb = max(0.0, sharp_sum.rgb);

	const float max_history = still ? g_constants.maxHistory : min(g_constants.maxHistory, MAX_MOVING_HISTORY);
	const float count = min(sum.a + 1.0, max_history);
	const float3 random = pcg4d_rng(uint4(index, g_constants.frameIndex, 0)).xyz;
	return float4(round_to_half(lerp(sum.rgb, emission, 1.0 / count), random), count);
}

// how the mirror image of what is reflected here moved since the last frame. motion is the one of the surface
float3 get_reflection_motion(int2 index, int2 size, float3 normal, float3 motion)
{
	// not every pixel has a reflected ray. NRD follows the closest object that the pixels around it reflect, so take the motion of
	// the same one
	float closest = 1e30;
	float4 hit_motion = 0.0;
	for (int y = -1; y <= 1; y++)
	{
		for (int x = -1; x <= 1; x++)
		{
			const int2 p = clamp(index + int2(x, y), 0, size - 1);
			const float dist = g_specular[p].a;
			if (dist > 0.0 && dist < closest)
			{
				closest = dist;
				hit_motion = g_reflectionMotion[p];
			}
		}
	}

	return get_image_motion(hit_motion, normal, motion);
}

// converts the raw path tracer outputs to what NRD needs
[numthreads(8, 8, 1)]
void prepare(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_viewZ.GetDimensions(width, height);
	if (tid.x >= width || tid.y >= height)
		return;

	const uint2 index = tid.xy;
	const NrdPixel pixel = load_pixel(index, float2(width, height));

	g_newAverageEmission[index] = 0.0;
	g_nrdReflectionMotion[index] = 0.0;

	if (pixel.dist < 0.0)
	{
		g_viewZ[index] = NRD_BACKGROUND_DEPTH;
		g_nrdNormalRoughness[index] = NRD_FrontEnd_PackNormalAndRoughness(-pixel.dir, 1.0, MATERIAL_ID_SOLID);
		g_nrdMotion[index] = 0.0;
		g_nrdDiffuse[index] = 0.0;
		g_nrdSpecular[index] = 0.0;
		g_thresholdMix[index] = 0.0;
		return;
	}

	const float view_z = pixel.dist * dot(pixel.dir, g_constants.viewDir);
	const uint material_id = pixel.see_through ? MATERIAL_ID_SEE_THROUGH : pixel.glass ? MATERIAL_ID_GLASS : MATERIAL_ID_SOLID;

	// NRD adds this to the current position to get the last one
	const float4 motion = g_motion[index];
	float3 to_prev = -motion.xyz;
	// a new object has no history, and glass in front of a lamp that was just switched has the wrong one. NRD has no input for that,
	// so claim that it was far behind everything else
	const bool is_switched = pixel.glass && is_switched_lamp(g_constants.switchedLamps, g_constants.viewPos.xyz + pixel.dir * pixel.dist);
	if ((motion.a == 0.0 && !pixel.see_through) || is_switched)
		to_prev = pixel.dir * 1000.0;

	const float4 diffuse = g_diffuse[index];
	const float4 specular = g_specular[index];

	// the emission is added after the denoiser
	if (pixel.see_through)
		g_newAverageEmission[index] = accumulate_emission(index, float2(width, height), pixel, motion.xyz);

	g_viewZ[index] = view_z;
	g_nrdNormalRoughness[index] = NRD_FrontEnd_PackNormalAndRoughness(pixel.normal, pixel.roughness, material_id);
	g_nrdMotion[index] = float4(to_prev, 0.0);
	g_nrdReflectionMotion[index] = float4(get_reflection_motion(index, int2(width, height), pixel.normal, motion.xyz), 0.0);
	g_nrdDiffuse[index] = pack_radiance(diffuse.rgb / pixel.diffuse_factor, diffuse.a, view_z, 1.0);
	g_nrdSpecular[index] = pack_radiance(specular.rgb / pixel.specular_factor, specular.a, view_z, pixel.roughness);
	// the distance of see-through surfaces is random, so NRD has to be more tolerant when it looks for their history
	g_thresholdMix[index] = pixel.see_through ? 1.0 : 0.0;
}
