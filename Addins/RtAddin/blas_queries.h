#pragma once

#include <span>
#include <stdint.h>
#include <unordered_map>
#include <vector>
#include <reshade_api_device.hpp>
#include "raytracing.h"

struct ID3D12Fence;

// values about BLASes that only the gpu knows: their compacted sizes, and how long the builds and copies took.
// they can be read a few frames after they were requested
class BlasQueries
{
public:
	enum Timer
	{
		Timer_Build,
		Timer_Compact,
		Timer_Count
	};

	struct Time
	{
		float ms = 0.0f;
		uint32_t count = 0; // of BLASes
	};

	// the timers are added up per frame. there are only so many per frame, start_timer returns NoTimer if they ran out
	static constexpr uint32_t NoTimer = ~0u;
	uint32_t start_timer(reshade::api::command_list *cmd_list, reshade::api::command_queue *cmd_queue, Timer timer, uint32_t blas_count);
	void stop_timer(reshade::api::command_list *cmd_list, uint32_t handle);

	struct Request
	{
		uint32_t blas_id;
		reshade::api::buffer_range blas;
	};
	uint32_t get_max_requests() const;
	// once per frame, after the last timer. the BLASes have to be built with allow_compaction
	void end_frame(reshade::api::command_list *cmd_list, reshade::api::command_queue *cmd_queue, std::span<const Request> requests);
	// after the command list of end_frame was sent to the gpu
	void on_submit(reshade::api::command_queue *cmd_queue);

	// reads what the gpu has finished. the sizes are added to compacted_sizes by blas_id
	void read(reshade::api::device *d, std::unordered_map<uint32_t, uint64_t> &compacted_sizes);

	// the last frame that had any work of this type
	const Time &get_last(Timer timer) const { return m_last[timer]; }
	// the frame with the most BLASes since the last reset
	const Time &get_most(Timer timer) const { return m_most[timer]; }
	void reset_times();

	void destroy(reshade::api::device *d);

private:
	// the gpu is at most 4 frames behind, see command_list_immediate_impl
	static constexpr uint32_t FrameCount = 5;

	struct TimerInfo
	{
		Timer timer;
		uint32_t blas_count;
	};
	struct Frame
	{
		std::vector<TimerInfo> timers;
		std::vector<uint32_t> blas_ids;
		uint64_t fence_value = 0;
		bool ended = false;
		bool submitted = false;
	};

	// false if the current frame can't be used, because the gpu isn't done with its last use
	bool begin(reshade::api::command_list *cmd_list, reshade::api::command_queue *cmd_queue);

	Frame m_frames[FrameCount];
	uint32_t m_current = 0;

	reshade::api::query_pool m_timer_pool = {};
	scopedresource m_sizes; // written by the gpu, then copied to m_readback
	scopedresource m_readback; // for each frame the sizes, then the timestamps
	ID3D12Fence *m_fence = nullptr;
	uint64_t m_fence_value = 0;
	double m_ms_per_tick = 0.0;

	Time m_last[Timer_Count];
	Time m_most[Timer_Count];
};
