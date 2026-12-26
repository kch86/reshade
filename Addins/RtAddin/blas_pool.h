#pragma once

#include <memory>
#include <vector>
#include <reshade_api_pipeline.hpp>
#include "range_allocator.h"
#include "raytracing.h"

// shared buffers for compacted BLASes. a buffer of its own takes up at least 64 KB, and most meshes need less than that
class BlasPool
{
public:
	static constexpr uint64_t PageSize = 64 * 1024; // smallest piece of memory that a buffer can have

	struct Chunk;

	struct Allocation
	{
		Chunk *chunk = nullptr;
		uint64_t offset = 0;
		uint64_t size = 0;

		explicit operator bool() const { return chunk != nullptr; }
		reshade::api::buffer_range range() const;
	};

	BlasPool();
	~BlasPool();

	Allocation allocate(reshade::api::device *d, uint64_t size);
	// the memory can be handed out again right away. the gpu may still trace against the old content at that point, which is
	// fine as long as there is a barrier before the memory is written
	void free(Allocation &allocation);
	// all allocations have to be freed before
	void destroy();

	// waits for everything that uses the buffers of these allocations
	static void barrier(reshade::api::command_list *cmd_list, const std::vector<Allocation> &allocations);

	uint64_t get_memory() const;

private:
	std::vector<std::unique_ptr<Chunk>> m_chunks;
};
