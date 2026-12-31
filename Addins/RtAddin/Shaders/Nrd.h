#ifndef NRD_COMMON_H
#define NRD_COMMON_H

#include "NrdShared.h"
#include "Material.h"
#include "Math.h"
#include "NRD.hlsli" // from deps/nrd

// raw path tracer outputs, see TraceOutput
Texture2D<float4> g_diffuse : register(t0);
Texture2D<float4> g_specular : register(t1);
Texture2D<float4> g_normalRoughness : register(t2);
Texture2D<float4> g_baseColorMetalness : register(t3);
Texture2D<float3> g_emission : register(t4);
Texture2D<float4> g_motion : register(t5);
Texture2D<float> g_hitDistance : register(t6);
Texture2D<float4> g_reflectionMotion : register(t7);

// average emission of see-through surfaces, a: number of accumulated frames. from the last frame in prepare, from this one in resolve
Texture2D<float4> g_averageEmission : register(t11);

cbuffer constants : register(b0)
{
	NrdConstants g_constants;
}

// a divisor for the noisy light, so that dark surfaces don't blow up the noise
#define MIN_MATERIAL_FACTOR 0.02

struct NrdPixel
{
	float dist; // from the camera, negative if nothing was hit
	float3 dir; // of the primary ray
	float3 normal;
	float roughness;
	bool see_through;
	bool glass;

	// the light is divided by these before the denoiser and multiplied afterwards, so that it only blurs the light and
	// not the textures
	float3 diffuse_factor;
	float3 specular_factor;
};

float3 get_ray_dir(uint2 index, float2 size)
{
	const float2 d = ((float2(index) + 0.5) / size) * 2.0 - 1.0;
	const float4 worldpos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.invViewProj);
	return normalize(worldpos.xyz / worldpos.w);
}

NrdPixel load_pixel(uint2 index, float2 size)
{
	const float4 normal_roughness = g_normalRoughness[index];

	NrdPixel pixel;
	pixel.dist = g_hitDistance[index];
	pixel.dir = get_ray_dir(index, size);
	pixel.normal = decode_normal(normal_roughness.xy);
	pixel.roughness = normal_roughness.z;
	pixel.see_through = is_see_through(normal_roughness.a);
	pixel.glass = is_glass(normal_roughness.a);
	pixel.diffuse_factor = 1.0;
	pixel.specular_factor = 1.0;

	// the surface is a different one in every frame, so its color has to be averaged with the light
	if (pixel.see_through)
		return pixel;

	const float4 base_color_metalness = g_baseColorMetalness[index];
	const float3 base_color = base_color_metalness.rgb * base_color_metalness.rgb;
	const float metalness = base_color_metalness.a;

	const float NoV = saturate(dot(pixel.normal, -pixel.dir));
	const float3 fenv = enironment_term_ross(specular_f0(base_color, metalness), NoV, pixel.roughness);

	pixel.diffuse_factor = max(diffuse_reflectance(base_color, metalness) * (1.0 - fenv), MIN_MATERIAL_FACTOR);
	// most of the specular light of glass comes from behind it, and doesn't depend on its reflectance
	if (!pixel.glass)
		pixel.specular_factor = max(fenv, MIN_MATERIAL_FACTOR);

	return pixel;
}

#endif
