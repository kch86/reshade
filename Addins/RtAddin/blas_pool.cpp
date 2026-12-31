#include "blas_pool.h"

#include <algorithm>
#include <reshade.hpp>

using namespace reshade::api;

constexpr uint64_t BufferSize = 4 * 1024 * 1024;
constexpr uint64_t BlasAlignment = 256; // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT

buffer_range BlasPool::allocate(device *d, uint64_t size)
{
	size = (size + BlasAlignment - 1) & ~(BlasAlignment - 1);

	for (const auto &buffer : m_buffers)
	{
		for (const auto [offset, free_size] : buffer->free_ranges)
		{
			if (free_size < size)
				continue;

			buffer->free_ranges.erase(offset);
			if (free_size > size)
				buffer->free_ranges[offset + size] = free_size - size;
			return { buffer->res.handle(), offset, size };
		}
	}

	const uint64_t buffer_size = std::max(BufferSize, size);
	resource res;
	ThrowIfFailed(d->create_resource(
		resource_desc(buffer_size, memory_heap::gpu_only, resource_usage::acceleration_structure),
		nullptr, resource_usage::acceleration_structure, &res));

	m_buffers.push_back(std::unique_ptr<Buffer>(new Buffer{ scopedresource(d, res), buffer_size, { { 0, buffer_size } } }));
	return allocate(d, size);
}

void BlasPool::free(const buffer_range &range)
{
	if (range.buffer == 0)
		return; // the BLAS was never built

	const auto buffer = std::find_if(m_buffers.begin(), m_buffers.end(), [&](const auto &b) { return b->res.handle() == range.buffer; });
	assert(buffer != m_buffers.end());

	auto &free_ranges = (*buffer)->free_ranges;
	auto it = free_ranges.emplace(range.offset, range.size).first;
	if (const auto next = std::next(it); next != free_ranges.end() && it->first + it->second == next->first)
	{
		it->second += next->second;
		free_ranges.erase(next);
	}
	if (it != free_ranges.begin())
	{
		if (const auto prev = std::prev(it); prev->first + prev->second == it->first)
		{
			prev->second += it->second;
			free_ranges.erase(it);
			it = prev;
		}
	}

	// the buffer itself is only destroyed once the gpu is done with it
	if (it->second == (*buffer)->size)
		m_buffers.erase(buffer);
}
