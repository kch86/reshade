#pragma once

#include "rain_cover.h"

#include <vector>

// reads the rain from the memory of the game. the city has showers that start and stop by themselves
namespace game_weather
{
	struct Weather
	{
		float rain = 0.0f; // 0 to 1, how much of it falls. fades in and out
		// 0 to 1. goes up within seconds in the rain, and takes about a minute to go back down.
		// the game only uses it for the reflections of light flares on the road
		float wetness = 0.0f;
		bool is_driving = false; // not in a menu or a garage. false for an unknown exe
	};

	// dry if the player isn't driving, or if the exe is another version and the addresses are unknown
	Weather get_weather();

	// the places under tunnels and bridges of the level that the player drives in. empty if there are none or if they can't be read
	std::vector<rain_cover::Zone> read_covered_places();

	// to test the rain without waiting for it. uses a debug switch of the game
	void force_rain(bool force);
}
