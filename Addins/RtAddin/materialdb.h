#pragma once

#include <stdint.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>

enum MaterialType : unsigned int;

// mtrldb.json describes the schema
namespace mtrldb
{
	static constexpr int InvalidOffset = -1;
	static constexpr int InvalidSlot = -1;

	// types
	struct MaterialMapping
	{
		// offsets in float4 slots as in the shader disasm
		int diffuse_offset = InvalidOffset;
		int specular_offset = InvalidOffset;
		int specular_power_offset = InvalidOffset;
		int env_power_offset = InvalidOffset;
		int min_spec_offset = InvalidOffset;
		int diffuse_range_offset = InvalidOffset; // not part of the MaterialConstants, or all of their hashes would change

		bool operator ==(const MaterialMapping& other) const = default;

		static const MaterialMapping& invalid();
	};

	// the raw material data in the vertex shader constants, in the order of MaterialMapping. missing ones are 0.
	// the game shares most of these between all cars
	struct MaterialConstants
	{
		float values[5][4] = {};
	};

	// what an entry matches on. a higher value is more specific than all the lower ones together
	enum MatchField : uint32_t
	{
		MatchField_vs = 1 << 0,
		MatchField_ps = 1 << 1,
		MatchField_constants = 1 << 2,
		MatchField_ib = 1 << 3,
		MatchField_vb = 1 << 4,
		MatchField_texture = 1 << 5,
		MatchField_index_range = 1 << 6,
	};

	// everything that identifies a draw. the hashes are of the contents, 0 if unknown
	struct DrawKey
	{
		uint64_t vs = 0;
		uint64_t ps = 0;
		uint64_t vb = 0;
		uint64_t ib = 0;
		uint64_t texture = 0;
		uint64_t constants = 0; // of the MaterialConstants
		// the part of the index buffer, both in indices
		uint32_t index_offset = 0;
		uint32_t index_count = 0;
	};

	struct Match
	{
		DrawKey key;
		uint32_t fields = 0; // MatchFields of the key that are used

		bool matches(const DrawKey &draw) const;
	};

	struct MaterialDef
	{
		std::string name;
		MaterialType type;
		// blended parts of the draws are headlights or glass, see apply_material_db
		bool glass_from_blend = false;
		float metalness = 0.0f; // 0 to 1. the color of metals still comes from the game
		std::optional<float> roughness; // 0 to 1. comes from the game if there is none. of the base if there is a clear coat
		float coat_roughness = 0.0f; // 0 to 1, adds a clear coat. 0 if there is none
		// clear coat of the glossiest regular paint of the game. parts that are a paint in the game get their coat and the
		// roughness of their metal flakes from there instead, see game_material_table.h. 0 if they don't
		float paint_coat_roughness = 0.0f;
		// parts that look like a metal in the constants of the game get values from there instead, see game_material.h
		bool detect_metal = false;
		// for emissive, additive and unlit materials
		float emission = 1.0f; // scale of the texture, how bright it looks. 1 is white
		// of a white part of the texture, for its light on other surfaces. in candela per square meter. 0 if it only glows
		float luminance = 0.0f;
		// for the red lamps of cars. how much brighter they are while the car brakes. 0 if they always stay the same
		float brake_light = 0.0f;
		float opacity = 1.0f; // 0 to 1, for rain and smoke. scales the opacity that it has in the game
		// scales of the roughness while driving, on top of the pattern in the texture. menus and garages don't use them.
		// the rain only changes a material if they differ
		float dry_roughness = 1.0f;
		float wet_roughness = 1.0f;
		// the game draws fog with it that lightdb.json has a real version of. it's hidden while the fog of lightdb.json is on
		bool is_fake_fog = false;
		// how much of the light of an emissive material shines on the height fog of lightdb.json, relative to its luminance. without
		// one it only shines on the fog, relative to how bright it looks
		float height_fog = 0.0f;
		std::vector<Match> matches;
	};

	// all types with their name in the file
	const std::vector<std::pair<const char *, MaterialType>> &get_material_types();

	// replaces the current db. keeps it if the file has errors, they are written to the log
	// save_db also writes to source_file if it had the same contents
	bool load_db(const std::string &file, const std::string &source_file = {});
	// loads the same file again and drops all changes that were not saved
	bool reload_db();

	// writes the changes of set_material and remove_material to the file that was loaded.
	// returns an error message, or an empty string
	std::string save_db();
	bool has_unsaved_changes();

	// most specific material that matches the draw, null if there is none. valid until the next change to the db
	const MaterialDef *find_material(const DrawKey &key);

	const std::vector<MaterialDef> &get_materials();
	// replaces a material, or adds a new one if the index is the number of materials.
	// only changes the text of that entry, the rest of the file keeps its comments.
	// returns an error message and changes nothing if it isn't valid, or an empty string
	std::string set_material(size_t index, const MaterialDef &material);
	void remove_material(size_t index);

	// MatchFields that at least one entry uses. the others don't have to be looked up
	uint32_t get_used_fields();

	// name of a vertex or pixel shader in the file, or an empty string if it has none
	std::string get_shader_name(uint64_t hash);

	int get_wvp_offset(uint64_t vshash);
	int get_albedo_tex_slot(uint64_t pshash);
	const MaterialMapping& get_mtrl_constant_offsets(uint64_t vshash);
}
