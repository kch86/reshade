#pragma once

#include "light_placement.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <vector>

// how much of the rain reaches a road. the game marks the places under tunnels and bridges, which it uses to stop the drops on the
// camera. this has no dependencies on the game or on d3d, so it can be tested on its own
namespace rain_cover
{
	using light_placement::Vec3;

	struct Point
	{
		float x = 0.0f, y = 0.0f;
	};

	// a covered place from above
	struct Zone
	{
		float roof = 0.0f; // height. what is above it gets wet
		Point low, high; // bounds of the points
		std::vector<Point> points;
	};

	// part of a mesh that is equally wet
	struct Run
	{
		uint32_t first_index = 0;
		uint32_t index_count = 0;
		float sky_visibility = 1.0f; // 0 under a roof, 1 in the open
	};

	// the road gets wet over this distance in front of a roof. it's dry from the edge on, because the zones don't tell where the walls
	// are, and the rain doesn't come in through those
	constexpr float EdgeWidth = 6.0f;
	// each step is its own mesh in the bvh, so keep it to a few
	constexpr uint32_t VisibilitySteps = 4;

	// goes through a list of the zones of the game. false if it isn't one
	inline bool read_zones(const uint8_t *data, size_t size, std::vector<Zone> &zones)
	{
		constexpr size_t HeaderSize = 0x44;
		constexpr int32_t TypeCount = 21;
		// the two types that the game looks for
		constexpr int32_t FirstCoveredType = 5;
		constexpr int32_t LastCoveredType = 6;

		zones.clear();
		for (size_t offset = 0; offset < size;)
		{
			if (size - offset < HeaderSize)
				return false;
			const uint8_t *const entry = data + offset;
			int32_t type;
			int16_t point_count, entry_size;
			memcpy(&type, entry, sizeof(type));
			memcpy(&point_count, entry + 0x40, sizeof(point_count));
			memcpy(&entry_size, entry + 0x42, sizeof(entry_size));
			if (type < 0 || type >= TypeCount || point_count < 0 || entry_size < int32_t(HeaderSize + point_count * sizeof(Point)) ||
				size_t(entry_size) > size - offset)
				return false;

			if (type >= FirstCoveredType && type <= LastCoveredType && point_count >= 3)
			{
				Zone zone;
				memcpy(&zone.roof, entry + 0x14, sizeof(zone.roof));
				memcpy(&zone.low, entry + 0x20, sizeof(zone.low));
				memcpy(&zone.high, entry + 0x28, sizeof(zone.high));
				zone.points.resize(point_count);
				memcpy(zone.points.data(), entry + HeaderSize, point_count * sizeof(Point));
				zones.push_back(std::move(zone));
			}
			offset += entry_size;
		}
		return true;
	}

	inline bool is_inside(const Zone &zone, const Point &p)
	{
		if (p.x < zone.low.x || p.y < zone.low.y || p.x > zone.high.x || p.y > zone.high.y)
			return false;
		bool inside = false;
		for (size_t i = 0, j = zone.points.size() - 1; i < zone.points.size(); j = i++)
		{
			const Point &a = zone.points[i], &b = zone.points[j];
			if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x)
				inside = !inside;
		}
		return inside;
	}

	// 0 under a roof, and up to 1 with the distance to the closest one
	inline float get_sky_visibility(const std::vector<Zone> &zones, const Vec3 &pos)
	{
		// two rings around the point, turned against each other
		constexpr float D = 0.70710678f;
		constexpr float C = 0.92387953f, S = 0.38268343f;
		constexpr Point Offsets[] = {
			{ 0, 0 },
			{ 1, 0 }, { D, D }, { 0, 1 }, { -D, D }, { -1, 0 }, { -D, -D }, { 0, -1 }, { D, -D },
			{ 0.5f * C, 0.5f * S }, { -0.5f * S, 0.5f * C }, { -0.5f * C, -0.5f * S }, { 0.5f * S, -0.5f * C },
		};

		uint32_t covered = 0;
		for (const Point &offset : Offsets)
		{
			const Point p = { pos.x + offset.x * EdgeWidth, pos.y + offset.y * EdgeWidth };
			covered += std::any_of(zones.begin(), zones.end(), [&](const Zone &zone) { return pos.z < zone.roof && is_inside(zone, p); });
		}
		// about half of the surroundings are covered at a straight edge
		return std::max(1.0f - 2.0f * float(covered) / float(std::size(Offsets)), 0.0f);
	}

	// splits a mesh where a roof starts or ends. vertices has 3 positions for each triangle, in the space of the world.
	// one run if all of it is equally wet
	inline std::vector<Run> split_mesh(const std::vector<Zone> &zones, const std::vector<Vec3> &vertices)
	{
		const auto is_shared_edge = [&](size_t a, size_t b) {
			int shared = 0;
			for (int i = 0; i < 3; i++)
				for (int j = 0; j < 3; j++)
					shared += memcmp(&vertices[a + i], &vertices[b + j], sizeof(Vec3)) == 0;
			return shared == 2;
		};

		std::vector<Run> runs;
		for (size_t i = 0; i + 2 < vertices.size();)
		{
			// the two triangles of a quad stay together, or the edge of the wet part would be a zigzag
			const size_t count = i + 5 < vertices.size() && is_shared_edge(i, i + 3) ? 6 : 3;
			Vec3 center;
			for (size_t j = i; j < i + count; j++)
				center = center + vertices[j] * (1.0f / float(count));

			const float visibility = std::round(get_sky_visibility(zones, center) * VisibilitySteps) / VisibilitySteps;
			if (runs.empty() || runs.back().sky_visibility != visibility)
				runs.push_back({ .first_index = uint32_t(i), .sky_visibility = visibility });
			runs.back().index_count += uint32_t(count);
			i += count;
		}
		return runs;
	}
}
