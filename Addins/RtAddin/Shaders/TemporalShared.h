#ifndef TEMPORAL_SHARED_H
#define TEMPORAL_SHARED_H

#include "RtShared.h"

struct TemporalConstants
{
	float4x4 invViewProj;
	float4x4 prevViewProj;

	float4 viewPos;
	float4 prevViewPos;

	float maxHistory; // in frames
	uint reset;
	float2 jitter; // of this frame, in pixels
};

#endif
