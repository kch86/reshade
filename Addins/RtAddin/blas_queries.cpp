#include "blas_queries.h"

#include <reshade.hpp>

using namespace reshade::api;

constexpr uint32_t MaxRequests = 1024; // per frame
constexpr uint32_t MaxTimers = 1024; // per frame

struct ReadbackData
{
	uint64_t compacted_sizes[MaxRequests];
	uint64_t timestamps[MaxTimers * 2];
};

bool BlasQueries::begin(command_list *cmd_list, command_queue *cmd_queue)
{
	if (!m_fence)
	{
		device *const d = cmd_list->get_device();

		ThrowIfFailed(d->create_query_pool(query_type::timestamp, FrameCount * MaxTimers * 2, &m_timer_pool));

		resource res;
		ThrowIfFailed(d->create_resource(
			resource_desc(sizeof(ReadbackData::compacted_sizes), memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::copy_source),
			nullptr, resource_usage::unordered_access, &res));
		m_sizes = scopedresource(d, res);

		ThrowIfFailed(d->create_resource(
			resource_desc(FrameCount * sizeof(ReadbackData), memory_heap::gpu_to_cpu, resource_usage::copy_dest),
			nullptr, resource_usage::copy_dest, &res));
		m_readback = scopedresource(d, res);

		uint64_t frequency;
		ThrowIfFailed(reinterpret_cast<ID3D12CommandQueue *>(cmd_queue->get_native())->GetTimestampFrequency(&frequency));
		m_ms_per_tick = 1000.0 / double(frequency);

		ThrowIfFailed(reinterpret_cast<ID3D12Device *>(d->get_native())->CreateFence(m_fence_value, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
	}

	return !m_frames[m_current].submitted;
}

uint32_t BlasQueries::start_timer(command_list *cmd_list, command_queue *cmd_queue, Timer timer, uint32_t blas_count)
{
	if (!begin(cmd_list, cmd_queue))
		return NoTimer;

	Frame &frame = m_frames[m_current];
	if (frame.timers.size() == MaxTimers)
		return NoTimer;

	const uint32_t handle = (m_current * MaxTimers + uint32_t(frame.timers.size())) * 2;
	frame.timers.push_back({ timer, blas_count });
	cmd_list->end_query(m_timer_pool, query_type::timestamp, handle, query_flags::none);
	return handle;
}

void BlasQueries::stop_timer(command_list *cmd_list, uint32_t handle)
{
	if (handle != NoTimer)
		cmd_list->end_query(m_timer_pool, query_type::timestamp, handle + 1, query_flags::none);
}

uint32_t BlasQueries::get_max_requests() const
{
	// a frame that was ended but not sent to the gpu yet keeps its requests
	const Frame &frame = m_frames[m_current];
	return frame.submitted || frame.ended ? 0 : MaxRequests;
}

void BlasQueries::end_frame(command_list *cmd_list, command_queue *cmd_queue, std::span<const Request> requests)
{
	assert(requests.size() <= get_max_requests());

	Frame &frame = m_frames[m_current];
	if ((requests.empty() && frame.timers.empty()) || !begin(cmd_list, cmd_queue))
		return;

	const uint64_t readback_offset = m_current * sizeof(ReadbackData);

	if (!requests.empty())
	{
		std::vector<buffer_range> sources;
		sources.reserve(requests.size());
		for (const Request &request : requests)
		{
			frame.blas_ids.push_back(request.blas_id);
			sources.push_back(request.blas);
		}

		const rt_acceleration_structure_postbuild_info_desc desc = {
			.dest_buffer = { .buffer = m_sizes.handle() },
			.info_type = rt_acceleration_structure_postbuild_info_type::compacted_size
		};
		cmd_list->emit_acceleration_structure_postbuild_info(desc, uint32_t(sources.size()), sources.data());
		cmd_list->barrier(m_sizes.handle(), resource_usage::unordered_access, resource_usage::copy_source);
		cmd_list->copy_buffer_region(m_sizes.handle(), 0, m_readback.handle(), readback_offset + offsetof(ReadbackData, compacted_sizes), sources.size() * sizeof(uint64_t));
		cmd_list->barrier(m_sizes.handle(), resource_usage::copy_source, resource_usage::unordered_access);
	}

	if (!frame.timers.empty())
	{
		cmd_list->copy_query_pool_results(m_timer_pool, query_type::timestamp,
			m_current * MaxTimers * 2, uint32_t(frame.timers.size()) * 2,
			m_readback.handle(), readback_offset + offsetof(ReadbackData, timestamps), sizeof(uint64_t));
	}

	frame.ended = true;
}

void BlasQueries::on_submit(command_queue *cmd_queue)
{
	Frame &frame = m_frames[m_current];
	if (!frame.ended || frame.submitted)
		return;

	m_fence_value++;
	ThrowIfFailed(reinterpret_cast<ID3D12CommandQueue *>(cmd_queue->get_native())->Signal(m_fence, m_fence_value));
	frame.fence_value = m_fence_value;
	frame.submitted = true;

	m_current = (m_current + 1) % FrameCount;
}

void BlasQueries::read(device *d, std::unordered_map<uint32_t, uint64_t> &compacted_sizes)
{
	if (!m_fence)
		return;

	const uint64_t completed_value = m_fence->GetCompletedValue();

	// oldest first
	for (uint32_t i = 0; i < FrameCount; i++)
	{
		const uint32_t index = (m_current + i) % FrameCount;
		Frame &frame = m_frames[index];
		if (!frame.submitted || frame.fence_value > completed_value)
			continue;

		void *ptr;
		ThrowIfFailed(d->map_buffer_region(m_readback.handle(), index * sizeof(ReadbackData), sizeof(ReadbackData), map_access::read_only, &ptr));
		const ReadbackData &data = *static_cast<const ReadbackData *>(ptr);

		for (size_t n = 0; n < frame.blas_ids.size(); n++)
			compacted_sizes[frame.blas_ids[n]] = data.compacted_sizes[n];

		Time times[Timer_Count];
		for (size_t n = 0; n < frame.timers.size(); n++)
		{
			const uint64_t start = data.timestamps[n * 2 + 0];
			const uint64_t end = data.timestamps[n * 2 + 1];
			Time &time = times[frame.timers[n].timer];
			if (end > start)
				time.ms += float((end - start) * m_ms_per_tick);
			time.count += frame.timers[n].blas_count;
		}
		d->unmap_buffer_region(m_readback.handle());

		for (uint32_t t = 0; t < Timer_Count; t++)
		{
			if (times[t].count == 0)
				continue;
			m_last[t] = times[t];
			if (times[t].count >= m_most[t].count)
				m_most[t] = times[t];
		}

		frame = {};
	}
}

void BlasQueries::reset_times()
{
	for (uint32_t t = 0; t < Timer_Count; t++)
	{
		m_last[t] = {};
		m_most[t] = {};
	}

	// don't count the frames that are still on their way
	for (Frame &frame : m_frames)
	{
		if (frame.submitted)
			frame.timers.clear();
	}
}

void BlasQueries::destroy(device *d)
{
	if (!m_fence)
		return;

	for (Frame &frame : m_frames)
		frame = {};
	m_current = 0;

	d->destroy_query_pool(m_timer_pool);
	m_timer_pool = {};
	m_sizes.free();
	m_readback.free();
	m_fence->Release();
	m_fence = nullptr;
}
