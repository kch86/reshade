#include "Nrd.h"

// inputs of NRD, see nrd::ResourceType
RWTexture2D<float> g_viewZ : register(u0);
RWTexture2D<unorm float4> g_nrdNormalRoughness : register(u1);
RWTexture2D<float4> g_nrdMotion : register(u2);
RWTexture2D<float4> g_nrdDiffuse : register(u3);
RWTexture2D<float4> g_nrdSpecular : register(u4);
RWTexture2D<unorm float> g_thresholdMix : register(u5);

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

	const float view_z = pixel.dist * dot(pixel.dir, g_constants.viewDir.xyz);
	const uint material_id = pixel.see_through ? MATERIAL_ID_SEE_THROUGH : pixel.glass ? MATERIAL_ID_GLASS : MATERIAL_ID_SOLID;

	// NRD adds this to the current position to get the last one
	const float4 motion = g_motion[index];
	float3 to_prev = -motion.xyz;
	// a new object has no history. NRD has no input for that, so claim that it was far behind everything else
	if (motion.a == 0.0 && !pixel.see_through)
		to_prev = pixel.dir * 1000.0;

	float4 diffuse = g_diffuse[index];
	const float4 specular = g_specular[index];

	// emission has no noise and is added after the denoiser, unless it is only visible part of the time
	if (pixel.see_through)
		diffuse.rgb += g_emission[index];

	g_viewZ[index] = view_z;
	g_nrdNormalRoughness[index] = NRD_FrontEnd_PackNormalAndRoughness(pixel.normal, pixel.roughness, material_id);
	g_nrdMotion[index] = float4(to_prev, 0.0);
	g_nrdDiffuse[index] = pack_radiance(diffuse.rgb / pixel.diffuse_factor, diffuse.a, view_z, 1.0);
	g_nrdSpecular[index] = pack_radiance(specular.rgb / pixel.specular_factor, specular.a, view_z, pixel.roughness);
	// the distance of see-through surfaces is random, so NRD has to be more tolerant when it looks for their history
	g_thresholdMix[index] = pixel.see_through ? 1.0 : 0.0;
}
