#include "level_detection.h"

#include <Windows.h>
#include <minhook/include/MinHook.h>
#include <reshade.hpp>

#include <algorithm>
#include <mutex>

namespace level_detection
{
	namespace
	{
		decltype(&CreateFileA) s_create_file = nullptr;

		std::mutex s_mutex; // the game opens files on several threads
		std::string s_level;

		// empty if it's not the file of a level
		std::string find_level(std::string path)
		{
			std::transform(path.begin(), path.end(), path.begin(), [](char c) {
				return c == '/' ? '\\' : c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
			});

			// tracks\l4r?.bun are the tracks, frontend\platforms\*.bin the garages and shops
			for (const std::string prefix : { "tracks\\l4r", "frontend\\platforms\\" })
			{
				const size_t start = path.rfind(prefix);
				if (start == std::string::npos)
					continue;
				const size_t name = path.rfind('\\') + 1;
				return path.substr(name, path.rfind('.') - name);
			}
			return {};
		}

		HANDLE WINAPI hook_create_file(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD flags, HANDLE file_template)
		{
			const HANDLE file = s_create_file(path, access, share, security, disposition, flags, file_template);
			if (file == INVALID_HANDLE_VALUE)
				return file;

			if (std::string level = find_level(path); !level.empty())
			{
				const std::lock_guard lock(s_mutex);
				s_level = std::move(level);
			}
			return file;
		}
	}

	void init()
	{
		if (MH_Initialize() != MH_OK ||
			MH_CreateHookApi(L"kernel32", "CreateFileA", reinterpret_cast<LPVOID>(&hook_create_file), reinterpret_cast<LPVOID *>(&s_create_file)) != MH_OK ||
			MH_EnableHook(MH_ALL_HOOKS) != MH_OK)
			reshade::log_message(1, "level detection: can't hook CreateFileA");
	}

	void shutdown()
	{
		MH_Uninitialize();
	}

	std::string get_level()
	{
		const std::lock_guard lock(s_mutex);
		return s_level;
	}
}
