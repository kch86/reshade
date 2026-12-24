#include "materialdb.h"

#include <rapidjson/document.h>

#include <reshade.hpp>

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Shaders/RtShared.h"

namespace mtrldb
{
	namespace
	{
		using Json = rapidjson::Value;

		// what an entry matches on. a higher value is more specific than all the lower ones together
		enum MatchField : uint32_t
		{
			MatchField_vs = 1 << 0,
			MatchField_ps = 1 << 1,
			MatchField_ib = 1 << 2,
			MatchField_vb = 1 << 3,
			MatchField_texture = 1 << 4,
			MatchField_index_range = 1 << 5,
		};

		struct VertexShaderLayout
		{
			int transform_slot = InvalidOffset;
			MaterialMapping constants;
		};

		// all entries that match on the same fields, by the hash of those fields
		struct MatchGroup
		{
			uint32_t fields;
			std::unordered_map<uint64_t, size_t> entries;
		};

		struct Database
		{
			std::unordered_map<uint64_t, VertexShaderLayout> vertex_shaders;
			std::unordered_map<uint64_t, int> pixel_shader_albedo_slots;
			std::vector<MaterialDef> materials;
			std::vector<MatchGroup> groups; // most specific first
			bool uses_textures = false;
		};

		Database s_db;

		MaterialType get_enum(const std::string &str)
		{
			static constexpr std::pair<const char *, MaterialType> names[] = {
				{ "standard", Material_Standard },
				{ "additive", Material_Standard_Additive },
				{ "coat", Material_Coat },
				{ "glass", Material_Glass },
				{ "headlight", Material_Headlight },
				{ "emissive", Material_Emissive },
			};

			for (const auto &[name, type] : names)
			{
				if (str == name)
				{
					return type;
				}
			}

			throw std::runtime_error("unknown material type \"" + str + "\"");
		}

		// a typo would silently change what an entry does otherwise
		void check_members(const Json &obj, std::initializer_list<const char *> known)
		{
			if (!obj.IsObject())
				throw std::runtime_error("expected an object");

			for (auto member = obj.MemberBegin(); member != obj.MemberEnd(); ++member)
			{
				const std::string name = member->name.GetString();
				if (std::find(known.begin(), known.end(), name) == known.end())
					throw std::runtime_error("unknown member \"" + name + "\"");
			}
		}

		const Json *find_member(const Json &obj, const char *name)
		{
			const auto iter = obj.FindMember(name);
			return iter != obj.MemberEnd() ? &iter->value : nullptr;
		}

		int get_int(const Json &obj, const char *name, int default_value)
		{
			const Json *value = find_member(obj, name);
			if (!value)
				return default_value;
			if (!value->IsInt())
				throw std::runtime_error(std::string("\"") + name + "\" has to be an integer");
			return value->GetInt();
		}

		uint64_t get_hash(const Json &obj, const char *name)
		{
			const Json *value = find_member(obj, name);
			// 0 stands for unknown, so nothing can match it
			if (!value || !value->IsUint64() || value->GetUint64() == 0)
				throw std::runtime_error(std::string("\"") + name + "\" has to be a hash");
			return value->GetUint64();
		}

		std::string get_string(const Json &obj, const char *name)
		{
			const Json *value = find_member(obj, name);
			if (!value || !value->IsString())
				throw std::runtime_error(std::string("\"") + name + "\" has to be a string");
			return value->GetString();
		}

		const Json &get_array(const Json &obj, const char *name)
		{
			const Json *value = find_member(obj, name);
			if (!value || !value->IsArray())
				throw std::runtime_error(std::string("\"") + name + "\" has to be an array");
			return *value;
		}

		uint64_t get_match_hash(const DrawKey &key, uint32_t fields)
		{
			// this runs for every draw. most of the fields are good hashes already, so they only have to be combined
			uint64_t hash = 0;
			auto combine = [&](uint32_t field, uint64_t value) {
				if ((fields & field) != 0)
					hash = (((hash << 5) | (hash >> 59)) ^ value) * 0x9E3779B97F4A7C15ull;
			};
			combine(MatchField_vs, key.vs);
			combine(MatchField_ps, key.ps);
			combine(MatchField_ib, key.ib);
			combine(MatchField_vb, key.vb);
			combine(MatchField_texture, key.texture);
			combine(MatchField_index_range, (uint64_t(key.index_offset) << 32) | key.index_count);
			return hash;
		}

		void add_vertex_shader(Database &db, const Json &json)
		{
			check_members(json, { "name", "hash", "transform_slot", "constants" });

			VertexShaderLayout layout;
			layout.transform_slot = get_int(json, "transform_slot", InvalidOffset);
			if (const Json *constants = find_member(json, "constants"))
			{
				check_members(*constants, { "diffuse_offset", "specular_offset", "specular_power_offset", "env_power_offset", "min_spec_offset" });
				layout.constants = {
					.diffuse_offset = get_int(*constants, "diffuse_offset", InvalidOffset),
					.specular_offset = get_int(*constants, "specular_offset", InvalidOffset),
					.specular_power_offset = get_int(*constants, "specular_power_offset", InvalidOffset),
					.env_power_offset = get_int(*constants, "env_power_offset", InvalidOffset),
					.min_spec_offset = get_int(*constants, "min_spec_offset", InvalidOffset),
				};
			}
			db.vertex_shaders[get_hash(json, "hash")] = layout;
		}

		void add_pixel_shader(Database &db, const Json &json)
		{
			check_members(json, { "name", "hash", "albedo_tex_slot" });
			db.pixel_shader_albedo_slots[get_hash(json, "hash")] = get_int(json, "albedo_tex_slot", InvalidSlot);
		}

		void add_material(Database &db, const Json &json)
		{
			check_members(json, { "name", "match", "type", "glass_from_blend" });

			MaterialDef material;
			material.name = get_string(json, "name");
			material.type = get_enum(get_string(json, "type"));
			if (const Json *value = find_member(json, "glass_from_blend"))
			{
				if (!value->IsBool())
					throw std::runtime_error("\"glass_from_blend\" has to be true or false");
				material.glass_from_blend = value->GetBool();
			}

			const size_t index = db.materials.size();
			db.materials.push_back(std::move(material));

			for (const Json &match : get_array(json, "match").GetArray())
			{
				check_members(match, { "vs", "ps", "ib", "vb", "texture", "index_offset", "index_count" });

				DrawKey key;
				uint32_t fields = 0;
				const std::pair<const char *, std::pair<MatchField, uint64_t *>> hashes[] = {
					{ "vs", { MatchField_vs, &key.vs } },
					{ "ps", { MatchField_ps, &key.ps } },
					{ "ib", { MatchField_ib, &key.ib } },
					{ "vb", { MatchField_vb, &key.vb } },
					{ "texture", { MatchField_texture, &key.texture } },
				};
				for (const auto &[name, target] : hashes)
				{
					if (find_member(match, name))
					{
						*target.second = get_hash(match, name);
						fields |= target.first;
					}
				}

				const int index_offset = get_int(match, "index_offset", -1);
				const int index_count = get_int(match, "index_count", -1);
				if (index_offset >= 0 && index_count >= 0)
				{
					// a range means nothing without knowing the buffer
					if ((fields & MatchField_ib) == 0)
						throw std::runtime_error("an index range needs \"ib\"");
					key.index_offset = index_offset;
					key.index_count = index_count;
					fields |= MatchField_index_range;
				}
				else if (find_member(match, "index_offset") || find_member(match, "index_count"))
				{
					throw std::runtime_error("an index range needs both \"index_offset\" and \"index_count\"");
				}

				db.uses_textures |= (fields & MatchField_texture) != 0;

				if (fields == 0)
					throw std::runtime_error("a match can't be empty");

				auto group = std::find_if(db.groups.begin(), db.groups.end(), [=](const MatchGroup &g) { return g.fields == fields; });
				if (group == db.groups.end())
					group = db.groups.insert(db.groups.end(), MatchGroup{ .fields = fields });

				if (!group->entries.emplace(get_match_hash(key, fields), index).second)
					throw std::runtime_error("another material already has the same match");
			}
		}

		// the errors should say which entry they are about
		void add_all(Database &db, const Json &array, const char *what, void (*add)(Database &, const Json &))
		{
			for (rapidjson::SizeType i = 0; i < array.Size(); i++)
			{
				try
				{
					add(db, array[i]);
				}
				catch (const std::exception &e)
				{
					std::string name;
					if (const Json *value = array[i].IsObject() ? find_member(array[i], "name") : nullptr; value && value->IsString())
						name = std::string(" (") + value->GetString() + ")";
					throw std::runtime_error(std::string(what) + " " + std::to_string(i) + name + ": " + e.what());
				}
			}
		}

		Database parse_db(const char *path)
		{
			std::ifstream file(path, std::ios::binary);
			if (!file)
				throw std::runtime_error("can't open the file");
			const std::string contents((std::istreambuf_iterator<char>(file)), {});

			rapidjson::Document json;
			json.Parse<rapidjson::kParseCommentsFlag | rapidjson::kParseTrailingCommasFlag>(contents.c_str());
			if (json.HasParseError())
			{
				const auto end = contents.begin() + std::min(json.GetErrorOffset(), contents.size());
				throw std::runtime_error("syntax error in line " + std::to_string(1 + std::count(contents.begin(), end, '\n')));
			}

			Database db;
			check_members(json, { "vertex_shaders", "pixel_shaders", "materials" });
			add_all(db, get_array(json, "vertex_shaders"), "vertex shader", add_vertex_shader);
			add_all(db, get_array(json, "pixel_shaders"), "pixel shader", add_pixel_shader);
			add_all(db, get_array(json, "materials"), "material", add_material);

			std::sort(db.groups.begin(), db.groups.end(), [](const MatchGroup &a, const MatchGroup &b) { return a.fields > b.fields; });
			return db;
		}
	}

	const MaterialMapping& MaterialMapping::invalid()
	{
		static MaterialMapping ret{};
		return ret;
	}

	bool load_db(const char *path)
	{
		try
		{
			s_db = parse_db(path);
			return true;
		}
		catch (const std::exception &e)
		{
			reshade::log_message(1, (std::string("material db ") + path + ": " + e.what()).c_str());
			return false;
		}
	}

	const MaterialDef *find_material(const DrawKey &key)
	{
		for (const MatchGroup &group : s_db.groups)
		{
			if (auto entry = group.entries.find(get_match_hash(key, group.fields)); entry != group.entries.end())
			{
				return &s_db.materials[entry->second];
			}
		}

		return nullptr;
	}

	bool uses_textures()
	{
		return s_db.uses_textures;
	}

	int get_wvp_offset(uint64_t vshash)
	{
		if (auto entry = s_db.vertex_shaders.find(vshash); entry != s_db.vertex_shaders.end())
		{
			return entry->second.transform_slot;
		}

		return InvalidOffset;
	}

	int get_albedo_tex_slot(uint64_t pshash)
	{
		if (auto entry = s_db.pixel_shader_albedo_slots.find(pshash); entry != s_db.pixel_shader_albedo_slots.end())
		{
			return entry->second;
		}

		return InvalidSlot;
	}

	const MaterialMapping& get_mtrl_constant_offsets(uint64_t vshash)
	{
		if (auto entry = s_db.vertex_shaders.find(vshash); entry != s_db.vertex_shaders.end())
		{
			return entry->second.constants;
		}

		return MaterialMapping::invalid();
	}
}
