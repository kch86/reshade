#ifndef LIGHT_TRIANGLES_SHARED_H
#define LIGHT_TRIANGLES_SHARED_H

#include "RtShared.h"

#define LIGHT_TRIANGLES_GROUP_SIZE 64

struct LightTrianglesConstants
{
	uint meshCount;
	uint triangleCount;
	uint furnace; // SceneMaterial.h needs it. always 0, because the furnace test has no lights
	uint pad;
};
CHECK_CONSTANT_BUFFER(LightTrianglesConstants);

#endif
