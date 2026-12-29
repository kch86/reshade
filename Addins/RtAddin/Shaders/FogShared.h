#ifndef FOG_SHARED_H
#define FOG_SHARED_H

#include "RtShared.h"

// fog that only one light shines on, see lightdb.json. for a disc, it fills the cone of the spot light. a rect counts as a thin
// tube that shines to all sides, and the fog is in a box around it
struct RtFogVolume
{
	RtLight light;

	float3 apex; // only for cones. behind the lamp, so that the cone is as wide as the lamp where the light starts
	float lamp_distance; // from the apex to the lamp

	float3 scattering; // light scattered towards the camera per meter, at a distance of 1 meter in the middle of the light.
						// for a tube, from each meter of it
	float end_distance; // from the apex to where the fog ends, or from the tube

	uint shadows; // trace shadow rays. without them, the light also gets to the fog behind solid objects
	float3 pad;
};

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
	uint lightCount; // RtFogVolumes, or RtLights for the height fog

	float2 jitter; // of the primary rays that the hit distances come from, in pixels
	uint frameIndex;
	float historyRange; // the history can differ this many standard deviations from the fog of this frame

	float strength; // scales the light of all fog volumes
	float maxHistory; // in frames. 0 if there is no history
	uint scale; // size of a pixel of the marched fog in pixels of the screen, 1 or 2
	uint shadows; // trace shadow rays, only for the height fog

	HeightFog height; // only its density is set for the fog volumes, to 0

	float3 skyColor; // scale of the sky texture, or its radiance if there is none
	uint hasSky;
};
CHECK_CONSTANT_BUFFER(FogConstants);

#endif
