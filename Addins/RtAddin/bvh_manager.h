#pragma once

#include <span>
#include <vector>
#include <unordered_map>
#include <shared_mutex>
#include <DirectXMath.h>
#include "raytracing.h"
#include "blas_pool.h"
#include "blas_queries.h"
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
	float cast_light = 0.0f; // see MaterialDef
	float roughness = 0.8f; // of the base if there is a clear coat
	float coat_roughness = 0.0f; // of the clear coat, 0 if there is none
	bool fixed_roughness = false; // the texture doesn't change the roughness
	float metalness = 0.0f;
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
	scopedresource build_tlas(DirectX::XMMATRIX *base_transform, reshade::api::command_list *cmd_list, reshade::api::command_queue *cmd_queue, uint32_t timer);
	reshade::api::resource_view build_attachments(reshade::api::command_list *cmd_list);
	reshade::api::resource_view build_instance_data(reshade::api::command_list *cmd_list);

	// after the command list of build_tlas was sent to the gpu
	void on_submit(reshade::api::command_queue *cmd_queue) { m_blas_queries.on_submit(cmd_queue); }
	// only affects new BLASes, so call destroy to build the others again
	void enable_compaction(bool enable) { m_enable_compaction = enable; }
	struct BlasStats
	{
		uint32_t count = 0;
		uint32_t compacted_count = 0;
		uint64_t memory = 0;
		uint64_t full_memory = 0; // without compaction
		uint64_t compacted_size = 0; // of the BLASes in the pool, without its unused parts
	};
	BlasStats get_blas_stats() const;
	const BlasQueries &get_blas_queries() const { return m_blas_queries; }
	// destroy keeps the queries, since the gpu can still be using them
	void destroy_queries(reshade::api::device *d) { m_blas_queries.destroy(d); }

	std::span<reshade::api::rt_instance_desc> get_instances() { return m_instances_flat; }
	// DrawDesc::draw_id of every instance in the last tlas
	const std::vector<uint32_t> &get_instance_draws() const { return m_instance_draws_flat; }
	// emissive instances in the last tlas that light other surfaces
	struct MeshLight
	{
		RtMeshLight data;
		BlasBuildDesc geometry;
		float scale;
	};
	const std::vector<MeshLight> &get_mesh_lights() const { return m_mesh_lights; }
	// without them, the emissive instances are only visible
	void enable_mesh_lights(bool enable) { m_enable_mesh_lights = enable; }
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
	};

	struct Blas
	{
		scopedresource buffer; // as big as the build could get, freed when the BLAS is compacted
		BlasPool::Allocation compacted;
		uint64_t full_size = 0;
		uint32_t id = 0; // changes with every build
		bool allow_compaction = false;
		bool size_requested = false;

		reshade::api::buffer_range range() { return compacted ? compacted.range() : reshade::api::buffer_range{ .buffer = buffer.handle() }; }
	};

	using Attachment = AttachmentT<reshade::api::resource_view>;

	Blas build_blas(const DrawDesc &desc);
	void free_blas(Blas &blas);
	// moves the BLASes that stopped changing to memory of the right size
	void compact_blases(reshade::api::command_list *cmd_list, reshade::api::command_queue *cmd_queue);
	void prune_stale_geo();
	// finds last frame's world matrix for each instance of a mesh. m_prev_worlds is indexed like instances,
	// and holds null for instances that are not visible or that are new
	void match_instances(std::vector<RtInstance> &instances);
	Attachment build_attachment(reshade::api::command_list *cmd_list, std::span<AttachmentDesc> attachments, bool create_srv = true);
	bool attachment_is_dirty(const Attachment &stored, std::span<AttachmentDesc> attachments);

	std::vector<GeometryState> m_geo_state;
	std::vector<BlasBuildDesc> m_geometry;
	std::vector<Blas> m_bvhs;
	std::vector<std::vector<RtInstance>> m_instances;
	std::vector<Attachment> m_attachments;

	std::vector<reshade::api::rt_instance_desc> m_instances_flat;
	std::vector<RtInstanceAttachElem> m_attachments_flat;
	std::vector<RtInstanceData> m_instance_data_flat;
	std::vector<uint32_t> m_instance_draws_flat;
	std::vector<MeshLight> m_mesh_lights;
	bool m_enable_mesh_lights = true;
	uint32_t m_highlighted_draw = 0;
	std::unordered_map<uint64_t, uint32_t> m_per_frame_instance_counts;

	// scratch memory for match_instances
	instance_matching::Matcher m_matcher;
	std::vector<const DirectX::XMMATRIX *> m_match_candidates;
	std::vector<const DirectX::XMMATRIX *> m_prev_worlds;

	BlasPool m_blas_pool;
	BlasQueries m_blas_queries;
	std::unordered_map<uint32_t, uint64_t> m_compacted_sizes; // by Blas::id, only used in compact_blases
	uint32_t m_next_blas_id = 0;
	bool m_enable_compaction = true;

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
