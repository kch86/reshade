#include "skinning.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

#include "bvh_manager.h"
#include "dxhelpers.h"
#include "hash.h"
#include "profiling.h"

using namespace reshade::api;

void Skinning::load(device *device)
{
	m_device = device;

	std::ifstream file("Shaders/Skinning.cso", std::ios::binary);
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
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(constant_range{ .binding = 0, .count = sizeof(SkinningConstants) / sizeof(int), .visibility = shader_stage::compute }),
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

	// the shader could have changed
	for (auto &[mesh, outputs] : m_outputs)
	{
		for (Output &output : outputs)
			output.pose_hash = 0;
	}
}

void Skinning::next_frame(bvh_manager &bvh)
{
	constexpr uint32_t MaxUnusedFrames = 100; // same as in bvh_manager::prune_stale_geo

	// the last frame wasn't rendered, so its poses were never written
	if (!m_dispatches.empty())
	{
		for (auto &[mesh, outputs] : m_outputs)
		{
			for (Output &output : outputs)
			{
				if (output.last_used == m_frame)
					output.pose_hash = 0;
			}
		}
		m_dispatches.clear();
	}

	for (auto it = m_outputs.begin(); it != m_outputs.end();)
	{
		std::vector<Output> &outputs = it->second;
		for (size_t i = 0; i < outputs.size();)
		{
			if (m_frame - outputs[i].last_used <= MaxUnusedFrames)
			{
				i++;
				continue;
			}
			bvh.on_resource_destroy(outputs[i].srv.handle());
			// moving another handle over them doesn't free them
			outputs[i].buffer.free();
			outputs[i].srv.free();
			outputs[i].uav.free();
			outputs.erase(outputs.begin() + i);
		}
		it = outputs.empty() ? m_outputs.erase(it) : std::next(it);
	}

	m_frame++;
	m_pose_count = 0;
	m_last_mesh_count = m_mesh_count;
	m_last_vertex_count = m_vertex_count;
	m_mesh_count = 0;
	m_vertex_count = 0;
}

Skinning::Output Skinning::create_output(uint32_t vertex_count)
{
	const uint32_t float_count = vertex_count * SKINNING_VERTEX_FLOATS;

	resource res;
	ThrowIfFailed(m_device->create_resource(
		resource_desc(uint64_t(float_count) * sizeof(float), memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource),
		nullptr, resource_usage::unordered_access, &res));

	resource_view uav;
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(format::r32_float, 0, float_count), &uav));

	// the path tracer reads it like the vertex buffers of the game
	resource_view_desc srv_desc(format::r32_uint, 0, float_count);
	srv_desc.flags = resource_view_flags::shader_visible | resource_view_flags::raw;
	resource_view srv;
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::shader_resource, srv_desc, &srv));

	Output output;
	output.buffer = scopedresource(m_device, res);
	output.srv = scopedresourceview(m_device, srv);
	output.uav = scopedresourceview(m_device, uav);
	return output;
}

bool Skinning::upload_pose(const DirectX::XMFLOAT4 *pose, uint32_t &first_row)
{
	if (m_pose_count == MaxPoses)
		return false;

	constexpr uint64_t PoseSize = SKINNING_POSE_ROWS * sizeof(DirectX::XMFLOAT4);
	const uint32_t index = m_frame % PoseBufferCount;

	if (m_poses[index].handle().handle == 0)
	{
		resource res;
		ThrowIfFailed(m_device->create_resource(
			resource_desc(MaxPoses * PoseSize, memory_heap::cpu_to_gpu, resource_usage::shader_resource),
			nullptr, resource_usage::cpu_access, &res));
		m_poses[index] = scopedresource(m_device, res);

		resource_view srv;
		ThrowIfFailed(m_device->create_resource_view(
			res, resource_usage::shader_resource, resource_view_desc(format::r32g32b32a32_float, 0, MaxPoses * SKINNING_POSE_ROWS), &srv));
		m_poses_srv[index] = scopedresourceview(m_device, srv);
	}

	void *ptr;
	ThrowIfFailed(m_device->map_buffer_region(m_poses[index].handle(), m_pose_count * PoseSize, PoseSize, map_access::write_only, &ptr));
	memcpy(ptr, pose, size_t(PoseSize));
	m_device->unmap_buffer_region(m_poses[index].handle());

	first_row = m_pose_count * SKINNING_POSE_ROWS;
	m_pose_count++;
	return true;
}

Skinning::Vertices Skinning::skin(const Mesh &mesh, const DirectX::XMFLOAT4 *pose, bvh_manager &bvh)
{
	PROFILE_SCOPE("Skinning::skin");

	const uint64_t mesh_key[] = {
		mesh.content_hash, mesh.vb.handle, mesh.vertex_count, mesh.stride,
		mesh.position_offset, mesh.normal_offset, mesh.weights_offset, mesh.bones_offset
	};
	std::vector<Output> &outputs = m_outputs[hash::hash(mesh_key, sizeof(mesh_key))];

	const auto use = [this](Output &output) {
		output.last_used = m_frame;
		return Vertices{ .buffer = output.buffer.handle(), .srv = output.srv.handle() };
	};

	// parts of a character with different materials share the vertices, and a character that stands still doesn't need a new BLAS
	const uint64_t pose_hash = hash::hash(pose, SKINNING_POSE_ROWS * sizeof(*pose));
	auto output = std::find_if(outputs.begin(), outputs.end(), [&](const Output &o) { return o.pose_hash == pose_hash; });
	if (output != outputs.end())
		return use(*output);

	uint32_t first_row;
	if (!upload_pose(pose, first_row))
		return {};

	// the game draws the characters in the same order in every frame, so this mostly finds the one of the same character
	output = std::find_if(outputs.begin(), outputs.end(), [&](const Output &o) { return o.last_used != m_frame; });
	if (output == outputs.end())
		output = outputs.insert(outputs.end(), create_output(mesh.vertex_count));
	output->pose_hash = pose_hash;

	m_dispatches.push_back({
		.constants = {
			.vertexBuffer = m_device->get_resource_view_descriptor_index(mesh.srv),
			.vertexStride = mesh.stride,
			.vertexCount = mesh.vertex_count,
			.firstPoseRow = first_row,
			.positionOffset = mesh.position_offset,
			.normalOffset = mesh.normal_offset,
			.weightsOffset = mesh.weights_offset,
			.bonesOffset = mesh.bones_offset,
		},
		.buffer = output->buffer.handle(),
		.uav = output->uav.handle(),
	});

	// also if it is new, since it can have the handle of one that was destroyed
	bvh.on_geo_updated(output->buffer.handle());

	m_mesh_count++;
	m_vertex_count += mesh.vertex_count;
	return use(*output);
}

void Skinning::dispatch(command_list *cmd_list)
{
	PROFILE_SCOPE("Skinning::dispatch");

	if (m_dispatches.empty())
		return;

	// this can be the first dispatch of the command list. push_descriptors binds the descriptor heaps before the layout, which the
	// index of the vertex buffer needs, so don't bind the layout here
	cmd_list->bind_pipeline(pipeline_stage::compute_shader, m_pipeline);
	const resource_view poses = m_poses_srv[m_frame % PoseBufferCount].handle();
	for (const Dispatch &mesh : m_dispatches)
	{
		const descriptor_set_update updates[] = {
			{
				.count = 1,
				.type = descriptor_type::shader_resource_view,
				.descriptors = &poses,
			},
			{
				.count = 1,
				.type = descriptor_type::unordered_access_view,
				.descriptors = &mesh.uav,
			},
		};
		for (uint32_t i = 0; i < ARRAYSIZE(updates); i++)
			cmd_list->push_descriptors(shader_stage::compute, m_layout, i, updates[i]);
		cmd_list->push_constants(shader_stage::compute, m_layout, ARRAYSIZE(updates), 0, sizeof(mesh.constants) / sizeof(int), &mesh.constants);
		cmd_list->dispatch((mesh.constants.vertexCount + SKINNING_GROUP_SIZE - 1) / SKINNING_GROUP_SIZE, 1, 1);
		m_readable.push_back(mesh.buffer);
	}
	m_dispatches.clear();

	const std::vector<resource_usage> old_usages(m_readable.size(), resource_usage::unordered_access);
	const std::vector<resource_usage> new_usages(m_readable.size(), resource_usage::shader_resource);
	cmd_list->barrier(uint32_t(m_readable.size()), m_readable.data(), old_usages.data(), new_usages.data());
}

void Skinning::end_frame(command_list *cmd_list)
{
	// see LightTriangles::end_frame
	const std::vector<resource_usage> old_usages(m_readable.size(), resource_usage::shader_resource);
	const std::vector<resource_usage> new_usages(m_readable.size(), resource_usage::unordered_access);
	cmd_list->barrier(uint32_t(m_readable.size()), m_readable.data(), old_usages.data(), new_usages.data());
	m_readable.clear();
}

void Skinning::free()
{
	m_outputs.clear();
	m_dispatches.clear();
	m_readable.clear();
	for (uint32_t i = 0; i < PoseBufferCount; i++)
	{
		m_poses[i].free();
		m_poses_srv[i].free();
	}
	m_pose_count = 0;
}
