#pragma once

#include "materialdb.h"

#include <rapidjson/document.h>

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

// helpers to read the json files of the material and light db. they throw std::runtime_error if something is wrong
namespace dbjson
{
	using Json = rapidjson::Value;

	// a typo would silently change what an entry does otherwise
	inline void check_members(const Json &obj, std::initializer_list<const char *> known)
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

	inline const Json *find_member(const Json &obj, const char *name)
	{
		const auto iter = obj.FindMember(name);
		return iter != obj.MemberEnd() ? &iter->value : nullptr;
	}

	inline int get_int(const Json &obj, const char *name, int default_value)
	{
		const Json *value = find_member(obj, name);
		if (!value)
			return default_value;
		if (!value->IsInt())
			throw std::runtime_error(std::string("\"") + name + "\" has to be an integer");
		return value->GetInt();
	}

	inline bool get_bool(const Json &obj, const char *name, bool default_value)
	{
		const Json *value = find_member(obj, name);
		if (!value)
			return default_value;
		if (!value->IsBool())
			throw std::runtime_error(std::string("\"") + name + "\" has to be true or false");
		return value->GetBool();
	}

	inline uint64_t get_hash(const Json &obj, const char *name)
	{
		const Json *value = find_member(obj, name);
		// 0 stands for unknown, so nothing can match it
		if (!value || !value->IsUint64() || value->GetUint64() == 0)
			throw std::runtime_error(std::string("\"") + name + "\" has to be a hash");
		return value->GetUint64();
	}

	inline std::string get_string(const Json &obj, const char *name)
	{
		const Json *value = find_member(obj, name);
		if (!value || !value->IsString())
			throw std::runtime_error(std::string("\"") + name + "\" has to be a string");
		return value->GetString();
	}

	inline const Json &get_array(const Json &obj, const char *name)
	{
		const Json *value = find_member(obj, name);
		if (!value || !value->IsArray())
			throw std::runtime_error(std::string("\"") + name + "\" has to be an array");
		return *value;
	}

	inline float get_float(const Json &obj, const char *name, float default_value, float min_value, float max_value)
	{
		const Json *value = find_member(obj, name);
		if (!value)
			return default_value;
		if (!value->IsNumber() || value->GetDouble() < min_value || value->GetDouble() > max_value)
			throw std::runtime_error("\"" + std::string(name) + "\" has to be a number from " + std::to_string(min_value) + " to " + std::to_string(max_value));
		return static_cast<float>(value->GetDouble());
	}

	inline mtrldb::Match parse_match(const Json &match)
	{
		using namespace mtrldb;

		check_members(match, { "vs", "ps", "constants", "ib", "vb", "texture", "index_offset", "index_count" });

		DrawKey key;
		uint32_t fields = 0;
		const std::pair<const char *, std::pair<MatchField, uint64_t *>> hashes[] = {
			{ "vs", { MatchField_vs, &key.vs } },
			{ "ps", { MatchField_ps, &key.ps } },
			{ "constants", { MatchField_constants, &key.constants } },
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

		if (fields == 0)
			throw std::runtime_error("a match can't be empty");
		return { key, fields };
	}

	// the errors should say which entry they are about
	template<typename Database>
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

	inline rapidjson::Document parse(const std::string &contents)
	{
		rapidjson::Document json;
		json.Parse<rapidjson::kParseCommentsFlag | rapidjson::kParseTrailingCommasFlag>(contents.c_str());
		if (json.HasParseError())
		{
			const auto end = contents.begin() + std::min(json.GetErrorOffset(), contents.size());
			throw std::runtime_error("syntax error in line " + std::to_string(1 + std::count(contents.begin(), end, '\n')));
		}
		return json;
	}

	inline bool read_file(const std::string &path, std::string &contents)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file)
			return false;
		contents.assign((std::istreambuf_iterator<char>(file)), {});
		return true;
	}
}
