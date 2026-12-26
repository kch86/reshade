#ifndef PICK_SHARED_H
#define PICK_SHARED_H

#include "RtShared.h"

// surfaces behind each other that are returned for a pixel
#define PICK_MAX_HITS 8

struct PickConstants
{
	float4x4 invViewProj; // relative to the camera

	float4 viewPos;

	uint2 pixel;
	uint2 size; // of the image
};
CHECK_CONSTANT_BUFFER(PickConstants);

#endif
