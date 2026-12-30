#pragma once

#include "light_placement.h"

#include <algorithm>
#include <cmath>
#include <vector>

// finds out which cars brake. the game doesn't change the lamps of a braking car. it only makes their glow brighter, and draws
// another one in the middle for the third brake light
namespace brake_lights
{
	using light_placement::Vec3;

	struct BrakingCar
	{
		Vec3 rear; // between the glow of the left and the right lamp
		Vec3 third; // glow of the third brake light
		Vec3 across; // unit vector from one side of the car to the other
	};

	// the glow of a car can be this far from its mesh, because it's from another update of the game. a fast car needs more: it was
	// about 1.7 times as far as the car moves in a frame in a recording
	constexpr float MinMaxLag = 3.0f;
	constexpr float MaxLagFrames = 2.0f;
	// it's only behind or ahead of the car, and a bit to the side in a turn
	constexpr float MaxSideways = 1.0f;

	// glows has the centers of all red glows of a frame, in the space of the world with z up
	inline std::vector<BrakingCar> find_braking_cars(const std::vector<Vec3> &glows)
	{
		std::vector<BrakingCar> cars;
		for (size_t left = 0; left < glows.size(); left++)
		{
			for (size_t right = left + 1; right < glows.size(); right++)
			{
				const Vec3 across = glows[right] - glows[left];
				const float width = light_placement::length(across);
				// a pair with a height difference is a lamp and the reflection of another one on the road
				if (width < 0.7f || width > 2.2f || std::abs(across.z) > 0.3f * width)
					continue;

				const Vec3 rear = (glows[left] + glows[right]) * 0.5f;
				for (size_t i = 0; i < glows.size(); i++)
				{
					const Vec3 delta = glows[i] - rear;
					// the reflections are below the car
					if (i == left || i == right || delta.z < -0.1f || light_placement::length(delta) > 1.2f)
						continue;
					if (std::abs(light_placement::dot(delta, across)) < 0.1f * width)
						cars.push_back({ rear, glows[i], across * (1.0f / width) });
				}
			}
		}
		return cars;
	}

	enum class Lamp
	{
		Normal,
		Brighter,
		Off,
	};

	// what a red lamp of a car does. center is the middle of its mesh in the space of the world, and movement is how far it moved
	// since the last frame. is_middle is for a lamp that is only in the middle of the car, which is off unless it's the third
	// brake light
	inline Lamp find_lamp_state(const std::vector<BrakingCar> &cars, const Vec3 &center, float movement, bool is_middle)
	{
		const float max_lag = std::max(MinMaxLag, MaxLagFrames * movement);
		for (const BrakingCar &car : cars)
		{
			const Vec3 delta = center - (is_middle ? car.third : car.rear);
			if (std::hypot(delta.x, delta.y) > max_lag)
				continue;
			// the middle of a lamp on one side is up to half a car away from the middle of the car
			if (is_middle && std::abs(light_placement::dot(delta, car.across)) > MaxSideways)
				continue;
			// other lamps in the middle are lower, for example a fog lamp in the bumper
			if (!is_middle || std::abs(delta.z) < 0.3f)
				return Lamp::Brighter;
		}
		return is_middle ? Lamp::Off : Lamp::Normal;
	}
}
