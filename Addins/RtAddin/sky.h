#pragma once

#include <reshade.hpp>
#include <vector>

#include "raytracing.h"
#include "Shaders/SkyShared.h"

// the sky of the game as a lat/long texture, see Shaders/Sky.h. the game draws it as a few domes around its camera
class Sky
{
public:
	struct Dome
	{
		SkyConstants data = {};
		uint64_t content_hash = 0; // of its texture and buffers
	};

	// creates the pipeline again when it is called again
	void load(reshade::api::device *device);
	// call this at the start of a frame, and add_dome for each dome in the order of the game
	void clear() { m_domes.clear(); }
	void add_dome(const Dome &dome) { m_domes.push_back(dome); }
	// draws the texture if the domes changed. call this before the path tracer runs
	void update(reshade::api::command_list *cmd_list, reshade::api::sampler texture_sampler);
	void free();

	// false if the game has drawn no sky in this frame
	bool is_visible() const { return !m_domes.empty(); }
	// null before the first update
	reshade::api::resource_view get_srv() { return m_srv.handle(); }

private:
	void create_texture();

	reshade::api::device *m_device = nullptr;
	reshade::api::pipeline_layout m_layout = {};
	reshade::api::pipeline m_pipeline = {};

	std::vector<Dome> m_domes;
	std::vector<Dome> m_drawn_domes; // what is in the texture

	scopedresource m_texture;
	scopedresourceview m_srv, m_uav;
};
