#ifndef NRD_SHARED_H
#define NRD_SHARED_H

#include "RtShared.h"

struct NrdConstants
{
	float4x4 invViewProj; // relative to the camera
	float4x4 prevViewProj; // of the last frame

	float4 viewPos;
	float3 viewDir; // the camera looks here
	float stillDistance; // pixels that moved less than this since the last frame didn't move, it is a rounding error

	float3 hitDistParams; // ReblurHitDistanceParameters
	uint relax; // use the formats of RELAX instead of REBLUR

	uint showValidation;
	uint reset; // there is no history
	uint maxHistory; // of the emission, in frames
	uint frameIndex;

	float4 switchedLamps[SWITCHED_LAMPS_COUNT]; // see is_switched_lamp
};
CHECK_CONSTANT_BUFFER(NrdConstants);

// view depth of pixels where nothing was hit. NRD ignores everything beyond its range
#define NRD_DENOISING_RANGE 100000.0f
#define NRD_BACKGROUND_DEPTH 1000000.0f

#endif
