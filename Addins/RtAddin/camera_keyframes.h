#pragma once

#include <DirectXMath.h>
#include <reshade.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

// views that are saved while playing, to compare pictures and timings of different builds later.
// every level has its own list in keyframes_<level>.json. a replay visits all views of the level and writes
// a picture of each and a table of the timings to replays/<level>_<number>
class CameraKeyframes
{
public:
	struct View
	{
		DirectX::XMFLOAT4X4 viewproj;
		DirectX::XMFLOAT3 pos;
	};

	struct Keyframe
	{
		View view;
		// the game only loads and draws what its own camera needs, so the car has to be at about the same place in a replay.
		// if there are far fewer instances then, a part of the scene is missing
		uint32_t instance_count = 0;
	};

	// of one frame
	struct Stats
	{
		float trace_ms = 0.0f;
		float light_triangles_ms = 0.0f;
		float denoise_ms = 0.0f;
		uint32_t instance_count = 0;
	};

	// loads the list of the level if it's another one than before
	void set_level(const std::string &level);

	void add(const Keyframe &keyframe);
	void remove_last();
	size_t get_count() const { return m_keyframes.size(); }
	// level and number of the keyframe that gets added next, for example l4ra_3
	std::string get_next_name() const { return get_name(m_keyframes.size()); }

	void start_replay();
	void stop_replay();
	bool is_replaying() const { return m_step != Step::None; }
	size_t get_replay_index() const { return m_index; }
	// the view that has to be shown, or null if there is no replay
	const View *get_view() const { return is_replaying() ? &m_keyframes[m_index].view : nullptr; }

	// call this at the end of every frame, before the picture is shown. returns true if the view has changed
	bool update(reshade::api::effect_runtime *runtime, const Stats &stats);

private:
	enum class Step
	{
		None,
		Settle, // until the denoiser has calmed down
		Measure,
	};

	using Clock = std::chrono::steady_clock;

	std::string get_name(size_t index) const { return m_level + "_" + std::to_string(index + 1); }
	std::string get_path() const { return "keyframes_" + m_level + ".json"; }
	void load();
	void save() const;
	void begin_keyframe(size_t index);
	void finish_keyframe(reshade::api::effect_runtime *runtime);

	std::string m_level;
	std::vector<Keyframe> m_keyframes;

	Step m_step = Step::None;
	size_t m_index = 0;
	Clock::time_point m_step_start;
	std::filesystem::path m_folder; // of the replay

	uint32_t m_frame_count = 0;
	double m_trace_ms = 0.0;
	double m_light_triangles_ms = 0.0;
	double m_denoise_ms = 0.0;
	uint32_t m_instance_count = 0;
};
