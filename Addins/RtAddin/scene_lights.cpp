#include "scene_lights.h"
#include "dxhelpers.h"
#include "hash.h"

#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace DirectX;
using namespace reshade::api;

SceneLights::Lamps SceneLights::find_lamps(const lightdb::LightDef &light, const Mesh &mesh)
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
	Lamps lamps = light_placement::find_lamps(indices.data(), indices.size(), light.end, [&](uint32_t index) {
		light_placement::Vec3 pos;
		memcpy(&pos, static_cast<const uint8_t *>(ptr) + size_t(index) * mesh.vertex_stride, sizeof(pos));
		return pos;
	});
	mesh.device->unmap_buffer_region(mesh.vb);
	return lamps;
}

void SceneLights::on_draw(const lightdb::LightDef &light, const mtrldb::DrawKey &key, const Mesh &mesh, const XMMATRIX &wvp)
{
	// the buffers don't have all of their data yet
	if (key.vb == 0 || key.ib == 0)
		return;

	const uint64_t id[] = {
		key.vb, key.ib, mesh.vb_offset, mesh.ib_offset, mesh.index_count, static_cast<uint64_t>(light.end)
	};
	const uint64_t mesh_hash = hash::hash(id, sizeof(id));

	auto lamps = m_lamps.find(mesh_hash);
	if (lamps == m_lamps.end())
		lamps = m_lamps.emplace(mesh_hash, find_lamps(light, mesh)).first;

	if (!lamps->second.empty())
		m_draws.push_back({ light, &lamps->second, wvp });
}

void SceneLights::add_sun(const XMFLOAT3 &direction, float intensity, float radius)
{
	RtLight light = {};
	light.type = Light_Sun;
	light.dir = direction;
	light.radius = radius;
	// the intensity is the radiance leaving a white diffuse surface that faces the sun.
	// the matching irradiance is pi times that, which cancels the 1/pi in the diffuse brdf
	light.color = { intensity * XM_PI, intensity * XM_PI, intensity * XM_PI };
	m_lights.push_back(light);
}

void SceneLights::add_lamps(const XMMATRIX &viewproj, float brightness)
{
	if (m_draws.empty())
		return;

	const XMMATRIX inv_viewproj = XMMatrixInverse(nullptr, viewproj);
	for (const Draw &draw : m_draws)
	{
		// column vectors, so the translation is in the last column. see bvh_manager::build_tlas
		const XMMATRIX world = inv_viewproj * draw.wvp;
		auto transform = [&](const light_placement::Vec3 &v, float w) {
			const XMVECTOR vec = XMVectorSet(v.x, v.y, v.z, w);
			return XMVectorSet(
				XMVectorGetX(XMVector4Dot(world.r[0], vec)), XMVectorGetX(XMVector4Dot(world.r[1], vec)), XMVectorGetX(XMVector4Dot(world.r[2], vec)), 0.0f);
		};

		for (const light_placement::Lamp &lamp : *draw.lamps)
		{
			// the car always stands on its wheels, so down is -z in its own space too
			const lightdb::LightDef &def = draw.light;
			const light_placement::Vec3 down = { lamp.direction.x * cosf(def.down_angle), 0.0f, -sinf(def.down_angle) };

			RtLight light = {};
			light.type = Light_Lamp;
			XMStoreFloat3(&light.pos, transform(lamp.outside, 1.0f));
			XMStoreFloat3(&light.dir, XMVector3Normalize(transform(down, 0.0f)));
			XMStoreFloat3(&light.glow_pos, transform(lamp.center, 1.0f));
			light.radius = lamp.disc_radius;
			// if it is not a spot light, every direction is inside of the inner angle
			light.cos_inner = def.is_spot ? cosf(def.inner_angle) : -1.0f;
			light.cos_outer = def.is_spot ? cosf(def.outer_angle) : -2.0f;
			// the parts behind the glass can be a bit further away than the glass itself
			light.glow_radius = lamp.radius + 0.2f;
			light.color = { def.color[0] * def.intensity * brightness, def.color[1] * def.intensity * brightness, def.color[2] * def.intensity * brightness };
			light.glow = { def.color[0] * def.glow * brightness, def.color[1] * def.glow * brightness, def.color[2] * def.glow * brightness };
			light.mirror_glow = def.glow > 0.0f ? def.mirror_glow / def.glow : 0.0f;

			// the game can draw the same glass more than once
			bool exists = false;
			for (const RtLight &other : m_lights)
			{
				const XMVECTOR delta = XMVectorSubtract(XMLoadFloat3(&other.pos), XMLoadFloat3(&light.pos));
				exists |= other.type == Light_Lamp && XMVectorGetX(XMVector3LengthSq(delta)) < 0.05f * 0.05f;
			}
			if (!exists)
				m_lights.push_back(light);
		}
	}
}

void SceneLights::clear()
{
	m_draws.clear();
}

void SceneLights::reload()
{
	lightdb::reload_db();
}

void SceneLights::free()
{
	m_draws.clear();
	m_lights.clear();
	m_lamps.clear();
	m_buffer.free();
}

resource_view SceneLights::upload(device *device)
{
	if (m_lights.empty())
		return {};

	return m_buffer.upload(device, m_lights.data(), static_cast<uint32_t>(m_lights.size()), sizeof(RtLight));
}
