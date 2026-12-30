#include "sky.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

#include "dxhelpers.h"

using namespace reshade::api;

// a bit more than the 1024 x 256 texels that the texture of the city's sky would have here, so it stays sharp
static constexpr uint32_t SkyWidth = 2048;
static constexpr uint32_t SkyHeight = 512;

void Sky::load(device *device)
{
	m_device = device;

	std::ifstream file("Shaders/Sky.cso", std::ios::binary);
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
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(constant_range{ .binding = 0, .count = sizeof(SkyConstants) / sizeof(int), .visibility = shader_stage::compute }),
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
	m_drawn_domes.clear(); // the shader could have changed
}

void Sky::create_texture()
{
	const format fmt = format::r16g16b16a16_float;
	const resource_desc desc(SkyWidth, SkyHeight, 1, 1, fmt, 1, memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource);

	resource res;
	ThrowIfFailed(m_device->create_resource(desc, nullptr, resource_usage::shader_resource, &res));
	m_texture = scopedresource(m_device, res);

	resource_view srv, uav;
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::shader_resource, resource_view_desc(fmt), &srv));
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(fmt), &uav));
	m_srv = scopedresourceview(m_device, srv);
	m_uav = scopedresourceview(m_device, uav);
}

void Sky::update(command_list *cmd_list, sampler texture_sampler)
{
	const auto is_same = [](const Dome &a, const Dome &b) {
		return a.content_hash == b.content_hash && memcmp(&a.data, &b.data, sizeof(a.data)) == 0;
	};
	const bool same_domes = std::equal(m_domes.begin(), m_domes.end(), m_drawn_domes.begin(), m_drawn_domes.end(), is_same);
	const bool same_filter = m_filter.gain_map_hash == m_drawn_filter.gain_map_hash && m_filter.ramp_map_hash == m_drawn_filter.ramp_map_hash && memcmp(&m_filter.data, &m_drawn_filter.data, sizeof(m_filter.data)) == 0;
	if (m_domes.empty() || (same_domes && same_filter))
		return;

	if (m_texture.handle().handle == 0)
		create_texture();

	const resource_view uav = m_uav.handle();
	const descriptor_set_update updates[] = {
		{
			.count = 1,
			.type = descriptor_type::sampler,
			.descriptors = &texture_sampler,
		},
		{
			.count = 1,
			.type = descriptor_type::unordered_access_view,
			.descriptors = &uav,
		},
	};

	cmd_list->barrier(m_texture.handle(), resource_usage::shader_resource, resource_usage::unordered_access);

	cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, m_layout);
	cmd_list->bind_pipeline(pipeline_stage::compute_shader, m_pipeline);
	for (uint32_t i = 0; i < ARRAYSIZE(updates); i++)
		cmd_list->push_descriptors(shader_stage::compute, m_layout, i, updates[i]);

	for (size_t i = 0; i < m_domes.size(); i++)
	{
		SkyConstants cb = m_domes[i].data;
		// there is nothing below the first one
		if (i == 0)
			cb.blend = SkyBlend_Opaque;
		else
			cmd_list->barrier(m_texture.handle(), resource_usage::unordered_access, resource_usage::unordered_access);

		// the filter is for the finished sky
		if (i + 1 == m_domes.size())
			cb.filter = m_filter.data;

		cmd_list->push_constants(shader_stage::compute, m_layout, ARRAYSIZE(updates), 0, sizeof(cb) / sizeof(int), &cb);
		cmd_list->dispatch(SkyWidth / SKY_GROUP_SIZE, SkyHeight / SKY_GROUP_SIZE, 1);
	}

	cmd_list->barrier(m_texture.handle(), resource_usage::unordered_access, resource_usage::shader_resource);
	m_drawn_domes = m_domes;
	m_drawn_filter = m_filter;
}

void Sky::free()
{
	m_texture.free();
	m_srv.free();
	m_uav.free();
	m_drawn_domes.clear();
}
