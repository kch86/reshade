#pragma once

#include <string>
#include <vector>

#include "materialdb.h"

// the game has a table of named materials for its cars and characters, such as REGPAINTBLUE or MAGCHROME. it only sends their
// values to the shader, so this finds the names by the values. nothing of it is stored here, it is read from the files of the game
namespace game_material_table
{
	// replaces the current table. returns false if the file isn't there or doesn't have one, the table is empty then
	bool load(const std::string &file);

	struct Material
	{
		std::vector<std::string> names; // some materials have the same values
		bool is_decal = false; // stickers and lettering
		bool is_paint = false;
		// only for paints
		float roughness = 0.0f; // of the metal flakes
		float coat_scale = 1.0f; // how much rougher the clear coat is than that of the glossiest regular paint
	};

	// null if there is no material with these constants
	const Material *find_material(const mtrldb::MaterialConstants &constants);
}
