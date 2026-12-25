#pragma once

#include <DirectXMath.h>
#include <reshade.hpp>

#include "raytracing.h"

// remembers which lights reached each tile of the screen, to guide the random light candidates of the next frame.
// see Shaders/LightTiles.h
class LightTiles
{
public:
	// call this before the shader runs. width and height are in pixels
	void begin_frame(reshade::api::device *device, reshade::api::command_list *cmd_list, uint32_t width, uint32_t height);
	// call this after the shader ran, with the camera that it used
	void end_frame(reshade::api::command_list *cmd_list, const DirectX::XMMATRIX &viewproj);
	void free();

	// false in the first frame
	bool has_prev() const { return m_has_prev; }
	const DirectX::XMMATRIX &get_prev_viewproj() const { return m_prev_viewproj; }

	reshade::api::resource_view get_prev_srv() { return m_tiles[1 - m_current].srv.handle(); }
	reshade::api::resource_view get_uav() { return m_tiles[m_current].uav.handle(); }

private:
	// one is read while the other is written, and they swap every frame
	struct Tiles
	{
		scopedresource res;
		scopedresourceview srv, uav;
	};
	Tiles m_tiles[2];
	uint32_t m_current = 0;
	uint32_t m_width = 0, m_height = 0;
	bool m_has_prev = false;
	DirectX::XMMATRIX m_prev_viewproj = DirectX::XMMatrixIdentity();
};
