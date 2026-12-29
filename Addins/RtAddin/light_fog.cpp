#include "light_fog.h"

#include <algorithm>
#include <cfloat>
#include <fstream>
#include <iterator>
#include <vector>

#include "camera.h"
#include "dxhelpers.h"

using namespace reshade::api;
using namespace DirectX;

static void create_pass(device *device, const char *file_name, uint32_t param_count, const pipeline_layout_param *params, pipeline_layout &layout, pipeline &pass)
{
	std::ifstream file(file_name, std::ios::binary);
	const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

	shader_desc shader = {
		.code = code.data(),
		.code_size = code.size(),
	};
	const pipeline_subobject object = {
		.type = pipeline_subobject_type::compute_shader,
		.count = 1,
		.data = &shader,
	};

	pipeline_layout new_layout;
	pipeline new_pipeline;
	ThrowIfFailed(device->create_pipeline_layout(param_count, params, &new_layout));
	ThrowIfFailed(device->create_pipeline(new_layout, 1, &object, &new_pipeline));

	if (layout.handle)
	{
		device->destroy_pipeline_layout(layout);
		device->destroy_pipeline(pass);
	}

	layout = new_layout;
	pass = new_pipeline;
}

void LightFog::load(device *device)
{
	m_device = device;

	const pipeline_layout_param constants(constant_range{ .binding = 0, .count = sizeof(FogConstants) / sizeof(int), .visibility = shader_stage::compute });

	// the tables of a pass and its constants just fit in a root signature, which has 64 values
	static_assert(sizeof(FogConstants) / sizeof(int) <= 60);

	auto create_march = [&](const char *file_name, uint32_t srv_count, Pass &pass) {
		const pipeline_layout_param params[] = {
			pipeline_layout_param(descriptor_range{ .binding = 0, .dx_register_space = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::acceleration_structure }),
			pipeline_layout_param(descriptor_range{ .binding = 0, .dx_register_space = 1, .count = srv_count, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
			pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
			pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::sampler }),
			constants,
		};
		create_pass(device, file_name, ARRAYSIZE(params), params, pass.layout, pass.pipeline);
	};
	create_march("Shaders/Fog_march.cso", 3, m_march);
	create_march("Shaders/Fog_height.cso", 6, m_height_march);

	const pipeline_layout_param resolve_params[] = {
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 4, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 3, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		constants,
	};
	create_pass(device, "Shaders/Fog_resolve.cso", ARRAYSIZE(resolve_params), resolve_params, m_resolve.layout, m_resolve.pipeline);
	// see HEIGHT_FOG in the shader
	create_pass(device, "Shaders/Fog_resolve_height.cso", ARRAYSIZE(resolve_params), resolve_params, m_height_resolve.layout, m_height_resolve.pipeline);
}

void LightFog::create_textures(uint32_t width, uint32_t height, uint32_t scale)
{
	free();

	for (Texture *texture : { &m_fog, &m_history[0], &m_history[1], &m_surface[0], &m_surface[1] })
	{
		const bool is_surface = texture == &m_surface[0] || texture == &m_surface[1];
		const format fmt = is_surface ? format::r16_float : format::r16g16b16a16_float;
		const uint32_t texture_scale = texture == &m_fog ? scale : 1;
		const resource_desc desc((width + texture_scale - 1) / texture_scale, (height + texture_scale - 1) / texture_scale, 1, 1, fmt, 1,
			memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource);
		resource res;
		ThrowIfFailed(m_device->create_resource(desc, nullptr, resource_usage::unordered_access, &res));
		texture->res = scopedresource(m_device, res);

		resource_view srv, uav;
		ThrowIfFailed(m_device->create_resource_view(res, resource_usage::shader_resource, resource_view_desc(fmt), &srv));
		ThrowIfFailed(m_device->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(fmt), &uav));
		texture->srv = scopedresourceview(m_device, srv);
		texture->uav = scopedresourceview(m_device, uav);
	}

	m_width = width;
	m_height = height;
	m_scale = scale;
}

void LightFog::free()
{
	for (Texture *texture : { &m_fog, &m_history[0], &m_history[1], &m_surface[0], &m_surface[1] })
	{
		texture->res.free();
		texture->srv.free();
		texture->uav.free();
	}
	m_width = m_height = m_scale = 0;
	m_has_history = false;
}

bool LightFog::has_camera_moved(const Frame &frame)
{
	// 0.05 pixels, see Fog_resolve.hlsl. the matrices are never exactly the same
	const XMVECTOR max_turn = XMVectorReplicate(1e-4f);
	const float max_distance = 0.002f;

	bool moved = XMVectorGetX(XMVector3Length(XMVectorSubtract(frame.view_pos, m_prev_view_pos))) > max_distance;
	for (int i = 0; i < 4; i++)
		moved |= !XMVector3NearEqual(frame.viewproj.r[i], m_prev_viewproj.r[i], max_turn);

	m_prev_viewproj = frame.viewproj;
	m_prev_view_pos = frame.view_pos;
	return moved;
}

bool LightFog::have_lights_moved(const std::vector<RtLight> &lights)
{
	// the positions are a bit different in every frame. a light that is further away than this from all others is a new one, such as
	// a lamp that flashes
	const float min_distance = 0.02f;
	const float max_distance = 2.0f;

	std::vector<LightPos> positions;
	bool moved = false;
	for (const RtLight &light : lights)
	{
		float distance = FLT_MAX;
		for (const LightPos &prev : m_prev_lights)
		{
			if (prev.type == light.type)
				distance = std::min(distance, XMVectorGetX(XMVector3Length(XMVectorSubtract(XMLoadFloat3(&prev.pos), XMLoadFloat3(&light.pos)))));
		}
		moved |= distance > min_distance && distance < max_distance;
		positions.push_back({ light.type, light.pos });
	}
	m_prev_lights = std::move(positions);
	return moved;
}

void LightFog::draw(const Frame &frame)
{
	const uint32_t scale = frame.is_height_fog && frame.half_size ? 2 : 1;
	if (m_width != frame.width || m_height != frame.height || m_scale != scale)
		create_textures(frame.width, frame.height, scale);

	Texture &history = m_history[m_current];
	Texture &prev_history = m_history[1 - m_current];
	Texture &surface = m_surface[m_current];
	Texture &prev_surface = m_surface[1 - m_current];
	m_current = 1 - m_current;

	FogConstants cb = {};
	cb.invViewProj = get_inverse_viewproj_at_camera(frame.viewproj, frame.view_pos);
	cb.prevViewProj = m_prev_viewproj;
	XMStoreFloat3(&cb.viewPos, frame.view_pos);
	cb.lightCount = frame.light_count;
	cb.jitter = frame.jitter;
	cb.frameIndex = m_frame_index++;
	cb.strength = frame.strength;
	cb.scale = scale;
	cb.shadows = frame.shadows;
	if (frame.is_height_fog)
		cb.height = frame.height_fog;
	cb.skyColor = frame.sky_color;
	cb.hasSky = frame.has_sky;

	// old light is wrong once something moves, so keep less of it. while everything is still, that would only add noise
	const bool camera_moved = has_camera_moved(frame);
	const bool lights_moved = have_lights_moved(*frame.scene_lights);
	const bool moved = camera_moved || lights_moved;
	cb.historyRange = moved ? 0.2f : 1.5f;
	cb.maxHistory = !m_has_history ? 0.0f : moved ? 8.0f : 24.0f;
	m_has_history = true;

	const std::vector<resource_view> march_srvs = frame.is_height_fog ?
		std::vector<resource_view>{ frame.lights, frame.mesh_lights, frame.light_triangles, frame.light_profiles, frame.hit_distance_srv, frame.sky } :
		std::vector<resource_view>{ frame.lights, frame.hit_distance_srv, frame.light_profiles };
	const resource_view march_uav = m_fog.uav.handle();
	const descriptor_set_update march_updates[] = {
		{
			.count = 1,
			.type = descriptor_type::acceleration_structure,
			.descriptors = &frame.tlas,
		},
		{
			.count = static_cast<uint32_t>(march_srvs.size()),
			.type = descriptor_type::shader_resource_view,
			.descriptors = march_srvs.data(),
		},
		{
			.count = 1,
			.type = descriptor_type::unordered_access_view,
			.descriptors = &march_uav,
		},
		{
			.count = 1,
			.type = descriptor_type::sampler,
			.descriptors = &frame.sampler,
		},
	};

	const resource_view resolve_srvs[] = { m_fog.srv.handle(), frame.hit_distance_srv, prev_history.srv.handle(), prev_surface.srv.handle() };
	const resource_view resolve_uavs[] = { history.uav.handle(), frame.target_uav, surface.uav.handle() };
	const descriptor_set_update resolve_updates[] = {
		{
			.count = ARRAYSIZE(resolve_srvs),
			.type = descriptor_type::shader_resource_view,
			.descriptors = resolve_srvs,
		},
		{
			.count = ARRAYSIZE(resolve_uavs),
			.type = descriptor_type::unordered_access_view,
			.descriptors = resolve_uavs,
		},
	};

	auto dispatch = [&](const Pass &pass, uint32_t pass_scale, uint32_t update_count, const descriptor_set_update *updates) {
		frame.cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, pass.layout);
		frame.cmd_list->bind_pipeline(pipeline_stage::compute_shader, pass.pipeline);
		for (uint32_t i = 0; i < update_count; i++)
			frame.cmd_list->push_descriptors(shader_stage::compute, pass.layout, i, updates[i]);
		frame.cmd_list->push_constants(shader_stage::compute, pass.layout, update_count, 0, sizeof(cb) / sizeof(int), &cb);
		const uint32_t group_size = 8 * pass_scale;
		frame.cmd_list->dispatch((frame.width + group_size - 1) / group_size, (frame.height + group_size - 1) / group_size, 1);
	};

	// all textures are in the unordered_access state between frames
	const resource inputs[] = { frame.hit_distance, prev_history.res.handle(), prev_surface.res.handle() };
	const resource_usage uav_state[] = { resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access };
	const resource_usage srv_state[] = { resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource };
	frame.cmd_list->barrier(ARRAYSIZE(inputs), inputs, uav_state, srv_state);

	dispatch(frame.is_height_fog ? m_height_march : m_march, scale, ARRAYSIZE(march_updates), march_updates);

	frame.cmd_list->barrier(m_fog.res.handle(), resource_usage::unordered_access, resource_usage::shader_resource);
	// the denoiser wrote to it, and the fog gets added to that
	frame.cmd_list->barrier(frame.target, resource_usage::unordered_access, resource_usage::unordered_access);

	dispatch(frame.is_height_fog ? m_height_resolve : m_resolve, 1, ARRAYSIZE(resolve_updates), resolve_updates);

	frame.cmd_list->barrier(m_fog.res.handle(), resource_usage::shader_resource, resource_usage::unordered_access);
	frame.cmd_list->barrier(ARRAYSIZE(inputs), inputs, srv_state, uav_state);
}
