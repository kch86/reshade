#include "game_material_table.h"

#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <unordered_map>

#include "game_material.h"
#include "hash.h"

namespace game_material_table
{
	namespace
	{
		// GLOBAL/GLOBALB.BUN of need for speed underground 2 starts with the table, after a header
		constexpr size_t s_table_offset = 28;
		constexpr size_t s_entry_size = 168;

		// only floats, so it has no padding
		struct Color
		{
			float level;
			float rgb[3];
		};

		struct Entry
		{
			char name[28]; // ends with a 0
			Color diffuse_min; // at the edges
			Color diffuse_max; // where the surface faces the camera
			float alpha_min;
			float alpha_max;
			float specular_power;
			Color specular_min;
			Color specular_max;
			float env_power;
			Color env_min;
			Color env_max;
		};
		static_assert(sizeof(Entry) == 28 + 28 * sizeof(float));
		static_assert(sizeof(Entry) <= s_entry_size);

		// the glossiest of the regular paints. all others are relative to it
		constexpr std::string_view s_reference_paint = "REGPAINTORANGE";
		// a few paints reflect next to nothing, but none of them is matte
		constexpr float s_max_coat_scale = 2.4f;

		std::unordered_map<uint64_t, Material> s_materials;

		uint64_t get_hash(mtrldb::MaterialConstants constants)
		{
			// the game replaces the opacity of glass and trim after it has read the table
			constants.values[0][3] = 0.0f;
			return hash::hash(constants);
		}

		bool is_valid(const Entry &entry)
		{
			const size_t length = strnlen(entry.name, sizeof(entry.name));
			if (length == 0 || length == sizeof(entry.name))
				return false;
			for (size_t i = 0; i < length; i++)
			{
				const char c = entry.name[i];
				if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
					return false;
			}

			float values[28];
			static_assert(sizeof(values) == sizeof(Entry) - sizeof(entry.name));
			memcpy(values, reinterpret_cast<const char *>(&entry) + sizeof(entry.name), sizeof(values));
			for (const float value : values)
			{
				if (!std::isfinite(value))
					return false;
			}
			return true;
		}

		// what the game sends to the shader. every bit has to be the same, or the hash is another one
		mtrldb::MaterialConstants get_constants(const Entry &entry)
		{
			// in the order of MaterialMapping
			mtrldb::MaterialConstants constants;
			for (int i = 0; i < 3; i++)
			{
				constants.values[0][i] = entry.diffuse_min.level * entry.diffuse_min.rgb[i];
				constants.values[1][i] = entry.specular_min.level * entry.specular_min.rgb[i];
				constants.values[4][i] = constants.values[1][i]; // mtrldb.json reads the same slot twice
			}
			constants.values[0][3] = entry.alpha_min;
			constants.values[2][0] = entry.specular_power * 1.1f;
			constants.values[3][0] = entry.env_power;
			return constants;
		}

		bool is_paint(std::string_view name)
		{
			return name.find("PAINT") != name.npos || name.find("PEARL") != name.npos;
		}

		// how much of the environment map the game reflects
		float get_reflection_strength(const Entry &entry, float n_dot_v)
		{
			const float fade = powf(n_dot_v, entry.env_power);
			const float luminance[3] = { 0.2126f, 0.7152f, 0.0722f };
			float env = 0.0f;
			for (int i = 0; i < 3; i++)
			{
				const float env_min = entry.env_min.level * entry.env_min.rgb[i];
				const float env_max = entry.env_max.level * entry.env_max.rgb[i];
				env += luminance[i] * (env_min + (env_max - env_min) * fade);
			}
			return env * std::max(entry.alpha_min + (entry.alpha_max - entry.alpha_min) * n_dot_v, 0.0f);
		}

		// the game can't blur its reflections, so its less glossy paints only reflect less. this makes them rougher instead
		float get_coat_scale(const Entry &entry, const Entry &reference)
		{
			// away from the center, because many paints reflect nothing where they face the camera
			const float angles[] = { 0.5f, 0.05f };
			float scale = 0.0f;
			for (const float n_dot_v : angles)
			{
				const float strength = std::max(get_reflection_strength(entry, n_dot_v), 0.0001f);
				scale += get_reflection_strength(reference, n_dot_v) / strength / float(std::size(angles));
			}
			return std::min(scale, s_max_coat_scale);
		}
	}

	bool load(const std::string &file)
	{
		s_materials.clear();

		std::ifstream stream(file, std::ios::binary);
		if (!stream)
		{
			reshade::log_message(3, ("no material names, " + file + " is missing").c_str());
			return false;
		}
		stream.seekg(s_table_offset);

		// there is no known number of entries, the table ends where the names do
		std::vector<Entry> entries;
		char data[s_entry_size];
		while (stream.read(data, sizeof(data)))
		{
			Entry entry;
			memcpy(&entry, data, sizeof(entry));
			if (!is_valid(entry))
				break;
			entries.push_back(entry);
		}

		const auto reference = std::find_if(entries.begin(), entries.end(), [](const Entry &entry) { return entry.name == s_reference_paint; });
		for (const Entry &entry : entries)
		{
			const mtrldb::MaterialConstants constants = get_constants(entry);
			Material &material = s_materials[get_hash(constants)];
			material.names.push_back(entry.name);
			if (reference != entries.end() && is_paint(entry.name))
			{
				material.is_paint = true;
				material.roughness = game_material::get_roughness(constants.values[2][0]);
				material.coat_scale = get_coat_scale(entry, *reference);
				for (int i = 0; i < 3; i++)
				{
					material.highlight_min[i] = entry.specular_min.level * entry.specular_min.rgb[i];
					material.highlight_max[i] = entry.specular_max.level * entry.specular_max.rgb[i];
				}
				material.highlight_min[3] = entry.alpha_min;
				material.highlight_max[3] = entry.alpha_max;
				material.highlight_power = constants.values[2][0];
			}
		}

		reshade::log_message(3, ("read " + std::to_string(entries.size()) + " materials of the game from " + file).c_str());
		return !entries.empty();
	}

	const Material *find_material(const mtrldb::MaterialConstants &constants)
	{
		const auto iter = s_materials.find(get_hash(constants));
		return iter != s_materials.end() ? &iter->second : nullptr;
	}
}
