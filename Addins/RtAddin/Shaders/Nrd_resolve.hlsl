#include "Nrd.h"

// outputs of NRD, see nrd::ResourceType
Texture2D<float4> g_denoisedDiffuse : register(t8);
Texture2D<float4> g_denoisedSpecular : register(t9);
Texture2D<float4> g_validation : register(t10); // only set for showValidation

RWTexture2D<float4> g_target : register(u0);

// puts the final image together from the denoised light
[numthreads(8, 8, 1)]
void resolve(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_target.GetDimensions(width, height);
	if (tid.x >= width || tid.y >= height)
		return;

	const uint2 index = tid.xy;
	const NrdPixel pixel = load_pixel(index, float2(width, height));

	float3 color = 0.0;

	// NRD doesn't write to the background
	if (pixel.dist >= 0.0)
	{
		float3 diffuse, specular;
		if (g_constants.relax)
		{
			diffuse = RELAX_BackEnd_UnpackRadiance(g_denoisedDiffuse[index]).rgb;
			specular = RELAX_BackEnd_UnpackRadiance(g_denoisedSpecular[index]).rgb;
		}
		else
		{
			diffuse = REBLUR_BackEnd_UnpackRadiance(g_denoisedDiffuse[index]).rgb;
			specular = REBLUR_BackEnd_UnpackRadiance(g_denoisedSpecular[index]).rgb;
		}
		color = diffuse * pixel.diffuse_factor + specular * pixel.specular_factor;
	}

	color += pixel.see_through ? g_averageEmission[index].rgb : g_emission[index];

	if (g_constants.showValidation)
	{
		const float4 validation = g_validation[index];
		color = lerp(saturate(color), validation.rgb, validation.a);
	}

	g_target[index] = float4(color, 1.0);
}
