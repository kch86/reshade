#include <imgui/imgui.h> // has to come before reshade.hpp
#include "temporal_denoiser.h"
#include "camera.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <utility>
#include <vector>

#include "Shaders/TemporalShared.h"

using namespace reshade::api;
using namespace DirectX;

// order of the path tracer outputs in t0 and up
static constexpr TraceOutput s_inputs[] = {
	TraceOutput_Diffuse,
	TraceOutput_Specular,
	TraceOutput_NormalRoughness,
	TraceOutput_Emission,
	TraceOutput_Motion,
	TraceOutput_HitDistance,
	TraceOutput_ReflectionMotion,
};
static constexpr uint32_t s_input_count = ARRAYSIZE(s_inputs);
static constexpr uint32_t s_srv_count = s_input_count + 3; // and the previous history
static constexpr uint32_t s_uav_count = 4;

uint32_t TemporalDenoiser::required_outputs() const
{
	uint32_t mask = 0;
	for (TraceOutput input : s_inputs)
		mask |= 1u << input;
	return mask;
}

void TemporalDenoiser::load(device *device)
{
	m_device = device;

	std::ifstream file("Shaders/Denoise_temporal.cso", std::ios::binary);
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
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = s_srv_count, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = s_uav_count, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(constant_range{ .binding = 0, .count = sizeof(TemporalConstants) / sizeof(int), .visibility = shader_stage::compute }),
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

void TemporalDenoiser::create_textures(uint32_t width, uint32_t height)
{
	free();

	auto create = [&](Texture &texture, format fmt) {
		const resource_desc desc(width, height, 1, 1, fmt, 1, memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource);

		resource res;
		ThrowIfFailed(m_device->create_resource(desc, nullptr, resource_usage::unordered_access, &res));
		texture.res = scopedresource(m_device, res);

		resource_view srv, uav;
		ThrowIfFailed(m_device->create_resource_view(res, resource_usage::shader_resource, resource_view_desc(fmt), &srv));
		ThrowIfFailed(m_device->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(fmt), &uav));
		texture.srv = scopedresourceview(m_device, srv);
		texture.uav = scopedresourceview(m_device, uav);
	};

	for (History &history : m_history)
	{
		create(history.radiance, format::r16g16b16a16_float);
		create(history.distance, format::r32_float);
		create(history.specular, format::r16g16b16a16_float);
	}

	m_width = width;
	m_height = height;
}

void TemporalDenoiser::free()
{
	for (History &history : m_history)
	{
		for (Texture *texture : { &history.radiance, &history.distance, &history.specular })
		{
			texture->res.free();
			texture->srv.free();
			texture->uav.free();
		}
	}
	m_width = m_height = 0;
}

void TemporalDenoiser::denoise(const DenoiserFrame &frame)
{
	bool reset = frame.reset;
	if (m_width != frame.width || m_height != frame.height)
	{
		create_textures(frame.width, frame.height);
		reset = true;
	}

	History &current = m_history[m_current];
	History &prev = m_history[1 - m_current];
	m_current = 1 - m_current;

	TemporalConstants cb = {};
	cb.invViewProj = get_inverse_viewproj_at_camera(frame.viewproj, frame.view_pos);
	cb.prevViewProj = reset ? frame.viewproj : m_prev_viewproj;
	cb.viewPos = frame.view_pos;
	cb.prevViewPos = reset ? frame.view_pos : m_prev_view_pos;
	cb.maxHistory = static_cast<float>(std::max(m_max_history, 1));
	cb.maxMovingHistory = static_cast<float>(std::max(m_max_moving_history, 1));
	cb.reset = reset;
	cb.jitter = frame.jitter;
	cb.showMotion = m_show_motion;
	cb.fireflyLimit = m_firefly_limit;
	cb.frameIndex = m_frame_index++;

	for (uint32_t i = 0; i < SWITCHED_LAMPS_COUNT; i++)
		cb.switchedLamps[i] = DirectX::XMLoadFloat4(&frame.switched_lamps[i]);

	cb.cameraMoved = memcmp(&cb.prevViewProj, &frame.viewproj, sizeof(frame.viewproj)) != 0;

	m_prev_viewproj = frame.viewproj;
	m_prev_view_pos = frame.view_pos;

	resource_view srvs[s_srv_count];
	for (uint32_t i = 0; i < s_input_count; i++)
		srvs[i] = frame.outputs[s_inputs[i]];
	srvs[s_input_count + 0] = prev.radiance.srv.handle();
	srvs[s_input_count + 1] = prev.distance.srv.handle();
	srvs[s_input_count + 2] = prev.specular.srv.handle();

	resource_view uavs[s_uav_count] = {
		frame.target,
		current.radiance.uav.handle(),
		current.distance.uav.handle(),
		current.specular.uav.handle(),
	};

	const descriptor_set_update updates[] = {
		{
			.count = s_srv_count,
			.type = descriptor_type::shader_resource_view,
			.descriptors = srvs,
		},
		{
			.count = s_uav_count,
			.type = descriptor_type::unordered_access_view,
			.descriptors = uavs,
		},
	};

	// the textures stay in the unordered_access state between frames
	const resource prev_resources[] = { prev.radiance.res.handle(), prev.distance.res.handle(), prev.specular.res.handle() };
	const resource_usage uav_state[] = { resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access };
	const resource_usage srv_state[] = { resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource };
	frame.cmd_list->barrier(ARRAYSIZE(prev_resources), prev_resources, uav_state, srv_state);

	frame.cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, m_layout);
	frame.cmd_list->bind_pipeline(pipeline_stage::compute_shader, m_pipeline);
	for (uint32_t i = 0; i < ARRAYSIZE(updates); i++)
		frame.cmd_list->push_descriptors(shader_stage::compute, m_layout, i, updates[i]);
	frame.cmd_list->push_constants(shader_stage::compute, m_layout, ARRAYSIZE(updates), 0, sizeof(cb) / sizeof(int), &cb);

	frame.cmd_list->dispatch((frame.width + 7) / 8, (frame.height + 7) / 8, 1);

	frame.cmd_list->barrier(ARRAYSIZE(prev_resources), prev_resources, srv_state, uav_state);
}

void TemporalDenoiser::draw_ui()
{
	ImGui::SliderInt("Max History Frames", &m_max_history, 1, 1024);
	ImGui::SliderInt("Max History Frames (Moving)", &m_max_moving_history, 1, 128);
	ImGui::Checkbox("Anti-Aliasing", &m_jitter);
	// how many times brighter than its surroundings a pixel can be. 0 turns the filter off
	ImGui::SliderFloat("Firefly Limit", &m_firefly_limit, 0.0f, 64.0f);

	// camera and objects together, exactly as used to find the history
	ImGui::Checkbox("Show Screen Motion", &m_show_motion);
	if (m_show_motion)
		ImGui::Text("hue: direction, brightness: speed, black: still, white: no history");
}
