#ifndef FOG_SHARED_H
#define FOG_SHARED_H

#include "RtShared.h"

// fog everywhere that gets thinner with the height, see "fog" in lightdb.json
struct HeightFog
{
	float3 color; // part of the light that it scatters. the rest is absorbed
	float density; // light that is scattered or absorbed per meter, at the height below. 0 if there is no fog

	float height;
	float falloff; // meters up to where the density is 1/e of that
	float forward; // -1 to 1, see get_phase
	float back;

	float back_share; // part of the light that is scattered with back instead of forward
	float3 pad;
};

#define MAX_FOG_LIGHTS 512 // any further lights don't shine on the height fog

// for all passes
struct FogConstants
{
	float4x4 invViewProj; // from the screen to the world, relative to the camera
	float4x4 prevViewProj;

	float3 viewPos;
	uint lightCount;

	float2 jitter; // of the primary rays that the hit distances come from, in pixels
	uint frameIndex;
	float historyRange; // the history can differ this many standard deviations from the fog of this frame

	float maxHistory; // in frames. 0 if there is no history
	uint scale; // size of a pixel of the marched fog in pixels of the screen, 1 or 2
	uint shadows; // trace shadow rays
	float pad;

	HeightFog height;

	float3 skyColor; // scale of the sky texture, or its radiance if there is none
	uint hasSky;
};
CHECK_CONSTANT_BUFFER(FogConstants);

#endif
