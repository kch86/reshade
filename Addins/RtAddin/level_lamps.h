#pragma once

#include "light_placement.h"
#include "lightdb.h"

#include <DirectXMath.h>
#include <cstdint>
#include <string>
#include <vector>

// finds all lamps of a track in the files of the game, because the game only draws the ones in view. nothing of it is saved
namespace level_lamps
{
	// a mesh that has a light, and all places where the track has it
	struct Lamp
	{
		lightdb::LightDef light;
		// of the part of the mesh that the light belongs to
		std::vector<uint32_t> indices;
		std::vector<light_placement::Vec3> vertices;
		std::vector<DirectX::XMFLOAT4X4> worlds; // for column vectors, so the position is in the last column
	};

	// reads the file with the geometry of the track (stream*.bun), which takes a moment. finds the lights of lightdb that have a
	// persistent distance. throws std::runtime_error if the file isn't as expected
	std::vector<Lamp> read(const std::string &path);
}
