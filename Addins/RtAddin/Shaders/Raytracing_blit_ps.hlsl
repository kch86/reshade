
#include "Color.h"
#include "RtShared.h"

Texture2D<float4> texture : register(t0);

cbuffer constants : register(b0)
{
	BlitConstants g_constants;
}

float4 blit_ps(in float4 position : SV_Position, in float2 texcoord : TEXCOORD0) : SV_TARGET0
{
	uint width, height;
	texture.GetDimensions(width, height);
	// texcoord is already at the pixel center
	uint2 index = uint2(texcoord * float2(width, height));

	float3 color = texture[index].rgb * g_constants.exposure;
	if (g_constants.toneMap == ToneMap_Neutral)
		color = tone_map_neutral(color);
	else if (g_constants.toneMap == ToneMap_PerChannel)
		color = tone_map_per_channel(color);
	color = to_srgb_from_linear(color);

	return float4(color, 1.0);
}
