#pragma once

#include <DirectXMath.h>

// reads the camera from the memory of the game. the shader constants only have it multiplied with the transform of the
// object, and there is no way to tell which objects have none
namespace game_view
{
	// the camera of the current draw, with column vectors like the shader constants.
	// false if there is none, or if the exe is another version and the addresses are unknown
	bool get_camera(DirectX::XMMATRIX &view, DirectX::XMMATRIX &viewproj);
}
