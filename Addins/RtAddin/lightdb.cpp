#include "lightdb.h"
#include "db_json.h"
#include "ies_profile.h"
#include "Shaders/RtShared.h"

#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace lightdb
{
	namespace
	{
		using namespace dbjson;

		// there is none, but the other values are fine if it gets a density
		HeightFog get_default_height_fog()
		{
			HeightFog fog = {};
			fog.color = { 1.0f, 1.0f, 1.0f };
			fog.falloff = 20.0f;
			fog.forward = 0.6f;
			fog.back = -0.3f;
			fog.back_share = 0.3f;
			return fog;
		}

		struct Database
		{
			std::vector<LightDef> lights;
			Sun sun;
			float ev100 = 0.0f;
			HeightFog height_fog = get_default_height_fog();
			std::vector<std::string> profile_names;
			std::vector<std::vector<float>> profiles; // texels, in the same order
			uint32_t used_fields = 0;
		};

		Database s_db;
		std::string s_path;
		std::string s_level;
		uint32_t s_version = 0;

		constexpr float deg_to_rad = 3.14159265f / 180.0f;

		light_placement::End get_end(const std::string &str)
		{
			if (str == "front")
				return light_placement::End::Front;
			if (str == "rear")
				return light_placement::End::Rear;
			throw std::runtime_error("unknown end \"" + str + "\"");
		}

		Shape get_shape(const Json &json)
		{
			if (!find_member(json, "shape"))
				return Shape::Disc;

			const std::string str = get_string(json, "shape");
			if (str == "disc")
				return Shape::Disc;
			if (str == "rect")
				return Shape::Rect;
			throw std::runtime_error("unknown shape \"" + str + "\"");
		}

		Place get_place(const Json &json)
		{
			const std::string str = get_string(json, "place");
			if (str == "car lamps")
				return Place::CarLamps;
			if (str == "painted car lamps")
				return Place::PaintedCarLamps;
			if (str == "objects")
				return Place::Objects;
			if (str == "fixed")
				return Place::Fixed;
			if (str == "neon tubes")
				return Place::NeonTubes;
			throw std::runtime_error("unknown place \"" + str + "\"");
		}

		void get_floats(const Json &json, const char *name, float *values, uint32_t count)
		{
			const Json &array = get_array(json, name);
			const std::string error = std::string("\"") + name + "\" needs " + std::to_string(count) + " numbers";
			if (array.Size() != count)
				throw std::runtime_error(error);
			for (rapidjson::SizeType i = 0; i < count; i++)
			{
				if (!array[i].IsNumber())
					throw std::runtime_error(error);
				values[i] = static_cast<float>(array[i].GetDouble());
			}
		}

		light_placement::Vec3 get_vec3(const Json &json, const char *name)
		{
			float values[3];
			get_floats(json, name, values, 3);
			return { values[0], values[1], values[2] };
		}

		light_placement::Vec3 get_direction(const Json &json, const char *name)
		{
			const light_placement::Vec3 vec = get_vec3(json, name);
			if (!(light_placement::length(vec) > 1e-3f))
				throw std::runtime_error(std::string("\"") + name + "\" can't be zero");
			return light_placement::normalize(vec);
		}

		void get_placement(LightDef &light, const Json &json)
		{
			light.place = get_place(json);
			light.shape = get_shape(json);

			const bool has_size = find_member(json, "size") != nullptr;
			if (has_size)
			{
				// a disc only has a diameter
				if (light.shape == Shape::Disc)
					light.size[0] = light.size[1] = get_float(json, "size", 0.0f, 0.001f, 1000.0f);
				else
					get_floats(json, "size", light.size, 2);
				if (!(light.size[0] > 0.0f) || !(light.size[1] > 0.0f))
					throw std::runtime_error("\"size\" has to be larger than 0");
			}

			if (is_car_lamp(light.place))
			{
				if (light.shape != Shape::Disc)
					throw std::runtime_error("car lamps have to be discs");
				for (const char *name : { "direction", "position", "axis", "size", "offset" })
				{
					if (find_member(json, name))
						throw std::runtime_error(std::string("car lamps can't have \"") + name + "\"");
				}
				light.end = get_end(get_string(json, "end"));
				light.down_angle = get_float(json, "down_angle", 0.0f, -90.0f, 90.0f) * deg_to_rad;
				light.glow = get_float(json, "glow", 0.0f, 0.0f, 1e6f);
				light.mirror_glow = get_float(json, "mirror_glow", 0.0f, 0.0f, 1e6f);
				return;
			}

			for (const char *name : { "end", "down_angle", "glow", "mirror_glow" })
			{
				if (find_member(json, name))
					throw std::runtime_error(std::string("only car lamps can have \"") + name + "\"");
			}
			light.direction = get_direction(json, "direction");
			light.offset = get_float(json, "offset", 0.0f, -100.0f, 100.0f);

			if (light.place == Place::Fixed)
			{
				light.position = get_vec3(json, "position");
				if (!has_size)
					throw std::runtime_error("a fixed light needs \"size\"");
				// the profile of a disc can be the same all around, so it doesn't need one
				if (light.shape == Shape::Rect || find_member(json, "axis"))
				{
					// it has to be at a right angle to the direction
					const light_placement::Vec3 axis = get_direction(json, "axis");
					light.axis = axis - light.direction * light_placement::dot(axis, light.direction);
					if (!(light_placement::length(light.axis) > 1e-3f))
						throw std::runtime_error("\"axis\" can't be the same as \"direction\"");
					light.axis = light_placement::normalize(light.axis);
				}
			}
			else if (find_member(json, "position") || find_member(json, "axis"))
			{
				throw std::runtime_error("only fixed lights can have \"position\" and \"axis\"");
			}

			if (light.place == Place::NeonTubes && (light.shape != Shape::Rect || has_size))
				throw std::runtime_error("neon tubes have to be rects without \"size\"");
		}

		Sun read_sun(const Json &json)
		{
			if (!json.IsObject())
				throw std::runtime_error("\"sun\" has to be an object");
			check_members(json, { "azimuth", "elevation", "intensity", "radius" });

			Sun sun;
			sun.azimuth = get_float(json, "azimuth", sun.azimuth, 0.0f, 360.0f);
			sun.elevation = get_float(json, "elevation", sun.elevation, -90.0f, 90.0f);
			sun.intensity = get_float(json, "intensity", sun.intensity, 0.0f, 1e6f);
			sun.radius = get_float(json, "radius", sun.radius, 0.0f, 100.0f);
			return sun;
		}

		HeightFog read_height_fog(const Json &json)
		{
			if (!json.IsObject())
				throw std::runtime_error("\"fog\" has to be an object");
			check_members(json, { "density", "color", "height", "falloff", "forward", "back", "back_share" });

			HeightFog fog = get_default_height_fog();
			fog.density = get_float(json, "density", fog.density, 0.0f, 10.0f);
			fog.height = get_float(json, "height", fog.height, -1e5f, 1e5f);
			fog.falloff = get_float(json, "falloff", fog.falloff, 0.1f, 1e6f);
			fog.forward = get_float(json, "forward", fog.forward, -0.95f, 0.95f);
			fog.back = get_float(json, "back", fog.back, -0.95f, 0.95f);
			fog.back_share = get_float(json, "back_share", fog.back_share, 0.0f, 1.0f);
			if (find_member(json, "color"))
			{
				float color[3];
				get_floats(json, "color", color, 3);
				for (float c : color)
				{
					if (c < 0.0f || c > 1.0f)
						throw std::runtime_error("the \"color\" of the fog has to be from 0 to 1");
				}
				fog.color = { color[0], color[1], color[2] };
			}
			return fog;
		}

		// returns its number in the db plus 1. lights can share a profile
		uint32_t add_profile(Database &db, const std::string &name)
		{
			const auto known = std::find(db.profile_names.begin(), db.profile_names.end(), name);
			const uint32_t number = static_cast<uint32_t>(known - db.profile_names.begin()) + 1;
			if (known != db.profile_names.end())
				return number;

			// next to the light db
			const std::string path = (std::filesystem::path(s_path).replace_filename("LightProfiles") / name).string();
			std::string text;
			if (!read_file(path, text))
				throw std::runtime_error("can't open " + path);
			try
			{
				db.profiles.push_back(ies::get_texels(ies::parse(text), LIGHT_PROFILE_SIZE));
			}
			catch (const std::exception &e)
			{
				throw std::runtime_error(path + ": " + e.what());
			}
			db.profile_names.push_back(name);
			return number;
		}

		// lumens of a light that has 1 candela straight in front of it, or in the brightest direction of its profile
		float get_lumens_per_candela(const Database &db, const LightDef &light)
		{
			if (light.profile != 0)
				return ies::get_lumens_per_candela(db.profiles[light.profile - 1], LIGHT_PROFILE_SIZE);

			// a flat surface is darker from the side by the cosine
			const float pi = 3.14159265f;
			if (!light.is_spot)
				return pi;

			// same as get_spot_falloff in LightIes.h
			const uint32_t steps = 256;
			const float cos_inner = std::cos(light.inner_angle);
			const float cos_outer = std::cos(light.outer_angle);
			float sum = 0.0f;
			for (uint32_t i = 0; i < steps; i++)
			{
				const float cosine = (i + 0.5f) / steps;
				const float t = std::clamp((cosine - cos_outer) / (cos_inner - cos_outer), 0.0f, 1.0f);
				const float falloff = t * t * (3.0f - 2.0f * t);
				sum += falloff * falloff * cosine;
			}
			return 2.0f * pi * sum / steps;
		}

		void add_light(Database &db, const Json &json)
		{
			check_members(json, { "name", "match", "place", "shape", "end", "direction", "position", "axis", "size", "offset",
				"color", "lumens", "inner_angle", "outer_angle", "down_angle", "profile", "glow", "mirror_glow", "color_end", "reflection", "pers_dist", "level_texture",
				"fog_color", "height_fog" });

			LightDef light;
			light.name = get_string(json, "name");
			get_placement(light, json);

			get_floats(json, "color", light.color, 3);
			std::copy(std::begin(light.color), std::end(light.color), light.color_end);
			if (light.shape == Shape::Rect)
			{
				if (find_member(json, "color_end"))
					get_floats(json, "color_end", light.color_end, 3);
				light.reflection = get_float(json, "reflection", 0.0f, 0.0f, 100.0f);
			}
			else if (find_member(json, "color_end") || find_member(json, "reflection"))
			{
				throw std::runtime_error("only rects can have \"color_end\" and \"reflection\"");
			}
			for (int i = 0; i < 3; i++)
			{
				if (light.color[i] < 0.0f || light.color_end[i] < 0.0f)
					throw std::runtime_error("\"color\" can't be negative");
			}

			light.pers_dist = get_float(json, "pers_dist", 0.0f, 0.0f, 1e6f);
			if (light.pers_dist > 0.0f && light.place != Place::Fixed && light.place != Place::Objects)
				throw std::runtime_error("only fixed lights and lights of objects can have \"pers_dist\"");
			if (find_member(json, "level_texture"))
			{
				const uint64_t name = get_hash(json, "level_texture");
				if (name > UINT32_MAX || !(light.pers_dist > 0.0f))
					throw std::runtime_error("\"level_texture\" has to be a hash with 32 bits, and needs \"pers_dist\"");
				light.level_texture = static_cast<uint32_t>(name);
			}

			light.is_spot = find_member(json, "inner_angle") || find_member(json, "outer_angle");
			if (light.is_spot)
			{
				light.inner_angle = get_float(json, "inner_angle", 0.0f, 0.0f, 89.0f) * deg_to_rad;
				light.outer_angle = get_float(json, "outer_angle", 90.0f, 1.0f, 90.0f) * deg_to_rad;
				if (light.inner_angle >= light.outer_angle)
					throw std::runtime_error("\"inner_angle\" has to be smaller than \"outer_angle\"");
			}

			if (find_member(json, "profile"))
			{
				if (light.is_spot)
					throw std::runtime_error("a light can't have both \"profile\" and a spot light's angles");
				light.profile = add_profile(db, get_string(json, "profile"));
			}

			// lumens are what the eye sees, so a red light needs more power for the same number
			float luminance = 0.0f;
			const float weights[3] = { 0.2126f, 0.7152f, 0.0722f };
			for (int i = 0; i < 3; i++)
				luminance += weights[i] * 0.5f * (light.color[i] + light.color_end[i]);
			const float lumens = get_float(json, "lumens", 0.0f, 0.0f, 1e9f);
			if (lumens > 0.0f && !(luminance > 0.0f))
				throw std::runtime_error("a light with \"lumens\" can't be black");
			light.intensity = lumens > 0.0f ? lumens / (luminance * std::max(get_lumens_per_candela(db, light), 1e-6f)) : 0.0f;

			std::copy(std::begin(light.color), std::end(light.color), light.fog_color);
			if (find_member(json, "fog_color"))
				get_floats(json, "fog_color", light.fog_color, 3);
			for (float color : light.fog_color)
			{
				if (color < 0.0f)
					throw std::runtime_error("\"fog_color\" can't be negative");
			}
			light.height_fog = get_float(json, "height_fog", 1.0f, 0.0f, 1e3f);

			for (const Json &match : get_array(json, "match").GetArray())
			{
				light.matches.push_back(parse_match(match));
				db.used_fields |= light.matches.back().fields;
			}

			db.lights.push_back(std::move(light));
		}

		void add_file(Database &db, const std::string &path)
		{
			try
			{
				std::string text;
				if (!read_file(path, text))
					throw std::runtime_error("can't open the file");

				const rapidjson::Document json = parse(text);
				check_members(json, { "sun", "ev100", "fog", "lights" });
				db.ev100 = get_float(json, "ev100", db.ev100, -20.0f, 20.0f);
				if (const Json *sun = find_member(json, "sun"))
					db.sun = read_sun(*sun);
				if (const Json *fog = find_member(json, "fog"))
					db.height_fog = read_height_fog(*fog);

				// a level replaces the lights that have the same name in the common file
				Database file;
				file.profile_names = std::move(db.profile_names);
				file.profiles = std::move(db.profiles);
				add_all(file, get_array(json, "lights"), "light", add_light);
				std::erase_if(db.lights, [&](const LightDef &common) {
					return std::any_of(file.lights.begin(), file.lights.end(), [&](const LightDef &light) { return light.name == common.name; });
				});
				std::move(file.lights.begin(), file.lights.end(), std::back_inserter(db.lights));
				db.profile_names = std::move(file.profile_names);
				db.profiles = std::move(file.profiles);
				db.used_fields |= file.used_fields;
			}
			catch (const std::exception &e)
			{
				throw std::runtime_error(path + ": " + e.what());
			}
		}

		// lightdb.json -> lightdb_<level>.json
		std::string get_level_path()
		{
			std::filesystem::path path = s_path;
			path.replace_filename(path.stem().string() + "_" + s_level + path.extension().string());
			return path.string();
		}
	}

	Sun &get_sun()
	{
		return s_db.sun;
	}

	float &get_exposure()
	{
		return s_db.ev100;
	}

	float get_white_luminance()
	{
		// the usual formula for cameras, from the saturation based speed of ISO 12232 and a lens that loses a third of the light
		return 1.2f * std::exp2(s_db.ev100);
	}

	HeightFog &get_height_fog()
	{
		return s_db.height_fog;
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
			Database db;
			add_file(db, s_path);
			// most levels don't have a file
			if (!s_level.empty() && std::filesystem::exists(get_level_path()))
				add_file(db, get_level_path());
			s_db = std::move(db);
			s_version++;
			return true;
		}
		catch (const std::exception &e)
		{
			reshade::log_message(1, (std::string("light db ") + e.what()).c_str());
			return false;
		}
	}

	bool set_level(const std::string &name)
	{
		if (name == s_level)
			return false;
		s_level = name;
		reshade::log_message(3, ("light db: level " + name).c_str());
		reload_db();
		return true;
	}

	const std::string &get_level()
	{
		return s_level;
	}

	void find_lights(const mtrldb::DrawKey &key, std::vector<const LightDef *> &lights)
	{
		for (const LightDef &light : s_db.lights)
		{
			for (const mtrldb::Match &match : light.matches)
			{
				if (match.matches(key))
				{
					lights.push_back(&light);
					break;
				}
			}
		}
	}

	void find_level_lights(const mtrldb::DrawKey &key, uint32_t texture_name, std::vector<const LightDef *> &lights)
	{
		constexpr uint32_t known_fields = mtrldb::MatchField_vb | mtrldb::MatchField_ib | mtrldb::MatchField_index_range;
		for (const LightDef &light : s_db.lights)
		{
			if (!(light.pers_dist > 0.0f))
				continue;
			if ((light.level_texture != 0 && light.level_texture == texture_name) ||
				std::any_of(light.matches.begin(), light.matches.end(), [&](const mtrldb::Match &match) {
					return (match.fields & ~known_fields) == 0 && match.matches(key);
				}))
				lights.push_back(&light);
		}
	}

	const std::vector<std::vector<float>> &get_profiles()
	{
		return s_db.profiles;
	}

	uint32_t get_version()
	{
		return s_version;
	}

	uint32_t get_used_fields()
	{
		return s_db.used_fields;
	}
}
