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

	// names of the materials with these constants, empty if there are none. some materials have the same values
	const std::vector<std::string> &find_names(const mtrldb::MaterialConstants &constants);
}
