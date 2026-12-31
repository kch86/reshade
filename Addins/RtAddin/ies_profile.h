#pragma once

#include "light_placement.h"

#include <string>
#include <vector>

// reads the light profiles that manufacturers of lamps publish (IES LM-63, .ies files). they tell how bright a lamp is in each direction
namespace ies
{
	struct Profile
	{
		// the lamp faces along x. with type A, y is to the left and z is up. with type C, the horizontal angles go from y to z
		enum class Type
		{
			C = 1, // vertical angles start at the direction of the lamp, horizontal angles go around it. for most lamps
			A = 3, // horizontal angles are to the right, and vertical angles are up. for the lights of cars
		};

		Type type = Type::C;
		std::vector<float> vertical; // in degrees, from low to high
		std::vector<float> horizontal;
		std::vector<float> candela; // all vertical angles of the first horizontal angle, then of the next one
		float max_candela = 0.0f;

		// brightness in this direction, relative to the brightest one. dir has to be normalized
		float get(const light_placement::Vec3 &dir) const;
	};

	// throws std::runtime_error if something is wrong
	Profile parse(const std::string &text);

	// the texels that get_light_profile in LightIes.h looks up, size * size of them
	std::vector<float> get_texels(const Profile &profile, uint32_t size);

	// lumens of a lamp with these texels that has 1 candela in its brightest direction
	float get_lumens_per_candela(const std::vector<float> &texels, uint32_t size);
}
