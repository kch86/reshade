#pragma once

#include <DirectXMath.h>
#include <reshade.hpp>
#include <unordered_map>
#include <vector>

#include "raytracing.h"
#include "Shaders/SkinningShared.h"

class bvh_manager;

// the game moves the bones of characters in its vertex shader, so their vertex buffers only have the pose that they were modeled in.
// this does the same in a compute shader. each pose of a mesh gets its own buffer, because several characters can share a mesh
class Skinning
{
public:
	struct Mesh
	{
		uint64_t content_hash = 0; // of the vertex buffer
		reshade::api::resource vb = {};
		reshade::api::resource_view srv = {}; // raw and shader visible
		uint32_t vertex_count = 0;
		// in bytes. the offsets are those of the first vertex
		uint32_t stride = 0;
		uint32_t position_offset = 0;
		uint32_t normal_offset = 0;
		uint32_t weights_offset = 0;
		uint32_t bones_offset = 0;
	};

	// positions and normals, all of them float3
	struct Vertices
	{
		static constexpr uint32_t Stride = SKINNING_VERTEX_FLOATS * sizeof(float);
		static constexpr uint32_t NormalOffset = 3 * sizeof(float);

		reshade::api::resource buffer = {}; // null if it didn't work
		reshade::api::resource_view srv = {};
	};

	// creates the pipeline again when it is called again
	void load(reshade::api::device *device);
	// call this between two frames
	void next_frame(bvh_manager &bvh);
	// pose has SKINNING_POSE_ROWS elements. the bvh is told to rebuild the BLASes of the vertices if they changed.
	// the vertices are only written in dispatch
	Vertices skin(const Mesh &mesh, const DirectX::XMFLOAT4 *pose, bvh_manager &bvh);
	// call this after the last draw and before the BLASes are built. all meshes are done together, so the gpu can overlap them
	void dispatch(reshade::api::command_list *cmd_list);
	// call this after the last pass that reads the vertices
	void end_frame(reshade::api::command_list *cmd_list);
	void free();

	// of the last frame
	uint32_t get_mesh_count() const { return m_last_mesh_count; }
	uint32_t get_vertex_count() const { return m_last_vertex_count; }

private:
	struct Output
	{
		scopedresource buffer;
		scopedresourceview srv, uav;
		uint64_t pose_hash = 0;
		uint32_t last_used = 0; // frame
	};
	struct Dispatch
	{
		SkinningConstants constants;
		reshade::api::resource buffer;
		reshade::api::resource_view uav;
	};

	Output create_output(uint32_t vertex_count);
	// first_row is where the pose starts in the buffer. returns false if there is no space left
	bool upload_pose(const DirectX::XMFLOAT4 *pose, uint32_t &first_row);

	reshade::api::device *m_device = nullptr;
	reshade::api::pipeline_layout m_layout = {};
	reshade::api::pipeline m_pipeline = {};

	std::unordered_map<uint64_t, std::vector<Output>> m_outputs; // by the hash of the mesh
	std::vector<Dispatch> m_dispatches; // of this frame, until dispatch
	std::vector<reshade::api::resource> m_readable; // buffers that were written, until end_frame

	// the gpu can still read the poses of the last frames. timing::flush keeps the cpu at most two frames ahead
	static constexpr uint32_t PoseBufferCount = 3;
	static constexpr uint32_t MaxPoses = 256; // per frame
	scopedresource m_poses[PoseBufferCount];
	scopedresourceview m_poses_srv[PoseBufferCount];
	uint32_t m_pose_count = 0;

	uint32_t m_frame = 0;
	uint32_t m_mesh_count = 0, m_last_mesh_count = 0;
	uint32_t m_vertex_count = 0, m_last_vertex_count = 0;
};
