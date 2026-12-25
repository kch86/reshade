#ifndef NRD_SHARED_H
#define NRD_SHARED_H

#include "RtShared.h"

struct NrdConstants
{
	float4x4 invViewProj;

	float4 viewPos;
	float4 viewDir; // the camera looks here

	float3 hitDistParams; // ReblurHitDistanceParameters
	uint relax; // use the formats of RELAX instead of REBLUR

	uint showValidation;
	uint3 pad;
};
CHECK_CONSTANT_BUFFER(NrdConstants);

// view depth of pixels where nothing was hit. NRD ignores everything beyond its range
#define NRD_DENOISING_RANGE 100000.0f
#define NRD_BACKGROUND_DEPTH 1000000.0f

#endif
