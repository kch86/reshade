#ifndef SKINNING_SHARED_H
#define SKINNING_SHARED_H

#include "RtShared.h"

#define SKINNING_GROUP_SIZE 64

#define SKINNING_MAX_BONES 16
// float4s for each bone in the vertex shader constants of the game. the last one is always 0, 0, 0, 1
#define SKINNING_BONE_ROWS 4
#define SKINNING_POSE_ROWS (SKINNING_MAX_BONES * SKINNING_BONE_ROWS)

// floats for each vertex in the output: position and normal
#define SKINNING_VERTEX_FLOATS 6

struct SkinningConstants
{
	// all offsets and strides are in bytes
	uint vertexBuffer; // index in the descriptor heap
	uint vertexStride;
	uint vertexCount;
	uint firstPoseRow;
	uint positionOffset; // of the first vertex, same for the ones below
	uint normalOffset;
	uint weightsOffset;
	uint bonesOffset;
};
CHECK_CONSTANT_BUFFER(SkinningConstants);

#endif
