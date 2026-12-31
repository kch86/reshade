#pragma once

#include "light_placement.h"
#include "materialdb.h"
#include "Shaders/FogShared.h"

#include <string>
#include <vector>

// lightdb.json describes the schema. it has the lights that all levels share, and a level can add more in lightdb_<level>.json
namespace lightdb
{
	enum class Shape
	{
		Disc,
		Rect,
	};

	// where the lights of a draw are
	enum class Place
	{
		CarLamps, // one behind the glass of each side of the car
		PaintedCarLamps, // same for cars that only have them in the texture of the body
		Objects, // one at each separate object of the mesh
		Fixed, // the position is in the db. the draw only tells that this place is visible
		NeonTubes, // the draws are the quads that the game draws for the glow of neon tubes, see find_neon_tube
	};

	inline bool is_car_lamp(Place place) { return place == Place::CarLamps || place == Place::PaintedCarLamps; }

	struct LightDef
	{
		std::string name;
		Place place = Place::CarLamps;
		light_placement::End end = light_placement::End::Front; // for both kinds of car lamps

		// in the space of the mesh, or of the world for neon tubes. not used for car lamps
		light_placement::Vec3 direction;
		light_placement::Vec3 position; // for fixed lights
		light_placement::Vec3 axis; // of the longer side, for fixed lights
		float size[2] = {}; // length and width or diameter, 0 if it comes from the mesh
		float offset = 0.0f; // moves the light along the direction

		Shape shape = Shape::Disc;
		float color[3] = { 1.0f, 1.0f, 1.0f };
		float color_end[3] = { 1.0f, 1.0f, 1.0f }; // for rects, on the other long side. same as color if there is none

		float intensity = 0.0f; // candela in the brightest direction for a color of 1, worked out from the lumens in the file
		bool is_spot = false; // shines in all directions in front of it if not
		float inner_angle = 0.0f; // of the spot light, in radians like the other angles
		float outer_angle = 0.0f;
		float down_angle = 0.0f;

		uint32_t profile = 0; // index into get_profiles() plus 1, instead of a spot light. 0 if there is none

		// how bright the parts behind the glass are
		float glow = 0.0f;
		float mirror_glow = 0.0f;

		// persistent distance in meters. when the game doesn't draw the object anymore, its light stays until the camera is this far
		// away. 0 if it doesn't stay, see SceneLights::add_persistent_light
		float pers_dist = 0.0f;
		uint32_t level_texture = 0; // of the lamp in the files of a level, see find_level_lights. 0 if it isn't known

		float reflection = 0.0f; // for rects, brightness in sharp reflections relative to the real one

		float fog_color[3] = { 1.0f, 1.0f, 1.0f }; // of its light in the height fog, same as color if there is none
		float height_fog = 1.0f; // how much of its light shines on the height fog, see get_height_fog

		std::vector<mtrldb::Match> matches;
	};

	// the same everywhere, not placed by a draw
	struct Sun
	{
		float azimuth = 0.0f; // degrees
		float elevation = 0.0f;
		float intensity = 0.0f; // there is no sun if it's 0
		float radius = 0.1f;
	};

	// replaces the current db. keeps it if the file has errors, they are written to the log
	bool load_db(const std::string &file);
	// loads the same files again
	bool reload_db();

	// loads the db again with the lights of this level, if it's another one than before. a level doesn't need a file.
	// returns true if it is another one
	bool set_level(const std::string &name);
	const std::string &get_level();

	// the overlay changes it directly, until the db is loaded again
	Sun &get_sun();

	// exposure of the level as EV100, higher is darker. the overlay changes it directly, like the sun
	float &get_exposure();
	// how bright a surface has to be to show up white with this exposure, in candela per square meter. the lights are divided by it
	// before the shaders get them, so there 1 is always white
	float get_white_luminance();

	// same for this one. there is no fog if its density is 0
	HeightFog &get_height_fog();

	// adds the lights that belong to the draw, there can be more than one. valid until the db is loaded again
	void find_lights(const mtrldb::DrawKey &key, std::vector<const LightDef *> &lights);

	// same for a mesh in the files of a level, but only the lights with a persistent distance. the key only has the hashes of the
	// buffers and the index range. the hash of the texture isn't known there, only the one of its name
	void find_level_lights(const mtrldb::DrawKey &key, uint32_t texture_name, std::vector<const LightDef *> &lights);

	// the texels of all light profiles that the lights use, see ies::get_texels
	const std::vector<std::vector<float>> &get_profiles();
	// changes each time the db is loaded, starts at 1
	uint32_t get_version();

	// MatchFields that at least one entry uses. the others don't have to be looked up
	uint32_t get_used_fields();
}
