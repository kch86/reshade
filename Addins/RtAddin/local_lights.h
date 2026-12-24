#pragma once

#include <DirectXMath.h>
#include <unordered_map>
#include <vector>

#include "bvh_manager.h"
#include "lightdb.h"
#include "Shaders/RtShared.h"

// the lights that belong to the geometry of the current frame
class LocalLights
{
public:
	// the part of the buffers that a draw uses
	struct Mesh
	{
		reshade::api::device *device;
		reshade::api::resource vb;
		reshade::api::resource ib;
		uint64_t vb_offset; // of the first vertex position, in bytes
		uint64_t ib_offset; // of the first index, in bytes
		uint64_t vb_size; // of the whole buffer, in bytes
		uint32_t vertex_stride;
		uint32_t index_stride;
		uint32_t index_count;
	};

	// adds the lights of a draw to this frame
	void on_draw(const lightdb::LightDef &light, const mtrldb::DrawKey &key, const Mesh &mesh, const DirectX::XMMATRIX &wvp);
	// call this once all draws of the frame are known. the brightness scales all lights
	void build(const DirectX::XMMATRIX &viewproj, float brightness);
	// turns all lights off, the draws are kept
	void remove_lights() { m_lights.clear(); }
	// call this at the start of a frame
	void clear();
	void reload();
	void free();

	// null if there are no lights
	reshade::api::resource_view upload(reshade::api::device *device);
	const std::vector<RtLight> &get_lights() const { return m_lights; }

private:
	using Lamps = std::vector<light_placement::Lamp>;

	struct Draw
	{
		lightdb::LightDef light;
		const Lamps *lamps;
		DirectX::XMMATRIX wvp;
	};

	static Lamps find_lamps(const lightdb::LightDef &light, const Mesh &mesh);

	std::vector<Draw> m_draws;
	std::vector<RtLight> m_lights;
	std::unordered_map<uint64_t, Lamps> m_lamps; // by the contents of the mesh
	bvh_manager::FrameUploadBuffer m_buffer;
};
