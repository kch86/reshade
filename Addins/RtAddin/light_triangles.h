#pragma once

#include <reshade.hpp>
#include <vector>

#include "raytracing.h"
#include "Shaders/RtShared.h"

// the triangles of all mesh lights with their emission, worked out on the gpu once per frame. see Shaders/LightTriangles.hlsl
class LightTriangles
{
public:
	// creates the pipeline again when it is called again
	void load(reshade::api::device *device);
	// the views and the sampler are the same as for the path tracer
	void update(reshade::api::command_list *cmd_list, const std::vector<RtMeshLight> &meshes,
		reshade::api::resource_view attachments, reshade::api::resource_view instance_data, reshade::api::resource_view mesh_lights,
		reshade::api::sampler texture_sampler);
	// call this after the path tracer ran
	void end_frame(reshade::api::command_list *cmd_list);
	void free();

	// null before the first update
	reshade::api::resource_view get_srv() { return m_srv.handle(); }

private:
	void create_buffer(uint32_t triangle_count);

	reshade::api::device *m_device = nullptr;
	reshade::api::pipeline_layout m_layout = {};
	reshade::api::pipeline m_pipeline = {};

	scopedresource m_buffer;
	scopedresourceview m_srv, m_uav;
	uint32_t m_capacity = 0; // in triangles
	bool m_is_readable = false;
};
