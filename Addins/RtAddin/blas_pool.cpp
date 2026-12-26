#include "blas_pool.h"

#include <algorithm>
#include <reshade.hpp>

using namespace reshade::api;

constexpr uint64_t ChunkSize = 2 * 1024 * 1024;
constexpr uint64_t BlasAlignment = 256; // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT

struct BlasPool::Chunk
{
	scopedresource buffer;
	RangeAllocator ranges;
};

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
	return (value + alignment - 1) & ~(alignment - 1);
}

BlasPool::BlasPool() = default;
BlasPool::~BlasPool() = default;

buffer_range BlasPool::Allocation::range() const
{
	return { .buffer = chunk->buffer.handle(), .offset = offset, .size = size };
}

BlasPool::Allocation BlasPool::allocate(device *d, uint64_t size)
{
	size = align_up(size, BlasAlignment);

	for (const auto &chunk : m_chunks)
	{
		if (const auto offset = chunk->ranges.allocate(size))
			return { chunk.get(), *offset, size };
	}

	const uint64_t chunk_size = std::max(ChunkSize, align_up(size, PageSize));

	resource buffer;
	ThrowIfFailed(d->create_resource(
		resource_desc(chunk_size, memory_heap::gpu_only, resource_usage::acceleration_structure),
		nullptr, resource_usage::acceleration_structure, &buffer));

	m_chunks.push_back(std::unique_ptr<Chunk>(new Chunk{ scopedresource(d, buffer), RangeAllocator(chunk_size) }));
	Chunk *const chunk = m_chunks.back().get();
	return { chunk, *chunk->ranges.allocate(size), size };
}

void BlasPool::free(Allocation &allocation)
{
	if (!allocation)
		return;

	Chunk *const chunk = allocation.chunk;
	chunk->ranges.free(allocation.offset, allocation.size);
	allocation = {};

	// the buffer itself is only destroyed once the gpu is done with it
	if (chunk->ranges.empty())
		std::erase_if(m_chunks, [chunk](const auto &c) { return c.get() == chunk; });
}

void BlasPool::destroy()
{
	m_chunks.clear();
}

void BlasPool::barrier(command_list *cmd_list, const std::vector<Allocation> &allocations)
{
	std::vector<Chunk *> chunks;
	for (const Allocation &allocation : allocations)
	{
		if (std::find(chunks.begin(), chunks.end(), allocation.chunk) == chunks.end())
			chunks.push_back(allocation.chunk);
	}
	for (Chunk *chunk : chunks)
		cmd_list->barrier(chunk->buffer.handle(), resource_usage::unordered_access, resource_usage::unordered_access);
}

uint64_t BlasPool::get_memory() const
{
	uint64_t memory = 0;
	for (const auto &chunk : m_chunks)
		memory += chunk->ranges.size();
	return memory;
}
