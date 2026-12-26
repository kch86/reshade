#pragma once

#include <algorithm>
#include <assert.h>
#include <optional>
#include <stdint.h>
#include <vector>

// hands out ranges of a block of memory, first fit
class RangeAllocator
{
public:
	explicit RangeAllocator(uint64_t size)
		: m_size(size)
		, m_free{ { 0, size } }
	{
	}

	// returns the offset, or nothing if there is no free range that is big enough
	std::optional<uint64_t> allocate(uint64_t size)
	{
		const auto range = std::find_if(m_free.begin(), m_free.end(), [size](const Range &r) { return r.size >= size; });
		if (range == m_free.end())
			return std::nullopt;

		const uint64_t offset = range->offset;
		range->offset += size;
		range->size -= size;
		if (range->size == 0)
			m_free.erase(range);
		return offset;
	}

	// takes the same size as allocate
	void free(uint64_t offset, uint64_t size)
	{
		// the free ranges are sorted, and neighbors are always merged
		auto next = std::lower_bound(m_free.begin(), m_free.end(), offset, [](const Range &r, uint64_t o) { return r.offset < o; });
		assert(next == m_free.end() || offset + size <= next->offset);
		assert(next == m_free.begin() || std::prev(next)->offset + std::prev(next)->size <= offset);

		const bool touches_next = next != m_free.end() && offset + size == next->offset;
		const bool touches_prev = next != m_free.begin() && std::prev(next)->offset + std::prev(next)->size == offset;
		if (touches_prev && touches_next)
		{
			std::prev(next)->size += size + next->size;
			m_free.erase(next);
		}
		else if (touches_prev)
		{
			std::prev(next)->size += size;
		}
		else if (touches_next)
		{
			next->offset = offset;
			next->size += size;
		}
		else
		{
			m_free.insert(next, { offset, size });
		}
	}

	bool empty() const { return m_free.size() == 1 && m_free[0].size == m_size; }
	uint64_t size() const { return m_size; }

private:
	struct Range
	{
		uint64_t offset;
		uint64_t size;
	};

	uint64_t m_size;
	std::vector<Range> m_free;
};
