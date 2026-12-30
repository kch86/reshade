#include "game_weather.h"

#include <Windows.h>
#include <reshade.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace game_weather
{
	namespace
	{
		// addresses in SPEED2.EXE, which is always loaded at the same place
		constexpr uintptr_t ImageBase = 0x400000;
		constexpr uintptr_t SetRain = 0x6139b0; // sets how much rain there is, reads ForceRain
		constexpr uintptr_t PlayerView = 0x832de0 + 0x70; // view of the first player, see game_view.cpp
		constexpr uintptr_t GameState = 0x8654a4;
		constexpr uintptr_t ForceRain = 0x8a1d38;
		constexpr uintptr_t TrackZones = 0x88f298 + 0x438; // size in bytes, then the pointer to the zones, see 0x5d9b30

		constexpr uint32_t GameState_driving = 6;

		// offsets in the objects of the game
		constexpr uint32_t ViewRain = 0x64;
		constexpr uint32_t RainAmount = 0x1f0;
		constexpr uint32_t RainWetness = 0x509c;

		// first bytes of SetRain, to recognize the version of the exe
		constexpr uint8_t SetRainCode[] = { 0xa1, 0x38, 0x1d, 0x8a, 0x00, 0x85, 0xc0, 0x56, 0x8b, 0xf1, 0x74, 0x0d, 0xa1, 0x68, 0x39, 0x80, 0x00 };

		bool check_exe()
		{
			const auto base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
			bool known = false;
			if (reinterpret_cast<uintptr_t>(base) == ImageBase)
			{
				const auto headers = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
				known = ImageBase + headers->OptionalHeader.SizeOfImage > ForceRain + sizeof(uint32_t) &&
					memcmp(reinterpret_cast<const void *>(SetRain), SetRainCode, sizeof(SetRainCode)) == 0;
			}
			if (!known)
				reshade::log_message(2, "game weather: unknown version of the game, the road stays dry in the rain");
			return known;
		}

		bool is_known_exe()
		{
			static const bool s_known_exe = check_exe();
			return s_known_exe;
		}
	}

	Weather get_weather()
	{
		// the game keeps the wetness at 1 in the menus
		if (!is_known_exe() || *reinterpret_cast<const uint32_t *>(GameState) != GameState_driving)
			return {};

		Weather weather;
		weather.is_driving = true;
		const auto rain = *reinterpret_cast<const uint8_t *const *>(PlayerView + ViewRain);
		if (!rain)
			return weather;

		memcpy(&weather.rain, rain + RainAmount, sizeof(float));
		memcpy(&weather.wetness, rain + RainWetness, sizeof(float));
		// this order also turns nan into 0
		weather.rain = std::min(std::max(0.0f, weather.rain), 1.0f);
		weather.wetness = std::min(std::max(0.0f, weather.wetness), 1.0f);
		return weather;
	}

	std::vector<rain_cover::Zone> read_covered_places()
	{
		if (!is_known_exe())
			return {};

		struct
		{
			uint32_t size;
			uint32_t data;
		} list;
		static_assert(sizeof(list) == 8);
		memcpy(&list, reinterpret_cast<const void *>(TrackZones), sizeof(list));

		constexpr uint32_t MaxSize = 4 * 1024 * 1024; // 70 kB in the city
		if (list.data == 0 || list.size == 0 || list.size > MaxSize)
			return {};

		// fails instead of crashing if the game has freed it
		std::vector<uint8_t> data(list.size);
		SIZE_T read_size = 0;
		std::vector<rain_cover::Zone> zones;
		if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(uintptr_t(list.data)), data.data(), data.size(), &read_size) ||
			read_size != data.size() || !rain_cover::read_zones(data.data(), data.size(), zones))
		{
			reshade::log_message(2, "game weather: can't read the covered places, roads in tunnels get wet too");
			return {};
		}
		return zones;
	}

	void force_rain(bool force)
	{
		if (is_known_exe())
			*reinterpret_cast<uint32_t *>(ForceRain) = force;
	}
}
