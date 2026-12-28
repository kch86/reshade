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

// for both passes
struct FogConstants
{
	float4x4 invViewProj; // from the screen to the world, relative to the camera
	float4x4 prevViewProj;

	float3 viewPos;
	uint volumeCount;

	float2 jitter; // of the primary rays that the hit distances come from, in pixels
	uint frameIndex;
	uint reset; // there is no history

	float strength; // scales the light of all fog
	float maxHistory; // in frames
	float2 pad;
};
CHECK_CONSTANT_BUFFER(FogConstants);

#endif
