#pragma once

#include <stdint.h>
#include <string>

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

		bool operator ==(const MaterialMapping& other) const = default;

		static const MaterialMapping& invalid();
	};

	// everything that identifies a draw. the hashes are of the contents, 0 if unknown
	struct DrawKey
	{
		uint64_t vs = 0;
		uint64_t ps = 0;
		uint64_t vb = 0;
		uint64_t ib = 0;
		uint64_t texture = 0;
		// the part of the index buffer, both in indices
		uint32_t index_offset = 0;
		uint32_t index_count = 0;
	};

	struct MaterialDef
	{
		std::string name;
		MaterialType type;
		// blended parts of the draws are headlights or glass, see get_material_type
		bool glass_from_blend = false;
	};

	// replaces the current db. keeps it if the file has errors, they are written to the log
	bool load_db(const char *file);

	// most specific material that matches the draw, null if there is none. valid until the next load_db
	const MaterialDef *find_material(const DrawKey &key);

	// false if no entry matches on the texture, so DrawKey::texture doesn't have to be looked up
	bool uses_textures();

	int get_wvp_offset(uint64_t vshash);
	int get_albedo_tex_slot(uint64_t pshash);
	const MaterialMapping& get_mtrl_constant_offsets(uint64_t vshash);
}
