#include "light_tiles.h"

#include "dxhelpers.h"
#include "Shaders/RtShared.h"

using namespace reshade::api;

void LightTiles::begin_frame(device *device, command_list *cmd_list, uint32_t width, uint32_t height)
{
	if (m_width != width || m_height != height)
	{
		free();

		const format fmt = format::r32g32b32a32_uint;
		const resource_desc desc((width + LIGHT_TILE_SIZE - 1) / LIGHT_TILE_SIZE, (height + LIGHT_TILE_SIZE - 1) / LIGHT_TILE_SIZE, 1, 1, fmt, 1,
			memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource);
		for (Tiles &tiles : m_tiles)
		{
			resource res;
			ThrowIfFailed(device->create_resource(desc, nullptr, resource_usage::unordered_access, &res));
			tiles.res = scopedresource(device, res);

			resource_view srv, uav;
			ThrowIfFailed(device->create_resource_view(res, resource_usage::shader_resource, resource_view_desc(fmt), &srv));
			ThrowIfFailed(device->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(fmt), &uav));
			tiles.srv = scopedresourceview(device, srv);
			tiles.uav = scopedresourceview(device, uav);
		}

		m_width = width;
		m_height = height;
	}

	// the textures stay in the unordered_access state between frames
	cmd_list->barrier(m_tiles[1 - m_current].res.handle(), resource_usage::unordered_access, resource_usage::shader_resource);
}

void LightTiles::end_frame(command_list *cmd_list, const DirectX::XMMATRIX &viewproj)
{
	cmd_list->barrier(m_tiles[1 - m_current].res.handle(), resource_usage::shader_resource, resource_usage::unordered_access);

	m_current = 1 - m_current;
	m_prev_viewproj = viewproj;
	m_has_prev = true;
}

void LightTiles::free()
{
	for (Tiles &tiles : m_tiles)
	{
		tiles.res.free();
		tiles.srv.free();
		tiles.uav.free();
	}
	m_width = m_height = 0;
	m_has_prev = false;
}
