#include "materialdb.h"

#include <reshade.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db_json.h"
#include "Shaders/RtShared.h"

namespace mtrldb
{
	namespace
	{
		using namespace dbjson;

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
			std::unordered_map<uint64_t, std::string> shader_names;
			std::vector<MaterialDef> materials;
			std::vector<MatchGroup> groups; // most specific first
			uint32_t used_fields = 0;

			// the file with all changes
			std::string text;
		};

		Database s_db;
		std::string s_path;
		std::string s_source_path;
		std::string s_saved_text; // contents of the file
		bool s_unsaved_changes = false;

		MaterialType get_enum(const std::string &str)
		{
			for (const auto &[name, type] : get_material_types())
			{
				if (str == name)
				{
					return type;
				}
			}

			throw std::runtime_error("unknown material type \"" + str + "\"");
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
			combine(MatchField_constants, key.constants);
			combine(MatchField_ib, key.ib);
			combine(MatchField_vb, key.vb);
			combine(MatchField_texture, key.texture);
			combine(MatchField_index_range, (uint64_t(key.index_offset) << 32) | key.index_count);
			return hash;
		}

		void add_shader_name(Database &db, const Json &json)
		{
			if (find_member(json, "name"))
				db.shader_names[get_hash(json, "hash")] = get_string(json, "name");
		}

		void add_vertex_shader(Database &db, const Json &json)
		{
			check_members(json, { "name", "hash", "transform_slot", "constants" });

			VertexShaderLayout layout;
			layout.transform_slot = get_int(json, "transform_slot", InvalidOffset);
			if (const Json *constants = find_member(json, "constants"))
			{
				check_members(*constants, { "diffuse_offset", "specular_offset", "specular_power_offset", "env_power_offset", "min_spec_offset", "diffuse_range_offset" });
				layout.constants = {
					.diffuse_offset = get_int(*constants, "diffuse_offset", InvalidOffset),
					.specular_offset = get_int(*constants, "specular_offset", InvalidOffset),
					.specular_power_offset = get_int(*constants, "specular_power_offset", InvalidOffset),
					.env_power_offset = get_int(*constants, "env_power_offset", InvalidOffset),
					.min_spec_offset = get_int(*constants, "min_spec_offset", InvalidOffset),
					.diffuse_range_offset = get_int(*constants, "diffuse_range_offset", InvalidOffset),
				};
			}
			db.vertex_shaders[get_hash(json, "hash")] = layout;
			add_shader_name(db, json);
		}

		void add_pixel_shader(Database &db, const Json &json)
		{
			check_members(json, { "name", "hash", "albedo_tex_slot" });
			db.pixel_shader_albedo_slots[get_hash(json, "hash")] = get_int(json, "albedo_tex_slot", InvalidSlot);
			add_shader_name(db, json);
		}

		// without a luminance, only the materials that ask for it shine on the fog
		float get_default_height_fog(const MaterialDef &material)
		{
			return material.luminance > 0.0f ? 1.0f : 0.0f;
		}

		void add_material(Database &db, const Json &json)
		{
			check_members(json, { "name", "match", "type", "glass_from_blend", "metalness", "roughness", "coat_roughness", "paint_coat_roughness", "detect_metal", "emission", "luminance", "brake_light", "opacity", "dry_roughness", "wet_roughness", "fake_fog", "height_fog" });

			MaterialDef material;
			material.name = get_string(json, "name");
			material.type = get_enum(get_string(json, "type"));
			if (const Json *value = find_member(json, "glass_from_blend"))
			{
				if (!value->IsBool())
					throw std::runtime_error("\"glass_from_blend\" has to be true or false");
				material.glass_from_blend = value->GetBool();
			}
			if (const Json *value = find_member(json, "detect_metal"))
			{
				if (!value->IsBool())
					throw std::runtime_error("\"detect_metal\" has to be true or false");
				material.detect_metal = value->GetBool();
			}
			if (const Json *value = find_member(json, "fake_fog"))
			{
				if (!value->IsBool())
					throw std::runtime_error("\"fake_fog\" has to be true or false");
				material.is_fake_fog = value->GetBool();
			}
			auto get_fraction = [&json](const char *name) -> std::optional<float> {
				const Json *value = find_member(json, name);
				if (!value)
					return std::nullopt;
				if (!value->IsNumber() || value->GetDouble() < 0.0 || value->GetDouble() > 1.0)
					throw std::runtime_error("\"" + std::string(name) + "\" has to be a number from 0 to 1");
				return static_cast<float>(value->GetDouble());
			};
			material.metalness = get_fraction("metalness").value_or(0.0f);
			material.roughness = get_fraction("roughness");
			material.coat_roughness = get_fraction("coat_roughness").value_or(0.0f);
			material.paint_coat_roughness = get_fraction("paint_coat_roughness").value_or(0.0f);
			material.emission = get_float(json, "emission", 1.0f, 0.0f, 1e6f);
			material.luminance = get_float(json, "luminance", 0.0f, 0.0f, 1e6f);
			material.height_fog = get_float(json, "height_fog", get_default_height_fog(material), 0.0f, 1e6f);
			material.brake_light = get_float(json, "brake_light", 0.0f, 0.0f, 1e6f);
			material.opacity = get_fraction("opacity").value_or(1.0f);
			material.dry_roughness = get_float(json, "dry_roughness", 1.0f, 0.0f, 4.0f);
			material.wet_roughness = get_float(json, "wet_roughness", material.dry_roughness, 0.0f, 4.0f);

			const size_t index = db.materials.size();
			for (const Json &match : get_array(json, "match").GetArray())
			{
				const Match parsed = dbjson::parse_match(match);
				db.used_fields |= parsed.fields;
				material.matches.push_back(parsed);

				auto group = std::find_if(db.groups.begin(), db.groups.end(), [&](const MatchGroup &g) { return g.fields == parsed.fields; });
				if (group == db.groups.end())
					group = db.groups.insert(db.groups.end(), MatchGroup{ .fields = parsed.fields });

				if (!group->entries.emplace(get_match_hash(parsed.key, parsed.fields), index).second)
					throw std::runtime_error("another material already has the same match");
			}

			db.materials.push_back(std::move(material));
		}

		Database parse_db(const std::string &contents)
		{
			const rapidjson::Document json = dbjson::parse(contents);

			Database db;
			check_members(json, { "vertex_shaders", "pixel_shaders", "materials" });
			add_all(db, get_array(json, "vertex_shaders"), "vertex shader", add_vertex_shader);
			add_all(db, get_array(json, "pixel_shaders"), "pixel shader", add_pixel_shader);
			add_all(db, get_array(json, "materials"), "material", add_material);

			std::sort(db.groups.begin(), db.groups.end(), [](const MatchGroup &a, const MatchGroup &b) { return a.fields > b.fields; });
			db.text = contents;
			return db;
		}

		bool write_file(const std::string &path, const std::string &contents)
		{
			std::ofstream file(path, std::ios::binary);
			file << contents;
			file.close();
			return !file.fail();
		}

		// where the material entries are in the text of the file
		struct MaterialsText
		{
			struct Entry
			{
				size_t begin; // of the '{'
				size_t end; // after the '}'
			};
			std::vector<Entry> entries;
			size_t array_begin = 0; // after the '['
			bool has_trailing_comma = false;
		};

		// rapidjson can't tell where a value is in the file, so look for the entries here. the text has to be valid
		MaterialsText find_materials_text(const std::string &text)
		{
			MaterialsText result;
			int depth = 0;
			bool in_materials = false;
			std::string last_string;

			for (size_t i = 0; i < text.size(); i++)
			{
				const char c = text[i];
				if (c == '/' && text[i + 1] == '/')
				{
					i = std::min(text.find('\n', i), text.size());
				}
				else if (c == '/' && text[i + 1] == '*')
				{
					i = std::min(text.find("*/", i + 2), text.size()) + 1;
				}
				else if (c == '"')
				{
					const size_t begin = ++i;
					while (text[i] != '"')
						i += text[i] == '\\' ? 2 : 1;
					last_string = text.substr(begin, i - begin);
				}
				else if (c == '{' || c == '[')
				{
					depth++;
					if (c == '[' && depth == 2 && last_string == "materials")
					{
						in_materials = true;
						result.array_begin = i + 1;
					}
					else if (in_materials && depth == 3)
					{
						result.entries.push_back({ .begin = i });
						result.has_trailing_comma = false;
					}
				}
				else if (c == '}' || c == ']')
				{
					if (in_materials && depth == 3)
						result.entries.back().end = i + 1;
					else if (in_materials && depth == 2)
						break;
					depth--;
				}
				else if (c == ',' && in_materials && depth == 2)
				{
					result.has_trailing_comma = true;
				}
			}

			return result;
		}

		std::string to_text(const MaterialDef &material, const char *newline)
		{
			std::string name;
			for (const char c : material.name)
			{
				if (c == '"' || c == '\\')
					name += '\\';
				if (static_cast<unsigned char>(c) >= 0x20)
					name += c;
			}

			const char *type_name = "";
			for (const auto &[str, type] : get_material_types())
			{
				if (type == material.type)
					type_name = str;
			}

			const std::string line = std::string(newline) + "\t\t\t";
			std::string text = "{" + line + "\"name\" : \"" + name + "\"," + line + "\"match\" : [";
			for (const Match &match : material.matches)
			{
				std::string fields;
				auto add = [&](MatchField field, const char *field_name, uint64_t value) {
					if ((match.fields & field) != 0)
						fields += (fields.empty() ? "\"" : ", \"") + std::string(field_name) + "\" : " + std::to_string(value);
				};
				add(MatchField_vs, "vs", match.key.vs);
				add(MatchField_ps, "ps", match.key.ps);
				add(MatchField_constants, "constants", match.key.constants);
				add(MatchField_vb, "vb", match.key.vb);
				add(MatchField_ib, "ib", match.key.ib);
				add(MatchField_texture, "texture", match.key.texture);
				add(MatchField_index_range, "index_offset", match.key.index_offset);
				add(MatchField_index_range, "index_count", match.key.index_count);
				text += line + "\t{ " + fields + " },";
			}
			text += line + "]," + line + "\"type\" : \"" + type_name + "\",";
			if (material.glass_from_blend)
				text += line + "\"glass_from_blend\" : true,";
			if (material.detect_metal)
				text += line + "\"detect_metal\" : true,";
			auto add_number = [&](const char *name, float value) {
				char number[16];
				snprintf(number, sizeof(number), "%.3g", value);
				text += line + "\"" + name + "\" : " + number + ",";
			};
			if (material.metalness != 0.0f)
				add_number("metalness", material.metalness);
			if (material.roughness)
				add_number("roughness", *material.roughness);
			if (material.coat_roughness != 0.0f)
				add_number("coat_roughness", material.coat_roughness);
			if (material.paint_coat_roughness != 0.0f)
				add_number("paint_coat_roughness", material.paint_coat_roughness);
			if (material.emission != 1.0f)
				add_number("emission", material.emission);
			if (material.luminance != 0.0f)
				add_number("luminance", material.luminance);
			if (material.brake_light != 0.0f)
				add_number("brake_light", material.brake_light);
			if (material.opacity != 1.0f)
				add_number("opacity", material.opacity);
			if (material.dry_roughness != 1.0f)
				add_number("dry_roughness", material.dry_roughness);
			if (material.wet_roughness != material.dry_roughness)
				add_number("wet_roughness", material.wet_roughness);
			if (material.is_fake_fog)
				text += line + "\"fake_fog\" : true,";
			if (material.height_fog != get_default_height_fog(material))
				add_number("height_fog", material.height_fog);
			return text + newline + "\t\t}";
		}
	}

	const std::vector<std::pair<const char *, MaterialType>> &get_material_types()
	{
		static const std::vector<std::pair<const char *, MaterialType>> types = {
			{ "standard", Material_Standard },
			{ "additive", Material_Standard_Additive },
			{ "coat", Material_Coat },
			{ "glass", Material_Glass },
			{ "headlight", Material_Headlight },
			{ "emissive", Material_Emissive },
			{ "rain", Material_Rain },
			{ "retroreflective", Material_Retroreflective },
			{ "smoke", Material_Smoke },
			{ "unlit", Material_Unlit },
		};
		return types;
	}

	bool Match::matches(const DrawKey &draw) const
	{
		return get_match_hash(key, fields) == get_match_hash(draw, fields);
	}

	const MaterialMapping& MaterialMapping::invalid()
	{
		static MaterialMapping ret{};
		return ret;
	}

	bool load_db(const std::string &path, const std::string &source_path)
	{
		s_path = path;
		s_source_path = source_path;
		return reload_db();
	}

	bool reload_db()
	{
		try
		{
			std::string text;
			if (!read_file(s_path, text))
				throw std::runtime_error("can't open the file");

			s_db = parse_db(text);
			s_saved_text = text;
			s_unsaved_changes = false;
			return true;
		}
		catch (const std::exception &e)
		{
			reshade::log_message(1, ("material db " + s_path + ": " + e.what()).c_str());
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

	std::string save_db()
	{
		std::string error;
		if (!write_file(s_path, s_db.text))
			error = "can't write " + s_path;
		else
			s_unsaved_changes = false;

		if (error.empty() && !s_source_path.empty())
		{
			std::string source_text;
			if (!read_file(s_source_path, source_text) || source_text != s_saved_text)
				error = "saved, but not to " + s_source_path + ", because it's different from the file that was loaded";
			else if (!write_file(s_source_path, s_db.text))
				error = "saved, but can't write " + s_source_path;
		}

		if (!s_unsaved_changes)
			s_saved_text = s_db.text;
		if (!error.empty())
			reshade::log_message(1, ("material db: " + error).c_str());
		return error;
	}

	bool has_unsaved_changes()
	{
		return s_unsaved_changes;
	}

	const std::vector<MaterialDef> &get_materials()
	{
		return s_db.materials;
	}

	std::string set_material(size_t index, const MaterialDef &material)
	{
		std::string text = s_db.text;
		const char *newline = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
		const std::string entry = to_text(material, newline);

		// nothing can be edited if the file couldn't be loaded
		if (text.empty())
			return "the material db is not loaded, see the log";

		const MaterialsText materials = find_materials_text(text);
		if (index < materials.entries.size())
		{
			const MaterialsText::Entry &old = materials.entries[index];
			text.replace(old.begin, old.end - old.begin, entry);
		}
		else
		{
			// the last entry can have a comment behind its comma, so the new one goes directly behind the '}'
			const bool first = materials.entries.empty();
			const size_t pos = first ? materials.array_begin : materials.entries.back().end;
			const bool needs_comma = first || !materials.has_trailing_comma;
			text.insert(pos, std::string(first ? "" : ",") + newline + "\t\t" + entry + (first && needs_comma ? "," : ""));
		}

		// parsing it again also checks it
		try
		{
			s_db = parse_db(text);
			s_unsaved_changes = true;
			return {};
		}
		catch (const std::exception &e)
		{
			return e.what();
		}
	}

	void remove_material(size_t index)
	{
		std::string text = s_db.text;
		const MaterialsText materials = find_materials_text(text);
		if (index >= materials.entries.size())
			return;

		size_t begin = materials.entries[index].begin;
		size_t end = materials.entries[index].end;
		if (index + 1 < materials.entries.size() || materials.has_trailing_comma)
		{
			// up to and with the comma. there can only be whitespace or comments in front of it
			while (text[end] != ',')
			{
				if (text[end] == '/')
					end = text[end + 1] == '/' ? text.find('\n', end) : text.find("*/", end + 2) + 1;
				end++;
			}
			end++;
		}
		while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t' || text[begin - 1] == '\r' || text[begin - 1] == '\n'))
			begin--;
		text.erase(begin, end - begin);

		s_db = parse_db(text);
		s_unsaved_changes = true;
	}

	uint32_t get_used_fields()
	{
		return s_db.used_fields;
	}

	std::string get_shader_name(uint64_t hash)
	{
		const auto entry = s_db.shader_names.find(hash);
		return entry != s_db.shader_names.end() ? entry->second : std::string();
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
