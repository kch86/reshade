#ifndef SKY_SHARED_H
#define SKY_SHARED_H

#include "RtShared.h"

#define SKY_GROUP_SIZE 8

// how a dome is drawn over the ones before it
enum SkyBlend : uint
{
	SkyBlend_Opaque = 0,
	SkyBlend_Alpha,
	SkyBlend_Additive,
};

struct SkyConstants
{
	RtInstanceAttachments attachments; // of the dome

	uint triangleCount;
	uint blend; // SkyBlend
	uint furnace; // SceneMaterial.h needs it. always 0, because the furnace test has its own sky
	uint pad;
};
CHECK_CONSTANT_BUFFER(SkyConstants);

#endif
