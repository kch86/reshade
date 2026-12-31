
#include "bvh_manager.h"
#include "raytracing.h"
#include "camera.h"

#include <reshade.hpp>
#include <algorithm>
#include "hash.h"
#include "profiling.h"

using namespace reshade::api;
using namespace DirectX;

uint32_t get_instance_mask(const BlasBuildDesc &desc)
{
	if (desc.transparent)
		return InstanceMask_transparent;
	else if (desc.alphatest)
		return InstanceMask_alphatest;

	return InstanceMask_opaque;
}

bvh_manager::Attachment bvh_manager::build_attachment(command_list *cmd_list, std::span<bvh_manager::AttachmentDesc> attachments, bool create_srv)
{
	Attachment gpuattach;
	for (const AttachmentDesc &attachment : attachments)
	{
		resource_view_flags flags = resource_view_flags::shader_visible;
		if (attachment.type == resource_type::buffer)
		{
			format fmt = attachment.fmt;
			uint32_t offset = attachment.offset;
			uint32_t stride = attachment.stride;
			if (attachment.view_as_raw)
			{
				fmt = format::r32_uint;
				flags |= resource_view_flags::raw;
				assert((stride % sizeof(uint32_t)) == 0);
				assert((attachment.elem_offset % sizeof(uint32_t)) == 0);
				offset *= stride;
			}

			Attachment::Elem data;
			data.srv = attachment.srv;
			data.offset = offset + attachment.elem_offset;
			data.stride = stride;
			data.fmt = (uint32_t)attachment.fmt;
			gpuattach.data.push_back(std::move(data));
		}
		else if (attachment.type == resource_type::texture_2d)
		{
			Attachment::Elem data;
			data.srv = attachment.srv;
			data.offset = 0;
			data.stride = 0;
			data.fmt = 0;
			gpuattach.data.push_back(std::move(data));
		}
	}
	return gpuattach;
}

bool bvh_manager::attachment_is_dirty(const Attachment &stored, std::span<AttachmentDesc> attachments)
{
	if (stored.data.size() != attachments.size())
		return true;

	Attachment new_att = build_attachment(nullptr, attachments, false);

	int i = 0;
	for (const Attachment::Elem &elem : new_att.data)
	{
		if(elem != stored.data[i])
			return true;

		i++;
	}

	return false;
}

void bvh_manager::init()
{
}

void bvh_manager::update()
{
	PROFILE_SCOPE("bvh_manager::update");

	PROFILE_BEGIN(get_lock);
	const std::unique_lock<std::shared_mutex> lock(m_mutex);
	PROFILE_END(get_lock);

	PROFILE_BEGIN(clear_instance_data);
	m_per_frame_instance_counts.clear();
	PROFILE_END(clear_instance_data);

	prune_stale_geo();
	m_frame_id++;
	m_draw_order = 0;
}

void bvh_manager::destroy()
{
	m_geometry.clear();
	m_geo_state.clear();
	for (const buffer_range &bvh : m_bvhs)
		m_blas_pool.free(bvh);
	m_bvhs.clear();
	m_instances.clear();
	m_attachments.clear();
	m_instances_flat.clear();
	m_attachments_flat.clear();
	m_per_frame_instance_counts.clear();

	m_instance_data_buffer.free();
	m_attachment_data_buffer.free();

	m_compaction_queue.clear();
	for (SizeRequest &request : m_size_requests)
		request = {};
	m_compacted_sizes.free();
	m_compacted_sizes_readback.free();
	m_scratch_buffer.free();

	init();
}

void bvh_manager::update_vbs(std::span<const resource> buffers)
{
	PROFILE_SCOPE("vh_manager::update_vbs");
	//TODO: do i want to hash the bound buffer handles or the contents?
	m_current_draw_stream_hash = XXH3_64bits(buffers.data(), buffers.size_bytes());
}

void bvh_manager::compact_blases(command_list *cmd_list)
{
	PROFILE_SCOPE("bvh_manager::compact_blases");

	device *const d = cmd_list->get_device();
	constexpr uint64_t SizesPerFrame = MaxCompactions * sizeof(uint64_t);

	if (m_compacted_sizes.handle() == 0)
	{
		resource res;
		ThrowIfFailed(d->create_resource(
			resource_desc(SizesPerFrame, memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::copy_source),
			nullptr, resource_usage::unordered_access, &res));
		m_compacted_sizes = scopedresource(d, res);

		ThrowIfFailed(d->create_resource(
			resource_desc(CompactionDelay * SizesPerFrame, memory_heap::gpu_to_cpu, resource_usage::copy_dest),
			nullptr, resource_usage::copy_dest, &res));
		m_compacted_sizes_readback = scopedresource(d, res);
	}

	// returns nothing if the mesh is gone or has changed
	auto find_blas = [this](uint32_t id) -> buffer_range * {
		const auto state = std::find_if(m_geo_state.begin(), m_geo_state.end(), [id](const GeometryState &s) { return s.compaction_id == id; });
		return state != m_geo_state.end() && !state->needs_rebuild ? &m_bvhs[state - m_geo_state.begin()] : nullptr;
	};

	SizeRequest &request = m_size_requests[m_next_size_request];
	std::vector<uint32_t> &ids = request.ids;
	const uint64_t readback_offset = m_next_size_request * SizesPerFrame;

	// copy the BLASes of the oldest request
	if (!ids.empty())
	{
		// try again in the next frame if the gpu isn't done
		if (!request.fence || request.fence->GetCompletedValue() < request.signal)
			return;

		void *ptr;
		ThrowIfFailed(d->map_buffer_region(m_compacted_sizes_readback.handle(), readback_offset, SizesPerFrame, map_access::read_only, &ptr));
		uint64_t sizes[MaxCompactions];
		memcpy(sizes, ptr, sizeof(sizes));
		d->unmap_buffer_region(m_compacted_sizes_readback.handle());

		std::vector<buffer_range> old_blases;
		for (size_t i = 0; i < ids.size(); i++)
		{
			buffer_range *const blas = find_blas(ids[i]);
			if (!blas)
				continue;

			const buffer_range compacted = m_blas_pool.allocate(d, sizes[i]);
			// the last frame can still be tracing against a BLAS that used this memory before
			cmd_list->barrier(compacted.buffer, resource_usage::unordered_access, resource_usage::unordered_access);
			cmd_list->copy_acceleration_structure(compacted, *blas, rt_acceleration_structure_copy_mode::compact);
			cmd_list->barrier(compacted.buffer, resource_usage::unordered_access, resource_usage::unordered_access);

			old_blases.push_back(*blas);
			*blas = compacted;
		}
		// this frame still traces against them, so none of the copies above can use their memory
		for (const buffer_range &blas : old_blases)
			m_blas_pool.free(blas);
		request = {};
	}
	m_next_size_request = (m_next_size_request + 1) % CompactionDelay;

	// ask for the sizes of the next ones
	std::vector<buffer_range> blases;
	while (!m_compaction_queue.empty() && blases.size() < MaxCompactions)
	{
		const uint32_t id = m_compaction_queue.front();
		m_compaction_queue.pop_front();
		if (const buffer_range *const blas = find_blas(id))
		{
			ids.push_back(id);
			blases.push_back(*blas);
		}
	}
	if (!blases.empty())
	{
		const resource sizes = m_compacted_sizes.handle();
		cmd_list->emit_acceleration_structure_postbuild_info(
			{ .dest_buffer = { .buffer = sizes }, .info_type = rt_acceleration_structure_postbuild_info_type::compacted_size },
			uint32_t(blases.size()), blases.data());
		cmd_list->barrier(sizes, resource_usage::unordered_access, resource_usage::copy_source);
		cmd_list->copy_buffer_region(sizes, 0, m_compacted_sizes_readback.handle(), readback_offset, blases.size() * sizeof(uint64_t));
		cmd_list->barrier(sizes, resource_usage::copy_source, resource_usage::unordered_access);
	}
}

void bvh_manager::on_submit(uint64_t fence, uint64_t signal)
{
	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	for (SizeRequest &request : m_size_requests)
	{
		if (request.ids.empty() || request.fence)
			continue;

		request.fence = reinterpret_cast<ID3D12Fence *>(fence);
		request.signal = signal;
		// the command list couldn't be sent, so these stay uncompacted
		if (!request.fence)
			request.ids.clear();
	}
}

void bvh_manager::prune_stale_geo()
{
	PROFILE_SCOPE("bvh_manager::prune_stale_geo");

	constexpr uint32_t PruneCount = 10;

	// erase from our geometry and bvh list
	uint32_t orig_count = m_geometry.size();
	uint32_t count = orig_count;
	uint32_t end = std::min(count, m_prune_iter + PruneCount);
	uint32_t pruned = 0;
	uint32_t prune_iter = m_prune_iter;

	for (uint32_t i = prune_iter; i < end; i++)
	{
		const uint32_t build_delta = m_frame_id - m_geo_state[i].last_rebuild;
		const uint32_t visible_delta = m_frame_id - m_geo_state[i].last_visible;

		const bool prune = (m_geo_state[i].needs_rebuild && visible_delta > 100) ||
						   (visible_delta > 100);
		if (prune)
		{
			m_geometry[i] = m_geometry[count - 1];

			m_blas_pool.free(m_bvhs[i]);
			m_bvhs[i] = m_bvhs[count - 1];

			m_instances[i] = m_instances[count - 1];

			m_attachments[i].data.clear();
			m_attachments[i].data = std::move(m_attachments[count - 1].data);

			m_geo_state[i] = m_geo_state[count - 1];

			//since we moved the last one here, we need to check i again
			--i;

			// decrement count to match erasing 1 element
			--count;
			--end;

			++pruned;
		}

		++m_prune_iter;

		if (i == 0 || i < prune_iter)
		{
			break;
		}
	}
	m_prune_iter += pruned;

	m_geometry.resize(count);
	m_bvhs.resize(count);
	m_instances.resize(count);
	m_attachments.resize(count);
	m_geo_state.resize(count);

	if (m_prune_iter >= count)
	{
		m_prune_iter = 0;
	}
}

void bvh_manager::on_geo_updated(resource res)
{
	PROFILE_SCOPE("bvh_manager::on_geo_updated");

	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	// schedule a rebuild when geo is updated
	const uint32_t count = m_geometry.size();
	for (uint32_t i = 0; i < count; i++)
	{
		if (m_geometry[i].vb.res == res.handle)
		{
			m_geo_state[i].needs_rebuild = true;
		}
	}
}

void bvh_manager::on_geo_draw(DrawDesc& desc)
{
	PROFILE_SCOPE("bvh_manager::on_geo_draw");

	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	struct
	{
		BlasBuildDesc desc;
		uint64_t stream_hash;
	} combinedHashData = {
			.desc = desc.blas_desc,
			.stream_hash = m_current_draw_stream_hash
	};

	const uint32_t draw_order = m_draw_order++;

	// combine the stream and draw data into one hash
	// use this to track instance count per frame
	XXH64_hash_t combined_hash = XXH3_64bits(&combinedHashData, sizeof(combinedHashData));
	uint32_t instanceIndex = 0;
	if (auto iter = m_per_frame_instance_counts.find(combined_hash); iter != m_per_frame_instance_counts.end())
	{
		instanceIndex = iter->second;
		iter->second++;
	}
	else
	{
		instanceIndex = 0;
		m_per_frame_instance_counts[combined_hash] = 1;
	}

	PROFILE_BEGIN(find_geo);
	auto result = std::find_if(m_geometry.begin(), m_geometry.end(), [&](const BlasBuildDesc &d) {
		if (desc.dynamic)
		{
			return d.vb.res == desc.blas_desc.vb.res && d.ib.res == desc.blas_desc.ib.res;
		}
		return 
			(d.vb.count == desc.blas_desc.vb.count &&
			d.vb.offset == desc.blas_desc.vb.offset &&
			d.vb.res == desc.blas_desc.vb.res &&
			d.ib.count == desc.blas_desc.ib.count &&
			d.ib.offset == desc.blas_desc.ib.offset &&
			d.ib.res == desc.blas_desc.ib.res);
		});
	PROFILE_END(find_geo);

	if (result == m_geometry.end())
	{
		PROFILE_SCOPE("new_geo");
		m_bvhs.push_back(desc.is_animated ? buffer_range{} :
			buildBlas(desc.d3d9device, desc.cmd_list, desc.cmd_queue, desc.blas_desc, true, m_blas_pool, m_scratch_buffer));

		//keep track of instance visible as well. drawing non-visible instances can result in artifacts
		assert(instanceIndex == 0);
		m_instances.push_back({});
		m_instances.back().push_back({
			.transform = desc.transform,
			.prev_transform = desc.transform,
			.mtrl = desc.material,
			.last_visible = m_frame_id,
			.draw_id = desc.draw_id,
			.draw_order = draw_order,
		});

		m_geometry.push_back(desc.blas_desc);
		m_geo_state.push_back({
			.last_visible = m_frame_id,
			.last_rebuild = m_frame_id,
			.needs_rebuild = desc.is_animated,
			.dynamic = !desc.is_static,
			.animated = desc.is_animated,
			.compaction_id = desc.is_animated ? 0 : m_next_compaction_id
		});
		if (!desc.is_animated)
			m_compaction_queue.push_back(m_next_compaction_id++);

		//TODO: add attachments to instance data
		Attachment gpuattach = build_attachment(desc.cmd_list, desc.attachments);
		m_attachments.push_back(std::move(gpuattach));

		//reset prune iter since the data may have changed
		m_prune_iter = 0;
	}
	else
	{
		PROFILE_SCOPE("update_geo");
		const uint32_t index = result - m_geometry.begin();

		GeometryState &geostate = m_geo_state[index];
		geostate.last_visible = m_frame_id;

		// the game puts a different number of puffs, sparks or drops into the same buffer each time
		if (desc.dynamic)
		{
			const BlasBuildDesc &old = m_geometry[index];
			geostate.needs_rebuild |=
				old.vb.count != desc.blas_desc.vb.count || old.vb.offset != desc.blas_desc.vb.offset ||
				old.ib.count != desc.blas_desc.ib.count || old.ib.offset != desc.blas_desc.ib.offset;
			m_geometry[index] = desc.blas_desc;
		}

		//update the attachments in case they've changed
		Attachment &attachment = m_attachments[index];
		if (attachment_is_dirty(attachment, desc.attachments) && instanceIndex == 0)
		{
			Attachment gpuattach = build_attachment(desc.cmd_list, desc.attachments);
			attachment.data.clear();
			attachment = std::move(gpuattach);
		}

		geostate.animated = desc.is_animated;
		if (geostate.needs_rebuild && !desc.is_animated)
		{
			m_blas_pool.free(m_bvhs[index]);
			m_bvhs[index] = buildBlas(desc.d3d9device, desc.cmd_list, desc.cmd_queue, desc.blas_desc, false, m_blas_pool, m_scratch_buffer);
			geostate.compaction_id = 0; // it changes, so it isn't static
			geostate.needs_rebuild = false;
			geostate.last_rebuild = m_frame_id;
		}
		if (instanceIndex < m_instances[index].size())
		{
			RtInstance &instance = m_instances[index][instanceIndex];
			// only valid if this instance was also drawn and resolved to a world matrix last frame
			instance.has_prev_transform = instance.transform_is_world && (instance.last_visible + 1) == m_frame_id;
			instance.prev_transform = instance.transform;
			instance.transform = desc.transform;
			instance.transform_is_world = false;
			instance.mtrl = desc.material;
			instance.last_visible = m_frame_id;
			instance.draw_id = desc.draw_id;
			instance.draw_order = draw_order;
		}
		else
		{
			m_instances[index].push_back({
				.transform = desc.transform,
				.prev_transform = desc.transform,
				.mtrl = desc.material,
				.last_visible = m_frame_id,
				.draw_id = desc.draw_id,
				.draw_order = draw_order,
			});
		}
	}
}

void bvh_manager::on_resource_destroy(reshade::api::resource_view view)
{
	// todo: make this fast
	// search our attachments for the srv and remove the entire attachment
	for (size_t i = 0; i < m_instances.size(); i++)
	{
		uint32_t attachment_count = 0;
		for (Attachment::Elem &elem : m_attachments[i].data)
		{
			if (elem.srv.handle == view.handle)
			{
				elem.srv.handle = 0;
			}
		}
	}
}

static instance_matching::Position get_position(const XMMATRIX &world)
{
	// column vectors, so the translation is in the last column
	return { XMVectorGetW(world.r[0]), XMVectorGetW(world.r[1]), XMVectorGetW(world.r[2]) };
}

static instance_matching::Position add(const instance_matching::Position &a, const instance_matching::Position &b)
{
	return { a.x + b.x, a.y + b.y, a.z + b.z };
}

void bvh_manager::match_instances(std::vector<RtInstance> &instances)
{
	PROFILE_SCOPE("bvh_manager::match_instances");

	// last frame's matrix is in prev_transform for slots that were drawn again, and still in transform for the others
	auto get_prev = [&](const RtInstance &instance) -> const XMMATRIX * {
		if (instance.last_visible == m_frame_id)
			return instance.has_prev_transform ? &instance.prev_transform : nullptr;
		return instance.transform_is_world && (instance.last_visible + 1) == m_frame_id ? &instance.transform : nullptr;
	};
	auto set_match = [](RtInstance &instance, const XMMATRIX *prev) {
		instance.velocity = {};
		if (prev)
		{
			const instance_matching::Position pos = get_position(instance.transform);
			const instance_matching::Position prev_pos = get_position(*prev);
			instance.velocity = { pos.x - prev_pos.x, pos.y - prev_pos.y, pos.z - prev_pos.z };
		}
	};

	m_prev_worlds.assign(instances.size(), nullptr);

	// most meshes are only drawn once, there is nothing to choose from
	if (instances.size() == 1)
	{
		RtInstance &instance = instances[0];
		if (instance.last_visible != m_frame_id)
			return;

		const XMMATRIX *prev = get_prev(instance);
		if (prev && instance_matching::distance_sq(get_position(instance.transform), add(get_position(*prev), instance.velocity)) >= instance_matching::MaxErrorSq)
			prev = nullptr;

		set_match(instance, prev);
		m_prev_worlds[0] = prev;
		return;
	}

	m_matcher.clear();
	m_match_candidates.clear();
	for (const RtInstance &instance : instances)
	{
		if (instance.last_visible == m_frame_id)
			m_matcher.current.push_back(get_position(instance.transform));

		if (const XMMATRIX *prev = get_prev(instance))
		{
			m_matcher.prev.push_back(get_position(*prev));
			m_matcher.expected.push_back(add(m_matcher.prev.back(), instance.velocity));
			m_match_candidates.push_back(prev);
		}
	}
	m_matcher.run();

	uint32_t current = 0;
	for (size_t i = 0; i < instances.size(); i++)
	{
		if (instances[i].last_visible != m_frame_id)
			continue;

		const uint32_t match = m_matcher.matches[current++];
		m_prev_worlds[i] = match != instance_matching::NoMatch ? m_match_candidates[match] : nullptr;
		set_match(instances[i], m_prev_worlds[i]);
	}
}

void bvh_manager::build_animated(command_list *cmd_list)
{
	PROFILE_SCOPE("bvh_manager::build_animated");

	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	std::vector<size_t> meshes;
	std::vector<BlasBuildDesc> descs;
	std::vector<buffer_range> blases;
	for (size_t i = 0; i < m_geo_state.size(); i++)
	{
		const GeometryState &geostate = m_geo_state[i];
		if (!geostate.animated || !geostate.needs_rebuild || geostate.last_visible != m_frame_id)
			continue;

		meshes.push_back(i);
		descs.push_back(m_geometry[i]);
		blases.push_back(m_bvhs[i]);
	}

	buildAnimatedBlases(cmd_list, descs, blases, m_blas_pool, m_scratch_buffer);

	for (size_t i = 0; i < meshes.size(); i++)
	{
		m_bvhs[meshes[i]] = blases[i];
		m_geo_state[meshes[i]].needs_rebuild = false;
		m_geo_state[meshes[i]].last_rebuild = m_frame_id;
	}
}

bvh_manager::Tlas bvh_manager::build_tlas(XMMATRIX* base_transform, const ApplyBrakes &apply_brakes, command_list* cmd_list, command_queue* cmd_queue)
{
	PROFILE_SCOPE("bvh_manager::build_tlas");

	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	if (m_bvhs.size() > 0)
	{
		device *d = cmd_list->get_device();

		std::vector<rt_instance_desc> instances;
		instances.reserve(m_bvhs.size());
		std::vector<rt_instance_desc> glow_instances;

		std::array<RtInstanceAttachElem, 10> per_instance_attachment;
		assert(m_attachments.empty() == false);

		const uint32_t attachmentsPerInstance = m_attachments[0].data.size();
		assert(per_instance_attachment.size() >= attachmentsPerInstance);

		std::vector<RtInstanceAttachElem> attachments;
		attachments.reserve(m_bvhs.size() * attachmentsPerInstance);

		std::vector<RtInstanceData> instance_data;
		instance_data.reserve(m_bvhs.size());

		assert(m_bvhs.size() == m_instances.size());

		const XMMATRIX inv_viewproj = base_transform ? XMMatrixInverse(nullptr, remove_depth(*base_transform)) : XMMatrixIdentity();

		m_instance_draws_flat.clear();
		m_mesh_lights.clear();
		m_has_rain = false;
		m_has_glow = false;
		m_smoke_draws.clear();

		int totalInstanceCount = 0;
		for (size_t i = 0; i < m_instances.size(); i++)
		{
			const GeometryState &geostate = m_geo_state[i];
			if (geostate.needs_rebuild || (geostate.dynamic && geostate.last_visible != m_frame_id))
				continue;

			assert(m_bvhs[i].buffer.handle != 0);

			uint32_t attachment_count = 0;
			for (Attachment::Elem &elem : m_attachments[i].data)
			{
				uint32_t srv_id = 0x7FFFFFFF;
				if (elem.srv.handle != 0)
				{
					srv_id = d->get_resource_view_descriptor_index(elem.srv);
					assert(srv_id < d->get_descriptor_count(true));
				}

				per_instance_attachment[attachment_count++] = RtInstanceAttachElem{
					.id = srv_id,
					.offset = elem.offset,
					.stride = elem.stride,
					.format = elem.fmt
				};
			}
			assert(attachment_count == attachmentsPerInstance);

			const BlasBuildDesc &blas_desc = m_geometry[i];

			rt_instance_desc instance{};
			instance.acceleration_structure = m_bvhs[i];
			instance.flags = rt_instance_flags::none;

			auto &instanceDatas = m_instances[i];

			// matching needs the world matrices of all instances
			if (base_transform)
			{
				for (auto &instanceData : instanceDatas)
				{
					if (instanceData.last_visible == m_frame_id && !instanceData.transform_is_world)
					{
						//matrices are row major, so mult happens right to left
						// hack: update the instance's transform with this actual world transform
						// when the object is drawn again, we'll copy this transform  into prev_transform
						instanceData.transform = inv_viewproj * remove_depth(instanceData.transform);
						instanceData.transform_is_world = true;
					}
				}
				match_instances(instanceDatas);
			}

			for (size_t slot = 0; slot < instanceDatas.size(); slot++)
			{
				const RtInstance &instanceData = instanceDatas[slot];
				if (instanceData.last_visible != m_frame_id)
					continue;
				if (m_hide_fake_fog && instanceData.mtrl.is_fake_fog)
					continue;

				XMFLOAT3X4 toPrevWorldTransform;
				XMMATRIX toPrevWorldTransform4x4 = XMMatrixIdentity();
				const XMMATRIX *prev_world = base_transform ? m_prev_worlds[slot] : nullptr;
				if (base_transform)
				{
					const XMMATRIX &world = instanceData.transform;
					memcpy(instance.transform, &world, sizeof(instance.transform));

					// go from this frame's world space to object space, then to last frame's world space
					// right to left: prev_world * inverse(world)
					// objects that didn't move at all can skip it
					if (prev_world && memcmp(prev_world, &world, sizeof(world)) != 0)
					{
						toPrevWorldTransform4x4 = *prev_world * XMMatrixInverse(nullptr, world);
					}
				}
				else
				{
					instance.transform[0][0] = instance.transform[1][1] = instance.transform[2][2] = 1.0f;
				}
				memcpy(&toPrevWorldTransform, &toPrevWorldTransform4x4, sizeof(XMFLOAT3X4));

				const bool is_rain = instanceData.mtrl.type == Material_Rain;
				const bool is_glow = (instanceData.mtrl.type == Material_Standard_Additive || instanceData.mtrl.type == Material_Unlit) && blas_desc.transparent;
				const bool is_smoke = instanceData.mtrl.type == Material_Smoke && blas_desc.transparent;
				instance.instance_mask = is_rain ? InstanceMask_rain : is_smoke ? InstanceMask_smoke : get_instance_mask(blas_desc);
				m_has_rain |= is_rain;
				m_has_glow |= is_glow;

				instance.instance_id = totalInstanceCount;
				if (is_smoke)
					m_smoke_draws.push_back({ instance.instance_id, static_cast<uint32_t>(blas_desc.ib.count), instanceData.draw_order });
				totalInstanceCount++;

				(is_glow || is_smoke ? glow_instances : instances).push_back(instance);
				attachments.insert(
					attachments.end(),
					per_instance_attachment.begin(),
					per_instance_attachment.begin() + attachmentsPerInstance);

				Material mtrl = instanceData.mtrl;
				if (mtrl.brake_light > 0.0f && base_transform)
				{
					const instance_matching::Position &velocity = instanceData.velocity;
					apply_brakes(blas_desc, instanceData.transform, sqrtf(instance_matching::distance_sq(velocity, {})), mtrl);
				}

				RtInstanceData rt_instance_data;
				rt_instance_data.diffuse = mtrl.diffuse;
				rt_instance_data.diffuse_range = DirectX::XMVectorSetW(mtrl.diffuse_range, mtrl.coat_roughness);
				rt_instance_data.specular = mtrl.specular;
				rt_instance_data.emissive = mtrl.emissive;
				rt_instance_data.roughness = mtrl.roughness;
				rt_instance_data.metalness = mtrl.metalness;
				rt_instance_data.toWorldPrevT = toPrevWorldTransform;
				rt_instance_data.flags = 0;
				if ((instance.instance_mask & InstanceMask_opaque_alphatest) != 0)
					rt_instance_data.flags |= InstanceFlag_opaque;
				if (prev_world)
					rt_instance_data.flags |= InstanceFlag_has_prev;
				if (m_highlighted_draw != 0 && instanceData.draw_id == m_highlighted_draw)
					rt_instance_data.flags |= InstanceFlag_highlight;
				if (mtrl.fixed_roughness)
					rt_instance_data.flags |= InstanceFlag_fixed_roughness;
				const bool casts_light = mtrl.cast_light > 0.0f;
				if (m_enable_mesh_lights && mtrl.type == Material_Emissive && blas_desc.ib.count >= 3 &&
					(casts_light || (m_enable_fog_lights && mtrl.height_fog > 0.0f)))
				{
					if (casts_light)
						rt_instance_data.flags |= InstanceFlag_mesh_light;

					MeshLight light = {};
					memcpy(&light.data.toWorld, instance.transform, sizeof(light.data.toWorld));
					light.data.instance_id = instance.instance_id;
					light.data.triangle_count = blas_desc.ib.count / 3;
					light.geometry = blas_desc;
					light.scale = casts_light ? mtrl.cast_light : 1.0f;
					light.fog_scale = mtrl.height_fog;
					light.only_fog = !casts_light;
					m_mesh_lights.push_back(light);
				}
				rt_instance_data.mtrl = mtrl.type;
				instance_data.push_back(rt_instance_data);
				m_instance_draws_flat.push_back(instanceData.draw_id);
			}
		}

		std::sort(m_smoke_draws.begin(), m_smoke_draws.end(), [](const SmokeDraw &a, const SmokeDraw &b) { return a.draw_order < b.draw_order; });

		m_instances_flat = std::move(instances);
		m_glow_instances_flat = std::move(glow_instances);
		m_attachments_flat = std::move(attachments);
		m_instance_data_flat = std::move(instance_data);

		if (m_instances_flat.empty())
		{
			return {};
		}

		TlasBuildDesc desc = {
			.instances = {m_instances_flat.data(), m_instances_flat.size() }
		};
		Tlas tlas;
		tlas.scene = buildTlas(cmd_list, cmd_queue, desc, m_scratch_buffer);
		if (!m_glow_instances_flat.empty())
		{
			TlasBuildDesc glow_desc = {
				.instances = {m_glow_instances_flat.data(), m_glow_instances_flat.size() }
			};
			tlas.glow = buildTlas(cmd_list, cmd_queue, glow_desc, m_scratch_buffer);
		}

		// the new tlas still uses the old BLASes, the next one uses the compacted ones
		compact_blases(cmd_list);
		return tlas;
	}

	return {};
}

resource_view bvh_manager::FrameUploadBuffer::upload(device *d, const void *data, uint32_t count, uint32_t stride)
{
	m_current = (m_current + 1) % CopyCount;
	Copy &copy = m_copies[m_current];

	const uint64_t size = uint64_t(count) * stride;
	if (copy.size < size)
	{
		//size for the resource is in bytes
		resource_desc res_desc = resource_desc(size, memory_heap::cpu_to_gpu, resource_usage::shader_resource);
		res_desc.buffer.stride = stride;
		res_desc.flags = resource_flags::structured;

		resource res;
		ThrowIfFailed(d->create_resource(res_desc, nullptr, resource_usage::cpu_access, &res));

		// size in element count not bytes
		resource_view_desc view_desc(format::unknown, 0, count);
		view_desc.flags = resource_view_flags::structured;
		view_desc.buffer.stride = stride;

		resource_view srv;
		ThrowIfFailed(d->create_resource_view(res, resource_usage::shader_resource, view_desc, &srv));

		copy.res.free();
		copy.srv.free();
		copy.res = scopedresource(d, res);
		copy.srv = scopedresourceview(d, srv);
		copy.size = size;
	}

	void *ptr;
	ThrowIfFailed(d->map_buffer_region(copy.res.handle(), 0, size, map_access::write_only, &ptr));
	memcpy(ptr, data, static_cast<size_t>(size));
	d->unmap_buffer_region(copy.res.handle());

	return copy.srv.handle();
}

void bvh_manager::FrameUploadBuffer::free()
{
	for (Copy &copy : m_copies)
	{
		copy.res.free();
		copy.srv.free();
		copy.size = 0;
	}
}

resource_view bvh_manager::build_attachments(reshade::api::command_list *cmd_list)
{
	PROFILE_SCOPE("bvh_manager::build_attachments");

	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	if (m_attachments_flat.empty())
		return resource_view{};

	// 1 "element" is however many attachments we have
	const uint32_t attachment_count = m_attachments[0].data.size();
	assert((m_attachments_flat.size() % attachment_count) == 0);

	return m_attachment_data_buffer.upload(
		cmd_list->get_device(),
		m_attachments_flat.data(),
		m_attachments_flat.size() / attachment_count,
		sizeof(RtInstanceAttachElem) * attachment_count);
}

resource_view bvh_manager::build_instance_data(reshade::api::command_list *cmd_list)
{
	PROFILE_SCOPE("bvh_manager::build_instance_data");

	const std::unique_lock<std::shared_mutex> lock(m_mutex);

	if (m_instance_data_flat.empty())
		return resource_view{};

	return m_instance_data_buffer.upload(
		cmd_list->get_device(),
		m_instance_data_flat.data(),
		m_instance_data_flat.size(),
		sizeof(RtInstanceData));
}
