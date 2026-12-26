#include "light_triangles.h"

#include <algorithm>
#include <fstream>
#include <iterator>

#include "dxhelpers.h"
#include "Shaders/LightTrianglesShared.h"

using namespace reshade::api;

void LightTriangles::load(device *device)
{
	m_device = device;

	std::ifstream file("Shaders/LightTriangles.cso", std::ios::binary);
	const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

	shader_desc shader = {
		.code = code.data(),
		.code_size = code.size(),
	};
	pipeline_subobject objects[] = {
		{
			.type = pipeline_subobject_type::compute_shader,
			.count = 1,
			.data = &shader,
		}
	};

	pipeline_layout_param params[] = {
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::sampler }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 3, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(constant_range{ .binding = 0, .count = sizeof(LightTrianglesConstants) / sizeof(int), .visibility = shader_stage::compute }),
	};

	pipeline_layout new_layout;
	pipeline new_pipeline;
	ThrowIfFailed(device->create_pipeline_layout(ARRAYSIZE(params), params, &new_layout));
	ThrowIfFailed(device->create_pipeline(new_layout, ARRAYSIZE(objects), objects, &new_pipeline));

	if (m_layout.handle)
	{
		device->destroy_pipeline_layout(m_layout);
		device->destroy_pipeline(m_pipeline);
	}

	m_layout = new_layout;
	m_pipeline = new_pipeline;
}

void LightTriangles::create_buffer(uint32_t triangle_count)
{
	free();

	// some space to grow, 64 KB at least
	m_capacity = std::max(triangle_count * 2, 1024u);
	const uint64_t size = uint64_t(m_capacity) * sizeof(RtLightTriangle);

	resource res;
	ThrowIfFailed(m_device->create_resource(
		resource_desc(size, memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource),
		nullptr, resource_usage::unordered_access, &res));
	m_buffer = scopedresource(m_device, res);

	// reshade has no structured views for writing, so the shader writes four float4s for each triangle
	resource_view uav;
	const format element = format::r32g32b32a32_float;
	ThrowIfFailed(m_device->create_resource_view(
		res, resource_usage::unordered_access, resource_view_desc(element, 0, size / (4 * sizeof(float))), &uav));
	m_uav = scopedresourceview(m_device, uav);

	resource_view_desc srv_desc(format::unknown, 0, m_capacity);
	srv_desc.flags = resource_view_flags::structured;
	srv_desc.buffer.stride = sizeof(RtLightTriangle);
	resource_view srv;
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::shader_resource, srv_desc, &srv));
	m_srv = scopedresourceview(m_device, srv);
}

void LightTriangles::update(command_list *cmd_list, const std::vector<RtMeshLight> &meshes, resource_view attachments, resource_view instance_data, resource_view mesh_lights,
	sampler texture_sampler)
{
	if (meshes.empty())
		return;

	LightTrianglesConstants cb = {};
	cb.meshCount = static_cast<uint32_t>(meshes.size());
	cb.triangleCount = meshes.back().first_triangle + meshes.back().triangle_count;

	if (cb.triangleCount > m_capacity)
		create_buffer(cb.triangleCount);

	const resource_view srvs[] = { attachments, instance_data, mesh_lights };
	const resource_view uav = m_uav.handle();
	const descriptor_set_update updates[] = {
		{
			.count = 1,
			.type = descriptor_type::sampler,
			.descriptors = &texture_sampler,
		},
		{
			.count = ARRAYSIZE(srvs),
			.type = descriptor_type::shader_resource_view,
			.descriptors = srvs,
		},
		{
			.count = 1,
			.type = descriptor_type::unordered_access_view,
			.descriptors = &uav,
		},
	};

	cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, m_layout);
	cmd_list->bind_pipeline(pipeline_stage::compute_shader, m_pipeline);
	for (uint32_t i = 0; i < ARRAYSIZE(updates); i++)
		cmd_list->push_descriptors(shader_stage::compute, m_layout, i, updates[i]);
	cmd_list->push_constants(shader_stage::compute, m_layout, ARRAYSIZE(updates), 0, sizeof(cb) / sizeof(int), &cb);
	cmd_list->dispatch((cb.triangleCount + LIGHT_TRIANGLES_GROUP_SIZE - 1) / LIGHT_TRIANGLES_GROUP_SIZE, 1, 1);

	cmd_list->barrier(m_buffer.handle(), resource_usage::unordered_access, resource_usage::shader_resource);
	m_is_readable = true;
}

void LightTriangles::end_frame(command_list *cmd_list)
{
	// buffers lose their state between command lists, so it can't stay readable until the next update
	if (m_is_readable)
		cmd_list->barrier(m_buffer.handle(), resource_usage::shader_resource, resource_usage::unordered_access);
	m_is_readable = false;
}

void LightTriangles::free()
{
	m_buffer.free();
	m_srv.free();
	m_uav.free();
	m_capacity = 0;
	m_is_readable = false;
}
