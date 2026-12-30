#ifndef SWITCHED_LAMPS_H
#define SWITCHED_LAMPS_H

#include "RtShared.h"

// true if one of the lamps that were switched in this frame is there, see DenoiserFrame::switched_lamps
bool is_switched_lamp(float4 lamps[SWITCHED_LAMPS_COUNT], float3 pos)
{
	for (uint i = 0; i < SWITCHED_LAMPS_COUNT; i++)
	{
		const float3 delta = pos - lamps[i].xyz;
		if (dot(delta, delta) < lamps[i].w * lamps[i].w)
			return true;
	}
	return false;
}

#endif
