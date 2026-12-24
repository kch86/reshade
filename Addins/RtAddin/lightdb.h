#pragma once

#include "light_placement.h"
#include "materialdb.h"

#include <string>
#include <vector>

// lightdb.json describes the schema
namespace lightdb
{
	struct LightDef
	{
		std::string name;
		light_placement::End end = light_placement::End::Front;
		float color[3] = { 1.0f, 1.0f, 1.0f };

		float intensity = 0.0f;
		bool is_spot = false; // shines in all directions in front of it if not
		float inner_angle = 0.0f; // of the spot light, in radians like the other angles
		float outer_angle = 0.0f;
		float down_angle = 0.0f;

		// how bright the parts behind the glass are
		float glow = 0.0f;
		float mirror_glow = 0.0f;

		std::vector<mtrldb::Match> matches;
	};

	// replaces the current db. keeps it if the file has errors, they are written to the log
	bool load_db(const std::string &file);
	// loads the same file again
	bool reload_db();

	// light that belongs to the draw, null if there is none. valid until the db is loaded again
	const LightDef *find_light(const mtrldb::DrawKey &key);

	// MatchFields that at least one entry uses. the others don't have to be looked up
	uint32_t get_used_fields();
}
