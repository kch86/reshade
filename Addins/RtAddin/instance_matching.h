#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

// finds where each instance of a mesh was last frame.
// the draw order can't be used for this. when a wheel enters the view, every wheel drawn after it shifts by one
namespace instance_matching
{
	struct Position
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
	};

	constexpr uint32_t NoMatch = ~0u;

	// didn't move at all. allows for the rounding in the world matrices
	constexpr float StaticErrorSq = 1e-3f * 1e-3f;
	// close enough to where the instance was expected to accept without looking at the others (in world units)
	constexpr float CloseErrorSq = 0.1f * 0.1f;
	// anything further away than this is treated as another object, or as a teleport
	constexpr float MaxErrorSq = 3.0f * 3.0f;

	inline float distance_sq(const Position &a, const Position &b)
	{
		const float x = a.x - b.x;
		const float y = a.y - b.y;
		const float z = a.z - b.z;
		return x * x + y * y + z * z;
	}

	// keep one of these around and reuse it, so it stops allocating once it has seen the largest mesh
	class Matcher
	{
	public:
		std::vector<Position> current;	// in: position of each instance in this frame
		std::vector<Position> prev;		// in: position of each instance in last frame
		std::vector<Position> expected;	// in: same order as prev, where the instance would be if it kept moving
		std::vector<uint32_t> matches;	// out: index into prev for each current instance, or NoMatch if it is new

		void clear()
		{
			current.clear();
			prev.clear();
			expected.clear();
		}

		// every previous instance is used at most once
		void run()
		{
			const uint32_t current_count = static_cast<uint32_t>(current.size());
			const uint32_t prev_count = static_cast<uint32_t>(expected.size());

			matches.assign(current_count, NoMatch);
			m_used.assign(prev_count, 0);

			// most instances don't move, or are where they were expected. check for the ones that don't move first,
			// or a wrong velocity could keep matching an instance to its neighbor
			uint32_t matched = match_close(prev, StaticErrorSq);
			if (matched < std::min(current_count, prev_count))
				matched += match_close(expected, CloseErrorSq);
			if (matched == std::min(current_count, prev_count))
				return;

			// the rest just started, stopped, or are new. pair them up, closest first
			m_pairs.clear();
			for (uint32_t c = 0; c < current_count; c++)
			{
				if (matches[c] != NoMatch)
					continue;

				for (uint32_t p = 0; p < prev_count; p++)
				{
					const float dist = distance_sq(current[c], expected[p]);
					if (!m_used[p] && dist < MaxErrorSq)
						m_pairs.push_back({ dist, c, p });
				}
			}
			std::sort(m_pairs.begin(), m_pairs.end());

			for (const Pair &pair : m_pairs)
			{
				if (matches[pair.current] == NoMatch && !m_used[pair.prev])
				{
					matches[pair.current] = pair.prev;
					m_used[pair.prev] = 1;
				}
			}
		}

	private:
		// takes the first unused instance within the error. when some instances appear or disappear, the rest are still
		// drawn in the same order, so this continues from the last match before searching the others
		uint32_t match_close(const std::vector<Position> &candidates, float max_error_sq)
		{
			const uint32_t count = static_cast<uint32_t>(candidates.size());
			uint32_t matched = 0;
			uint32_t next = 0;
			for (uint32_t c = 0; c < current.size(); c++)
			{
				if (matches[c] != NoMatch)
					continue;

				for (uint32_t i = 0; i < count; i++)
				{
					const uint32_t p = next + i < count ? next + i : next + i - count;
					if (!m_used[p] && distance_sq(current[c], candidates[p]) < max_error_sq)
					{
						matches[c] = p;
						m_used[p] = 1;
						matched++;
						next = p + 1 < count ? p + 1 : 0;
						break;
					}
				}
			}
			return matched;
		}

		struct Pair
		{
			float dist;
			uint32_t current, prev;

			bool operator<(const Pair &other) const
			{
				if (dist != other.dist)
					return dist < other.dist;
				return current != other.current ? current < other.current : prev < other.prev;
			}
		};

		std::vector<uint8_t> m_used;
		std::vector<Pair> m_pairs;
	};
}
