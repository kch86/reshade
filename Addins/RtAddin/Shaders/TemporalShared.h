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

	float maxMovingHistory; // same as maxHistory, for pixels that move on the screen
	uint cameraMoved; // since last frame
	uint showMotion;
	uint pad;
};
CHECK_CONSTANT_BUFFER(TemporalConstants);

#endif
