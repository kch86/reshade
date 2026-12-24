#pragma once

#include "hash.h"

// hash of what the game wrote to a buffer or texture. identifies the same content in every run, while handles change
class ContentHash
{
public:
	uint64_t get() const { return m_hash; }

	// call this for every write.
	// dynamic resources get new content all the time, so they keep the hash of their first content
	void write(const void *data, uint64_t offset, uint64_t size, uint64_t resource_size, bool dynamic)
	{
		if (offset == 0 && size == resource_size)
		{
			if (dynamic && m_hash != 0)
				return;

			m_hash = hash::hash(data, static_cast<size_t>(size));
			m_filled = size;
		}
		else if (m_filled < resource_size)
		{
			// filled in parts, include all of them until the resource had enough data to be full.
			// later small updates are ignored, or the hash would never settle
			const uint64_t parts[] = { m_hash, offset, size, hash::hash(data, static_cast<size_t>(size)) };
			m_hash = hash::hash(parts, sizeof(parts));
			m_filled += size;
		}
	}

private:
	uint64_t m_hash = 0; // 0 if nothing was written yet
	uint64_t m_filled = 0;
};
