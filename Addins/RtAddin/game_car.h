#pragma once

#include <cstdint>

// tells where the car of the player is, also when the game doesn't draw it. it needs the addresses of the game's
// functions, so it does nothing if the exe is another version
namespace game_car
{
	struct Place
	{
		float pos[3];
		// unit vectors to its front, its left side and its top, the same as x, y and z of its meshes
		float axes[3][3];
	};

	// level_detection has to be initialized first and shut down last, it owns the hooking library
	void init();

	// false if the game hasn't updated a car since the last call of forget
	bool get_place(Place &place);
	// call this when the level changes
	void forget();
}
