#pragma once

#include <string>

// finds out which level the game is in by hooking the function that it opens its files with
namespace level_detection
{
	void init();
	void shutdown();

	// name of the last level file that was opened, in lower case and without extension. empty if there was none yet.
	// for example l4ra for the city, or showroom for the main menu
	std::string get_level();
}
