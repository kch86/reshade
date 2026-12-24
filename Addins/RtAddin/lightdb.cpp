#include "lightdb.h"
#include "db_json.h"

#include <reshade.hpp>

namespace lightdb
{
	namespace
	{
		using namespace dbjson;

		struct Database
		{
			std::vector<LightDef> lights;
			uint32_t used_fields = 0;
		};

		Database s_db;
		std::string s_path;

		light_placement::End get_end(const std::string &str)
		{
			if (str == "front")
				return light_placement::End::Front;
			if (str == "rear")
				return light_placement::End::Rear;
			throw std::runtime_error("unknown end \"" + str + "\"");
		}

		void add_light(Database &db, const Json &json)
		{
			check_members(json, { "name", "match", "end", "color", "intensity", "inner_angle", "outer_angle", "down_angle", "glow", "mirror_glow" });

			const float deg_to_rad = 3.14159265f / 180.0f;

			LightDef light;
			light.name = get_string(json, "name");
			light.end = get_end(get_string(json, "end"));

			const Json &color = get_array(json, "color");
			if (color.Size() != 3)
				throw std::runtime_error("\"color\" needs 3 numbers");
			for (rapidjson::SizeType i = 0; i < 3; i++)
			{
				if (!color[i].IsNumber() || color[i].GetDouble() < 0.0)
					throw std::runtime_error("\"color\" needs 3 numbers");
				light.color[i] = static_cast<float>(color[i].GetDouble());
			}

			light.intensity = get_float(json, "intensity", 0.0f, 0.0f, 1e6f);
			light.is_spot = find_member(json, "inner_angle") || find_member(json, "outer_angle");
			if (light.is_spot)
			{
				light.inner_angle = get_float(json, "inner_angle", 0.0f, 0.0f, 89.0f) * deg_to_rad;
				light.outer_angle = get_float(json, "outer_angle", 90.0f, 1.0f, 90.0f) * deg_to_rad;
				if (light.inner_angle >= light.outer_angle)
					throw std::runtime_error("\"inner_angle\" has to be smaller than \"outer_angle\"");
			}
			light.down_angle = get_float(json, "down_angle", 0.0f, -90.0f, 90.0f) * deg_to_rad;
			light.glow = get_float(json, "glow", 0.0f, 0.0f, 1e6f);
			light.mirror_glow = get_float(json, "mirror_glow", 0.0f, 0.0f, 1e6f);

			for (const Json &match : get_array(json, "match").GetArray())
			{
				light.matches.push_back(parse_match(match));
				db.used_fields |= light.matches.back().fields;
			}

			db.lights.push_back(std::move(light));
		}
	}

	bool load_db(const std::string &path)
	{
		s_path = path;
		return reload_db();
	}

	bool reload_db()
	{
		try
		{
			std::string text;
			if (!read_file(s_path, text))
				throw std::runtime_error("can't open the file");

			const rapidjson::Document json = parse(text);
			check_members(json, { "lights" });

			Database db;
			add_all(db, get_array(json, "lights"), "light", add_light);
			s_db = std::move(db);
			return true;
		}
		catch (const std::exception &e)
		{
			reshade::log_message(1, ("light db " + s_path + ": " + e.what()).c_str());
			return false;
		}
	}

	const LightDef *find_light(const mtrldb::DrawKey &key)
	{
		for (const LightDef &light : s_db.lights)
		{
			for (const mtrldb::Match &match : light.matches)
			{
				if (match.matches(key))
					return &light;
			}
		}

		return nullptr;
	}

	uint32_t get_used_fields()
	{
		return s_db.used_fields;
	}
}
