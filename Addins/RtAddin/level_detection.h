#pragma once

#include <string>

// finds out which level the game is in by hooking the function that it opens its files with
namespace level_detection
{
	void init();
	void shutdown();

	struct Level
	{
		// name of its file, in lower case and without extension. for example l4ra for the city, or showroom for the main menu
		std::string name;
		// full path of the file with the geometry of a track. empty for the garages and shops
		std::string stream_file;
	};

	// of the last level file that was opened. both are empty if there was none yet
	Level get_level();
}
