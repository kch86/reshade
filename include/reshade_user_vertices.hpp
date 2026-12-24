/*
 * SPDX-License-Identifier: BSD-3-Clause
 */

#pragma once

#include <cstdint>

namespace reshade::api
{
	/// <summary>
	/// The vertices of a D3D9 'DrawPrimitiveUP' call. They are in memory of the application instead of a vertex buffer, so they are not part of the bound state.
	/// This is set as private data on the device during the 'draw' event of such a call (see <see cref="device::get_private_data"/>), and is only valid during that event.
	/// </summary>
	struct __declspec(uuid("5B0C2D0B-6F0E-4B4A-9C61-2E2C5B1D7A43")) user_vertices
	{
		const void *data;
		uint32_t stride; // in bytes
	};
}
