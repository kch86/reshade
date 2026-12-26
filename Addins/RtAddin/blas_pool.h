#pragma once

#include <map>
#include <memory>
#include <vector>
#include "raytracing.h"

// shared buffers for BLASes. a buffer of its own takes up at least 64 KB, and most meshes need less than that
class BlasPool
{
public:
	// the memory of a freed range can be handed out again right away. the gpu may still trace against the old BLAS at that
	// point, so there has to be a barrier before the memory is written
	reshade::api::buffer_range allocate(reshade::api::device *d, uint64_t size);
	// returns false if the range is from another pool
	bool free(const reshade::api::buffer_range &range);

private:
	struct Buffer
	{
		scopedresource res;
		uint64_t size;
		std::map<uint64_t, uint64_t> free_ranges; // offset and size, neighbors are always merged
	};
	std::vector<std::unique_ptr<Buffer>> m_buffers;
};
