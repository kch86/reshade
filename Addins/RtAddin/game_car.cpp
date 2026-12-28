#include "game_car.h"

#include <Windows.h>
#include <minhook/include/MinHook.h>
#include <reshade.hpp>

#include <cstring>
#include <mutex>
#include <optional>

namespace game_car
{
	namespace
	{
		// addresses in SPEED2.EXE, which is always loaded at the same place
		constexpr uintptr_t ImageBase = 0x400000;
		constexpr uintptr_t UpdatePlayer = 0x600e10; // the game calls it in every update, for each player
		constexpr uintptr_t Players = 0x8900b4;

		// offsets in the objects of the game
		constexpr uint32_t PlayerCar = 0x4;
		constexpr uint32_t CarPos = 0x60;
		constexpr uint32_t CarAxes = 0x90; // a matrix with 4 floats in each row

		// first bytes of the function, to recognize the version of the exe
		constexpr uint8_t UpdatePlayerCode[] = { 0x55, 0x8b, 0xec, 0x83, 0xe4, 0xf0, 0x6a, 0xff, 0x68, 0x8b, 0x9e, 0x77, 0x00 };

		// it's a member function without parameters. fastcall passes the object in the same register, the second parameter isn't used
		using UpdatePlayerFunc = void(__fastcall *)(uint8_t *player, void *);
		UpdatePlayerFunc s_update_player = nullptr;

		std::mutex s_mutex;
		std::optional<Place> s_place;

		// the car is only read in here, because it always exists while the game updates it
		void __fastcall hook_update_player(uint8_t *player, void *unused)
		{
			s_update_player(player, unused);

			const uint8_t *const car = *reinterpret_cast<uint8_t *const *>(player + PlayerCar);
			if (player != *reinterpret_cast<uint8_t *const *>(Players) || !car)
				return;

			Place place;
			memcpy(place.pos, car + CarPos, sizeof(place.pos));
			for (uint32_t i = 0; i < 3; i++)
				memcpy(place.axes[i], car + CarAxes + i * 4 * sizeof(float), sizeof(place.axes[i]));

			const std::lock_guard lock(s_mutex);
			s_place = place;
		}

		bool is_known_exe()
		{
			const auto base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
			if (reinterpret_cast<uintptr_t>(base) != ImageBase)
				return false;
			const auto headers = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
			return ImageBase + headers->OptionalHeader.SizeOfImage > Players &&
				memcmp(reinterpret_cast<const void *>(UpdatePlayer), UpdatePlayerCode, sizeof(UpdatePlayerCode)) == 0;
		}
	}

	void init()
	{
		const auto target = reinterpret_cast<LPVOID>(UpdatePlayer);
		if (!is_known_exe())
			reshade::log_message(2, "game car: unknown version of the game, the headlights go out when the game doesn't draw the car");
		else if (MH_CreateHook(target, reinterpret_cast<LPVOID>(&hook_update_player), reinterpret_cast<LPVOID *>(&s_update_player)) != MH_OK ||
			MH_EnableHook(target) != MH_OK)
			reshade::log_message(1, "game car: can't hook the update of the player");
	}

	bool get_place(Place &place)
	{
		const std::lock_guard lock(s_mutex);
		if (s_place)
			place = *s_place;
		return s_place.has_value();
	}

	void forget()
	{
		const std::lock_guard lock(s_mutex);
		s_place.reset();
	}
}
