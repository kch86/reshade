#include "game_material_table.h"

#include <reshade.hpp>

#include <cmath>
#include <cstring>
#include <fstream>
#include <unordered_map>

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

		std::unordered_map<uint64_t, std::vector<std::string>> s_names;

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
	}

	bool load(const std::string &file)
	{
		s_names.clear();

		std::ifstream stream(file, std::ios::binary);
		if (!stream)
		{
			reshade::log_message(3, ("no material names, " + file + " is missing").c_str());
			return false;
		}
		stream.seekg(s_table_offset);

		// there is no known number of entries, the table ends where the names do
		size_t count = 0;
		char data[s_entry_size];
		while (stream.read(data, sizeof(data)))
		{
			Entry entry;
			memcpy(&entry, data, sizeof(entry));
			if (!is_valid(entry))
				break;
			s_names[get_hash(get_constants(entry))].push_back(entry.name);
			count++;
		}

		reshade::log_message(3, ("read " + std::to_string(count) + " materials of the game from " + file).c_str());
		return count != 0;
	}

	const std::vector<std::string> &find_names(const mtrldb::MaterialConstants &constants)
	{
		static const std::vector<std::string> s_none;
		const auto iter = s_names.find(get_hash(constants));
		return iter != s_names.end() ? iter->second : s_none;
	}
}
