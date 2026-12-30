#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// finds out where lights are from the meshes of the game
namespace light_placement
{
	struct Vec3
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
	};

	inline Vec3 operator-(const Vec3 &a, const Vec3 &b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	inline Vec3 operator+(const Vec3 &a, const Vec3 &b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	inline Vec3 operator*(const Vec3 &a, float b) { return { a.x * b, a.y * b, a.z * b }; }
	inline float dot(const Vec3 &a, const Vec3 &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	inline Vec3 cross(const Vec3 &a, const Vec3 &b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	inline float length(const Vec3 &a) { return std::sqrt(dot(a, a)); }
	inline Vec3 normalize(const Vec3 &a) { return a * (1.0f / std::max(length(a), 1e-12f)); }

	// the space of a car mesh, in meters. x points to the front, y to the side and z up. the origin is close to the center
	enum class End
	{
		Front,
		Rear,
	};

	struct Lamp
	{
		Vec3 center;	// of the glass
		Vec3 outside;	// in front of the center of the glass
		Vec3 direction;	// away from the car
		float radius = 0.0f; // of a sphere around the center that holds all of the glass
		float disc_radius = 0.0f; // of a disc that faces the direction, about as large as the glass looks from there
	};

	// a flat rectangle
	struct Rect
	{
		Vec3 center;
		Vec3 normal;
		Vec3 axis;	// along the longer side
		float half_length = 0.0f;
		float half_width = 0.0f;
	};

	// finds the triangle that is the furthest away from the car at the y and z of pos, and returns its x there times front.
	// returns -INFINITY if there is none
	inline float find_surface(const std::vector<Vec3> &vertices, const Vec3 &pos, float front)
	{
		float surface = -INFINITY;
		for (size_t i = 0; i + 2 < vertices.size(); i += 3)
		{
			const Vec3 a = vertices[i] - pos, b = vertices[i + 1] - pos, c = vertices[i + 2] - pos;
			// twice the areas of the triangles between pos and each edge, seen from the front. they have the same sign if pos is inside
			const float wa = b.y * c.z - b.z * c.y;
			const float wb = c.y * a.z - c.z * a.y;
			const float wc = a.y * b.z - a.z * b.y;
			const float sum = wa + wb + wc;
			if (!(std::fabs(sum) > 1e-9f) || wa * sum < 0.0f || wb * sum < 0.0f || wc * sum < 0.0f)
				continue;
			surface = std::max(surface, (pos.x + (a.x * wa + b.x * wb + c.x * wc) / sum) * front);
		}
		return surface;
	}

	// one mesh has the glass of both sides, and sometimes the glass of both ends.
	// returns one lamp for each side that has glass at that end. get_vertex(i) returns the position of vertex i
	template<typename GetVertex>
	std::vector<Lamp> find_lamps(const uint32_t *indices, size_t index_count, End end, GetVertex &&get_vertex)
	{
		const float front = end == End::Front ? 1.0f : -1.0f;
		const float outside_distance = 0.01f;

		struct Side
		{
			Vec3 sum;
			float area = 0.0f;
			float facing_area = 0.0f; // seen from the front or rear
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

			const Vec3 n = cross(v[1] - v[0], v[2] - v[0]);
			const float area = 0.5f * length(n);

			Side &side = sides[center.y > 0.0f ? 1 : 0];
			side.sum.x += center.x * area;
			side.sum.y += center.y * area;
			side.sum.z += center.z * area;
			side.area += area;
			side.facing_area += 0.5f * std::fabs(n.x);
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
			// light that starts inside of the car would be blocked by it. most glass is swept back, so in front of all of it would be
			// far away from its center. the disc can cut through the glass, which doesn't block light
			float surface = find_surface(side.vertices, lamp.center, front);
			// the center can be between two lamps
			if (!std::isfinite(surface))
				surface = side.outermost;
			lamp.outside = { (surface + outside_distance) * front, lamp.center.y, lamp.center.z };
			lamp.direction = { front, 0.0f, 0.0f };
			Vec3 min = side.vertices[0];
			Vec3 max = side.vertices[0];
			for (const Vec3 &vertex : side.vertices)
			{
				min = { std::min(min.x, vertex.x), std::min(min.y, vertex.y), std::min(min.z, vertex.z) };
				max = { std::max(max.x, vertex.x), std::max(max.y, vertex.y), std::max(max.z, vertex.z) };

				lamp.radius = std::max(lamp.radius, length(vertex - lamp.center));
			}
			// same area as the glass, but it shouldn't stick out above or below a flat one
			lamp.disc_radius = std::sqrt(side.facing_area / 3.14159265f);
			lamp.disc_radius = std::min(lamp.disc_radius, 0.5f * std::min(max.y - min.y, max.z - min.z));
			lamp.disc_radius = std::max(lamp.disc_radius, 0.01f);
			lamps.push_back(lamp);
		}
		return lamps;
	}

	// traffic cars are one simple mesh, and their lamps are only painted on. their size tells where the lamps are.
	// returns one lamp for each side, get_vertex(i) returns the position of vertex i
	template<typename GetVertex>
	std::vector<Lamp> find_painted_lamps(const uint32_t *indices, size_t index_count, End end, GetVertex &&get_vertex)
	{
		const float front = end == End::Front ? 1.0f : -1.0f;
		const float outside_distance = 0.03f;

		float length = 0.0f, half_width = 0.0f, height = 0.0f;
		for (size_t i = 0; i < index_count; i++)
		{
			const Vec3 v = get_vertex(indices[i]);
			length = std::max(length, v.x * front);
			half_width = std::max(half_width, std::fabs(v.y));
			height = std::max(height, v.z);
		}
		if (!(length > 0.0f) || !(half_width > 0.0f) || !(height > 0.0f) || !std::isfinite(length + half_width + height))
			return {};

		std::vector<Lamp> lamps;
		for (const float side : { -1.0f, 1.0f })
		{
			Lamp lamp;
			// the lamps of trucks and buses are not much higher than those of cars
			lamp.center = { length * front, side * 0.75f * half_width, std::min(0.45f * height, 0.8f) };
			lamp.outside = { (length + outside_distance) * front, lamp.center.y, lamp.center.z };
			lamp.direction = { front, 0.0f, 0.0f };
			lamp.radius = 0.15f;
			lamp.disc_radius = 0.07f;
			lamps.push_back(lamp);
		}
		return lamps;
	}

	// one draw can have several objects, like the glow of all street lamps. returns a rectangle around each of them.
	// triangles belong to the same object if their bounding boxes are not further apart than max_gap.
	// the normals point to the same side as the direction
	template<typename GetVertex>
	std::vector<Rect> find_rects(const uint32_t *indices, size_t index_count, const Vec3 &direction, float max_gap, GetVertex &&get_vertex)
	{
		struct Object
		{
			Vec3 min, max;
			std::vector<Vec3> vertices; // 3 for each triangle
		};
		std::vector<Object> objects;

		for (size_t i = 0; i + 2 < index_count; i += 3)
		{
			const Vec3 v[3] = { get_vertex(indices[i]), get_vertex(indices[i + 1]), get_vertex(indices[i + 2]) };
			const float double_area = length(cross(v[1] - v[0], v[2] - v[0]));
			if (!(double_area > 1e-8f) || !std::isfinite(double_area))
				continue;

			Object object;
			object.min = { std::min({ v[0].x, v[1].x, v[2].x }), std::min({ v[0].y, v[1].y, v[2].y }), std::min({ v[0].z, v[1].z, v[2].z }) };
			object.max = { std::max({ v[0].x, v[1].x, v[2].x }), std::max({ v[0].y, v[1].y, v[2].y }), std::max({ v[0].z, v[1].z, v[2].z }) };
			object.vertices.assign(v, v + 3);

			// this triangle can connect objects that were separate until now. the box grows with each of them, so start over then
			for (size_t j = 0; j < objects.size();)
			{
				Object &other = objects[j];
				const bool is_close =
					object.min.x <= other.max.x + max_gap && other.min.x <= object.max.x + max_gap &&
					object.min.y <= other.max.y + max_gap && other.min.y <= object.max.y + max_gap &&
					object.min.z <= other.max.z + max_gap && other.min.z <= object.max.z + max_gap;
				if (!is_close)
				{
					j++;
					continue;
				}

				object.min = { std::min(object.min.x, other.min.x), std::min(object.min.y, other.min.y), std::min(object.min.z, other.min.z) };
				object.max = { std::max(object.max.x, other.max.x), std::max(object.max.y, other.max.y), std::max(object.max.z, other.max.z) };
				object.vertices.insert(object.vertices.end(), other.vertices.begin(), other.vertices.end());
				objects.erase(objects.begin() + j);
				j = 0;
			}
			objects.push_back(std::move(object));
		}

		std::vector<Rect> rects;
		for (const Object &object : objects)
		{
			// the winding can differ between the triangles
			Vec3 normal;
			for (size_t i = 0; i < object.vertices.size(); i += 3)
			{
				const Vec3 *v = &object.vertices[i];
				const Vec3 n = cross(v[1] - v[0], v[2] - v[0]);
				normal = normal + n * (dot(n, direction) < 0.0f ? -1.0f : 1.0f);
			}
			// nothing faces this way
			if (!(length(normal) > 1e-8f))
				continue;

			Rect best;
			best.normal = normalize(normal);
			float best_area = INFINITY;
			// the smallest rectangle always has a side along an edge, if the edge is on the outside
			for (size_t i = 0; i < object.vertices.size(); i++)
			{
				const Vec3 &next = object.vertices[i % 3 == 2 ? i - 2 : i + 1];
				Vec3 axis = next - object.vertices[i];
				axis = axis - best.normal * dot(axis, best.normal);
				if (!(length(axis) > 1e-4f))
					continue;
				axis = normalize(axis);
				const Vec3 other_axis = cross(best.normal, axis);

				float min[3] = { INFINITY, INFINITY, INFINITY };
				float max[3] = { -INFINITY, -INFINITY, -INFINITY };
				for (const Vec3 &vertex : object.vertices)
				{
					const float p[3] = { dot(vertex, axis), dot(vertex, other_axis), dot(vertex, best.normal) };
					for (int j = 0; j < 3; j++)
					{
						min[j] = std::min(min[j], p[j]);
						max[j] = std::max(max[j], p[j]);
					}
				}

				const float size[2] = { max[0] - min[0], max[1] - min[1] };
				if (size[0] * size[1] >= best_area)
					continue;
				best_area = size[0] * size[1];
				best.center = axis * (0.5f * (min[0] + max[0])) + other_axis * (0.5f * (min[1] + max[1])) + best.normal * (0.5f * (min[2] + max[2]));
				best.axis = size[0] >= size[1] ? axis : other_axis;
				best.half_length = 0.5f * std::max(size[0], size[1]);
				best.half_width = 0.5f * std::min(size[0], size[1]);
			}
			if (std::isfinite(best_area))
				rects.push_back(best);
		}
		return rects;
	}

	struct NeonTube
	{
		Vec3 ends[2];
		float half_width = 0.0f;
		float color[3] = {}; // of the vertices, 0 to 1
	};

	// the game draws the glow of a tube with quads that face the camera. two of them meet in the middle of the tube: both ends of
	// that edge are at the center of the texture. the others are the round ends, and don't have such an edge.
	// get_vertex(i) returns the position, uv and color of the 4 vertices, in the order of a triangle fan
	template<typename GetVertex>
	bool find_neon_tube(GetVertex &&get_vertex, NeonTube &tube)
	{
		struct Vertex
		{
			Vec3 pos;
			float uv[2];
			float color[3];
		};
		Vertex v[4];
		for (uint32_t i = 0; i < 4; i++)
			get_vertex(i, v[i].pos, v[i].uv, v[i].color);

		const auto is_center = [](const Vertex &vertex) { return std::abs(vertex.uv[0] - 0.5f) < 0.01f && std::abs(vertex.uv[1] - 0.5f) < 0.01f; };
		for (uint32_t i = 0; i < 4; i++)
		{
			const Vertex &begin = v[i];
			const Vertex &end = v[(i + 1) % 4];
			if (!is_center(begin) || !is_center(end))
				continue;

			tube.ends[0] = begin.pos;
			tube.ends[1] = end.pos;
			tube.half_width = length(v[(i + 2) % 4].pos - end.pos);
			for (uint32_t j = 0; j < 3; j++)
				tube.color[j] = begin.color[j];
			return length(end.pos - begin.pos) > 1e-3f && tube.half_width > 1e-3f;
		}
		return false;
	}
}
