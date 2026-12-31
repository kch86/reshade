#pragma once

#include <deque>
#include <functional>
#include <span>
#include <vector>
#include <unordered_map>
#include <shared_mutex>
#include <DirectXMath.h>
#include "raytracing.h"
#include "blas_pool.h"
#include "instance_matching.h"
#include "Shaders/RtShared.h"

//forward declarations
struct RtInstanceData;

struct Material
{
	DirectX::XMVECTOR diffuse = { 1.0f, 1.0f, 1.0f, 1.0f };
	DirectX::XMVECTOR diffuse_range = { 0.0f, 0.0f, 0.0f, 0.0f }; // see RtInstanceData
	DirectX::XMVECTOR specular = { 1.0f, 1.0f, 1.0f, 1.0f };
	DirectX::XMVECTOR emissive = { 0.0f, 0.0f, 0.0f, 1.0f }; // a scales the texture of emissive materials
	float cast_light = 0.0f; // brightness of the light on other surfaces, relative to how bright it looks
	float brake_light = 0.0f; // see MaterialDef
	float roughness = 0.8f; // of the base if there is a clear coat
	float coat_roughness = 0.0f; // of the clear coat, 0 if there is none
	bool fixed_roughness = false; // the texture doesn't change the roughness
	float metalness = 0.0f;
	bool is_fake_fog = false; // see MaterialDef
	float height_fog = 0.0f; // same
	MaterialType type = MaterialType::Material_Standard;
};

class bvh_manager
{
public:
	struct AttachmentDesc
	{
		reshade::api::resource_view srv = {};
		reshade::api::resource_type type = {};
		uint32_t offset = 0; // in elements
		uint32_t elem_offset = 0; // offset in bytes inside the stride
		uint32_t stride = 0; // in bytes
		reshade::api::format fmt = reshade::api::format::unknown;
		bool view_as_raw = false;

		bool operator==(const AttachmentDesc &other) const
		{
			return
				srv == other.srv &&
				type == other.type &&
				offset == other.offset &&
				elem_offset == other.elem_offset &&
				stride == other.stride &&
				fmt == other.fmt &&
				view_as_raw == other.view_as_raw;
		}

		bool operator!=(const AttachmentDesc &other) const
		{
			return !(*this == other);
		}
	};

	struct DrawDesc
	{
		reshade::api::device *d3d9device;
		reshade::api::command_list *cmd_list;
		reshade::api::command_queue *cmd_queue;
		const BlasBuildDesc &blas_desc;
		DirectX::XMMATRIX &transform;
		std::span<AttachmentDesc> attachments = {};
		Material material = {};
		uint32_t draw_id = 0; // see MaterialEditor
		bool dynamic = false;
		bool is_static = false;
		bool is_animated = false; // the vertices change in most frames. the BLAS is built in build_animated
	};
public:
	bvh_manager() = default;
	~bvh_manager() = default;

	void init();
	void update();
	void destroy();
	void update_vbs(std::span<const reshade::api::resource> buffers);
	void on_geo_updated(reshade::api::resource res);
	void on_geo_draw(DrawDesc& desc);
	void on_resource_destroy(reshade::api::resource_view view);
	// builds the BLASes of the animated meshes that were drawn. call this before build_tlas, once their vertices are ready
	void build_animated(reshade::api::command_list *cmd_list);
	struct Tlas
	{
		scopedresource scene;
		scopedresource glow; // additive and unlit instances, and the smoke so that it can be picked in the material editor. empty if there are none
	};
	// changes the material of a car lamp, given its mesh, its transform to the world and how far it moved since the last frame
	using ApplyBrakes = std::function<void(const BlasBuildDesc &geometry, const DirectX::XMMATRIX &world, float movement, Material &mtrl)>;
	// apply_brakes is called for all materials with a brake light
	Tlas build_tlas(DirectX::XMMATRIX *base_transform, const ApplyBrakes &apply_brakes, reshade::api::command_list *cmd_list, reshade::api::command_queue *cmd_queue);
	// after the command list of build_tlas was sent to the gpu, with the values from flush_immediate_command_list
	void on_submit(uint64_t fence, uint64_t signal);
	reshade::api::resource_view build_attachments(reshade::api::command_list *cmd_list);
	reshade::api::resource_view build_instance_data(reshade::api::command_list *cmd_list);

	// both parts of the last tlas share the instance ids
	uint32_t get_instance_count() const { return static_cast<uint32_t>(m_instance_data_flat.size()); }
	// DrawDesc::draw_id of every instance in the last tlas
	const std::vector<uint32_t> &get_instance_draws() const { return m_instance_draws_flat; }
	// emissive instances in the last tlas that light other surfaces
	struct MeshLight
	{
		RtMeshLight data;
		BlasBuildDesc geometry;
		float scale;
		float fog_scale; // see RtLight
		bool only_fog; // not a light for other surfaces
	};
	const std::vector<MeshLight> &get_mesh_lights() const { return m_mesh_lights; }
	// the last tlas has rain in it
	bool has_rain() const { return m_has_rain; }
	// Tlas::glow has additive or unlit instances in it
	bool has_glow() const { return m_has_glow; }
	// the smoke in the last tlas, in the order in which the game draws it
	struct SmokeDraw
	{
		uint32_t instance_id;
		uint32_t index_count;
		uint32_t draw_order;
	};
	const std::vector<SmokeDraw> &get_smoke_draws() const { return m_smoke_draws; }
	// without them, the emissive instances are only visible
	void enable_mesh_lights(bool enable) { m_enable_mesh_lights = enable; }
	// leaves out the fog that the game draws in the cones of its lights
	void hide_fake_fog(bool hide) { m_hide_fake_fog = hide; }
	// adds the emissive instances that only shine on the fog to the mesh lights
	void enable_fog_lights(bool enable) { m_enable_fog_lights = enable; }
	// marks the instances of a draw in the next tlas, 0 for none
	void set_highlighted_draw(uint32_t draw_id) { m_highlighted_draw = draw_id; }
public:
	template<typename T>
	struct AttachmentT
	{
		struct Elem
		{
			T srv;
			uint32_t offset; // in elements
			uint32_t stride; // in bytes
			uint32_t fmt;

			bool operator == (const Elem& other) const
			{
				return
					srv == other.srv && // animated textures only change this
					offset == other.offset &&
					stride == other.stride &&
					fmt == other.fmt;
			}

			bool operator != (const Elem & other) const
			{
				return !(*this == other);
			}
		};
		std::vector<Elem> data;
	};

	struct RtInstance
	{
		DirectX::XMMATRIX transform;
		DirectX::XMMATRIX prev_transform;
		Material mtrl;
		uint32_t last_visible;
		uint32_t draw_id;
		uint32_t draw_order; // in the frame that it was last visible in
		// transform holds the wvp when the draw is recorded and is replaced by the world matrix in build_tlas
		bool transform_is_world = false;
		// prev_transform holds last frame's world matrix of this slot. false for new or reappearing slots.
		// slots follow the draw order, so this can belong to another instance. see match_instances
		bool has_prev_transform = false;
		// movement during the last frame, zero if unknown
		instance_matching::Position velocity;
	};

	struct GeometryState
	{
		uint32_t last_visible;
		uint32_t last_rebuild;
		bool needs_rebuild;
		bool dynamic;
		bool animated; // see DrawDesc
		uint32_t compaction_id; // 0 if the BLAS won't be compacted
	};

	using Attachment = AttachmentT<reshade::api::resource_view>;

	// moves BLASes of static meshes to memory of the right size. only call this in frames that are sent to the gpu
	void compact_blases(reshade::api::command_list *cmd_list);
	void prune_stale_geo();
	// finds last frame's world matrix for each instance of a mesh. m_prev_worlds is indexed like instances,
	// and holds null for instances that are not visible or that are new
	void match_instances(std::vector<RtInstance> &instances);
	Attachment build_attachment(reshade::api::command_list *cmd_list, std::span<AttachmentDesc> attachments, bool create_srv = true);
	bool attachment_is_dirty(const Attachment &stored, std::span<AttachmentDesc> attachments);

	std::vector<GeometryState> m_geo_state;
	std::vector<BlasBuildDesc> m_geometry;
	std::vector<reshade::api::buffer_range> m_bvhs; // in m_blas_pool
	BlasPool m_blas_pool;
	ScratchBuffer m_scratch_buffer;

	// the compacted size is only known after the gpu has built the BLAS
	struct SizeRequest
	{
		std::vector<uint32_t> ids; // compaction_id of the BLASes
		// of the command list that writes the sizes. ReShade owns the fence, the reference keeps it alive until it was checked
		ComPtr<ID3D12Fence> fence;
		uint64_t signal = 0;
	};
	// ReShade has 4 command lists in flight at most, so with one request for each, the oldest should always be done
	static constexpr uint32_t CompactionDelay = 4;
	static constexpr uint32_t MaxCompactions = 10; // per frame
	std::deque<uint32_t> m_compaction_queue; // compaction_id of new BLASes
	SizeRequest m_size_requests[CompactionDelay];
	scopedresource m_compacted_sizes; // written by the gpu, then copied to m_compacted_sizes_readback
	scopedresource m_compacted_sizes_readback; // MaxCompactions for each frame of the delay
	uint32_t m_next_size_request = 0; // the oldest one
	uint32_t m_next_compaction_id = 1;
	std::vector<std::vector<RtInstance>> m_instances;
	std::vector<Attachment> m_attachments;

	std::vector<reshade::api::rt_instance_desc> m_instances_flat;
	std::vector<reshade::api::rt_instance_desc> m_glow_instances_flat;
	std::vector<RtInstanceAttachElem> m_attachments_flat;
	std::vector<RtInstanceData> m_instance_data_flat;
	std::vector<uint32_t> m_instance_draws_flat;
	std::vector<MeshLight> m_mesh_lights;
	bool m_enable_mesh_lights = true;
	bool m_hide_fake_fog = false;
	bool m_enable_fog_lights = false;
	uint32_t m_highlighted_draw = 0;
	uint32_t m_draw_order = 0;
	bool m_has_rain = false;
	bool m_has_glow = false;
	std::vector<SmokeDraw> m_smoke_draws;
	std::unordered_map<uint64_t, uint32_t> m_per_frame_instance_counts;

	// scratch memory for match_instances
	instance_matching::Matcher m_matcher;
	std::vector<const DirectX::XMMATRIX *> m_match_candidates;
	std::vector<const DirectX::XMMATRIX *> m_prev_worlds;

	std::shared_mutex m_mutex;

	uint64_t m_current_draw_stream_hash = 0;
	uint32_t m_frame_id = 0;
	uint32_t m_prune_iter = 0;

	// buffer that the cpu fills every frame. the gpu can still be reading the data of the last frame while the next one
	// is written, so every frame in flight needs its own copy
	class FrameUploadBuffer
	{
	public:
		reshade::api::resource_view upload(reshade::api::device *device, const void *data, uint32_t count, uint32_t stride);
		void free();

	private:
		struct Copy
		{
			uint64_t size = 0; // in bytes
			scopedresource res;
			scopedresourceview srv;
		};

		// timing::flush keeps the cpu at most two frames ahead
		static constexpr uint32_t CopyCount = 3;

		Copy m_copies[CopyCount];
		uint32_t m_current = 0;
	};

	FrameUploadBuffer m_instance_data_buffer;
	FrameUploadBuffer m_attachment_data_buffer;
};
