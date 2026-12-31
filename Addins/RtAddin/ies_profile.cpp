#include "ies_profile.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace ies
{
	namespace
	{
		constexpr float rad_to_deg = 180.0f / 3.14159265f;

		std::vector<float> read_numbers(std::istream &stream, size_t count, const char *what)
		{
			std::vector<float> values(count);
			for (float &value : values)
			{
				if (!(stream >> value))
					throw std::runtime_error(std::string("can't read the ") + what);
			}
			return values;
		}

		std::vector<float> read_angles(std::istream &stream, size_t count, const char *what)
		{
			std::vector<float> angles = read_numbers(stream, count, what);
			if (std::adjacent_find(angles.begin(), angles.end(), [](float a, float b) { return !(a < b); }) != angles.end())
				throw std::runtime_error(std::string("the ") + what + " are not in order");
			return angles;
		}

		// where a value is between two of the angles. false if it's outside of all of them
		bool find_angle(const std::vector<float> &angles, float angle, size_t &index, float &fraction)
		{
			const float tolerance = 1e-3f; // from the conversion to degrees
			if (angle < angles.front() - tolerance || angle > angles.back() + tolerance)
				return false;

			index = 0;
			fraction = 0.0f;
			if (angles.size() == 1)
				return true;
			const auto next = std::upper_bound(angles.begin() + 1, angles.end() - 1, angle);
			index = next - angles.begin() - 1;
			fraction = std::clamp((angle - angles[index]) / (angles[index + 1] - angles[index]), 0.0f, 1.0f);
			return true;
		}
	}

	float Profile::get(const light_placement::Vec3 &dir) const
	{
		float h, v;
		if (type == Type::A)
		{
			h = std::atan2(-dir.y, dir.x) * rad_to_deg;
			v = std::asin(std::clamp(dir.z, -1.0f, 1.0f)) * rad_to_deg;
			// only one side is in the file if both are the same
			if (horizontal.front() == 0.0f)
				h = std::fabs(h);
		}
		else
		{
			h = std::atan2(dir.z, dir.y) * rad_to_deg;
			v = std::acos(std::clamp(dir.x, -1.0f, 1.0f)) * rad_to_deg;
			if (h < 0.0f)
				h += 360.0f;
			// the file only has the part that isn't the same as another one
			const float last = horizontal.back();
			if (last <= 180.0f && h > 180.0f)
				h = 360.0f - h;
			if (last <= 90.0f && h > 90.0f)
				h = 180.0f - h;
			if (last == 0.0f)
				h = 0.0f;
		}

		size_t h_index, v_index;
		float h_fraction, v_fraction;
		if (!find_angle(horizontal, h, h_index, h_fraction) || !find_angle(vertical, v, v_index, v_fraction))
			return 0.0f;

		const auto get_candela = [&](size_t h_offset, size_t v_offset) {
			const size_t h_pos = std::min(h_index + h_offset, horizontal.size() - 1);
			const size_t v_pos = std::min(v_index + v_offset, vertical.size() - 1);
			return candela[h_pos * vertical.size() + v_pos];
		};
		const float low = std::lerp(get_candela(0, 0), get_candela(0, 1), v_fraction);
		const float high = std::lerp(get_candela(1, 0), get_candela(1, 1), v_fraction);
		return std::lerp(low, high, h_fraction) / max_candela;
	}

	Profile parse(const std::string &text)
	{
		// lines with text, until the one that starts with TILT
		std::istringstream lines(text);
		std::string line;
		if (!std::getline(lines, line) || line.rfind("IESNA", 0) != 0)
			throw std::runtime_error("not an IES file");
		while (line.rfind("TILT=", 0) != 0)
		{
			if (!std::getline(lines, line))
				throw std::runtime_error("no TILT line");
		}
		if (line.rfind("TILT=NONE", 0) != 0)
			throw std::runtime_error("only TILT=NONE is supported");

		// the rest is only numbers. some files have commas between them
		std::string rest((std::istreambuf_iterator<char>(lines)), {});
		std::replace(rest.begin(), rest.end(), ',', ' ');
		std::istringstream numbers(rest);

		// number of lamps, lumens, multiplier, vertical angles, horizontal angles, type, units, width, length, height,
		// ballast factor, unused, watts. the brightness is relative, so the ones that scale it don't matter
		const std::vector<float> header = read_numbers(numbers, 13, "header");
		const float max_angles = 1000.0f;
		if (!(header[3] >= 1.0f && header[3] <= max_angles && header[4] >= 1.0f && header[4] <= max_angles))
			throw std::runtime_error("wrong number of angles");
		const size_t vertical_count = static_cast<size_t>(header[3]);
		const size_t horizontal_count = static_cast<size_t>(header[4]);

		Profile profile;
		if (header[5] != float(Profile::Type::A) && header[5] != float(Profile::Type::C))
			throw std::runtime_error("only type A and type C are supported");
		profile.type = static_cast<Profile::Type>(static_cast<int>(header[5]));

		profile.vertical = read_angles(numbers, vertical_count, "vertical angles");
		profile.horizontal = read_angles(numbers, horizontal_count, "horizontal angles");
		if (profile.type == Profile::Type::C)
		{
			const float last = profile.horizontal.back();
			if (profile.horizontal.front() != 0.0f || (last != 0.0f && last != 90.0f && last != 180.0f && last != 360.0f))
				throw std::runtime_error("the horizontal angles have to go from 0 to 0, 90, 180 or 360");
		}

		profile.candela = read_numbers(numbers, vertical_count * horizontal_count, "candela values");
		profile.max_candela = *std::max_element(profile.candela.begin(), profile.candela.end());
		if (!(profile.max_candela > 0.0f) || *std::min_element(profile.candela.begin(), profile.candela.end()) < 0.0f)
			throw std::runtime_error("the candela values can't be negative or all 0");
		return profile;
	}

	std::vector<float> get_texels(const Profile &profile, uint32_t size)
	{
		// the first and last texel are at -1 and 1. see get_light_profile
		const auto get_sine = [&](uint32_t texel) {
			const float pos = 2.0f * texel / (size - 1) - 1.0f;
			return pos * std::fabs(pos);
		};

		std::vector<float> texels;
		texels.reserve(size_t(size) * size);
		for (uint32_t y = 0; y < size; y++)
		{
			for (uint32_t x = 0; x < size; x++)
			{
				light_placement::Vec3 dir = { 0.0f, get_sine(x), get_sine(y) };
				const float sine2 = dir.y * dir.y + dir.z * dir.z;
				// the corners are not a direction, but filtering can still read those next to the edge
				if (sine2 > 1.0f)
					dir = dir * (1.0f / std::sqrt(sine2));
				else
					dir.x = std::sqrt(1.0f - sine2);

				// the shader treats every light as a flat surface, which is darker from the side. that is part of the file already
				const float min_cosine = 0.05f;
				texels.push_back(profile.get(dir) / std::max(dir.x, min_cosine));
			}
		}
		return texels;
	}

	float get_lumens_per_candela(const std::vector<float> &texels, uint32_t size)
	{
		// the texels are already divided by the cosine to the light, and so is the solid angle of a part of the unit disc.
		// both cancel out, so this only needs the area that each texel has on the disc
		std::vector<float> sines(size), widths(size);
		const auto get_sine = [size](float texel) {
			const float pos = std::clamp(2.0f * texel / (size - 1) - 1.0f, -1.0f, 1.0f);
			return pos * std::fabs(pos);
		};
		for (uint32_t i = 0; i < size; i++)
		{
			sines[i] = get_sine(static_cast<float>(i));
			widths[i] = get_sine(i + 0.5f) - get_sine(i - 0.5f);
		}

		float sum = 0.0f;
		for (uint32_t y = 0; y < size; y++)
		{
			for (uint32_t x = 0; x < size; x++)
			{
				if (sines[x] * sines[x] + sines[y] * sines[y] <= 1.0f)
					sum += texels[size_t(y) * size + x] * widths[x] * widths[y];
			}
		}
		return sum;
	}
}
