// for sprintf in stb_image_write.h. it has to be set before the first header of the c runtime
#define _CRT_SECURE_NO_WARNINGS

#include "camera_keyframes.h"
#include "db_json.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include <stb/stb_image_write.h>

#include <sstream>

using namespace dbjson;

namespace
{
	constexpr std::chrono::seconds SettleTime(3);
	constexpr uint32_t MeasuredFrames = 100;

	void read_floats(const Json &json, const char *name, float *values, uint32_t count)
	{
		const Json &array = get_array(json, name);
		if (array.Size() != count)
			throw std::runtime_error(std::string("\"") + name + "\" needs " + std::to_string(count) + " numbers");
		for (uint32_t i = 0; i < count; i++)
		{
			if (!array[i].IsNumber())
				throw std::runtime_error(std::string("\"") + name + "\" can only have numbers");
			values[i] = static_cast<float>(array[i].GetDouble());
		}
	}

	void write_floats(std::ostream &out, const char *name, const float *values, uint32_t count)
	{
		out << '"' << name << "\": [";
		for (uint32_t i = 0; i < count; i++)
			out << (i > 0 ? ", " : "") << values[i];
		out << ']';
	}

	void add_keyframe(std::vector<CameraKeyframes::Keyframe> &keyframes, const Json &json)
	{
		check_members(json, { "viewproj", "pos", "instances" });

		CameraKeyframes::Keyframe keyframe;
		read_floats(json, "viewproj", &keyframe.view.viewproj.m[0][0], 16);
		read_floats(json, "pos", &keyframe.view.pos.x, 3);
		keyframe.instance_count = get_int(json, "instances", 0);
		keyframes.push_back(keyframe);
	}

	bool save_picture(reshade::api::effect_runtime *runtime, const std::filesystem::path &path)
	{
		uint32_t width = 0, height = 0;
		runtime->get_screenshot_width_and_height(&width, &height);
		std::vector<uint8_t> pixels(size_t(width) * height * 4);
		if (pixels.empty() || !runtime->capture_screenshot(pixels.data()))
			return false;
		// the alpha of the back buffer means nothing
		for (size_t i = 3; i < pixels.size(); i += 4)
			pixels[i] = 255;
		return stbi_write_png(path.string().c_str(), width, height, 4, pixels.data(), width * 4) != 0;
	}
}

void CameraKeyframes::set_level(const std::string &level)
{
	if (level == m_level)
		return;
	stop_replay();
	m_level = level;
	load();
}

void CameraKeyframes::load()
{
	m_keyframes.clear();
	std::string text;
	// most levels don't have a file
	if (!read_file(get_path(), text))
		return;

	try
	{
		const rapidjson::Document json = parse(text);
		check_members(json, { "keyframes" });
		std::vector<Keyframe> keyframes;
		add_all(keyframes, get_array(json, "keyframes"), "keyframe", add_keyframe);
		m_keyframes = std::move(keyframes);
	}
	catch (const std::exception &e)
	{
		reshade::log_message(1, (get_path() + ": " + e.what()).c_str());
		// saving must not overwrite the keyframes that can't be read
		std::error_code error;
		std::filesystem::rename(get_path(), get_path() + ".broken", error);
	}
}

void CameraKeyframes::save() const
{
	std::ofstream file(get_path());
	file.precision(9); // enough to get the same floats back
	file << "{\n\t\"keyframes\": [\n";
	for (const Keyframe &keyframe : m_keyframes)
	{
		file << "\t\t{ ";
		write_floats(file, "viewproj", &keyframe.view.viewproj.m[0][0], 16);
		file << ", ";
		write_floats(file, "pos", &keyframe.view.pos.x, 3);
		file << ", \"instances\": " << keyframe.instance_count << " },\n";
	}
	file << "\t]\n}\n";
	file.close();
	if (!file)
		reshade::log_message(1, ("can't write " + get_path()).c_str());
}

void CameraKeyframes::add(const Keyframe &keyframe)
{
	if (is_replaying())
		return;
	reshade::log_message(3, ("keyframe " + get_next_name() + " saved").c_str());
	m_keyframes.push_back(keyframe);
	save();
}

void CameraKeyframes::remove_last()
{
	if (is_replaying() || m_keyframes.empty())
		return;
	m_keyframes.pop_back();
	save();
}

void CameraKeyframes::start_replay()
{
	if (is_replaying() || m_keyframes.empty())
		return;

	std::error_code error;
	uint32_t number = 1;
	do
		m_folder = std::filesystem::path("replays") / (m_level + "_" + std::to_string(number++));
	while (std::filesystem::exists(m_folder, error));

	std::filesystem::create_directories(m_folder, error);
	std::ofstream file(m_folder / "timings.csv");
	file << "keyframe,frame ms,trace ms,light triangles ms,denoise ms,instances,instances when saved\n";
	if (!file)
	{
		reshade::log_message(1, ("replay: can't write to " + m_folder.string()).c_str());
		return;
	}
	begin_keyframe(0);
}

void CameraKeyframes::stop_replay()
{
	m_step = Step::None;
}

void CameraKeyframes::begin_keyframe(size_t index)
{
	m_index = index;
	m_step = Step::Settle;
	m_step_start = Clock::now();
}

bool CameraKeyframes::update(reshade::api::effect_runtime *runtime, const Stats &stats)
{
	const Clock::time_point now = Clock::now();

	if (m_step == Step::Settle && now - m_step_start >= SettleTime)
	{
		m_step = Step::Measure;
		m_step_start = now;
		m_frame_count = 0;
		m_trace_ms = m_light_triangles_ms = m_denoise_ms = 0.0;
	}
	else if (m_step == Step::Measure)
	{
		m_trace_ms += stats.trace_ms;
		m_light_triangles_ms += stats.light_triangles_ms;
		m_denoise_ms += stats.denoise_ms;
		m_instance_count = stats.instance_count;
		if (++m_frame_count == MeasuredFrames)
		{
			finish_keyframe(runtime);
			return true;
		}
	}
	return false;
}

void CameraKeyframes::finish_keyframe(reshade::api::effect_runtime *runtime)
{
	// before the picture, because that takes a while
	const double frame_ms = std::chrono::duration<double, std::milli>(Clock::now() - m_step_start).count() / m_frame_count;

	const std::string name = get_name(m_index);
	std::ostringstream line;
	line << name << ',' << frame_ms << ',' << m_trace_ms / m_frame_count << ',' << m_light_triangles_ms / m_frame_count << ','
		<< m_denoise_ms / m_frame_count << ',' << m_instance_count << ',' << m_keyframes[m_index].instance_count;
	std::ofstream(m_folder / "timings.csv", std::ios::app) << line.str() << '\n';
	reshade::log_message(3, ("replay: " + line.str()).c_str());

	if (!save_picture(runtime, m_folder / (name + ".png")))
		reshade::log_message(1, ("replay: no picture of " + name).c_str());

	if (m_index + 1 < m_keyframes.size())
	{
		begin_keyframe(m_index + 1);
		return;
	}
	stop_replay();
	reshade::log_message(3, ("replay: done, results are in " + m_folder.string()).c_str());
}
