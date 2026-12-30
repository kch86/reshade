#ifndef TEMPORAL_SHARED_H
#define TEMPORAL_SHARED_H

#include "RtShared.h"

struct TemporalConstants
{
	float4x4 invViewProj; // relative to the camera
	float4x4 prevViewProj;

	float4 viewPos;
	float4 prevViewPos;

	float maxHistory; // in frames
	uint reset;
	float2 jitter; // of this frame, in pixels

	float maxMovingHistory; // same as maxHistory, for pixels that move on the screen
	uint cameraMoved; // since last frame
	uint showMotion;
	float fireflyLimit; // how many times brighter than its surroundings a pixel can be, 0 turns the filter off

	uint frameIndex;
	uint3 pad;

	float4 switchedLamps[SWITCHED_LAMPS_COUNT]; // see is_switched_lamp
};
CHECK_CONSTANT_BUFFER(TemporalConstants);

#endif
