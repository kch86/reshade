#ifndef SKY_SHARED_H
#define SKY_SHARED_H

#include "RtShared.h"

#define SKY_GROUP_SIZE 8

// how a dome is drawn over the ones before it
enum SkyBlend : uint
{
	SkyBlend_Opaque = 0,
	SkyBlend_Alpha,
	SkyBlend_Additive,
};

#define SKY_MAX_TRIANGLES 256 // of one dome
#define SKY_NO_TEXTURE 0x7FFFFFFF

// the color filter that the game puts over its picture, see apply_filter. only the sky gets it here
struct SkyFilter
{
	float3 tint; // gets added to colors with little saturation
	float desaturation;

	uint gainMap; // index in the descriptor heap, or SKY_NO_TEXTURE
	uint gainMapIsSrgb; // its view converts to linear, but it holds plain numbers
	uint rampMap; // same as gainMap
	uint rampMapIsSrgb;

	uint enabled;
	uint3 pad;
};

struct SkyConstants
{
	RtInstanceAttachments attachments; // of the dome

	uint triangleCount;
	uint blend; // SkyBlend
	uint furnace; // SceneMaterial.h needs it. always 0, because the furnace test has its own sky
	uint fadeTexture; // the game fades from one sky to another. index in the descriptor heap, or SKY_NO_TEXTURE

	float3 fogColor; // srgb
	float fogAmount;

	float fadeWeight; // of the texture in the attachments, fadeTexture has the rest
	uint3 pad;

	SkyFilter filter; // only enabled for the last dome
};
CHECK_CONSTANT_BUFFER(SkyFilter);
CHECK_CONSTANT_BUFFER(SkyConstants);

#endif
