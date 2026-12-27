#include "game_view.h"

#include <Windows.h>
#include <reshade.hpp>

#include <cstdint>
#include <cstring>

using namespace DirectX;

namespace game_view
{
	namespace
	{
		// addresses in SPEED2.EXE, which is always loaded at the same place
		constexpr uintptr_t ImageBase = 0x400000;
		constexpr uintptr_t SetTransform = 0x5bdde0; // sets the shader constants for the transform of an object and a view
		constexpr uintptr_t CurrentView = 0x800534; // number of the view that this function used last
		constexpr uintptr_t Views = 0x832de0;
		constexpr uint32_t ViewSize = 0x70;

		// first bytes of the function, to recognize the version of the exe
		constexpr uint8_t SetTransformCode[] = { 0x55, 0x8b, 0xec, 0x83, 0xe4, 0xf0, 0x81, 0xec, 0x84, 0x00, 0x00, 0x00, 0x8b, 0x15, 0xf4, 0x2e, 0x87, 0x00 };

		// the first member of a view points to them. they use row vectors
		struct ViewMatrices
		{
			XMFLOAT4X4 view;
			XMFLOAT4X4 proj;
			XMFLOAT4X4 viewproj;
		};

		bool is_known_exe()
		{
			const auto base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
			if (reinterpret_cast<uintptr_t>(base) != ImageBase)
				return false;
			const auto headers = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
			return ImageBase + headers->OptionalHeader.SizeOfImage > Views &&
				memcmp(reinterpret_cast<const void *>(SetTransform), SetTransformCode, sizeof(SetTransformCode)) == 0;
		}

		bool check_exe()
		{
			const bool known = is_known_exe();
			if (!known)
				reshade::log_message(2, "game view: unknown version of the game, the camera can be wrong outside of the menu");
			return known;
		}
	}

	bool get_camera(XMMATRIX &view, XMMATRIX &viewproj)
	{
		static const bool s_known_exe = check_exe();
		if (!s_known_exe)
			return false;

		// -1 until it draws something
		const int32_t index = *reinterpret_cast<const int32_t *>(CurrentView);
		if (index < 0)
			return false;
		const auto matrices = *reinterpret_cast<const ViewMatrices *const *>(Views + index * ViewSize);
		if (!matrices)
			return false;

		view = XMMatrixTranspose(XMLoadFloat4x4(&matrices->view));
		viewproj = XMMatrixTranspose(XMLoadFloat4x4(&matrices->viewproj));
		return true;
	}
}
