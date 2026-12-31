#include "scene_lights.h"
#include "camera.h"
#include "dxhelpers.h"
#include "hash.h"
#include "level_lamps.h"

#include <reshade.hpp>

#include <DirectXCollision.h>
#include <DirectXPackedVector.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <utility>

using namespace DirectX;
using namespace reshade::api;

SceneLights::Placements SceneLights::find_placements(const lightdb::LightDef &light, const Mesh &mesh)
{
	const uint64_t ib_size = uint64_t(mesh.index_count) * mesh.index_stride;

	// the copies of the buffers are in upload heaps. reading those is slow, but it only happens once for each mesh
	std::vector<uint32_t> indices(mesh.index_count);
	void *ptr = nullptr;
	if (!mesh.device->map_buffer_region(mesh.ib, mesh.ib_offset, ib_size, map_access::read_only, &ptr))
		return {};
	for (uint32_t i = 0; i < mesh.index_count; i++)
	{
		if (mesh.index_stride == 2)
			indices[i] = static_cast<const uint16_t *>(ptr)[i];
		else
			indices[i] = static_cast<const uint32_t *>(ptr)[i];
	}
	mesh.device->unmap_buffer_region(mesh.ib);

	if (indices.empty())
		return {};
	const uint64_t vertex_count = uint64_t(*std::max_element(indices.begin(), indices.end())) + 1;
	const uint64_t used_size = (vertex_count - 1) * mesh.vertex_stride + sizeof(light_placement::Vec3);
	if (mesh.vb_offset + used_size > mesh.vb_size)
		return {};

	if (!mesh.device->map_buffer_region(mesh.vb, mesh.vb_offset, used_size, map_access::read_only, &ptr))
		return {};
	const auto get_vertex = [&](uint32_t index) {
		light_placement::Vec3 pos;
		memcpy(&pos, static_cast<const uint8_t *>(ptr) + size_t(index) * mesh.vertex_stride, sizeof(pos));
		return pos;
	};

	const Placements placements = find_placements(light, indices, get_vertex);
	mesh.device->unmap_buffer_region(mesh.vb);
	return placements;
}

template<typename GetVertex>
SceneLights::Placements SceneLights::find_placements(const lightdb::LightDef &light, const std::vector<uint32_t> &indices, GetVertex &&get_vertex)
{
	Placements placements;
	if (lightdb::is_car_lamp(light.place))
	{
		const std::vector<light_placement::Lamp> lamps = light.place == lightdb::Place::CarLamps ?
			light_placement::find_lamps(indices.data(), indices.size(), light.end, get_vertex) :
			light_placement::find_painted_lamps(indices.data(), indices.size(), light.end, get_vertex);
		for (const light_placement::Lamp &lamp : lamps)
		{
			placements.push_back({
				.pos = lamp.outside,
				.dir = lamp.direction,
				.disc_radius = lamp.disc_radius,
				.glow_pos = lamp.center,
				// the parts behind the glass can be a bit further away than the glass itself
				.glow_radius = lamp.radius + 0.2f,
			});
		}
	}
	else
	{
		const float max_gap = 0.05f;
		for (const light_placement::Rect &rect : light_placement::find_rects(indices.data(), indices.size(), light.direction, max_gap, get_vertex))
		{
			placements.push_back({
				.pos = rect.center,
				// a rect lies on its object, but the glow of a lamp can face any way
				.dir = light.shape == lightdb::Shape::Rect ? rect.normal : light.direction,
				.axis = rect.axis,
				.half_length = rect.half_length,
				.half_width = rect.half_width,
				.disc_radius = rect.half_width,
			});
		}
	}
	return placements;
}

void SceneLights::add_draw(const mtrldb::DrawKey &key, const XMMATRIX &wvp, const Mesh &mesh)
{
	for (const lightdb::LightDef *light : m_matches)
	{
		if (light->place == lightdb::Place::Fixed)
		{
			m_draws.push_back({
				.light = *light,
				.placement = { .pos = light->position, .dir = light->direction, .axis = light->axis },
				.wvp = wvp,
			});
			continue;
		}
		// its draws come with on_draw_quad
		if (light->place == lightdb::Place::NeonTubes)
			continue;

		// the buffers don't have all of their data yet
		if (key.vb == 0 || key.ib == 0)
			continue;

		// everything that find_placements uses
		struct
		{
			uint64_t vb, ib, vb_offset, ib_offset;
			uint32_t index_count;
			uint32_t place, end, shape;
			light_placement::Vec3 direction;
			uint32_t pad;
		} const id = {
			key.vb, key.ib, mesh.vb_offset, mesh.ib_offset, mesh.index_count,
			static_cast<uint32_t>(light->place), static_cast<uint32_t>(light->end), static_cast<uint32_t>(light->shape), light->direction, 0
		};
		static_assert(sizeof(id) == 64, "padding would end up in the hash");
		const uint64_t hash = hash::hash(&id, sizeof(id));

		auto placements = m_placements.find(hash);
		if (placements == m_placements.end())
			placements = m_placements.emplace(hash, find_placements(*light, mesh)).first;

		if (!placements->second.empty())
			m_draws.push_back({ .light = *light, .placements = &placements->second, .wvp = wvp });
	}
}

void SceneLights::add_neon_tube(const light_placement::NeonTube &tube)
{
	for (const lightdb::LightDef *light : m_matches)
	{
		if (light->place != lightdb::Place::NeonTubes)
			continue;

		// the quads turn with the camera, so only their middle is part of the tube
		const light_placement::Vec3 axis = light_placement::normalize(tube.ends[1] - tube.ends[0]);
		const light_placement::Vec3 dir = light->direction - axis * light_placement::dot(axis, light->direction);
		if (!(light_placement::length(dir) > 1e-3f))
			continue;

		Draw draw = {
			.light = *light,
			.placement = {
				.pos = (tube.ends[0] + tube.ends[1]) * 0.5f,
				.dir = light_placement::normalize(dir),
				.axis = axis,
				.half_length = 0.5f * light_placement::length(tube.ends[1] - tube.ends[0]),
				.half_width = tube.half_width,
			},
			.wvp = XMMatrixIdentity(),
			.is_world = true,
		};

		// only take over the hue. the brightness is in the db
		const float max_color = std::max({ tube.color[0], tube.color[1], tube.color[2] });
		if (!(max_color > 0.0f))
			continue;
		for (int i = 0; i < 3; i++)
		{
			const float hue = std::pow(tube.color[i] / max_color, 2.2f);
			draw.light.color[i] *= hue;
			draw.light.color_end[i] *= hue;
			draw.light.fog_color[i] *= hue;
		}
		m_draws.push_back(std::move(draw));
	}
}

void SceneLights::add_sun(const XMFLOAT3 &direction, float intensity, float radius)
{
	RtLight light = {};
	light.type = Light_Sun;
	light.fog_scale = { 1.0f, 1.0f, 1.0f };
	light.dir = direction;
	light.radius = radius;
	// the intensity is the radiance leaving a white diffuse surface that faces the sun.
	// the matching irradiance is pi times that, which cancels the 1/pi in the diffuse brdf
	light.color = { intensity * XM_PI, intensity * XM_PI, intensity * XM_PI };
	m_lights.push_back(light);
}

void SceneLights::add_persistent_light(const RtLight &light, float pers_dist, float white_luminance)
{
	// the position is a bit different in every frame, and between the near and the far version of a lamp
	const float max_distance = 0.5f;
	for (PersistentLight &other : m_persistent_lights)
	{
		const XMVECTOR delta = XMVectorSubtract(XMLoadFloat3(&other.light.pos), XMLoadFloat3(&light.pos));
		if (XMVectorGetX(XMVector3LengthSq(delta)) < max_distance * max_distance)
		{
			other = { light, pers_dist, white_luminance };
			return;
		}
	}
	m_persistent_lights.push_back({ light, pers_dist, white_luminance });
}

void SceneLights::update_car(const XMMATRIX &viewproj, const game_car::Place &car)
{
	const XMVECTOR car_pos = XMVectorSet(car.pos[0], car.pos[1], car.pos[2], 0.0f);
	XMVECTOR car_axes[3];
	for (int i = 0; i < 3; i++)
		car_axes[i] = XMVectorSet(car.axes[i][0], car.axes[i][1], car.axes[i][2], 0.0f);

	// the lamps of all cars have the same material. the other cars can't be this close, because they would be inside of this one
	const float max_distance = 1.5f;
	bool is_drawn = false;
	const XMMATRIX inv_viewproj = XMMatrixInverse(nullptr, remove_depth(viewproj));
	for (const Draw &draw : m_draws)
	{
		if (draw.light.place != lightdb::Place::CarLamps)
			continue;
		// the axes of the mesh and its origin are in the rows after this
		const XMMATRIX axes = XMMatrixTranspose(inv_viewproj * remove_depth(draw.wvp));
		const XMVECTOR delta = XMVectorSetW(XMVectorSubtract(axes.r[3], car_pos), 0.0f);
		if (XMVectorGetX(XMVector3Length(delta)) > max_distance)
			continue;
		if (!is_drawn)
			m_car_draws.clear();
		is_drawn = true;
		m_car_draws.push_back({ .draw = draw });
		XMStoreFloat3(&m_car_draws.back().offset, XMVectorSet(
			XMVectorGetX(XMVector3Dot(axes.r[0], delta)), XMVectorGetX(XMVector3Dot(axes.r[1], delta)), XMVectorGetX(XMVector3Dot(axes.r[2], delta)), 0.0f));
	}
	if (is_drawn)
		return;

	for (const CarDraw &hidden : m_car_draws)
	{
		XMVECTOR origin = XMVectorAdd(car_pos, XMVectorScale(car_axes[0], hidden.offset.x));
		origin = XMVectorAdd(origin, XMVectorScale(car_axes[1], hidden.offset.y));
		origin = XMVectorAdd(origin, XMVectorScale(car_axes[2], hidden.offset.z));

		Draw draw = hidden.draw;
		draw.wvp = XMMatrixTranspose(XMMATRIX(car_axes[0], car_axes[1], car_axes[2], XMVectorSetW(origin, 1.0f)));
		draw.is_world = true;
		m_draws.push_back(std::move(draw));
	}
}

void SceneLights::add_local_lights(const XMMATRIX &viewproj, const XMVECTOR &camera_pos, const game_car::Place *car, float brightness, float white_luminance)
{
	const size_t draw_count = m_draws.size();
	if (car)
		update_car(viewproj, *car);

	// the lamps that are still drawn are added again below
	std::erase_if(m_persistent_lights, [&](const PersistentLight &other) {
		return XMVectorGetX(XMVector3Length(XMVectorSubtract(XMLoadFloat3(&other.light.pos), camera_pos))) > other.pers_dist;
	});

	// these come after the draws, so they replace the same lamps from there. the matrices of the draws are less exact
	if (m_use_level_lamps)
	{
		for (const LevelLamp &lamp : m_level_lamps)
		{
			const lightdb::LightDef &def = m_level_lights[lamp.light];
			if (XMVectorGetX(XMVector3Length(XMVectorSubtract(XMLoadFloat3(&lamp.pos), camera_pos))) < def.pers_dist)
				m_draws.push_back({ .light = def, .placement = lamp.placement, .wvp = XMLoadFloat4x4(&lamp.world), .is_world = true });
		}
	}

	const XMMATRIX inv_viewproj = XMMatrixInverse(nullptr, remove_depth(viewproj));
	for (const Draw &draw : m_draws)
	{
		// column vectors, so the translation is in the last column. see bvh_manager::build_tlas
		const XMMATRIX world = draw.is_world ? draw.wvp : inv_viewproj * remove_depth(draw.wvp);
		auto transform = [&](const light_placement::Vec3 &v, float w) {
			const XMVECTOR vec = XMVectorSet(v.x, v.y, v.z, w);
			return XMVectorSet(
				XMVectorGetX(XMVector4Dot(world.r[0], vec)), XMVectorGetX(XMVector4Dot(world.r[1], vec)), XMVectorGetX(XMVector4Dot(world.r[2], vec)), 0.0f);
		};

		const lightdb::LightDef &def = draw.light;
		const Placement *const placements = draw.placements ? draw.placements->data() : &draw.placement;
		const size_t count = draw.placements ? draw.placements->size() : 1;

		for (size_t i = 0; i < count; i++)
		{
			const Placement &placement = placements[i];

			light_placement::Vec3 dir = placement.dir;
			if (lightdb::is_car_lamp(def.place))
			{
				// the car always stands on its wheels, so down is -z in its own space too
				dir = { placement.dir.x * cosf(def.down_angle), 0.0f, -sinf(def.down_angle) };
			}

			RtLight light = {};
			light.type = def.shape == lightdb::Shape::Rect ? Light_Rect : Light_Disc;
			XMStoreFloat3(&light.pos, transform(placement.pos + dir * def.offset, 1.0f));
			XMStoreFloat3(&light.dir, XMVector3Normalize(transform(dir, 0.0f)));
			if (light.type == Light_Rect)
			{
				XMStoreFloat3(&light.axis, XMVector3Normalize(transform(placement.axis, 0.0f)));
				light.half_length = def.size[0] > 0.0f ? 0.5f * def.size[0] : placement.half_length;
				light.half_width = def.size[1] > 0.0f ? 0.5f * def.size[1] : placement.half_width;
			}
			else
			{
				light.radius = def.size[0] > 0.0f ? 0.5f * def.size[0] : placement.disc_radius;
			}
			// if it is not a spot light, every direction is inside of the inner angle
			light.cos_inner = def.is_spot ? cosf(def.inner_angle) : -1.0f;
			light.cos_outer = def.is_spot ? cosf(def.outer_angle) : -2.0f;
			light.profile = def.profile;
			// relative to the color of the light, which can't add a color that the light doesn't have
			auto get_fog_scale = [&](int i) { return def.color[i] > 0.0f ? def.height_fog * def.fog_color[i] / def.color[i] : 0.0f; };
			light.fog_scale = { get_fog_scale(0), get_fog_scale(1), get_fog_scale(2) };
			if (light.profile != 0 && light.type == Light_Disc)
			{
				// the left side of a car is at y. seen from its rear lamps, that is on the right
				light_placement::Vec3 axis = placement.axis;
				if (lightdb::is_car_lamp(def.place))
					axis = { 0.0f, def.end == light_placement::End::Front ? 1.0f : -1.0f, 0.0f };

				// it has to be at a right angle to the direction. any axis is fine if there is none
				const XMVECTOR world_dir = XMLoadFloat3(&light.dir);
				XMVECTOR side = XMVector3Cross(world_dir, transform(axis, 0.0f));
				if (!(XMVectorGetX(XMVector3LengthSq(side)) > 1e-6f))
					side = XMVector3Orthogonal(world_dir);
				XMStoreFloat3(&light.axis, XMVector3Normalize(XMVector3Cross(side, world_dir)));
			}

			XMStoreFloat3(&light.glow_pos, transform(placement.glow_pos, 1.0f));
			light.glow_radius = placement.glow_radius;
			light.glow = { def.color[0] * def.glow * brightness, def.color[1] * def.glow * brightness, def.color[2] * def.glow * brightness };
			light.mirror_glow = def.glow > 0.0f ? def.mirror_glow / def.glow : 0.0f;

			const float scale = def.intensity * brightness / white_luminance;
			if (light.type == Light_Rect)
			{
				const float half = 0.5f * scale;
				light.color = { (def.color[0] + def.color_end[0]) * half, (def.color[1] + def.color_end[1]) * half, (def.color[2] + def.color_end[2]) * half };
				light.glow = { (def.color_end[0] - def.color[0]) * half, (def.color_end[1] - def.color[1]) * half, (def.color_end[2] - def.color[2]) * half };
				light.mirror_glow = def.reflection;
			}
			else
			{
				light.color = { def.color[0] * scale, def.color[1] * scale, def.color[2] * scale };
			}

			if (def.pers_dist > 0.0f)
			{
				add_persistent_light(light, def.pers_dist, white_luminance);
				continue;
			}

			// the game can draw the same mesh more than once
			bool exists = false;
			for (const RtLight &other : m_lights)
			{
				const XMVECTOR delta = XMVectorSubtract(XMLoadFloat3(&other.pos), XMLoadFloat3(&light.pos));
				exists |= other.type == light.type && memcmp(&other.color, &light.color, sizeof(light.color)) == 0 &&
					XMVectorGetX(XMVector3LengthSq(delta)) < 0.05f * 0.05f;
			}
			if (!exists)
				m_lights.push_back(light);
		}
	}
	for (const PersistentLight &other : m_persistent_lights)
	{
		// for a rect, the glow is the change of its color across the width. the others here have none
		RtLight light = other.light;
		const float scale = other.white_luminance / white_luminance;
		light.color = { light.color.x * scale, light.color.y * scale, light.color.z * scale };
		light.glow = { light.glow.x * scale, light.glow.y * scale, light.glow.z * scale };
		m_lights.push_back(light);
	}

	// the draws stay the same during a pause, so don't keep the ones from update_car and the level
	m_draws.resize(draw_count);
}

SceneLights::MeshBounds SceneLights::find_bounds(device *device, const BlasBuildDesc &geometry)
{
	const uint32_t index_stride = geometry.ib.fmt == format::r16_uint ? 2 : 4;
	const uint32_t index_count = geometry.ib.count;

	// same as in find_placements, this only happens once for each mesh
	std::vector<uint32_t> indices(index_count);
	void *ptr = nullptr;
	if (indices.empty() || !device->map_buffer_region({ geometry.ib.res }, geometry.ib.offset, uint64_t(index_count) * index_stride, map_access::read_only, &ptr))
		return {};
	for (uint32_t i = 0; i < index_count; i++)
		indices[i] = index_stride == 2 ? static_cast<const uint16_t *>(ptr)[i] : static_cast<const uint32_t *>(ptr)[i];
	device->unmap_buffer_region({ geometry.ib.res });

	const uint64_t last_vertex = *std::max_element(indices.begin(), indices.end());
	const uint64_t used_size = last_vertex * geometry.vb.stride + sizeof(light_placement::Vec3);
	if (!device->map_buffer_region({ geometry.vb.res }, geometry.vb.offset, used_size, map_access::read_only, &ptr))
		return {};
	std::vector<light_placement::Vec3> vertices(index_count);
	for (uint32_t i = 0; i < index_count; i++)
		memcpy(&vertices[i], static_cast<const uint8_t *>(ptr) + size_t(indices[i]) * geometry.vb.stride, sizeof(vertices[i]));
	device->unmap_buffer_region({ geometry.vb.res });

	light_placement::Vec3 low = vertices[0], high = vertices[0];
	for (const light_placement::Vec3 &v : vertices)
	{
		low = { std::min(low.x, v.x), std::min(low.y, v.y), std::min(low.z, v.z) };
		high = { std::max(high.x, v.x), std::max(high.y, v.y), std::max(high.z, v.z) };
	}

	MeshBounds bounds;
	bounds.center = (low + high) * 0.5f;
	bounds.radius = 0.5f * light_placement::length(high - low);
	bounds.half_width = 0.5f * (high.y - low.y);
	for (size_t i = 0; i + 2 < vertices.size(); i += 3)
		bounds.area += 0.5f * light_placement::length(light_placement::cross(vertices[i + 1] - vertices[i], vertices[i + 2] - vertices[i]));
	return bounds;
}

const SceneLights::MeshBounds &SceneLights::get_bounds(device *device, const BlasBuildDesc &geometry)
{
	const uint64_t id[] = {
		geometry.vb.res, geometry.ib.res, geometry.vb.offset, geometry.ib.offset, geometry.ib.count, geometry.vb.stride, uint64_t(geometry.ib.fmt) };
	const uint64_t hash = hash::hash(id, sizeof(id));
	auto bounds = m_mesh_bounds.find(hash);
	if (bounds == m_mesh_bounds.end())
		bounds = m_mesh_bounds.emplace(hash, find_bounds(device, geometry)).first;
	return bounds->second;
}

void SceneLights::find_braking_cars()
{
	m_braking_cars = brake_lights::find_braking_cars(m_tail_glows);

	std::swap(m_car_lamps, m_prev_car_lamps);
	m_car_lamps.clear();
	for (XMFLOAT4 &sphere : m_switched_lamps)
		sphere = {};
}

void SceneLights::apply_brakes(device *device, const BlasBuildDesc &geometry, const XMMATRIX &world, float movement, Material &mtrl)
{
	const MeshBounds &bounds = get_bounds(device, geometry);
	if (!(bounds.area > 0.0f))
		return;

	const XMVECTOR local = XMVectorSet(bounds.center.x, bounds.center.y, bounds.center.z, 1.0f);
	const light_placement::Vec3 center = {
		XMVectorGetX(XMVector4Dot(world.r[0], local)), XMVectorGetX(XMVector4Dot(world.r[1], local)), XMVectorGetX(XMVector4Dot(world.r[2], local)) };
	// the lamps of both sides can be in one mesh, which is wider
	const bool is_middle = std::abs(bounds.center.y) < 0.1f && bounds.half_width < 0.5f;

	const brake_lights::Lamp state = brake_lights::find_lamp_state(m_braking_cars, center, movement, is_middle);
	find_switched_lamp({ &bounds, center, state }, movement, is_middle);

	switch (state)
	{
	case brake_lights::Lamp::Brighter:
		// scales how it looks and the light on other surfaces. the third brake light has the same brightness as the other lamps
		mtrl.emissive = XMVectorSetW(mtrl.emissive, XMVectorGetW(mtrl.emissive) * mtrl.brake_light);
		break;
	case brake_lights::Lamp::Off:
		// red plastic
		mtrl.type = Material_Standard;
		mtrl.cast_light = 0.0f;
		mtrl.roughness = 0.2f;
		mtrl.fixed_roughness = true;
		break;
	default:
		break;
	}
}

void SceneLights::find_switched_lamp(const CarLamp &lamp, float movement, bool is_middle)
{
	m_car_lamps.push_back(lamp);

	for (const CarLamp &prev : m_prev_car_lamps)
	{
		// cars of the same model share their meshes
		if (prev.mesh != lamp.mesh || light_placement::length(lamp.center - prev.center) > movement + 0.1f)
			continue;
		if (prev.state == lamp.state)
			return;

		// the glass is a bit in front of the lamp
		const float radius = lamp.mesh->radius + 0.1f;
		XMFLOAT4 &sphere = m_switched_lamps[is_middle ? 1 : 0];
		if (sphere.w > 0.0f)
		{
			// make it large enough for both
			BoundingSphere merged;
			BoundingSphere::CreateMerged(merged, BoundingSphere({ sphere.x, sphere.y, sphere.z }, sphere.w),
				BoundingSphere({ lamp.center.x, lamp.center.y, lamp.center.z }, radius));
			sphere = { merged.Center.x, merged.Center.y, merged.Center.z, merged.Radius };
		}
		else
		{
			sphere = { lamp.center.x, lamp.center.y, lamp.center.z, radius };
		}
		return;
	}
}

void SceneLights::add_mesh_lights(device *device, const std::vector<bvh_manager::MeshLight> &meshes, float brightness, bool only_fog)
{
	for (const bvh_manager::MeshLight &mesh : meshes)
	{
		if (mesh.only_fog != only_fog)
			continue;

		RtLight light = {};
		light.type = Light_Mesh;
		light.fog_scale = { mesh.fog_scale, mesh.fog_scale, mesh.fog_scale };
		light.color = { mesh.scale * brightness, mesh.scale * brightness, mesh.scale * brightness };
		light.mesh_index = static_cast<uint32_t>(m_mesh_lights.size());

		const BlasBuildDesc &geometry = mesh.geometry;
		const MeshBounds &bounds = get_bounds(device, geometry);
		if (!(bounds.area > 0.0f))
			continue;

		// row major with column vectors, and without scale
		const auto &to_world = mesh.data.toWorld;
		const light_placement::Vec3 &center = bounds.center;
		const auto transform_row = [&](int row) {
			return to_world.m[row][0] * center.x + to_world.m[row][1] * center.y + to_world.m[row][2] * center.z + to_world.m[row][3];
		};
		light.pos = { transform_row(0), transform_row(1), transform_row(2) };
		light.radius = bounds.radius;
		light.area = bounds.area;
		m_lights.push_back(light);

		RtMeshLight data = mesh.data;
		data.first_triangle = m_mesh_lights.empty() ? 0 : m_mesh_lights.back().first_triangle + m_mesh_lights.back().triangle_count;
		m_mesh_lights.push_back(data);
	}
}

void SceneLights::clear()
{
	m_draws.clear();
	m_tail_glows.clear();
}

void SceneLights::reload()
{
	lightdb::reload_db();
	clear_persistent_lights();
	load_level_lamps();
}

void SceneLights::set_level(const std::string &stream_file)
{
	clear_persistent_lights();
	m_stream_file = stream_file;
	load_level_lamps();
}

void SceneLights::load_level_lamps()
{
	m_level_lights.clear();
	m_level_lamps.clear();
	if (m_stream_file.empty())
		return;

	const auto start = std::chrono::steady_clock::now();
	std::vector<level_lamps::Lamp> lamps;
	try
	{
		std::ifstream file(m_stream_file, std::ios::binary);
		lamps = level_lamps::find(file);
	}
	catch (const std::exception &e)
	{
		// the lamps that the game draws still work
		reshade::log_message(2, ("level lamps: " + m_stream_file + ": " + e.what()).c_str());
		return;
	}

	for (const level_lamps::Lamp &lamp : lamps)
	{
		const lightdb::LightDef &def = lamp.light;
		const Placements placements = def.place == lightdb::Place::Fixed ?
			Placements{ { .pos = def.position, .dir = def.direction, .axis = def.axis } } :
			find_placements(def, lamp.indices, [&](uint32_t index) { return lamp.vertices[index]; });
		for (const XMFLOAT4X4 &world : lamp.worlds)
		{
			for (const Placement &placement : placements)
			{
				const light_placement::Vec3 pos = placement.pos + placement.dir * def.offset;
				const auto transform_row = [&](int row) {
					return world.m[row][0] * pos.x + world.m[row][1] * pos.y + world.m[row][2] * pos.z + world.m[row][3];
				};
				m_level_lamps.push_back({
					.light = static_cast<uint32_t>(m_level_lights.size()),
					.placement = placement,
					.world = world,
					.pos = { transform_row(0), transform_row(1), transform_row(2) },
				});
			}
		}
		m_level_lights.push_back(def);
	}

	const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
	reshade::log_message(3, ("level lamps: " + std::to_string(m_level_lamps.size()) + " lights in " + m_stream_file + ", took " +
		std::to_string(time.count()) + " ms").c_str());
}

void SceneLights::free()
{
	m_draws.clear();
	m_lights.clear();
	clear_persistent_lights();
	m_placements.clear();
	m_car_lamps.clear(); // these point to the bounds
	m_prev_car_lamps.clear();
	m_mesh_bounds.clear();
	m_mesh_lights.clear();
	m_buffer.free();
	m_mesh_buffer.free();
	m_profiles.free();
	m_profiles_srv.free();
	m_profiles_version = 0;
}

resource_view SceneLights::upload(device *device)
{
	if (m_lights.empty())
		return {};

	return m_buffer.upload(device, m_lights.data(), static_cast<uint32_t>(m_lights.size()), sizeof(RtLight));
}

resource_view SceneLights::upload_mesh_lights(device *device)
{
	if (m_mesh_lights.empty())
		return {};

	return m_mesh_buffer.upload(device, m_mesh_lights.data(), static_cast<uint32_t>(m_mesh_lights.size()), sizeof(RtMeshLight));
}

resource_view SceneLights::upload_profiles(command_list *cmd_list)
{
	const std::vector<std::vector<float>> &profiles = lightdb::get_profiles();
	if (m_profiles_version == lightdb::get_version() || profiles.empty())
		return m_profiles_srv.handle();
	m_profiles_version = lightdb::get_version();

	device *const device = cmd_list->get_device();
	const uint32_t count = static_cast<uint32_t>(profiles.size());
	const uint32_t row_size = LIGHT_PROFILE_SIZE * sizeof(PackedVector::HALF);
	const uint64_t slice_size = uint64_t(row_size) * LIGHT_PROFILE_SIZE;
	// so that the rows and slices don't need any padding for the copy
	static_assert(row_size % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0 && row_size * LIGHT_PROFILE_SIZE % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0);

	resource res;
	ThrowIfFailed(device->create_resource(resource_desc(count * slice_size, memory_heap::cpu_to_gpu, resource_usage::copy_source),
		nullptr, resource_usage::cpu_access, &res));
	scopedresource upload(device, res); // it is only deleted after the gpu is done with it

	void *ptr = nullptr;
	ThrowIfFailed(device->map_buffer_region(res, 0, count * slice_size, map_access::write_only, &ptr));
	for (uint32_t i = 0; i < count; i++)
	{
		PackedVector::XMConvertFloatToHalfStream(reinterpret_cast<PackedVector::HALF *>(static_cast<uint8_t *>(ptr) + i * slice_size), sizeof(PackedVector::HALF),
			profiles[i].data(), sizeof(float), profiles[i].size());
	}
	device->unmap_buffer_region(res);

	const resource_desc desc(LIGHT_PROFILE_SIZE, LIGHT_PROFILE_SIZE, static_cast<uint16_t>(count), 1, format::r16_float, 1,
		memory_heap::gpu_only, resource_usage::shader_resource | resource_usage::copy_dest);
	ThrowIfFailed(device->create_resource(desc, nullptr, resource_usage::copy_dest, &res));
	m_profiles.free();
	m_profiles = scopedresource(device, res);
	for (uint32_t i = 0; i < count; i++)
		cmd_list->copy_buffer_to_texture(upload.handle(), i * slice_size, 0, 0, res, i);
	cmd_list->barrier(res, resource_usage::copy_dest, resource_usage::shader_resource);

	resource_view srv;
	ThrowIfFailed(device->create_resource_view(res, resource_usage::shader_resource,
		resource_view_desc(resource_view_type::texture_2d_array, format::r16_float, 0, 1, 0, count), &srv));
	m_profiles_srv.free();
	m_profiles_srv = scopedresourceview(device, srv);
	return srv;
}
