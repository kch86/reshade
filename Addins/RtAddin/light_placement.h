#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

// finds out where the lamps of a car are from the mesh of their glass
namespace light_placement
{
	struct Vec3
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
	};

	inline Vec3 operator-(const Vec3 &a, const Vec3 &b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }

	// the space of a car mesh, in meters. x points to the front, y to the side and z up. the origin is close to the center
	enum class End
	{
		Front,
		Rear,
	};

	struct Lamp
	{
		Vec3 center;	// of the glass
		Vec3 outside;	// in front of all of the glass
		Vec3 direction;	// away from the car
		float radius = 0.0f; // of a sphere around the center that holds all of the glass
	};

	// one mesh has the glass of both sides, and sometimes the glass of both ends.
	// returns one lamp for each side that has glass at that end. get_vertex(i) returns the position of vertex i
	template<typename GetVertex>
	std::vector<Lamp> find_lamps(const uint32_t *indices, size_t index_count, End end, GetVertex &&get_vertex)
	{
		const float front = end == End::Front ? 1.0f : -1.0f;
		const float outside_distance = 0.03f;

		struct Side
		{
			Vec3 sum;
			float area = 0.0f;
			float outermost = 0.0f;
			std::vector<Vec3> vertices;
		};
		Side sides[2];

		for (size_t i = 0; i + 2 < index_count; i += 3)
		{
			const Vec3 v[3] = { get_vertex(indices[i]), get_vertex(indices[i + 1]), get_vertex(indices[i + 2]) };
			const Vec3 center = { (v[0].x + v[1].x + v[2].x) / 3.0f, (v[0].y + v[1].y + v[2].y) / 3.0f, (v[0].z + v[1].z + v[2].z) / 3.0f };
			if (!(center.x * front > 0.0f))
				continue;

			const Vec3 a = v[1] - v[0];
			const Vec3 b = v[2] - v[0];
			const Vec3 n = { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
			const float area = 0.5f * std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);

			Side &side = sides[center.y > 0.0f ? 1 : 0];
			side.sum.x += center.x * area;
			side.sum.y += center.y * area;
			side.sum.z += center.z * area;
			side.area += area;
			for (const Vec3 &vertex : v)
			{
				side.outermost = std::max(side.outermost, vertex.x * front);
				side.vertices.push_back(vertex);
			}
		}

		std::vector<Lamp> lamps;
		for (const Side &side : sides)
		{
			if (!(side.area > 0.0f) || !std::isfinite(side.area))
				continue;

			Lamp lamp;
			lamp.center = { side.sum.x / side.area, side.sum.y / side.area, side.sum.z / side.area };
			// a beam that starts inside of the car would be blocked by it
			lamp.outside = { (side.outermost + outside_distance) * front, lamp.center.y, lamp.center.z };
			lamp.direction = { front, 0.0f, 0.0f };
			for (const Vec3 &vertex : side.vertices)
			{
				const Vec3 d = vertex - lamp.center;
				lamp.radius = std::max(lamp.radius, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z));
			}
			lamps.push_back(lamp);
		}
		return lamps;
	}
}
