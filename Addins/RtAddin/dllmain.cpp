// dllmain.cpp : Defines the entry point for the DLL application
#include <imgui/imgui.h>
#include <reshade.hpp>
#include <reshade_user_vertices.hpp>
#include "state_tracking.hpp"
#include <scope_guard/scope_guard.h>

// std
#include <assert.h>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <shared_mutex>
#include <unordered_set>
#include <vector>
#include <span>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include "psapi.h"

// dx12
#include <d3d12.h>
#include <d3d9on12.h>
#include "dxhelpers.h"

extern "C" { __declspec(dllexport) extern const UINT D3D12SDKVersion = D3D12_SDK_VERSION; }

extern "C" { __declspec(dllexport) extern const char *D3D12SDKPath = ".\\D3D12\\"; }

//ray tracing includes
#include "raytracing.h"
#include "bvh_manager.h"
#include "Shaders/RtShared.h"
#include "content_hash.h"
#include "level_detection.h"
#include "game_car.h"
#include "lightdb.h"
#include "scene_lights.h"
#include "light_tiles.h"
#include "light_triangles.h"
#include "light_fog.h"
#include "sky.h"
#include "skinning.h"
#include "hash.h"
#include "camera.h"
#include "camera_keyframes.h"
#include "shader_constants.h"
#include "game_material.h"
#include "game_material_table.h"
#include "game_view.h"
#include "game_weather.h"
#include "rain_cover.h"
#include "timing.h"
#include "sample_gen.h"
#include "profiling.h"
#include "materialdb.h"
#include "material_editor.h"
#include "temporal_denoiser.h"
#include "nrd_denoiser.h"

#define INCLUDE_RT_SHADERS 0
#if INCLUDE_RT_SHADERS
#include "CompiledShaders/Raytracing_inline.hlsl.h"
#endif
#include "CompiledShaders/Raytracing_blit_vs.hlsl.h"
#include "CompiledShaders/Raytracing_blit_ps.hlsl.h"

using namespace reshade::api;
using namespace DirectX;

namespace math
{
	constexpr float DegToRad = XM_PI / 180.0f;
	constexpr float RadToDeg = 180.0f / XM_PI;
}

namespace
{
	struct MapRegion
	{
		struct Buffer {
			void *data;
			void *dst_data;
			uint64_t offset;
			uint64_t size;
			map_access flags;
		};

		struct Texture {
			uint32_t subresource;
			subresource_box box;
			subresource_data data;
		};

		Buffer buffer;
		Texture texture;
	};

	struct StreamInfo
	{
		struct stream
		{
			uint32_t index = 0;
			uint32_t offset = 0;
			uint32_t stride = 0;
			format format = format::unknown;
		};

		stream pos;
		stream normal;
		stream color;
		stream uv;
		// only characters have these
		stream bone_weights;
		stream bone_indices;
	};

	struct StreamData
	{
		struct stream
		{
			resource res = {};
			uint32_t offset = 0;
			uint32_t elem_offset = 0;
			uint32_t stride = 0;
			uint64_t size_bytes = 0;
			format fmt = format::unknown;
		};

		stream index;
		stream pos;
		stream normal;
		stream color;
		stream mtrl;
		stream uv;
		stream bone_weights;
		stream bone_indices;
	};

	struct TextureBindings
	{
		resource slots[4];
		void clear()
		{
			for (auto &res : slots)
				res.handle = 0;
		}
	};

	// wrapper for updatable buffers. the game can fill the same one several times in a frame and draw it each time, like the rain, smoke
	// and sparks. the gpu only reads them at the end of the frame, so once a map_discard comes along, each new content gets its own copy
	struct DynamicResource
	{
		// copies that the last frames used can still be read by the gpu
		static constexpr uint32_t FramesInFlight = 4;
		static constexpr size_t MaxCopies = 128;

		struct Copy
		{
			scopedresource res;
			scopedresourceview view;
			uint32_t last_used = 0; // frame in which the next copy replaced it
			bool was_used = false;
		};

		std::vector<Copy> copies; // a ring, so the one after the current one is the oldest
		resource_desc desc;
		resource_view_desc view_desc;
		device *dev = nullptr;
		size_t current = 0;
		bool is_dynamic = false;

		DynamicResource() = default;

		DynamicResource(device* _dev, resource _res, const resource_desc& _desc, resource_view _view, const resource_view_desc& _view_desc)
		{
			copies.push_back({ .res = scopedresource(_dev, _res), .view = scopedresourceview(_dev, _view) });
			desc = _desc;
			view_desc = _view_desc;
			dev = _dev;
		}

		void set_dynamic()
		{
			// only supported by buffers
			assert(desc.type == resource_type::buffer);
			is_dynamic = true;
		}

		// the copy that an update writes to. it is the current one from then on
		resource get_map_resource(uint32_t frame, bool new_content)
		{
			if (is_dynamic && new_content)
			{
				copies[current].last_used = frame;
				copies[current].was_used = true;

				size_t next = (current + 1) % copies.size();
				const bool in_use = copies[next].was_used && frame - copies[next].last_used < FramesInFlight;
				if (in_use && copies.size() < MaxCopies)
				{
					resource d3d12res;
					ThrowIfFailed(dev->create_resource(desc, nullptr, resource_usage::cpu_access, &d3d12res));

					resource_view srv{};
					ThrowIfFailed(dev->create_resource_view(d3d12res, resource_usage::shader_resource, view_desc, &srv));

					next = current + 1;
					copies.insert(copies.begin() + next, Copy{ .res = scopedresource(dev, d3d12res), .view = scopedresourceview(dev, srv) });
				}
				current = next;
			}

			return copies[current].res.handle();
		}

		resource handle()
		{
			return copies.empty() ? resource{} : copies[current].res.handle();
		}

		resource_view srv()
		{
			return copies.empty() ? resource_view{} : copies[current].view.handle();
		}

		void destroy(bvh_manager& bvh)
		{
			for (Copy &copy : copies)
			{
				bvh.on_resource_destroy(copy.view.handle());
				copy.res.free();
				copy.view.free();
			}
			copies.clear();
			current = 0;
		}
	};

	struct FrameState
	{
		TextureBindings bindings;
		StreamData stream_data;
		Material mtrl;
		mtrldb::MaterialConstants mtrl_constants; // only filled in if needs_draw_key_field(MatchField_constants)
		bool has_mtrl_constants = false;
		game_material::Metal metal;
		XMMATRIX wvp = XMMatrixIdentity();

		pipeline vs = {};
		pipeline ps = {};
		pipeline il = {};
		resource_view rtv = {};
		resource_desc rtv_desc = {};
		resource reflection_texture = {};

		uint32_t draw_count = 0;
		uint32_t width;
		uint32_t height;

		blend_factor dst_blend = blend_factor::zero;
		bool blend_enable = false;
		bool alpha_test_enable = false;
		bool null_shader_has_been_bound = false;
		bool static_geo_shader_is_bound = false;
		bool got_viewproj = false;
		bool rtv_is_main_backbuffer = false;
		bool have_rendered_this_frame = false;
		bool rtv_is_2d_texture = false;
		bool ui_has_started = false;

		void reset()
		{
			bindings.clear();
			*this = {};
		}
	};

	std::shared_mutex s_mutex;
	std::unordered_set<uint64_t> s_backbuffers;
	std::unordered_map<uint64_t, resource_desc> s_resources;
	std::unordered_map<uint64_t, DynamicResource> s_shadow_resources;
	std::unordered_map<uint64_t, MapRegion> s_mapped_resources;
	std::unordered_set<uint64_t> s_dynamic_resources;
	std::unordered_map<uint64_t, StreamInfo> s_inputLayoutPipelines;
	bvh_manager::Tlas s_tlas;
	resource_view s_attachments_srv;
	resource_view s_instance_data_srv;
	scopedresource s_samples_buffer;
	scopedresourceview s_samples_srv;
	pipeline_layout s_pipeline_layout;
	pipeline s_pipeline;
	pipeline s_rain_pipeline;
	pipeline s_glow_pipeline;
	pipeline s_smoke_pipeline;
	pipeline s_smoke_light_pipeline;

	pipeline_layout s_blit_layout;
	pipeline s_blit_pipeline;

	scopedresource s_output;
	scopedresourceview s_output_uav, s_output_srv, s_output_rtv;

	// one float4 for each index of the smoke, see Smoke.hlsl
	constexpr uint32_t MaxSmokeIndices = 6 * 4096;
	scopedresource s_smoke_light;
	scopedresourceview s_smoke_light_uav;

	// textures for the path tracer outputs, bound from u1 in this order. they only exist while something needs them
	constexpr format s_trace_output_formats[] = {
		format::r16g16b16a16_float,	// TraceOutput_Diffuse
		format::r16g16b16a16_float,	// TraceOutput_Specular
		format::r10g10b10a2_unorm,	// TraceOutput_NormalRoughness
		format::r8g8b8a8_unorm,		// TraceOutput_BaseColorMetalness
		format::r11g11b10_float,	// TraceOutput_Emission
		format::r16g16b16a16_float,	// TraceOutput_Motion
		format::r32_float,			// TraceOutput_HitDistance
		format::r16g16b16a16_float,	// TraceOutput_ReflectionMotion
	};
	static_assert(ARRAYSIZE(s_trace_output_formats) == TraceOutput_Count);
	scopedresource s_trace_outputs[TraceOutput_Count];
	scopedresourceview s_trace_output_uavs[TraceOutput_Count];
	scopedresourceview s_trace_output_srvs[TraceOutput_Count];

	TemporalDenoiser s_temporal_denoiser;
	NrdDenoiser s_reblur_denoiser(NrdDenoiser::Method::Reblur);
	NrdDenoiser s_relax_denoiser(NrdDenoiser::Method::Relax);
	Denoiser *const s_denoisers[] = {
		nullptr, // shows the noisy image
		&s_temporal_denoiser,
		&s_reblur_denoiser,
		&s_relax_denoiser,
	};
	int s_ui_denoiser = 3; // index into s_denoisers
	bool s_denoiser_has_history = false; // false if the selected denoiser didn't run last frame, or has to restart
	uint32_t s_width = 0, s_height = 0;

	FrameState s_frame_state;
	MaterialEditor s_material_editor;
	resource s_spec_cube_resource = { 0 };
	sampler s_texture_sampler = {}; // trilinear, wraps

	scopedresource s_empty_buffer;
	scopedresourceview s_empty_srv;

	device *s_d3d12device = nullptr;
	command_list *s_d3d12cmdlist = nullptr;
	command_queue *s_d3d12cmdqueue = nullptr;

	float s_ui_fov = 60.0f;
	float s_ui_sky_color[3] = { 0.05f, 0.05f, 0.045f }; // linear. the unlit parts of the game are dark and slightly warm
	float s_ui_bounce_boost = 0.0f; // 0 is physically correct
	bool s_ui_sky_tint = true;
	bool s_ui_animate_characters = true;
	bool s_ui_game_wetness = true;
	float s_ui_wetness = 0.0f; // instead of the one of the game
	bool s_ui_force_rain = false;
	bool s_ui_dry_under_roofs = true;
	float s_ui_sky_brightness = 1.0f; // of the sky that the game draws, the color is for levels without one
	float s_ui_max_t = 10000.0f; // buildings at the skyline of the city are up to 7000 away
	int s_ui_drawCallBegin = 0;
	int s_ui_drawCallEnd = 4095;
	int s_ui_pathtrace_path_count = 3;
	int s_ui_pathtrace_iter_count = 2;
	int s_ui_show_debug = 0;
	bool s_ui_write_all_outputs = false; // to test and time the path tracer outputs without a denoiser
	int s_ui_debug_channel = 4;
	bool s_ui_use_game_camera = true;
	bool s_ui_show_rt = false;
	bool s_ui_transparent_enable = true;
	bool s_ui_enable = true;
	bool s_ui_pause = false;
	bool s_ui_render_before_ui = true;
	bool s_ui_furnace = false;
	bool s_ui_local_lights = true;
	bool s_ui_level_lamps = true;
	bool s_ui_random_lights = true;
	bool s_ui_light_ranges = true; // only for random lights
	bool s_ui_light_tiles = true; // same
	bool s_ui_fog = true; // see "fog" in lightdb.json
	bool s_ui_fog_shadows = true;
	bool s_ui_fog_half_size = true;
	bool s_reload_shaders = false; // set by the overlay, for the start of the next frame
	float s_ui_unseen_light_weight = 0.03f; // only for light tiles
	int s_ui_light_candidates = 4;
	float s_ui_dim_light = 0.02f; // on the screen, where 1 is white
	float s_ui_local_light_brightness = 1.0f;
	float s_ui_exposure = 0.0f; // in stops
	bool s_ui_tone_map = true;

	uint32_t s_mouse_x = 0;
	uint32_t s_mouse_y = 0;
	bool s_ctrl_down = false;

	const uint64_t StaticGeoVsHash = 18047787432603860385;
	std::unordered_set<uint64_t> s_static_geo_vs_pipelines;
	std::unordered_map<uint64_t, uint64_t> s_vs_hash_map;
	std::unordered_map<uint64_t, uint64_t> s_ps_hash_map;

	// where a vertex shader of the game has the constants that depend on the camera
	struct CameraRegisters
	{
		int wvp = shader_constants::NotFound;
		int world_view = shader_constants::NotFound;
		int eye_pos = shader_constants::NotFound; // in object space
	};
	std::unordered_map<uint64_t, CameraRegisters> s_vs_camera_registers;

	std::unordered_map<uint64_t, int> s_vs_fog_registers; // of FogValue
	std::unordered_map<uint64_t, int> s_vs_bone_registers; // of BlendMatrices, only for the shaders that have them
	bool s_fog_enable = false;
	XMFLOAT4 s_fog_color = {}; // srgb

	// the vertex shader constants as the game set them
	constexpr uint32_t VsConstantCount = 256;
	XMFLOAT4 s_vs_constants[VsConstantCount] = {};

	// same for the pixel shaders. the ones that we read only use the first few
	constexpr uint32_t PsConstantCount = 8;
	XMFLOAT4 s_ps_constants[PsConstantCount] = {};

	// ranges of vertex shader constants that have the debug camera in them right now
	struct ConstantRange
	{
		uint32_t first;
		uint32_t count;
	};
	std::vector<ConstantRange> s_changed_vs_constants;
	std::unordered_map<uint64_t, ContentHash> s_content_hashes; // of buffers and textures

	// the passes of the color filter that the game puts over its picture, in this order
	const uint64_t FilterGainPsHash = 0x51d216d27ce734f2;
	const uint64_t FilterTintPsHash = 0xd77f94c1b3976135;
	const uint64_t FilterDesaturatePsHash = 0x3ccf6fd99538d3eb;

	const uint64_t LampGlowTextureHash = 0xd6af9256aee29f81; // of car lamps and street lamps

	const uint64_t SkyFadePsHash = 0xc2bfd30c18caca18; // from one sky texture to another

	const uint64_t UiVsHash = 9844442386646808009;
	const uint64_t UiPsHash = 15657049591930699901;
	std::unordered_set<uint64_t> s_ui_pipelines;

	bvh_manager s_bvh_manager;
	SceneLights s_lights;
	LightTiles s_light_tiles;
	LightTriangles s_light_triangles;
	LightFog s_light_fog;
	Sky s_sky;
	Skinning s_skinning;
	GameCamera s_game_camera;
	game_car::Place s_player_car; // only valid if there is one
	game_weather::Weather s_weather; // of the current frame
	std::vector<rain_cover::Zone> s_covered_places; // of the level
	std::unordered_map<uint64_t, std::vector<rain_cover::Run>> s_rain_runs; // by the contents of the mesh
	bool s_has_player_car = false;
	FpsCamera s_camera;
	CameraKeyframes s_keyframes;
	uint32_t s_frame_id = 0;
	uint32_t s_rt_timer = 0;
	uint32_t s_light_triangles_timer = 0;
	uint32_t s_sky_timer = 0;
	uint32_t s_denoiser_timer = 0;
	uint32_t s_fog_timer = 0;
	uint32_t s_rain_timer = 0;
	uint32_t s_glow_timer = 0;
	uint32_t s_animation_timer = 0;
	uint32_t s_smoke_timer = 0;
	uint32_t s_smoke_light_timer = 0;

	bool s_d3d_debug_enabled = false;
}

struct __declspec(uuid("7251932A-ADAF-4DFC-B5CB-9A4E8CD5D6EB")) device_data
{
	effect_runtime *main_runtime = nullptr;
	uint32_t offset_from_last_pass = 0;
	uint32_t last_render_pass_count = 1;
	uint32_t current_render_pass_count = 0;
};

bvh_manager::AttachmentDesc get_attach_desc(const StreamData::stream &stream, uint32_t count, uint32_t offset, bool is_raw)
{
	const resource_view srv = stream.res.handle == 0 ? resource_view{} : s_shadow_resources[stream.res.handle].srv();
	return
	{
		.srv = srv,
		.type = resource_type::buffer,
		.offset = srv == 0 ? 0 : (stream.offset + (offset * stream.stride)) / stream.stride,
		.elem_offset = stream.elem_offset,
		.stride = stream.stride,
		.fmt = stream.fmt,
		.view_as_raw = is_raw,
	};
}

StreamData::stream get_stream_data(
	command_list *cmd_list,
	const StreamInfo::stream &info,
	const resource *buffers,
	const uint64_t *offsets,
	const uint32_t *strides,
	uint32_t first,
	uint32_t count)
{
	if (info.format == format::unknown || !(first <= info.index && count > (info.index - first)))
	{
		return {};
	}

	resource res = buffers[info.index];
	resource_desc desc = cmd_list->get_device()->get_resource_desc(res);
	return
	{
		.res = res,
		.offset = (uint32_t)offsets[info.index],
		.elem_offset = info.offset,
		.stride = strides[info.index],
		.size_bytes = desc.buffer.size,
		.fmt = info.format,
	};

}

static uint64_t find_hash(const std::unordered_map<uint64_t, uint64_t> &hashes, uint64_t handle)
{
	const auto iter = hashes.find(handle);
	return iter != hashes.end() ? iter->second : 0;
}

static uint64_t find_content_hash(uint64_t handle)
{
	const auto iter = s_content_hashes.find(handle);
	return iter != s_content_hashes.end() ? iter->second.get() : 0;
}

// true if the field of the DrawKey has to be filled in. the others are left at 0 to save time
static bool needs_draw_key_field(mtrldb::MatchField field)
{
	return ((mtrldb::get_used_fields() | lightdb::get_used_fields()) & field) != 0 || s_material_editor.is_open();
}

static mtrldb::DrawKey get_draw_key(const FrameState &frame, uint64_t albedo_texture, uint32_t index_count, uint32_t index_offset)
{
	return {
		.vs = find_hash(s_vs_hash_map, frame.vs.handle),
		.ps = find_hash(s_ps_hash_map, frame.ps.handle),
		.vb = find_content_hash(frame.stream_data.pos.res.handle),
		.ib = find_content_hash(frame.stream_data.index.res.handle),
		.texture = needs_draw_key_field(mtrldb::MatchField_texture) ? find_content_hash(albedo_texture) : 0,
		.constants = frame.has_mtrl_constants ? hash::hash(&frame.mtrl_constants, sizeof(frame.mtrl_constants)) : 0,
		.index_offset = index_offset,
		.index_count = index_count,
	};
}

// the game draws the sky as domes around its camera. nothing else has its origin there. they are 3.5 cm off in the bumper and
// hood cameras
static bool is_sky(const XMMATRIX &wvp)
{
	// z is the near plane
	const XMVECTOR origin = XMVectorSet(XMVectorGetW(wvp.r[0]), XMVectorGetW(wvp.r[1]), XMVectorGetW(wvp.r[3]), 0.0f);
	// 2d draws have no perspective, so w doesn't depend on the position
	const bool has_perspective = XMVectorGetX(XMVector3Length(wvp.r[3])) > 0.5f;
	return has_perspective && XMVectorGetX(XMVector3Length(origin)) < 0.1f;
}

// the fog that the vertex shaders of the game add, which makes the sky hazy
static void add_sky_fog(SkyConstants &sky)
{
	const auto iter = s_vs_fog_registers.find(s_frame_state.vs.handle);
	if (!s_fog_enable || iter == s_vs_fog_registers.end() || iter->second == shader_constants::NotFound)
		return;

	// x is where the fog ends, y the inverse of its length and z what is always visible. the sky is far behind the end
	const float distance = 9700.0f;
	const XMFLOAT4 &fog = s_vs_constants[iter->second];
	const float visible = std::clamp((fog.x - distance) * fog.y, std::clamp(fog.z, 0.0f, 1.0f), 1.0f);
	sky.fogAmount = roundf((1.0f - visible) * 255.0f) / 255.0f; // tiny changes shouldn't draw the sky again
	sky.fogColor = { s_fog_color.x, s_fog_color.y, s_fog_color.z };
}

static Sky::Dome get_sky_dome(command_list *cmd_list, std::span<bvh_manager::AttachmentDesc> attachments, uint32_t index_count, uint64_t texture)
{
	Sky::Dome dome;

	// both have the same order
	RtInstanceAttachElem elems[sizeof(RtInstanceAttachments) / sizeof(RtInstanceAttachElem)];
	assert(attachments.size() == ARRAYSIZE(elems));
	const bvh_manager::Attachment attachment = s_bvh_manager.build_attachment(cmd_list, attachments);
	for (size_t i = 0; i < ARRAYSIZE(elems); i++)
	{
		const auto &elem = attachment.data[i];
		elems[i] = {
			.id = elem.srv.handle != 0 ? s_d3d12device->get_resource_view_descriptor_index(elem.srv) : 0x7FFFFFFF,
			.offset = elem.offset,
			.stride = elem.stride,
			.format = elem.fmt,
		};
	}
	memcpy(&dome.data.attachments, elems, sizeof(elems));

	dome.data.triangleCount = index_count / 3;
	if (s_frame_state.blend_enable)
		dome.data.blend = s_frame_state.dst_blend == blend_factor::one ? SkyBlend_Additive : SkyBlend_Alpha;

	const uint64_t fade_texture = s_frame_state.bindings.slots[1].handle;
	dome.data.fadeTexture = SKY_NO_TEXTURE;
	if (find_hash(s_ps_hash_map, s_frame_state.ps.handle) == SkyFadePsHash && fade_texture != 0)
	{
		dome.data.fadeTexture = s_d3d12device->get_resource_view_descriptor_index(s_shadow_resources[fade_texture].srv());
		dome.data.fadeWeight = roundf(std::clamp(s_ps_constants[0].x, 0.0f, 1.0f) * 255.0f) / 255.0f;
	}
	if (s_ui_sky_tint)
		add_sky_fog(dome.data);

	const uint64_t hashes[] = {
		find_content_hash(texture),
		dome.data.fadeTexture != SKY_NO_TEXTURE ? find_content_hash(fade_texture) : 0,
		find_content_hash(s_frame_state.stream_data.pos.res.handle),
		find_content_hash(s_frame_state.stream_data.index.res.handle),
	};
	dome.content_hash = hash::hash(hashes, sizeof(hashes));
	return dome;
}

// sets everything that comes from the material db
static float get_wetness()
{
	if (!s_weather.is_driving)
		return 0.0f;
	return s_ui_game_wetness ? s_weather.wetness : s_ui_wetness;
}

static bool changes_in_rain(const mtrldb::DrawKey &key)
{
	const mtrldb::MaterialDef *material = mtrldb::find_material(key);
	return material && material->type == Material_Standard && material->wet_roughness != material->dry_roughness;
}

// 3 vertices for each triangle, or empty if they can't be read
static std::vector<rain_cover::Vec3> read_triangles(const BlasBuildDesc &desc, const StreamData::stream &pos, uint32_t index_stride)
{
	// the copies of the buffers are in upload heaps. reading those is slow, but it only happens once for each mesh
	std::vector<uint32_t> indices(desc.ib.count);
	void *ptr = nullptr;
	if (indices.empty() || !s_d3d12device->map_buffer_region({ desc.ib.res }, desc.ib.offset, uint64_t(desc.ib.count) * index_stride, map_access::read_only, &ptr))
		return {};
	for (uint32_t i = 0; i < desc.ib.count; i++)
		indices[i] = index_stride == 2 ? static_cast<const uint16_t *>(ptr)[i] : static_cast<const uint32_t *>(ptr)[i];
	s_d3d12device->unmap_buffer_region({ desc.ib.res });

	const uint64_t offset = uint64_t(desc.vb.offset) + pos.elem_offset;
	const uint64_t used_size = uint64_t(*std::max_element(indices.begin(), indices.end())) * desc.vb.stride + sizeof(rain_cover::Vec3);
	if (offset + used_size > pos.size_bytes || !s_d3d12device->map_buffer_region({ desc.vb.res }, offset, used_size, map_access::read_only, &ptr))
		return {};
	std::vector<rain_cover::Vec3> vertices(indices.size());
	for (size_t i = 0; i < indices.size(); i++)
		memcpy(&vertices[i], static_cast<const uint8_t *>(ptr) + size_t(indices[i]) * desc.vb.stride, sizeof(vertices[i]));
	s_d3d12device->unmap_buffer_region({ desc.vb.res });
	return vertices;
}

// null if the whole draw is equally wet, and in the open. the vertices of the roads are in the space of the world
static const std::vector<rain_cover::Run> *find_rain_runs(const mtrldb::DrawKey &key, const BlasBuildDesc &desc, const StreamData::stream &pos, uint32_t index_stride)
{
	if (!s_ui_dry_under_roofs || s_covered_places.empty() || get_wetness() <= 0.0f || pos.fmt != format::r32g32b32_float || !changes_in_rain(key))
		return nullptr;
	// the buffers don't have all of their data yet
	if (key.vb == 0 || key.ib == 0)
		return nullptr;

	const uint64_t id[] = { key.vb, key.ib, desc.vb.offset, desc.ib.offset, desc.ib.count };
	const uint64_t hash = hash::hash(id, sizeof(id));
	auto runs = s_rain_runs.find(hash);
	if (runs == s_rain_runs.end())
		runs = s_rain_runs.emplace(hash, rain_cover::split_mesh(s_covered_places, read_triangles(desc, pos, index_stride))).first;

	const bool in_the_open = runs->second.empty() || (runs->second.size() == 1 && runs->second[0].sky_visibility == 1.0f);
	return in_the_open ? nullptr : &runs->second;
}

// sky_visibility is how much of the rain gets there, 0 to 1
static void apply_material_db(const FrameState &frame, const mtrldb::DrawKey &key, Material &mtrl, float sky_visibility = 1.0f)
{
	const mtrldb::MaterialDef *material = mtrldb::find_material(key);
	if (!material)
	{
		mtrl.type = frame.blend_enable && frame.dst_blend == blend_factor::one ? Material_Standard_Additive : Material_Standard;
		return;
	}

	// auto detect headlights and glass based on blend states
	// this works well for a large portion of cars.
	// otherwise I'll need to tag every piece of headlight geo
	if (material->glass_from_blend && frame.blend_enable)
	{
		const game_material_table::Material *game_material = frame.has_mtrl_constants ? game_material_table::find_material(frame.mtrl_constants) : nullptr;
		if (frame.dst_blend == blend_factor::one)
			mtrl.type = Material_Headlight;
		else if (game_material && game_material->is_decal)
			mtrl.type = Material_Standard; // glass has a surface wherever its opacity isn't 0, which would fill in lettering
		else
			mtrl.type = Material_Glass;
		return;
	}

	// some body paints have the same kind of constants as metals, but the game only alpha tests the parts with the texture of
	// the wheel (rim, bolts, tire, brakes), and never the body. if the entry is a metal already, only the values are needed
	const bool can_be_metal = frame.alpha_test_enable || material->metalness >= 1.0f;
	if (material->detect_metal && can_be_metal && !frame.blend_enable && frame.metal.is_metal)
	{
		mtrl.type = Material_Standard;
		mtrl.metalness = 1.0f;
		mtrl.roughness = frame.metal.roughness;
		mtrl.coat_roughness = frame.metal.coat_roughness;
		mtrl.fixed_roughness = true; // the texture has a cutout in its alpha, not a gloss map
		return;
	}

	mtrl.type = material->type;
	mtrl.metalness = material->metalness;
	mtrl.coat_roughness = material->coat_roughness;
	mtrl.emissive = XMVectorSetW(mtrl.emissive, material->emission);
	// how it looks is relative to white, but its light is not
	mtrl.cast_light = material->emission > 0.0f ? material->luminance / (lightdb::get_white_luminance() * material->emission) : 0.0f;
	mtrl.brake_light = material->brake_light;
	mtrl.is_fake_fog = material->is_fake_fog;
	mtrl.height_fog = material->height_fog;
	if (material->type == Material_Rain || material->type == Material_Smoke)
		mtrl.diffuse = XMVectorSetW(mtrl.diffuse, XMVectorGetW(mtrl.diffuse) * material->opacity);
	if (material->roughness)
	{
		mtrl.roughness = *material->roughness;
		mtrl.fixed_roughness = true;
	}
	// the floors of the menu and the garages have the same shaders as the roads, but no weather
	if (material->type == Material_Standard && s_weather.is_driving)
	{
		// water fills the bumps of the surface
		const float wetness = get_wetness() * sky_visibility;
		mtrl.roughness *= std::lerp(material->dry_roughness, material->wet_roughness, wetness);
	}
	if (material->paint_coat_roughness > 0.0f && frame.has_mtrl_constants)
	{
		const game_material_table::Material *game_material = game_material_table::find_material(frame.mtrl_constants);
		if (game_material && game_material->is_paint)
		{
			// the metal flakes. the texture has the strength of the reflections in its alpha, not a gloss map
			mtrl.roughness = game_material->roughness;
			mtrl.fixed_roughness = true;
			mtrl.coat_roughness = std::min(material->paint_coat_roughness * game_material->coat_scale, 1.0f);
		}
	}
}

static void clear_bvhs()
{
	s_bvh_manager.destroy();
}

static bool filter_command()
{
	// add 1 for the filter because the draw call index is only incremented on the draw
	// so all the bound state is 1 behind
	const int drawId = s_frame_state.draw_count;
	return !s_ui_enable || !(drawId >= (s_ui_drawCallBegin) && drawId <= s_ui_drawCallEnd);
}

static void on_init_swapchain(swapchain *swapchain)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	const device_api api = swapchain->get_device()->get_api();

	for (uint32_t i = 0; i < swapchain->get_back_buffer_count(); ++i)
	{
		const resource buffer = swapchain->get_back_buffer(i);

		s_backbuffers.emplace(buffer.handle);
	}
}

static pipeline load_compute_pipeline(pipeline_layout layout, const char *file_name)
{
	std::ifstream file(file_name, std::ios::binary);
	const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

	shader_desc shader = {
		.code = code.data(),
		.code_size = code.size(),
	};
	const pipeline_subobject object = {
		.type = pipeline_subobject_type::compute_shader,
		.count = 1,
		.data = &shader,
	};

	pipeline result;
	ThrowIfFailed(s_d3d12device->create_pipeline(layout, 1, &object, &result));
	return result;
}

// see Smoke.hlsl. blends over the image like the game does
static pipeline load_smoke_pipeline(pipeline_layout layout)
{
	std::ifstream vs_file("Shaders/Smoke_vs.cso", std::ios::binary);
	const std::vector<char> vs_code((std::istreambuf_iterator<char>(vs_file)), std::istreambuf_iterator<char>());
	std::ifstream ps_file("Shaders/Smoke_ps.cso", std::ios::binary);
	const std::vector<char> ps_code((std::istreambuf_iterator<char>(ps_file)), std::istreambuf_iterator<char>());

	shader_desc vs_desc = {
		.code = vs_code.data(),
		.code_size = vs_code.size(),
	};
	shader_desc ps_desc = {
		.code = ps_code.data(),
		.code_size = ps_code.size(),
	};
	format fmt = format::r16g16b16a16_float;
	rasterizer_desc raster = {
		.cull_mode = cull_mode::none,
	};
	depth_stencil_desc ds = {
		.depth_enable = false
	};
	blend_desc blend = {};
	blend.blend_enable[0] = true;
	blend.source_color_blend_factor[0] = blend_factor::source_alpha;
	blend.dest_color_blend_factor[0] = blend_factor::one_minus_source_alpha;
	// keep the alpha of the image
	blend.source_alpha_blend_factor[0] = blend_factor::zero;
	blend.dest_alpha_blend_factor[0] = blend_factor::one;

	const pipeline_subobject objects[] = {
		{ pipeline_subobject_type::vertex_shader, 1, &vs_desc },
		{ pipeline_subobject_type::pixel_shader, 1, &ps_desc },
		{ pipeline_subobject_type::render_target_formats, 1, &fmt },
		{ pipeline_subobject_type::rasterizer_state, 1, &raster },
		{ pipeline_subobject_type::depth_stencil_state, 1, &ds },
		{ pipeline_subobject_type::blend_state, 1, &blend },
	};

	pipeline result;
	ThrowIfFailed(s_d3d12device->create_pipeline(layout, ARRAYSIZE(objects), objects, &result));
	return result;
}

static void load_rt_pipeline()
{
#if INCLUDE_RT_SHADERS == 0
	// see RANDOM_LIGHTS in SceneLights.h
	const char *file_name = s_ui_random_lights ? "Shaders/Raytracing_inline.cso" : "Shaders/Raytracing_inline_estimate.cso";
	std::ifstream t(file_name, std::ios::binary);

	t.seekg(0, std::ios::end);
	size_t size = (size_t)t.tellg();
	t.seekg(0);

	std::vector<char> buffer(size, 0);
	t.read(buffer.data(), size);
	t.close();

	shader_desc shader_desc = {
			.code = buffer.data(),
			.code_size = buffer.size(),
	};
	pipeline_subobject objects[] = {
		{
			.type = pipeline_subobject_type::compute_shader,
			.count = 1,
			.data = &shader_desc,
		}
	};
#else
	shader_desc shader_desc = {
			.code = g_pRaytracing_inline,
			.code_size = ARRAYSIZE(g_pRaytracing_inline)
	};
	pipeline_subobject objects[] = {
		{
			.type = pipeline_subobject_type::compute_shader,
			.count = 1,
			.data = &shader_desc,
		}
	};
#endif

	pipeline_layout_param params[] = {
			pipeline_layout_param(descriptor_range{.binding = 0, .dx_register_space = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::sampler}),
			pipeline_layout_param(descriptor_range{.binding = 0, .dx_register_space = 0, .count = 2, .visibility = shader_stage::compute, .type = descriptor_type::acceleration_structure}),
			pipeline_layout_param(descriptor_range{.binding = 0, .dx_register_space = 1, .count = 10, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view}),
			pipeline_layout_param(descriptor_range{.binding = 0, .count = 2 + TraceOutput_Count, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view}),
			pipeline_layout_param(constant_range{.binding = 0, .count = sizeof(RtConstants) / sizeof(int), .visibility = shader_stage::compute}),
	};

	pipeline_layout _layout;
	pipeline _pipeline;
	ThrowIfFailed(s_d3d12device->create_pipeline_layout(ARRAYSIZE(params), params, &_layout));
	ThrowIfFailed(s_d3d12device->create_pipeline(_layout, ARRAYSIZE(objects), objects, &_pipeline));
	const pipeline rain_pipeline = load_compute_pipeline(_layout, "Shaders/Rain.cso");
	const pipeline glow_pipeline = load_compute_pipeline(_layout, "Shaders/Glow.cso");
	const pipeline smoke_pipeline = load_smoke_pipeline(_layout);
	const pipeline smoke_light_pipeline = load_compute_pipeline(_layout, "Shaders/Smoke_light.cso");

	if (s_pipeline_layout.handle)
	{
		s_d3d12device->destroy_pipeline_layout(s_pipeline_layout);
		s_d3d12device->destroy_pipeline(s_pipeline);
		s_d3d12device->destroy_pipeline(s_rain_pipeline);
		s_d3d12device->destroy_pipeline(s_glow_pipeline);
		s_d3d12device->destroy_pipeline(s_smoke_pipeline);
		s_d3d12device->destroy_pipeline(s_smoke_light_pipeline);
	}

	s_pipeline_layout = _layout;
	s_pipeline = _pipeline;
	s_rain_pipeline = rain_pipeline;
	s_glow_pipeline = glow_pipeline;
	s_smoke_pipeline = smoke_pipeline;
	s_smoke_light_pipeline = smoke_light_pipeline;

	for (Denoiser *denoiser : s_denoisers)
	{
		if (denoiser)
			denoiser->load(s_d3d12device);
	}

	s_material_editor.load(s_d3d12device);
	s_light_triangles.load(s_d3d12device);
	s_light_fog.load(s_d3d12device);
	s_sky.load(s_d3d12device);
	s_skinning.load(s_d3d12device);
}
static void init_pipeline()
{
	// init rt pipeline
	{
		load_rt_pipeline();
	}

	// init blit pipeline
	{
		pipeline_layout_param params[] = {
			pipeline_layout_param(descriptor_range{.binding = 0, .count = 1, .visibility = shader_stage::pixel, .type = descriptor_type::shader_resource_view }),
			pipeline_layout_param(constant_range{.binding = 0, .count = sizeof(BlitConstants) / sizeof(int), .visibility = shader_stage::pixel }),
		};

		shader_desc vs_desc = {
			.code = g_pRaytracing_blit_vs,
			.code_size = ARRAYSIZE(g_pRaytracing_blit_vs)
		};

		shader_desc ps_desc = {
			.code = g_pRaytracing_blit_ps,
			.code_size = ARRAYSIZE(g_pRaytracing_blit_ps)
		};

		std::vector<pipeline_subobject> subobjects;
		subobjects.push_back({ pipeline_subobject_type::vertex_shader, 1, &vs_desc });
		subobjects.push_back({ pipeline_subobject_type::pixel_shader, 1, &ps_desc });

		format fmt = format::b8g8r8a8_unorm;
		subobjects.push_back({ pipeline_subobject_type::render_target_formats, 1, &fmt });

		rasterizer_desc raster = {
			.cull_mode = cull_mode::none,
		};
		subobjects.push_back({ pipeline_subobject_type::rasterizer_state, 1, &raster });

		depth_stencil_desc ds = {
			.depth_enable = false
		};
		subobjects.push_back({ pipeline_subobject_type::depth_stencil_state, 1, &ds });

		ThrowIfFailed(s_d3d12device->create_pipeline_layout(ARRAYSIZE(params), params, &s_blit_layout));
		ThrowIfFailed(s_d3d12device->create_pipeline(s_blit_layout, static_cast<uint32_t>(subobjects.size()), subobjects.data(), &s_blit_pipeline));
	}
}

static void init_default_resources()
{
	resource d3d12res;
	s_d3d12device->create_resource(
		resource_desc(sizeof(uint32_t), memory_heap::cpu_to_gpu, resource_usage::shader_resource),
		nullptr, resource_usage::cpu_access, &d3d12res);

	void *ptr;
	s_d3d12device->map_buffer_region(d3d12res, 0, sizeof(uint32_t), map_access::write_only, &ptr);
	uint32_t value = 0;
	memcpy(ptr, &value, sizeof(uint32_t));
	s_d3d12device->unmap_buffer_region(d3d12res);

	resource_view_desc view_desc(format::r32_uint, 0, 1);

	resource_view srv;
	s_d3d12device->create_resource_view(d3d12res, resource_usage::shader_resource, view_desc, &srv);

	s_empty_buffer = scopedresource(s_d3d12device, d3d12res);
	s_empty_srv = scopedresourceview(s_d3d12device, srv);

	sampler_desc s_desc{};
	s_desc.address_u = texture_address_mode::wrap;
	s_desc.address_v = texture_address_mode::wrap;
	s_d3d12device->create_sampler(s_desc, &s_texture_sampler);

	resource smoke_light;
	ThrowIfFailed(s_d3d12device->create_resource(
		resource_desc(MaxSmokeIndices * 4 * sizeof(float), memory_heap::gpu_only, resource_usage::unordered_access),
		nullptr, resource_usage::unordered_access, &smoke_light));
	s_smoke_light = scopedresource(s_d3d12device, smoke_light);

	resource_view smoke_light_uav;
	ThrowIfFailed(s_d3d12device->create_resource_view(
		smoke_light, resource_usage::unordered_access, resource_view_desc(format::r32g32b32a32_float, 0, MaxSmokeIndices), &smoke_light_uav));
	s_smoke_light_uav = scopedresourceview(s_d3d12device, smoke_light_uav);

	// 8 for max path count
	auto [res, view] = sample_gen::gen_sobol_sequence(s_d3d12device, 8, 2048);
	s_samples_buffer = scopedresource(s_d3d12device, res);
	s_samples_srv = scopedresourceview(s_d3d12device, view);
}

static void on_init_device(device *device)
{
	device->create_private_data<device_data>();

	if (device->get_api() == device_api::d3d9)
	{
		ID3D12CommandQueue *d3d12queue = (ID3D12CommandQueue *)s_d3d12cmdqueue->get_native();
		//resource->SetPrivateData(__uuidof(device_proxy), &device_proxy, sizeof(device_proxy), 0);
		device->set_private_data(reinterpret_cast<const uint8_t *>(&__uuidof(d3d12queue)), (uint64_t)d3d12queue);
	}
	else if (device->get_api() == device_api::d3d12)
	{
		s_d3d12device = device;
	}
}
static void on_destroy_device(device *device)
{
	device->destroy_private_data<device_data>();
}

static void on_init_command_list(command_list *cmd_list)
{
	if (cmd_list->get_device()->get_api() == device_api::d3d12)
	{
		s_d3d12cmdlist = cmd_list;

		init_pipeline();
		init_default_resources();
	}
}
static void on_destroy_command_list(command_list *cmd_list)
{
}

static void on_init_command_queue(command_queue *cmd_queue)
{
	if (cmd_queue->get_device()->get_api() == device_api::d3d12)
	{
		if (!s_d3d12cmdqueue && (cmd_queue->get_type() & command_queue_type::graphics) != 0)
		{
			s_d3d12cmdqueue = cmd_queue;
			timing::init(s_d3d12cmdqueue, 64);
			s_rt_timer = timing::alloc_timer_handle();
			s_light_triangles_timer = timing::alloc_timer_handle();
			s_sky_timer = timing::alloc_timer_handle();
			s_denoiser_timer = timing::alloc_timer_handle();
			s_fog_timer = timing::alloc_timer_handle();
			s_rain_timer = timing::alloc_timer_handle();
			s_glow_timer = timing::alloc_timer_handle();
			s_animation_timer = timing::alloc_timer_handle();
			s_smoke_timer = timing::alloc_timer_handle();
			s_smoke_light_timer = timing::alloc_timer_handle();
		}
	}
}
static void on_destroy_command_queue(command_queue *cmd_list)
{

}

static void on_init_pipeline(device *device, pipeline_layout, uint32_t subObjectCount, const pipeline_subobject *subObjects, pipeline handle)
{
#if 1
	for (uint32_t i = 0; i < subObjectCount; i++)
	{
		const pipeline_subobject &object = subObjects[i];
		if (object.type == pipeline_subobject_type::input_layout)
		{
			StreamInfo info;

			uint32_t stream_count = 0;

#if 0
			// todo: there are a bunch of texcoord streams. maybbe some are normals mislabeled...
			{
				std::stringstream s;
				s << "init_pipeline(input_layout, " << (void *)handle.handle << ", ";

				for (uint32_t elemIdx = 0; elemIdx < object.count; elemIdx++)
				{
					const input_element &elem = reinterpret_cast<input_element *>(object.data)[elemIdx];

					s << elem.semantic << ", ";
				}

				s << ")";
				reshade::log_message(3, s.str().c_str());
			}
#endif	

			for (uint32_t elemIdx = 0; elemIdx < object.count; elemIdx++)
			{
				const input_element &elem = reinterpret_cast<input_element *>(object.data)[elemIdx];

				stream_count = std::max(elem.buffer_binding + 1u, stream_count);

				if (strstr(elem.semantic, "POSITION") != nullptr)
				{
					assert(info.pos.format == format::unknown);
					info.pos.format = elem.format;
					info.pos.offset = elem.offset;
					info.pos.index = elem.buffer_binding;
					info.pos.stride = elem.stride;
				}
				// there are a lot of texcoord semantics, i'm surprised this is working at all?
				else if (strstr(elem.semantic, "TEXCOORD") != nullptr)
				{
					info.uv.format = elem.format;
					info.uv.offset = elem.offset;
					info.uv.index = elem.buffer_binding;
					info.uv.stride = elem.stride;

					std::stringstream s;

					s << "vertex_buffer_stream_uv(" << handle.handle << ", ";

					if (info.uv.format == format::r32g32b32a32_float)
					{
						s << "float32x4";
					}
					else if (info.uv.format == format::r32g32b32_float)
					{
						s << "float32x3";
					}
					else if (info.uv.format == format::r32g32_float)
					{
						s << "float32x2";
					}
					else if (info.uv.format == format::r16g16b16a16_float)
					{
						s << "float16x4";
					}
					else if (info.uv.format == format::r16g16_float)
					{
						s << "float16x2";
					}
					else if (info.uv.format == format::r8g8b8a8_unorm)
					{
						s << "float8x4";
					}
					else if (info.uv.format == format::r8g8_unorm)
					{
						s << "float8x2";
					}
					else
					{
						s << "unkown";
					}
					s << ", " << elemIdx;
					s << ")";

					reshade::log_message(3, s.str().c_str());
				}
				else if (strstr(elem.semantic, "BLENDWEIGHT") != nullptr)
				{
					info.bone_weights = { .index = elem.buffer_binding, .offset = elem.offset, .format = elem.format };
				}
				else if (strstr(elem.semantic, "BLENDINDICES") != nullptr)
				{
					info.bone_indices = { .index = elem.buffer_binding, .offset = elem.offset, .format = elem.format };
				}
				else if (strstr(elem.semantic, "NORMAL") != nullptr)
				{
					info.normal.format = elem.format;
					info.normal.offset = elem.offset;
					info.normal.index = elem.buffer_binding;
					info.normal.stride = elem.stride;

					std::stringstream s;

					s << "vertex_buffer_stream_normal(" << handle.handle << ", ";

					if (info.normal.format == format::r32g32b32a32_float)
					{
						s << "float32x4";
					}
					else if (info.normal.format == format::r32g32b32_float)
					{
						s << "float32x3";
					}
					else if (info.normal.format == format::r16g16b16a16_float)
					{
						s << "float16x4";
					}
					else
					{
						s << "unkown";
					}
					s << ", " << elemIdx;
					s << ")";

					reshade::log_message(3, s.str().c_str());
				}
				else if (strstr(elem.semantic, "COLOR") != nullptr)
				{
					info.color.format = elem.format;
					info.color.offset = elem.offset;
					info.color.index = elem.buffer_binding;
					info.color.stride = elem.stride;

					std::stringstream s;

					s << "vertex_buffer_stream_color(" << handle.handle << ", ";

					if (info.color.format == format::r32g32b32a32_float)
					{
						s << "float32x4";
					}
					else if (info.color.format == format::r32g32b32_float)
					{
						s << "float32x3";
					}
					else if (info.color.format == format::r16g16b16a16_float)
					{
						s << "float16x4";
					}
					else if (info.color.format == format::b8g8r8a8_unorm)
					{
						s << "float8x4";
					}
					else
					{
						s << "unkown";
						assert(false);
					}
					s << ", " << elemIdx;
					s << ")";

					reshade::log_message(3, s.str().c_str());
				}
			}

			if (info.pos.format != format::unknown)
			{
				temp_mem<uint32_t> strides(stream_count);
				for (uint32_t s = 0; s < stream_count; s++)
					strides[s] = 0;

				// found our position stream, calculate the stride
				// the incoming stride is always 0, so we must manually calculate here
				for (uint32_t elemIdx = 0; elemIdx < object.count; elemIdx++)
				{
					const input_element &elem = reinterpret_cast<input_element *>(object.data)[elemIdx];

					strides[elem.buffer_binding] += format_size(elem.format);
				}

				info.pos.stride = strides[info.pos.index];
				if (info.uv.format != format::unknown)
				{
					info.uv.stride = strides[info.uv.index];
				}
				if (info.normal.format != format::unknown)
				{
					info.normal.stride = strides[info.normal.index];
				}
				if (info.color.format != format::unknown)
				{
					info.color.stride = strides[info.color.index];
				}

				const std::unique_lock<std::shared_mutex> lock(s_mutex);
				// this is hitting.... is memory getting re-used inside the target app?
				/*if (s_inputLayoutPipelines.find(handle.handle) != s_inputLayoutPipelines.end())
				{
					assert(false);
				}*/
				s_inputLayoutPipelines[handle.handle] = info;
				return;
			}
		}
		else if (object.type == pipeline_subobject_type::vertex_shader)
		{
			shader_desc *shader_data = (shader_desc *)object.data;
			XXH64_hash_t hash = hash::hash(shader_data->code, shader_data->code_size);

			s_vs_hash_map[handle.handle] = hash;
			s_vs_camera_registers[handle.handle] = {
				.wvp = shader_constants::find_register(shader_data->code, shader_data->code_size, "WorldViewProj"),
				.world_view = shader_constants::find_register(shader_data->code, shader_data->code_size, "WorldView"),
				.eye_pos = shader_constants::find_register(shader_data->code, shader_data->code_size, "LocalEyePos"),
			};
			s_vs_fog_registers[handle.handle] = shader_constants::find_register(shader_data->code, shader_data->code_size, "FogValue");
			// handles get reused
			s_vs_bone_registers.erase(handle.handle);
			if (const int bones = shader_constants::find_register(shader_data->code, shader_data->code_size, "BlendMatrices"); bones != shader_constants::NotFound)
				s_vs_bone_registers[handle.handle] = bones;
			if (hash == StaticGeoVsHash)
			{
				s_static_geo_vs_pipelines.insert(handle.handle);
			}
			else if (hash == UiVsHash)
			{
				s_ui_pipelines.insert(handle.handle);
			}
		}
		else if (object.type == pipeline_subobject_type::pixel_shader)
		{
			shader_desc *shader_data = (shader_desc *)object.data;
			XXH64_hash_t hash = hash::hash(shader_data->code, shader_data->code_size);

			s_ps_hash_map[handle.handle] = hash;

			if (hash == UiPsHash)
			{
				s_ui_pipelines.insert(handle.handle);
			}
		}
	}
#endif
}
static void on_destroy_pipeline(device *device, pipeline handle)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	assert(s_inputLayoutPipelines.find(handle.handle) != s_inputLayoutPipelines.end());
	s_inputLayoutPipelines.erase(handle.handle);
}
static void on_bind_pipeline(command_list *, pipeline_stage type, pipeline pipeline)
{
	if (filter_command())
		return;

	if (type == pipeline_stage::input_assembler)
	{
		s_frame_state.il = pipeline;
	}
	else if (type == pipeline_stage::vertex_shader)
	{
		s_frame_state.static_geo_shader_is_bound = s_static_geo_vs_pipelines.contains(pipeline.handle);

		s_frame_state.vs = pipeline;
	}
	else if (type == pipeline_stage::pixel_shader)
	{
		s_frame_state.ps = pipeline;
	}
}
static void on_bind_pipeline_states(command_list *, uint32_t count, const dynamic_state *states, const uint32_t *values)
{
	// the game doesn't set these again in every frame
	for (uint32_t i = 0; i < count; ++i)
	{
		if (states[i] == dynamic_state::fog_enable)
			s_fog_enable = values[i] != 0;
		else if (states[i] == dynamic_state::fog_color)
			memcpy(&s_fog_color, reinterpret_cast<const void *>(static_cast<uintptr_t>(values[i])), sizeof(s_fog_color)); // a pointer in d3d9
	}

	if (filter_command())
		return;

	for (uint32_t i = 0; i < count; ++i)
	{
		if (states[i] == dynamic_state::blend_enable)
		{
			s_frame_state.blend_enable = values[i];
			break;
		}
		else if (states[i] == dynamic_state::alpha_test_enable)
		{
			s_frame_state.alpha_test_enable = values[i];
			break;
		}
		else if (states[i] == dynamic_state::dest_color_blend_factor)
		{
			s_frame_state.dst_blend = (blend_factor)values[i];
		}
	}
}

static void on_init_effect_runtime(effect_runtime *runtime)
{
	auto &dev_data = runtime->get_device()->get_private_data<device_data>();
	// Assume last created effect runtime is the main one
	dev_data.main_runtime = runtime;
}
static void on_destroy_effect_runtime(effect_runtime *runtime)
{
	auto &dev_data = runtime->get_device()->get_private_data<device_data>();
	if (runtime == dev_data.main_runtime)
		dev_data.main_runtime = nullptr;
}

static void on_init_resource(device *device, const resource_desc &desc, const subresource_data *, resource_usage usage, resource handle)
{
	bool supported_resource = false;
	bool geo_buffer = false;
	bool texture = false;
	if ((desc.usage == resource_usage::vertex_buffer || desc.usage == resource_usage::index_buffer))
	{
		geo_buffer = true;
		supported_resource |= true;
	}
	else if (desc.type == resource_type::texture_2d && (desc.usage & resource_usage::render_target) == 0)
	{
		// make sure it's not dynamic? or strip later?
		// only use texture2d for now
		//if (desc.texture.depth_or_layers == 1)
		//if((desc.flags & resource_flags::dynamic) == 0)
		{
			texture = true;
			supported_resource |= true;
		}
	}

	if (!supported_resource)
		return;

	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	assert(s_resources.find(handle.handle) == s_resources.end());
	s_resources[handle.handle] = desc;

	if (geo_buffer)
	{
		resource_desc new_desc = resource_desc(desc.buffer.size, memory_heap::cpu_to_gpu, desc.usage);
		resource d3d12res;
		ThrowIfFailed(s_d3d12device->create_resource(
			new_desc,
			nullptr, resource_usage::cpu_access, &d3d12res));

		const bool view_as_raw = desc.usage == resource_usage::vertex_buffer;
		format fmt = desc.buffer.format;
		uint32_t offset = 0;
		uint32_t count = 0;
		resource_view_flags flags = resource_view_flags::shader_visible;
		if (view_as_raw)
		{
			fmt = format::r32_uint;
			flags |= resource_view_flags::raw;
			assert((desc.buffer.size % sizeof(uint32_t)) == 0);
			count = uint32_t(desc.buffer.size) / sizeof(uint32_t);
		}
		else
		{
			const uint32_t stride = desc.buffer.format == format::r16_uint ? 2 : 4;
			assert((desc.buffer.size % stride) == 0);
			count = uint32_t(desc.buffer.size) / stride;
		}

		resource_view_desc view_desc(fmt, 0, count);
		view_desc.flags = flags;

		resource_view srv{};
		s_d3d12device->create_resource_view(d3d12res, resource_usage::shader_resource, view_desc, &srv);

		s_shadow_resources[handle.handle] = DynamicResource(s_d3d12device, d3d12res, new_desc, srv, view_desc);
	}
	else if (texture)
	{
		resource_desc new_desc = desc;
		new_desc.heap = memory_heap::gpu_only;
		new_desc.flags &= ~resource_flags::dynamic;

		// the colors have to be linear before they get filtered. only typeless textures can have an srgb view
		const format view_format = format_to_default_typed(desc.texture.format, 1);
		if (view_format != desc.texture.format)
			new_desc.texture.format = format_to_typeless(desc.texture.format);
		else
			reshade::log_message(2, ("texture format " + std::to_string(uint32_t(view_format)) + " has no srgb view, its colors will be too bright").c_str());

		if (new_desc.texture.depth_or_layers > 1)
		{
			s_spec_cube_resource = handle;
		}

		resource d3d12res;
		s_d3d12device->create_resource(
			new_desc,
			nullptr, resource_usage::shader_resource, &d3d12res);

		// the game only fills the first mip if the driver generates the others
		const uint32_t levels = (desc.flags & resource_flags::generate_mipmaps) != 0 ? 1 : UINT32_MAX;
		resource_view_desc view_desc(view_format, 0, levels, 0, 1);
		view_desc.flags = resource_view_flags::shader_visible;

		resource_view srv{};
		s_d3d12device->create_resource_view(d3d12res, resource_usage::shader_resource, view_desc, &srv);

		s_shadow_resources[handle.handle] = DynamicResource(s_d3d12device, d3d12res, new_desc, srv, view_desc);
	}
}
static void on_destroy_resource(device *device, resource handle)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	//assert(s_resources.find(handle.handle) != s_resources.end());
	s_resources.erase(handle.handle);

	// handles get reused, a stale hash would match the new buffer to the old buffer's material
	s_content_hashes.erase(handle.handle);

	auto iter = s_shadow_resources.find(handle.handle);
	if (iter != s_shadow_resources.end())
	{
		iter->second.destroy(s_bvh_manager);
		s_shadow_resources.erase(iter);
	}
}

bool on_map_buffer_region(device *device, resource handle, uint64_t offset, uint64_t size, map_access access, void **data)
{
	PROFILE_SCOPE("rtAddon::on_map_buffer");
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	if (!s_ui_enable)
	{
		return false;
	}

	resource_desc desc = device->get_resource_desc(handle);

	if (desc.usage == resource_usage::vertex_buffer || desc.usage == resource_usage::index_buffer)
	{
		if (s_resources.contains(handle.handle))
		{
			uint64_t map_size = size == UINT64_MAX ? desc.buffer.size : size;

			MapRegion region = MapRegion{
				.buffer = MapRegion::Buffer{
					.data = malloc((size_t)map_size),
					.dst_data = *data,
					.offset = offset,
					.size = map_size,
					.flags = access
				}
			};

			*data = region.buffer.data;

			s_mapped_resources[handle.handle] = region;
			if (access == map_access::write_discard)
			{
				s_dynamic_resources.insert(handle.handle);
				s_shadow_resources[handle.handle].set_dynamic();
			}		
		}

		return true;
	}

	return false;
}
map_range on_unmap_buffer_region(device *device, resource handle)
{
	PROFILE_SCOPE("rtAddon::on_unmap_buffer");

	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	if (!s_ui_enable)
	{
		return map_range{};
	}

	//create shadow copy
	if (s_mapped_resources.find(handle.handle) != s_mapped_resources.end())
	{
		const MapRegion &region = s_mapped_resources[handle.handle];
		const resource_desc &desc = s_resources[handle.handle];
		if (!s_ui_pause)
		{
			assert(region.buffer.size <= desc.buffer.size);
			assert((region.buffer.offset + region.buffer.size) <= desc.buffer.size);

			auto iter = s_shadow_resources.find(handle.handle);
			assert(iter != s_shadow_resources.end());
			// the other maps add to what's already in the buffer, so they have to stay in the same copy
			const bool new_content = region.buffer.flags == map_access::write_discard || region.buffer.size == desc.buffer.size;
			resource d3d12res = iter->second.get_map_resource(s_frame_id, new_content);

			void *ptr;
			s_d3d12device->map_buffer_region(d3d12res, region.buffer.offset, region.buffer.size, map_access::write_only, &ptr);
			memcpy(ptr, region.buffer.data, (size_t)region.buffer.size);
			s_d3d12device->unmap_buffer_region(d3d12res);

			s_bvh_manager.on_geo_updated(iter->second.handle());

			//defer free the malloc so the ptr is valid by the caller
			reshade::api::alloc handle = { (uint64_t)region.buffer.data };
			scopedalloc alloc(s_d3d12device, handle);
		}

		// copy the range data as the erase will clear out this data
		map_range range = map_range{
			.data = region.buffer.data,
			.dst_data = region.buffer.dst_data,
			.offset = region.buffer.offset,
			.size = region.buffer.size,
			.access_flags = region.buffer.flags
		};

		s_content_hashes[handle.handle].write(
			region.buffer.data, region.buffer.offset, region.buffer.size, desc.buffer.size, s_dynamic_resources.contains(handle.handle));

		s_mapped_resources.erase(handle.handle);

		return range;
	}

	return map_range{};
}

static void on_map_texture_region(device *device, resource resource, uint32_t subresource, const subresource_box *box, map_access access, subresource_data *data)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	if (!s_ui_enable)
	{
		return;
	}

	if (s_resources.find(resource.handle) != s_resources.end())
	{
		if (s_shadow_resources.contains(resource.handle))
		{
			s_mapped_resources[resource.handle] = MapRegion{
				.texture = {
					.subresource = subresource,
					.box = box ? *box : subresource_box{},
					.data = *data
				}
			};
		}

	}
}
static void hash_texture(resource handle, const MapRegion::Texture &region, const resource_desc &desc)
{
	// the largest mip is enough to identify a texture
	if (region.subresource != 0 || region.data.data == nullptr)
		return;

	// the d3d9 box is empty if the whole texture is mapped
	const bool whole_texture = region.box.width() == 0 ||
		(region.box.width() == desc.texture.width && region.box.height() == desc.texture.height);
	if (!whole_texture)
		return;

	const bool dynamic = (desc.flags & resource_flags::dynamic) != 0;
	ContentHash &content_hash = s_content_hashes[handle.handle];
	if (dynamic && content_hash.get() != 0)
		return;

	// skip the padding at the end of the rows, it can have anything in it
	const uint32_t row_size = format_row_pitch(desc.texture.format, desc.texture.width);
	if (row_size == 0 || row_size > region.data.row_pitch)
		return;
	const uint32_t row_count = format_slice_pitch(desc.texture.format, row_size, desc.texture.height) / row_size;

	std::vector<uint64_t> row_hashes(row_count);
	for (uint32_t row = 0; row < row_count; row++)
	{
		row_hashes[row] = hash::hash(static_cast<const uint8_t *>(region.data.data) + size_t(row) * region.data.row_pitch, row_size);
	}

	const uint64_t size = row_hashes.size() * sizeof(uint64_t);
	content_hash.write(row_hashes.data(), 0, size, size, dynamic);
}
static void on_unmap_texture_region(device *device, resource handle, uint32_t subresource)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	if (!s_ui_enable)
	{
		return;
	}

	//create shadow copy
	if (s_mapped_resources.find(handle.handle) != s_mapped_resources.end())
	{
		hash_texture(handle, s_mapped_resources[handle.handle].texture, s_resources[handle.handle]);

		// execute command list crashes when d3d debug enabled
		if (!s_d3d_debug_enabled)
		{
			const MapRegion &region = s_mapped_resources[handle.handle];

			const resource_desc &desc = s_resources[handle.handle];

			auto iter = s_shadow_resources.find(handle.handle);
			assert(iter != s_shadow_resources.end());
			resource d3d12res = iter->second.handle();

			// TODO/HACK:
			// this is kind of bad what we're doing here. you should never read from a mapped pointer
			// and this is exactly what we're doing (data). but how else to get to the d3d9 data?
			const bool valid_box = region.texture.box.width() > 0 || region.texture.box.height() > 0 || region.texture.box.depth() > 0;
			s_d3d12device->update_texture_region(
				region.texture.data,
				d3d12res,
				region.texture.subresource,
				valid_box ? &region.texture.box : nullptr);
		}

		s_mapped_resources.erase(handle.handle);
	}
}

static void on_bind_render_targets_and_depth_stencil(command_list *cmd_list, uint32_t count, const resource_view *rtvs, resource_view dsv)
{
	const resource_view new_main_rtv = (count != 0) ? rtvs[0] : resource_view{ 0 };

	// the scene draws straight to the backbuffer.
	// any other target is for secondary effects
	if (s_backbuffers.contains(new_main_rtv.handle))
	{
		s_frame_state.rtv = new_main_rtv;
		device *d = cmd_list->get_device();
		s_frame_state.rtv_desc = d->get_resource_desc(d->get_resource_from_view(new_main_rtv));

		s_frame_state.rtv_is_main_backbuffer =
			s_frame_state.rtv_desc.texture.width == s_frame_state.width &&
			s_frame_state.rtv_desc.texture.height == s_frame_state.height;
	}
	else
	{
		s_frame_state.rtv.handle = 0;
		s_frame_state.reflection_texture = cmd_list->get_device()->get_resource_from_view(new_main_rtv);
		s_frame_state.rtv_is_main_backbuffer = false;

		s_frame_state.rtv_is_2d_texture = false;
		if (new_main_rtv.handle != 0)
		{
			const resource_desc desc = cmd_list->get_device()->get_resource_desc(s_frame_state.reflection_texture);
			s_frame_state.rtv_is_2d_texture = (desc.flags & resource_flags::cube_compatible) == 0;
		}
	}
}
static void on_bind_index_buffer(command_list *cmd_list, resource buffer, uint64_t offset, uint32_t index_size)
{
	if (filter_command())
		return;

	s_frame_state.stream_data.index.res = buffer;
	s_frame_state.stream_data.index.offset = (uint32_t)offset;
	s_frame_state.stream_data.index.elem_offset = 0;
	s_frame_state.stream_data.index.stride = index_size;
	s_frame_state.stream_data.index.fmt = index_size == 2 ? format::r16_uint : format::r32_uint;

	resource_desc desc = cmd_list->get_device()->get_resource_desc(buffer);
	s_frame_state.stream_data.index.size_bytes = desc.buffer.size;
}
static void on_bind_vertex_buffers(command_list *cmd_list, uint32_t first, uint32_t count, const resource *buffers, const uint64_t *offsets, const uint32_t *strides)
{
	if (filter_command())
		return;

	const StreamInfo &streamInfo = s_inputLayoutPipelines[s_frame_state.il.handle];

	s_frame_state.stream_data.pos = get_stream_data(cmd_list, streamInfo.pos, buffers, offsets, strides, first, count);
	s_frame_state.stream_data.normal = get_stream_data(cmd_list, streamInfo.normal, buffers, offsets, strides, first, count);
	s_frame_state.stream_data.uv = get_stream_data(cmd_list, streamInfo.uv, buffers, offsets, strides, first, count);
	s_frame_state.stream_data.color = get_stream_data(cmd_list, streamInfo.color, buffers, offsets, strides, first, count);
	s_frame_state.stream_data.mtrl = {};
	s_frame_state.stream_data.bone_weights = get_stream_data(cmd_list, streamInfo.bone_weights, buffers, offsets, strides, first, count);
	s_frame_state.stream_data.bone_indices = get_stream_data(cmd_list, streamInfo.bone_indices, buffers, offsets, strides, first, count);

	s_bvh_manager.update_vbs(std::span<const resource>(buffers, (size_t)count));
}
static void on_push_constants(command_list *, shader_stage stages, pipeline_layout layout, uint32_t param_index, uint32_t first, uint32_t count, const uint32_t *values)
{
	// integer and bool constants have other layout params
	constexpr uint32_t VsFloatConstantsParam = 2;
	if ((stages & shader_stage::vertex) != 0 && param_index == VsFloatConstantsParam && first < VsConstantCount)
	{
		memcpy(&s_vs_constants[first], values, std::min(count, VsConstantCount - first) * sizeof(XMFLOAT4));
	}

	constexpr uint32_t PsFloatConstantsParam = 5;
	if ((stages & shader_stage::pixel) != 0 && param_index == PsFloatConstantsParam && first < PsConstantCount)
	{
		memcpy(&s_ps_constants[first], values, std::min(count, PsConstantCount - first) * sizeof(XMFLOAT4));
	}

	if (filter_command())
		return;

	// early out for the wrong rtv bound
	if (s_frame_state.rtv.handle == 0)
	{
		return;
	}

	if (s_frame_state.static_geo_shader_is_bound && !s_frame_state.got_viewproj)
	{
		s_frame_state.got_viewproj = true;

		XMMATRIX view, viewproj;
		if (!game_view::get_camera(view, viewproj))
		{
			// the constants start with both matrices. they are only right if the object has no transform, like in the menu
			viewproj = ((const XMMATRIX *)values)[0];
			view = ((const XMMATRIX *)values)[1];
		}
		XMFLOAT3X4 viewAffine;
		memcpy(&viewAffine, &view, sizeof(viewAffine));
		s_game_camera.set_view(viewAffine);
		s_game_camera.set_viewproj(viewproj);
	}

	if (s_frame_state.vs.handle != 0 && (stages & shader_stage::vertex) != 0)
	{
		// extract the wvp from vertex shader constants
		// some vs do not have the WVP at slot 0
		// we hashed those shaders earlier and check them here
		{
			assert(s_vs_hash_map.contains(s_frame_state.vs.handle));
			const uint64_t hash = s_vs_hash_map[s_frame_state.vs.handle];
			if(int offset = mtrldb::get_wvp_offset(hash); offset != mtrldb::InvalidOffset)
			{
				//found a mapping, index by vector4 slot
				XMVECTOR *vectors = (XMVECTOR *)values;

				s_frame_state.wvp = *((XMMATRIX *)&vectors[offset]);
			}
			else
			{
				//most vs have the same layout, assume so for now
				XMMATRIX *matrices = (XMMATRIX *)values;
				s_frame_state.wvp = matrices[0];
			}
		}

		// extract material data from vertex constants
		s_frame_state.mtrl = {};
		s_frame_state.has_mtrl_constants = false;
		s_frame_state.metal = {};
		{
			assert(s_vs_hash_map.contains(s_frame_state.vs.handle));
			const uint64_t hash = s_vs_hash_map[s_frame_state.vs.handle];
			
			const mtrldb::MaterialMapping& mtrlmap = mtrldb::get_mtrl_constant_offsets(hash);
			if(mtrlmap != mtrldb::MaterialMapping::invalid())
			{
				XMVECTOR *vectors = (XMVECTOR *)values;

				auto get_elem = [=](int offset, XMVECTOR default_value) {
					if (offset >= 0 && offset < (int)count)
					{
						return vectors[offset];
					}

					return default_value;
				};

				if (needs_draw_key_field(mtrldb::MatchField_constants))
				{
					const int offsets[] = {
						mtrlmap.diffuse_offset, mtrlmap.specular_offset, mtrlmap.specular_power_offset, mtrlmap.env_power_offset, mtrlmap.min_spec_offset
					};
					static_assert(sizeof(offsets) / sizeof(int) * sizeof(XMVECTOR) == sizeof(mtrldb::MaterialConstants));
					for (int i = 0; i < ARRAYSIZE(offsets); i++)
					{
						const XMVECTOR value = get_elem(offsets[i], XMVectorZero());
						memcpy(s_frame_state.mtrl_constants.values[i], &value, sizeof(value));
					}
					s_frame_state.has_mtrl_constants = true;
				}

				const float default_roughness = 0.8f;
				auto get_roughness = [=](XMVECTOR spec_power) {
					float s = XMVectorGetX(spec_power);
					float roughness = sqrtf(2.0f / (s + 2.0f));

					// TODO: this helps with the car paint, but hurts the tires
					// I probably need a per-mtrl override, where mtrl is vs/ps/texture bindings combo
					// analyze the spec min, range, and power. maybe this will be enough info to modify roughness accordingly
					roughness = powf(roughness, 5.0);
					return roughness;
				};

				// interpreting env power as roughness seems to work well
				// envpower is smoother 
				// there's a bug somewhere with either 0.0 or 1.0 roughness
				// clamp to [.1, .9]
				auto get_roughness_envpower = [=](XMVECTOR spec_power) {
					float s = 1.0f - XMVectorGetX(spec_power);
					if (s < 0.0f)
						s = 0.0f;
					if (s > 1.0f)
						s = 1.0f;

					float roughness = powf(s, 2.0f);
					return roughness;
				};

				auto get_elem_f = [=](int offset, float default_value) {
					if (offset >= 0 && offset < (int)count)
					{
						return XMVectorGetX(vectors[offset]);
					}

					return default_value;
				};

				// this seems to work well on the car
				// doesn't quite match every setup but looks ok most of the time
				auto get_roughness2 = [=](float spec_power, float spec_min, float env_power) {
					float s = spec_power;
					//float e = max(0.4f, env_power);
					float e = std::max(0.0f, std::min(1.0f, 1.0f - env_power));
					float m = spec_min == 0.0f ? 1.0f : spec_min;
					s = (s * m) / e;
					float roughness = sqrtf(2.0f / (s + 2.0f));

					roughness = powf(roughness, 2.0);
					return roughness;
				};

				// only if all of them are known
				if (mtrlmap.diffuse_offset >= 0 && mtrlmap.diffuse_range_offset >= 0 && mtrlmap.specular_offset >= 0 &&
					mtrlmap.specular_power_offset >= 0 && mtrlmap.env_power_offset >= 0)
				{
					XMFLOAT4 diffuse, specular;
					XMStoreFloat4(&diffuse, XMVectorAdd(get_elem(mtrlmap.diffuse_offset, XMVectorZero()), get_elem(mtrlmap.diffuse_range_offset, XMVectorZero())));
					XMStoreFloat4(&specular, get_elem(mtrlmap.specular_offset, XMVectorZero()));
					s_frame_state.metal = game_material::find_metal({
						.diffuse = { diffuse.x, diffuse.y, diffuse.z },
						.strength = diffuse.w,
						.specular = { specular.x, specular.y, specular.z },
						.specular_power = get_elem_f(mtrlmap.specular_power_offset, 0.0f),
						.env_power = get_elem_f(mtrlmap.env_power_offset, 0.0f),
					});
				}

				s_frame_state.mtrl = {
					.diffuse = get_elem(mtrlmap.diffuse_offset, {1.0f, 1.0f, 1.0f, 1.0f}),
					.diffuse_range = get_elem(mtrlmap.diffuse_range_offset, XMVectorZero()),
					//TODO most of the specular color values are bogus pre-pbr values
					// they are only used for metals, where this is how much of the environment map the game reflects
					.specular = XMVectorScale(get_elem(mtrlmap.specular_offset, {1.0f, 1.0f, 1.0f, 1.0f}), get_elem_f(mtrlmap.env_power_offset, 1.0f)),
					//.roughness = get_roughness(get_elem(mtrlmap.specular_power_offset, XMVectorReplicate(default_roughness))),
					//.roughness = get_roughness_envpower(get_elem(mtrlmap.env_power_offset, XMVectorReplicate(.1f))),
					.roughness = get_roughness2(get_elem_f(mtrlmap.specular_power_offset, .8f),
												get_elem_f(mtrlmap.min_spec_offset, .5f),
												get_elem_f(mtrlmap.env_power_offset, .8f)),
				};
			}
		}
	}
}
static void on_push_descriptors(command_list *cmd_list, shader_stage stages, pipeline_layout layout, uint32_t param_index, const descriptor_set_update &update)
{
	if (filter_command())
		return;

	const std::shared_lock<std::shared_mutex> lock(s_mutex);

	resource res;
	resource_desc desc;

	switch (update.type)
	{
#if 0
	case descriptor_type::sampler:
		for (uint32_t i = 0; i < update.count; ++i)
			assert(static_cast<const sampler *>(update.descriptors)[i].handle == 0 || s_samplers.find(static_cast<const sampler *>(update.descriptors)[i].handle) != s_samplers.end());
		break;
#endif
	case descriptor_type::sampler_with_resource_view:
		for (uint32_t i = 0; i < update.count; ++i)
		{
			sampler_with_resource_view *sv = (sampler_with_resource_view *)update.descriptors;

			resource_view view = sv[i].view;
			if (view.handle != 0)
			{
				res = cmd_list->get_device()->get_resource_from_view(view);
				s_frame_state.bindings.slots[update.binding] = res;
			}
		}
		break;
#if 0
	case descriptor_type::shader_resource_view:
	case descriptor_type::unordered_access_view:
		for (uint32_t i = 0; i < update.count; ++i)
			assert(static_cast<const resource_view *>(update.descriptors)[i].handle == 0 || s_resource_views.find(static_cast<const resource_view *>(update.descriptors)[i].handle) != s_resource_views.end());
		break;
	case descriptor_type::constant_buffer:
		for (uint32_t i = 0; i < update.count; ++i)
			assert(static_cast<const buffer_range *>(update.descriptors)[i].buffer.handle == 0 || s_resources.find(static_cast<const buffer_range *>(update.descriptors)[i].buffer.handle) != s_resources.end());
		break;
#endif
	default:
		break;
	}
}

// the game's camera isn't used in a replay either
static bool use_game_camera()
{
	return s_ui_use_game_camera && !s_keyframes.is_replaying();
}

// from the world to the screen, for the camera that replaces the one of the game
static XMMATRIX get_debug_viewproj()
{
	const CameraKeyframes::View *view = s_keyframes.get_view();
	return view ? XMLoadFloat4x4(&view->viewproj) : s_camera.get_viewproj();
}

static XMVECTOR get_debug_pos()
{
	const CameraKeyframes::View *view = s_keyframes.get_view();
	return view ? XMLoadFloat3(&view->pos) : s_camera.get_pos();
}

// this doesn't call on_push_constants, so the path tracer only ever sees the camera of the game
static void set_vs_constants(command_list *cmd_list, uint32_t first, uint32_t count, const void *values)
{
	cmd_list->push_constants(shader_stage::vertex, pipeline_layout{ 0 }, 0, first * 4, count * 4, values);
}

// puts back what the last draw changed. the game doesn't always set all of the constants for the next one
static void restore_game_camera(command_list *cmd_list)
{
	for (const ConstantRange &range : s_changed_vs_constants)
	{
		set_vs_constants(cmd_list, range.first, range.count, &s_vs_constants[range.first]);
	}
	s_changed_vs_constants.clear();
}

// draws the scene of the game from the debug camera
static void apply_debug_camera(command_list *cmd_list)
{
	if (use_game_camera() || s_frame_state.ui_has_started)
		return;

	// the floor reads its reflection at the screen position, so the reflection texture has to use the same camera
	const bool is_scene = s_frame_state.rtv.handle != 0;
	if (!is_scene && !s_frame_state.rtv_is_2d_texture)
		return;

	const auto iter = s_vs_camera_registers.find(s_frame_state.vs.handle);
	if (iter == s_vs_camera_registers.end() || iter->second.wvp == shader_constants::NotFound)
		return;
	const CameraRegisters &registers = iter->second;

	const auto change_constants = [cmd_list](uint32_t first, uint32_t count, const void *values) {
		set_vs_constants(cmd_list, first, count, values);
		s_changed_vs_constants.push_back({ first, count });
	};

	// until the first static geometry of the frame, this is still the camera of the last frame. the reflection can be drawn before that
	XMMATRIX wvp = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4 *>(&s_vs_constants[registers.wvp]));
	const XMVECTOR game_depth = wvp.r[3];
	XMMATRIX world;
	if (!change_camera(s_game_camera.get_viewproj(), get_debug_viewproj(), !is_scene, wvp, world))
		return;
	change_constants(registers.wvp, 4, &wvp);

	if (registers.eye_pos != shader_constants::NotFound)
	{
		// the car. it uses WorldView to look up its reflections in a cube map that still has the camera of the game,
		// so only the eye moves
		const XMVECTOR eye_pos = XMVector3Transform(get_debug_pos(), XMMatrixTranspose(XMMatrixInverse(nullptr, world)));
		change_constants(registers.eye_pos, 1, &eye_pos);
	}
	else if (registers.world_view != shader_constants::NotFound)
	{
		// everything else only uses the view depth in the 3rd row, for the fog and the focus. w has the same depth
		const uint32_t depth_register = registers.world_view + 2;
		const bool flipped = XMVectorGetX(XMVector3Dot(XMLoadFloat4(&s_vs_constants[depth_register]), game_depth)) < 0.0f;
		const XMVECTOR depth = flipped ? -wvp.r[3] : wvp.r[3];
		change_constants(depth_register, 1, &depth);
	}
}

// the neon tubes under the cars and the glow of tail lamps are drawn with vertices in the memory of the game, that are in the
// space of the world already
static void read_glow_quad(command_list *cmd_list, uint32_t vertices)
{
	if (vertices != 4 || !s_frame_state.blend_enable || s_frame_state.dst_blend != blend_factor::one || !s_frame_state.got_viewproj || s_ui_pause)
		return;

	uint64_t data = 0;
	cmd_list->get_device()->get_private_data(reinterpret_cast<const uint8_t *>(&__uuidof(user_vertices)), &data);
	const user_vertices *const source = reinterpret_cast<const user_vertices *>(static_cast<uintptr_t>(data));
	if (!source || !source->data)
		return;

	// the same draw can also be in a reflection, which has its own camera
	const auto registers = s_vs_camera_registers.find(s_frame_state.vs.handle);
	if (registers == s_vs_camera_registers.end() || registers->second.wvp == shader_constants::NotFound)
		return;
	const XMMATRIX wvp = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4 *>(&s_vs_constants[registers->second.wvp]));
	const XMVECTOR epsilon = XMVectorReplicate(1e-4f);
	for (int i = 0; i < 4; i++)
	{
		if (!XMVector4NearEqual(wvp.r[i], s_game_camera.get_viewproj().r[i], epsilon))
			return;
	}

	const std::shared_lock<std::shared_mutex> lock(s_mutex);

	const auto layout = s_inputLayoutPipelines.find(s_frame_state.il.handle);
	if (layout == s_inputLayoutPipelines.end())
		return;
	const StreamInfo &info = layout->second;
	const bool is_valid =
		info.pos.format == format::r32g32b32_float && info.uv.format == format::r32g32_float && info.color.format == format::b8g8r8a8_unorm &&
		info.pos.offset + 12 <= source->stride && info.uv.offset + 8 <= source->stride && info.color.offset + 4 <= source->stride;
	if (!is_valid)
		return;

	const mtrldb::DrawKey key = {
		.vs = find_hash(s_vs_hash_map, s_frame_state.vs.handle),
		.ps = find_hash(s_ps_hash_map, s_frame_state.ps.handle),
		.texture = find_content_hash(s_frame_state.bindings.slots[0].handle),
	};
	const auto get_vertex = [&](uint32_t index, light_placement::Vec3 &pos, float (&uv)[2], float (&color)[3]) {
		const uint8_t *const vertex = static_cast<const uint8_t *>(source->data) + size_t(index) * source->stride;
		memcpy(&pos, vertex + info.pos.offset, sizeof(pos));
		memcpy(uv, vertex + info.uv.offset, sizeof(uv));
		for (int i = 0; i < 3; i++)
			color[i] = vertex[info.color.offset + 2 - i] / 255.0f;
	};
	s_lights.on_draw_quad(key, get_vertex);

	if (key.texture == LampGlowTextureHash)
	{
		light_placement::Vec3 center;
		float uv[2], color[3];
		for (uint32_t i = 0; i < 4; i++)
		{
			light_placement::Vec3 pos;
			get_vertex(i, pos, uv, color);
			center = center + pos * 0.25f;
		}
		// street lamps have the same texture
		if (color[0] > 2.0f * color[1] && color[0] > 2.0f * color[2])
			s_lights.add_tail_glow(center);
	}
}

// the game tints its picture at the end, for example red or green, depending on the area. the sky gets the same tint
static void read_color_filter()
{
	const uint64_t ps = find_hash(s_ps_hash_map, s_frame_state.ps.handle);
	if (ps != FilterGainPsHash && ps != FilterTintPsHash && ps != FilterDesaturatePsHash)
		return;
	if (s_ui_pause || !s_ui_sky_tint)
		return;

	// these shaders limit their constants to this range. the steps keep tiny changes from drawing the sky again
	const auto limit = [](float x) { return std::clamp(x, -1.0f, 1.0f); };
	const auto round = [](float x) { return roundf(x * 255.0f) / 255.0f; };

	Sky::Filter &filter = s_sky.get_filter();
	filter.data.enabled = 1;
	// both of these passes have a map in the second slot
	const auto read_map = [](uint &id, uint &is_srgb, uint64_t &content_hash) {
		const std::shared_lock<std::shared_mutex> lock(s_mutex);

		const uint64_t map = s_frame_state.bindings.slots[1].handle;
		const auto texture = s_shadow_resources.find(map);
		if (texture == s_shadow_resources.end() || texture->second.srv().handle == 0)
			return;

		const format fmt = texture->second.view_desc.format;
		id = s_d3d12device->get_resource_view_descriptor_index(texture->second.srv());
		is_srgb = fmt != format_to_default_typed(fmt, 0);
		content_hash = find_content_hash(map);
	};

	if (ps == FilterGainPsHash)
	{
		read_map(filter.data.gainMap, filter.data.gainMapIsSrgb, filter.gain_map_hash);
	}
	else if (ps == FilterTintPsHash)
	{
		const float scale = limit(s_ps_constants[0].x);
		const XMFLOAT4 &tint = s_ps_constants[1];
		filter.data.tint = { round(scale * limit(tint.x)), round(scale * limit(tint.y)), round(scale * limit(tint.z)) };
	}
	else
	{
		read_map(filter.data.rampMap, filter.data.rampMapIsSrgb, filter.ramp_map_hash);
		filter.data.desaturation = round(limit(s_ps_constants[0].w));
	}
}

static bool on_draw(command_list *cmd_list, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance)
{
	PROFILE_SCOPE("rtAddon::on_draw");

	auto on_exit = sg::make_scope_guard([&]() {
		s_frame_state.draw_count++;
	});

	restore_game_camera(cmd_list);

	if (filter_command())
		return false;

	// null pipelines are bound and a draw occurs right before the ui is drawn
	if (s_frame_state.vs.handle == 0 && s_frame_state.ps.handle == 0)
	{
		s_frame_state.null_shader_has_been_bound = true;
	}

	const bool is_ui_draw = s_frame_state.null_shader_has_been_bound && s_ui_pipelines.contains(s_frame_state.vs.handle) && s_ui_pipelines.contains(s_frame_state.ps.handle);
	if (is_ui_draw)
	{
		s_frame_state.ui_has_started = true;
	}

	apply_debug_camera(cmd_list);
	read_glow_quad(cmd_list, vertices);
	read_color_filter();

	// we filtered out this rtv at some point
	if (s_frame_state.rtv_is_main_backbuffer)
	{
		return false;
	}

	if (s_frame_state.have_rendered_this_frame)
	{
		return false;
	}

	// Render post-processing effects when a specific render pass is found (instead of at the end of the frame)
	// This is not perfect, since there may be multiple command lists and this will try and render effects in every single one ...
	if (s_ui_render_before_ui && is_ui_draw)
	{
		device *const device = cmd_list->get_device();
		auto &dev_data = device->get_private_data<device_data>();

		// TODO: find last valid 3d render target and apply that before drawing
		const auto &current_state = cmd_list->get_private_data<state_block>();

		dev_data.main_runtime->render_effects(cmd_list, s_frame_state.rtv);

		// Re-apply state to the command-list, as it may have been modified by the call to 'render_effects'
		current_state.apply(cmd_list);
		s_frame_state.have_rendered_this_frame = true;
	}

	return false;
}

// returns null if the bound mesh has no bones
static Skinning::Vertices skin_bound_mesh(int32_t vertex_offset, uint32_t vertex_count)
{
	const auto bones = s_vs_bone_registers.find(s_frame_state.vs.handle);
	if (bones == s_vs_bone_registers.end() || bones->second + SKINNING_POSE_ROWS > VsConstantCount)
		return {};

	// the game has all of them in one buffer
	const StreamData &streams = s_frame_state.stream_data;
	for (const StreamData::stream *stream : { &streams.pos, &streams.normal, &streams.bone_weights, &streams.bone_indices })
	{
		if (stream->fmt != format::r32g32b32_float || stream->res.handle != streams.pos.res.handle)
			return {};
	}

	DynamicResource &vb = s_shadow_resources[streams.pos.res.handle];
	const uint32_t first = streams.pos.offset + vertex_offset * streams.pos.stride;
	const Skinning::Mesh mesh = {
		.content_hash = find_content_hash(streams.pos.res.handle),
		.vb = vb.handle(),
		.srv = vb.srv(),
		.vertex_count = vertex_count,
		.stride = streams.pos.stride,
		.position_offset = first + streams.pos.elem_offset,
		.normal_offset = first + streams.normal.elem_offset,
		.weights_offset = first + streams.bone_weights.elem_offset,
		.bones_offset = first + streams.bone_indices.elem_offset,
	};
	return s_skinning.skin(mesh, &s_vs_constants[bones->second], s_bvh_manager);
}

static bool on_draw_indexed(command_list *cmd_list, uint32_t index_count, uint32_t instances, uint32_t first_index, int32_t vertex_offset,
	/*uint32_t first_instance hack: interp instance offset as vertex count*/ uint32_t vertex_count)
{
	PROFILE_SCOPE("rtAddon::on_draw_indexed");

	auto on_exit = sg::make_scope_guard([&]() {
		s_frame_state.draw_count++;
		s_frame_state.bindings.clear();
	});

	restore_game_camera(cmd_list);

	if (filter_command())
		return false;

	apply_debug_camera(cmd_list);

	if (s_frame_state.rtv.handle == 0)
	{
		return false;
	}

	// a grid over the whole screen, which the game draws before the ui. it isn't part of the scene, and would get the transform and
	// material of the draw before it
	if (s_frame_state.vs.handle == 0 && s_frame_state.ps.handle == 0)
	{
		return false;
	}

	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	assert(s_shadow_resources.find(s_frame_state.stream_data.pos.res.handle) != s_shadow_resources.end());
	assert(s_shadow_resources.find(s_frame_state.stream_data.index.res.handle) != s_shadow_resources.end());
	const bool dynamic_resource = s_dynamic_resources.contains(s_frame_state.stream_data.pos.res.handle);

	BlasBuildDesc desc = {
		.vb = {
			.res = s_shadow_resources[s_frame_state.stream_data.pos.res.handle].handle().handle,
			.offset = s_frame_state.stream_data.pos.offset + (vertex_offset * s_frame_state.stream_data.pos.stride),
			.count = vertex_count,
			.stride = s_frame_state.stream_data.pos.stride,
			.fmt = s_frame_state.stream_data.pos.fmt
		},
		.ib = {
			.res = s_shadow_resources[s_frame_state.stream_data.index.res.handle].handle().handle,
			.offset = s_frame_state.stream_data.index.offset + (first_index * s_frame_state.stream_data.index.stride),
			.count = index_count,
			.fmt = s_frame_state.stream_data.index.fmt
		},
		.transparent = s_frame_state.blend_enable,
		.alphatest = s_frame_state.alpha_test_enable,
	};

	const bool has_uvs = s_frame_state.stream_data.uv.res.handle != 0;
	uint32_t texslot = 0;
	uint64_t texhandle = 0;

	// get the albedo texture slot
	{
		if (s_frame_state.ps.handle)
		{
			assert(s_ps_hash_map.contains(s_frame_state.ps.handle));
			const uint64_t hash = s_ps_hash_map[s_frame_state.ps.handle];
			if(int slot = mtrldb::get_albedo_tex_slot(hash); slot != mtrldb::InvalidSlot)
			{
				texslot = slot;
			}
		}
		if (texslot == 1 && s_frame_state.bindings.slots[1].handle)
		{
			texhandle = s_frame_state.bindings.slots[1].handle;
		}
		else
		{
			texhandle = s_frame_state.bindings.slots[0].handle;
		}
	}

	// is the reflection view bound?
	bool reflection_view_bound = false;
	for (auto &res : s_frame_state.bindings.slots)
	{
		if (res.handle == s_frame_state.reflection_texture)
		{
			reflection_view_bound = true;
			break;
		}
	}

	// this layout needs to match the layout in the shader. see: RtInstanceAttachments
	bvh_manager::AttachmentDesc attachments[] = {
		// ib
		get_attach_desc(s_frame_state.stream_data.index, index_count, first_index, false),
		// pos
		get_attach_desc(s_frame_state.stream_data.pos, vertex_count, vertex_offset, true),
		// uv
		get_attach_desc(s_frame_state.stream_data.uv, vertex_count, vertex_offset, true),
		// normal
		get_attach_desc(s_frame_state.stream_data.normal, vertex_count, vertex_offset, true),
		// vert color
		get_attach_desc(s_frame_state.stream_data.color, vertex_count, vertex_offset, true),
		// material vertex data
		get_attach_desc(s_frame_state.stream_data.mtrl, vertex_count, vertex_offset, true),
		// texture 0 (only if the texcoord is valid)
		{
			.srv = has_uvs && texhandle != 0 ? s_shadow_resources[texhandle].srv() : resource_view{0},
			.type = resource_type::texture_2d,
			.fmt = format::unknown,
		},
	};

	// the rays that miss everything look it up in a texture, so it doesn't have to be in the bvh
	if (is_sky(s_frame_state.wvp))
	{
		if (!s_ui_pause)
			s_sky.add_dome(get_sky_dome(cmd_list, attachments, index_count, texhandle));
		return false;
	}

	Material mtrl = s_frame_state.mtrl;
	const mtrldb::DrawKey draw_key = get_draw_key(s_frame_state, texhandle, index_count, first_index);
	apply_material_db(s_frame_state, draw_key, mtrl);

	uint32_t draw_id = MaterialEditor::NoDraw;
	if (s_material_editor.is_open())
	{
		MaterialEditor::DrawInfo info = {
			.key = draw_key,
			.blend = s_frame_state.blend_enable,
			.type = mtrl.type,
		};
		XMStoreFloat4(&info.diffuse_range, mtrl.diffuse_range);
		if (s_frame_state.has_mtrl_constants)
			info.constants = s_frame_state.mtrl_constants;
		if (const auto texture = s_shadow_resources.find(texhandle); texture != s_shadow_resources.end())
		{
			info.texture_width = texture->second.desc.texture.width;
			info.texture_height = texture->second.desc.texture.height;
		}
		draw_id = s_material_editor.on_draw(info);
	}
#if 0
	// disable this for now as multiplying roughness by texture.a seems to work well
	if (reflection_view_bound)
	{
		mtrl.roughness = 0.15f;
	}
#endif

	BlasBuildDesc blas_desc = desc;
	bool is_animated = false;
	if (s_ui_animate_characters && !s_ui_pause)
	{
		const Skinning::Vertices vertices = skin_bound_mesh(vertex_offset, vertex_count);
		if (vertices.buffer.handle != 0)
		{
			is_animated = true;
			blas_desc.vb = {
				.res = vertices.buffer.handle,
				.offset = 0,
				.count = vertex_count,
				.stride = Skinning::Vertices::Stride,
				.fmt = format::r32g32b32_float,
			};

			bvh_manager::AttachmentDesc &position = attachments[1];
			position.srv = vertices.srv;
			position.offset = 0;
			position.elem_offset = 0;
			position.stride = Skinning::Vertices::Stride;
			bvh_manager::AttachmentDesc &normal = attachments[3];
			normal = position;
			normal.elem_offset = Skinning::Vertices::NormalOffset;
		}
	}

	bvh_manager::DrawDesc draw_desc = {
		.d3d9device = cmd_list->get_device(),
		.cmd_list = s_d3d12cmdlist,
		.cmd_queue = s_d3d12cmdqueue,
		.blas_desc = blas_desc,
		.transform = s_frame_state.wvp,
		.attachments = attachments,
		.material = mtrl,
		.draw_id = draw_id,
		.dynamic = dynamic_resource && !is_animated,
		.is_static = s_frame_state.static_geo_shader_is_bound,
		.is_animated = is_animated,
	};

	if (!s_ui_pause)
	{
		const std::vector<rain_cover::Run> *runs = dynamic_resource || is_animated ? nullptr :
			find_rain_runs(draw_key, desc, s_frame_state.stream_data.pos, s_frame_state.stream_data.index.stride);
		if (runs)
		{
			// the parts under a roof stay dry, so they need their own material
			for (const rain_cover::Run &run : *runs)
			{
				BlasBuildDesc run_blas = desc;
				run_blas.ib.offset += run.first_index * s_frame_state.stream_data.index.stride;
				run_blas.ib.count = run.index_count;
				attachments[0] = get_attach_desc(s_frame_state.stream_data.index, run.index_count, first_index + run.first_index, false);
				Material run_mtrl = s_frame_state.mtrl;
				apply_material_db(s_frame_state, draw_key, run_mtrl, run.sky_visibility);

				bvh_manager::DrawDesc run_desc = {
					.d3d9device = draw_desc.d3d9device,
					.cmd_list = draw_desc.cmd_list,
					.cmd_queue = draw_desc.cmd_queue,
					.blas_desc = run_blas,
					.transform = draw_desc.transform,
					.attachments = attachments,
					.material = run_mtrl,
					.draw_id = draw_desc.draw_id,
					.dynamic = draw_desc.dynamic,
					.is_static = draw_desc.is_static,
				};
				s_bvh_manager.on_geo_draw(run_desc);
			}
		}
		else
		{
			s_bvh_manager.on_geo_draw(draw_desc);
		}

		// the positions of the vertices are needed to place the lights
		if (s_frame_state.stream_data.pos.fmt == format::r32g32b32_float)
		{
			s_lights.on_draw(draw_key, s_frame_state.wvp, [&]() {
				return SceneLights::Mesh{
					.device = s_d3d12device,
					.vb = { desc.vb.res },
					.ib = { desc.ib.res },
					.vb_offset = uint64_t(desc.vb.offset) + s_frame_state.stream_data.pos.elem_offset,
					.ib_offset = desc.ib.offset,
					.vb_size = s_frame_state.stream_data.pos.size_bytes,
					.vertex_stride = desc.vb.stride,
					.index_stride = s_frame_state.stream_data.index.stride,
					.index_count = index_count,
				};
			});
		}
	}

	return false;
}

static void updateCamera(effect_runtime *runtime);
static void update_keyframes(effect_runtime *runtime);

static void on_present(effect_runtime *runtime)
{
	PROFILE_SCOPE("rtAddon::on_present");

	device *const device = runtime->get_device();
	auto &dev_data = device->get_private_data<device_data>();

	doDeferredDeletes();

	timing::flush(s_d3d12cmdlist);

	s_ctrl_down = runtime->is_key_down(VK_CONTROL) || runtime->is_key_down(VK_LCONTROL);
	s_frame_state.draw_count = 0;
	s_bvh_manager.update();
	s_skinning.next_frame(s_bvh_manager);
	s_frame_state.reset();
	if (!s_ui_pause)
	{
		s_lights.clear();
		s_sky.clear();
	}
	if (const level_detection::Level level = level_detection::get_level(); lightdb::set_level(level.name))
	{
		game_car::forget();
		s_lights.set_level(level.stream_file);
	}
	const bool was_driving = s_weather.is_driving;
	s_weather = game_weather::get_weather();
	if (s_weather.is_driving != was_driving)
	{
		// each race has its own list, which is loaded by the time that the driving starts
		s_covered_places = s_weather.is_driving ? game_weather::read_covered_places() : std::vector<rain_cover::Zone>{};
		s_rain_runs.clear();
	}
	update_keyframes(runtime);

	// move the camera between the frames, so the game and the path tracer draw with the same one
	if (s_ui_enable && (s_ui_show_rt || !s_ui_use_game_camera))
	{
		updateCamera(runtime);
	}

	bool is_shift_down = runtime->is_key_down(VK_SHIFT) || runtime->is_key_down(VK_LSHIFT);
	if (s_ctrl_down && is_shift_down && (runtime->is_key_down('r') || runtime->is_key_down('R')))
	{
		s_bvh_manager.destroy();
	}
	else if (const bool reload_all = runtime->is_key_pressed(VK_F11); reload_all || s_reload_shaders)
	{
		s_reload_shaders = false;
		// the last frames can still be using the pipelines that get destroyed
		s_d3d12cmdqueue->wait_idle();
		load_rt_pipeline();
		if (reload_all)
			s_lights.reload();
		s_denoiser_has_history = false;
	}
	else if (runtime->is_key_pressed(VK_F12))
	{
		PROCESS_MEMORY_COUNTERS memCounter;
		BOOL result = GetProcessMemoryInfo(GetCurrentProcess(),
										   &memCounter,
										   sizeof(memCounter));

		const uint32_t in_use = memCounter.WorkingSetSize / 1024 / 1024;
		const uint32_t in_use_hw = memCounter.PeakWorkingSetSize / 1024 / 1024;
		std::stringstream s;
		s << "memory in use: " << in_use << "MB, HW: " << in_use_hw << "MB";
		reshade::log_message(3, s.str().c_str());
	}

	s_frame_id++;
	PROFILE_END_FRAME();
}

static void on_reset_cmd_list(command_list *cmd_list)
{
	//PROFILE_BEGIN("RtAddin::Frame");
}

static void on_execute_cmd_list(command_queue* cmd_queue, command_list *cmd_list)
{
	//PROFILE_END();
}

static bool should_draw_fog();

static void update_rt()
{
	s_tlas.scene.free();
	s_tlas.glow.free();

	s_bvh_manager.enable_mesh_lights(s_ui_local_lights && s_ui_local_light_brightness > 0.0f);
	s_bvh_manager.hide_fake_fog(should_draw_fog());
	s_bvh_manager.enable_fog_lights(should_draw_fog());
	s_bvh_manager.set_highlighted_draw(s_material_editor.get_highlighted_draw());
	s_lights.find_braking_cars();

	timing::start_timer(s_d3d12cmdlist, s_animation_timer);
	s_skinning.dispatch(s_d3d12cmdlist);
	s_bvh_manager.build_animated(s_d3d12cmdlist);
	timing::stop_timer(s_d3d12cmdlist, s_animation_timer);

	s_tlas = s_bvh_manager.build_tlas(
		s_frame_state.got_viewproj ? &s_game_camera.get_viewproj() : nullptr,
		[](const BlasBuildDesc &geometry, const XMMATRIX &world, float movement, Material &mtrl) { s_lights.apply_brakes(s_d3d12device, geometry, world, movement, mtrl); },
		s_d3d12cmdlist,
		s_d3d12cmdqueue);

	// build all the bindless attachments
	s_attachments_srv = s_bvh_manager.build_attachments(s_d3d12cmdlist);

	// build the per instance data buffer
	s_instance_data_srv = s_bvh_manager.build_instance_data(s_d3d12cmdlist);
}

static void updateCamera(effect_runtime *runtime)
{
	uint32_t mousex, mousey;
	runtime->get_mouse_cursor_position(&mousex, &mousey);
	float deltaX = float((int)s_mouse_x - (int)mousex) * 0.004f;
	float deltaY = float((int)s_mouse_y - (int)mousey) * 0.004f;
	s_mouse_x = mousex;
	s_mouse_y = mousey;

	if (s_ctrl_down && (fabs(deltaX) > 0.0f || fabs(deltaY) > 0.0f))
	{
		s_camera.rotate(deltaX, deltaY);
	}

	s_camera.set_fov(s_ui_fov * math::DegToRad);

	// don't fly around while a name is typed
	if (s_material_editor.is_typing())
		return;

	if (runtime->is_key_down('W'))
	{
		s_camera.move_forward(0.5f);
	}
	else if (runtime->is_key_down('S'))
	{
		s_camera.move_forward(-0.5f);
	}
	if (runtime->is_key_down('A'))
	{
		s_camera.move_lateral(-0.5f);
	}
	else if (runtime->is_key_down('D'))
	{
		s_camera.move_lateral(0.5f);
	}
}

// from the world to the screen, for the camera that the path tracer uses
XMMATRIX get_active_viewproj()
{
	return use_game_camera() ? s_game_camera.get_viewproj() : get_debug_viewproj();
}

XMVECTOR getViewPos()
{
	return use_game_camera() ? s_game_camera.get_pos() : get_debug_pos();
}

// F8 saves the current view, F9 starts or stops the replay
static void update_keyframes(effect_runtime *runtime)
{
	s_keyframes.set_level(lightdb::get_level());

	const uint32_t instance_count = s_bvh_manager.get_instance_count();
	const bool was_replaying = s_keyframes.is_replaying();

	CameraKeyframes::Stats stats;
	stats.instance_count = instance_count;
	if (s_ui_enable && s_ui_show_rt)
	{
		stats.trace_ms = timing::get_timer_value(s_rt_timer);
		stats.light_triangles_ms = timing::get_timer_value(s_light_triangles_timer);
		stats.denoise_ms = timing::get_timer_value(s_denoiser_timer);
	}
	bool view_changed = s_keyframes.update(runtime, stats);

	// not while a name is typed in the material editor
	if (!s_material_editor.is_typing())
	{
		if (runtime->is_key_pressed(VK_F8))
		{
			CameraKeyframes::Keyframe keyframe;
			XMStoreFloat4x4(&keyframe.view.viewproj, get_active_viewproj());
			XMStoreFloat3(&keyframe.view.pos, getViewPos());
			keyframe.instance_count = instance_count;
			s_keyframes.add(keyframe);
		}
		if (runtime->is_key_pressed(VK_F9))
		{
			if (s_keyframes.is_replaying())
				s_keyframes.stop_replay();
			else
				s_keyframes.start_replay();
		}
	}

	view_changed |= was_replaying != s_keyframes.is_replaying();
	if (view_changed)
		s_denoiser_has_history = false;
}

// from the screen to the world, relative to the camera
XMMATRIX getViewMatrix()
{
	return get_inverse_viewproj_at_camera(get_active_viewproj(), getViewPos());
}

XMFLOAT3 getSunDirection(float azimuth, float elevation)
{
	float sinTheta;
	float cosTheta;
	XMScalarSinCos(&sinTheta, &cosTheta, azimuth * math::DegToRad);

	float sinPhi;
	float cosPhi;
	XMScalarSinCos(&sinPhi, &cosPhi, elevation * math::DegToRad);

	return XMFLOAT3(sinTheta * cosPhi, cosTheta * cosPhi, sinPhi);
}

bool create_trace_resources(uint32_t width, uint32_t height, resource_desc src_desc)
{
	if (s_width != width || s_height != height)
	{
		// rt output
		{
			s_output.free();
			s_output_srv.free();
			s_output_uav.free();
			s_output_rtv.free();

			resource_desc desc = src_desc;
			desc.usage = resource_usage::unordered_access | resource_usage::shader_resource | resource_usage::render_target;
			desc.heap = memory_heap::gpu_only;
			desc.texture.format = format::r16g16b16a16_float;

			resource res;
			s_d3d12device->create_resource(desc, nullptr, resource_usage::unordered_access, &res);
			s_output = scopedresource(s_d3d12device, res);

			resource_view_desc view_desc(desc.texture.format);

			resource_view srv, uav, rtv;
			s_d3d12device->create_resource_view(res, resource_usage::unordered_access, view_desc, &uav);
			s_d3d12device->create_resource_view(res, resource_usage::shader_resource, view_desc, &srv);
			s_d3d12device->create_resource_view(res, resource_usage::render_target, view_desc, &rtv);

			s_output_srv = scopedresourceview(s_d3d12device, srv);
			s_output_uav = scopedresourceview(s_d3d12device, uav);
			s_output_rtv = scopedresourceview(s_d3d12device, rtv);
		}

		// create_trace_outputs makes new ones with the right size
		for (uint32_t i = 0; i < TraceOutput_Count; i++)
		{
			s_trace_outputs[i].free();
			s_trace_output_uavs[i].free();
			s_trace_output_srvs[i].free();
		}

		s_width = width;
		s_height = height;

		return true;
	}

	return false;
}

// the denoiser that runs this frame, or null
static Denoiser *get_active_denoiser()
{
	// debug views are shown as they are
	return s_ui_show_debug == DebugView_None ? s_denoisers[s_ui_denoiser] : nullptr;
}

// the fog is part of this frame
static bool should_draw_fog()
{
	const Denoiser *denoiser = get_active_denoiser();
	return s_ui_fog && lightdb::get_height_fog().density > 0.0f && !s_ui_furnace &&
		s_ui_show_debug == DebugView_None && !(denoiser && denoiser->shows_debug_view());
}

static bool should_draw_rain()
{
	const Denoiser *denoiser = get_active_denoiser();
	return s_bvh_manager.has_rain() && s_ui_show_debug == DebugView_None && !(denoiser && denoiser->shows_debug_view());
}

// sparks and light flares are added to the final image, see Glow.hlsl. the debug views don't show them
static bool should_draw_glow()
{
	const Denoiser *denoiser = get_active_denoiser();
	return s_bvh_manager.has_glow() && s_ui_show_debug == DebugView_None && !(denoiser && denoiser->shows_debug_view());
}

// tire smoke is blended over the final image, see Smoke.hlsl
static bool should_draw_smoke()
{
	const Denoiser *denoiser = get_active_denoiser();
	return !s_bvh_manager.get_smoke_draws().empty() && s_ui_show_debug == DebugView_None && !(denoiser && denoiser->shows_debug_view());
}

// TraceOutputs that have to be written this frame, one bit each
static uint32_t get_trace_output_mask()
{
	const Denoiser *denoiser = get_active_denoiser();
	uint32_t mask = denoiser ? denoiser->required_outputs() : 0;

	// only the smoke, glow, fog and rain in front of the surface are visible
	if (should_draw_smoke() || should_draw_glow() || should_draw_fog() || should_draw_rain())
		mask |= 1u << TraceOutput_HitDistance;

	if (s_ui_write_all_outputs)
		mask |= (1u << TraceOutput_Count) - 1;

	return mask;
}

static float halton(uint32_t index, uint32_t base)
{
	float result = 0.0f;
	float digit = 1.0f;
	for (; index > 0; index /= base)
	{
		digit /= base;
		result += digit * (index % base);
	}
	return result;
}

// offset of the primary rays from the pixel center, in pixels. averaging the frames smooths the edges
static XMFLOAT2 get_jitter()
{
	const Denoiser *denoiser = get_active_denoiser();
	if (!denoiser || !denoiser->wants_jitter())
		return { 0.0f, 0.0f };

	// index 0 is the pixel corner for every base
	const uint32_t index = s_frame_id % 64 + 1;
	return { halton(index, 2) - 0.5f, halton(index, 3) - 0.5f };
}

static void create_trace_outputs(uint32_t mask, resource_desc src_desc)
{
	for (uint32_t i = 0; i < TraceOutput_Count; i++)
	{
		const bool needed = (mask & (1u << i)) != 0;
		const bool exists = s_trace_outputs[i].handle().handle != 0;

		if (needed && exists)
		{
			s_d3d12cmdlist->barrier(s_trace_outputs[i].handle(), resource_usage::unordered_access, resource_usage::unordered_access);
		}
		else if (needed)
		{
			resource_desc desc = src_desc;
			desc.usage = resource_usage::unordered_access | resource_usage::shader_resource;
			desc.heap = memory_heap::gpu_only;
			desc.texture.format = s_trace_output_formats[i];

			resource res;
			ThrowIfFailed(s_d3d12device->create_resource(desc, nullptr, resource_usage::unordered_access, &res));
			s_trace_outputs[i] = scopedresource(s_d3d12device, res);

			resource_view_desc view_desc(desc.texture.format);

			resource_view srv, uav;
			ThrowIfFailed(s_d3d12device->create_resource_view(res, resource_usage::unordered_access, view_desc, &uav));
			ThrowIfFailed(s_d3d12device->create_resource_view(res, resource_usage::shader_resource, view_desc, &srv));
			s_trace_output_uavs[i] = scopedresourceview(s_d3d12device, uav);
			s_trace_output_srvs[i] = scopedresourceview(s_d3d12device, srv);
		}
		else if (exists)
		{
			s_trace_outputs[i].free();
			s_trace_output_uavs[i].free();
			s_trace_output_srvs[i].free();
		}
	}
}

static void run_denoiser(uint32_t width, uint32_t height)
{
	Denoiser *denoiser = get_active_denoiser();

	// always time this, reading a timer that never ran is an error
	timing::start_timer(s_d3d12cmdlist, s_denoiser_timer);
	if (denoiser)
	{
		DenoiserFrame frame = {};
		frame.cmd_list = s_d3d12cmdlist;
		frame.width = width;
		frame.height = height;
		frame.target = s_output_uav.handle();
		frame.viewproj = get_active_viewproj();
		frame.view_pos = getViewPos();
		frame.jitter = get_jitter();
		frame.reset = s_frame_id == 0 || !s_denoiser_has_history;
		std::copy(std::begin(s_lights.get_switched_lamps()), std::end(s_lights.get_switched_lamps()), frame.switched_lamps);

		std::vector<resource> resources;
		for (uint32_t i = 0; i < TraceOutput_Count; i++)
		{
			if ((denoiser->required_outputs() & (1u << i)) != 0)
			{
				frame.outputs[i] = s_trace_output_srvs[i].handle();
				resources.push_back(s_trace_outputs[i].handle());
			}
		}
		const std::vector<resource_usage> uav_state(resources.size(), resource_usage::unordered_access);
		const std::vector<resource_usage> srv_state(resources.size(), resource_usage::shader_resource);
		const uint32_t count = static_cast<uint32_t>(resources.size());

		s_d3d12cmdlist->barrier(count, resources.data(), uav_state.data(), srv_state.data());
		denoiser->denoise(frame);
		s_d3d12cmdlist->barrier(count, resources.data(), srv_state.data(), uav_state.data());
	}
	timing::stop_timer(s_d3d12cmdlist, s_denoiser_timer);

	s_denoiser_has_history = denoiser != nullptr;
}

// what the lights are in for the path tracer. everything has to be a valid view
struct LightViews
{
	resource_view lights;
	resource_view mesh_lights;
	resource_view light_triangles;
	resource_view profiles;
	resource_view sky;
};

static void draw_fog(uint32_t width, uint32_t height, resource_view tlas, const LightViews &views)
{
	// always time this, same as the denoiser
	timing::start_timer(s_d3d12cmdlist, s_fog_timer);
	if (should_draw_fog())
	{
		// the sky shines on the fog too
		const float sky_brightness = s_ui_sky_brightness;
		s_light_fog.draw({
			.cmd_list = s_d3d12cmdlist,
			.width = width,
			.height = height,
			.tlas = tlas,
			.lights = views.lights,
			.light_count = static_cast<uint32_t>(s_lights.get_lights().size()),
			.light_profiles = views.profiles,
			.sampler = s_texture_sampler,
			.hit_distance = s_trace_outputs[TraceOutput_HitDistance].handle(),
			.hit_distance_srv = s_trace_output_srvs[TraceOutput_HitDistance].handle(),
			.target = s_output.handle(),
			.target_uav = s_output_uav.handle(),
			.viewproj = get_active_viewproj(),
			.view_pos = getViewPos(),
			.jitter = get_jitter(),
			.scene_lights = &s_lights.get_lights(),
			.height_fog = lightdb::get_height_fog(),
			.mesh_lights = views.mesh_lights,
			.light_triangles = views.light_triangles,
			.sky = views.sky,
			.has_sky = s_sky.is_visible(),
			.sky_color = s_sky.is_visible() ? XMFLOAT3(sky_brightness, sky_brightness, sky_brightness) :
				XMFLOAT3(s_ui_sky_color[0], s_ui_sky_color[1], s_ui_sky_color[2]),
			.shadows = s_ui_fog_shadows,
			.half_size = s_ui_fog_half_size,
		});
	}
	else
	{
		s_light_fog.reset();
	}
	timing::stop_timer(s_d3d12cmdlist, s_fog_timer);
}

static void do_trace(uint32_t width, uint32_t height, resource_desc src_desc)
{
	// if new resources weren't created (false), then barrier
	if (!create_trace_resources(width, height, src_desc))
	{
		s_d3d12cmdlist->barrier(s_output.handle(), resource_usage::shader_resource, resource_usage::unordered_access);
	}
	else
	{
		//1st allocation, reset the frame id to restart the denoiser
		s_frame_id = 0;
	}

	const uint32_t output_mask = get_trace_output_mask();
	create_trace_outputs(output_mask, src_desc);

	const auto create_tlas_view = [](resource tlas) {
		resource_view_desc desc;
		desc.type = resource_view_type::acceleration_structure;
		desc.acceleration_structure.offset = 0;
		desc.acceleration_structure.resource = tlas;

		resource_view srv;
		s_d3d12device->create_resource_view(tlas, resource_usage::acceleration_structure, desc, &srv);
		scopedresourceview scoped_view(s_d3d12device, srv);
		return srv;
	};
	const resource_view tlas_srv = create_tlas_view(s_tlas.scene.handle());
	// the second one always needs a valid view
	const resource_view tlas_srvs[] = { tlas_srv, s_tlas.glow.handle().handle != 0 ? create_tlas_view(s_tlas.glow.handle()) : tlas_srv };
	resource_view spec_srv;
	{
		DynamicResource &res = s_shadow_resources[s_spec_cube_resource.handle];
		resource_view_desc view_desc(format_to_default_typed(res.desc.texture.format));
		view_desc.type = resource_view_type::texture_cube;

		s_d3d12device->create_resource_view(res.handle(), resource_usage::shader_resource, view_desc, &spec_srv);
		scopedresourceview scoped_tlas_view(s_d3d12device, spec_srv);
	}

	const lightdb::Sun &sun = lightdb::get_sun();
	s_lights.remove_lights();
	// only the uniform sky lights the scene in the furnace test
	if (!s_ui_furnace)
	{
		// a light that is off would still take up some of the random candidates
		if (sun.intensity > 0.0f)
			s_lights.add_sun(getSunDirection(sun.azimuth, sun.elevation), sun.intensity, sun.radius);
		// the draws of the car stay where they are during a pause, so its place has to stay there too
		if (!s_ui_pause)
			s_has_player_car = game_car::get_place(s_player_car);
		if (s_ui_local_lights && s_frame_state.got_viewproj)
			s_lights.add_local_lights(s_game_camera.get_viewproj(), s_game_camera.get_pos(), s_has_player_car ? &s_player_car : nullptr, s_ui_local_light_brightness, lightdb::get_white_luminance());
		if (s_ui_local_lights)
		{
			s_lights.add_mesh_lights(s_d3d12device, s_bvh_manager.get_mesh_lights(), s_ui_local_light_brightness, false);
			s_lights.end_surface_lights();
			s_lights.add_mesh_lights(s_d3d12device, s_bvh_manager.get_mesh_lights(), s_ui_local_light_brightness, true);
		}
		else
		{
			s_lights.end_surface_lights();
		}
	}
	resource_view lights_srv = s_lights.upload(s_d3d12device);
	resource_view mesh_lights_srv = s_lights.upload_mesh_lights(s_d3d12device);
	resource_view light_profiles_srv = s_lights.upload_profiles(s_d3d12cmdlist);

	timing::start_timer(s_d3d12cmdlist, s_light_triangles_timer);
	s_light_triangles.update(s_d3d12cmdlist, s_lights.get_mesh_lights(), s_attachments_srv, s_instance_data_srv, mesh_lights_srv, s_texture_sampler);
	timing::stop_timer(s_d3d12cmdlist, s_light_triangles_timer);
	resource_view light_triangles_srv = s_light_triangles.get_srv();

	timing::start_timer(s_d3d12cmdlist, s_sky_timer);
	s_sky.update(s_d3d12cmdlist, s_texture_sampler);
	timing::stop_timer(s_d3d12cmdlist, s_sky_timer);
	resource_view sky_srv = s_sky.get_srv();

	s_light_tiles.begin_frame(s_d3d12device, s_d3d12cmdlist, width, height);

	RtConstants cb = {};
	cb.viewMatrix = getViewMatrix();
	XMStoreFloat3(&cb.viewPos, getViewPos());
	// the limit is for the brightness on the screen
	cb.dimLight = s_ui_dim_light / exp2f(s_ui_exposure);
	cb.debugView = (DebugViewEnum)s_ui_show_debug;
	cb.debugChannel = s_ui_debug_channel;
	cb.transparentEnable = s_ui_transparent_enable;
	cb.sunIntensity = sun.intensity;
	cb.pathCount = s_ui_pathtrace_path_count;
	cb.iterCount = s_ui_pathtrace_iter_count;
	cb.frameIndex = s_frame_id;
	cb.skyColor = { s_ui_sky_color[0], s_ui_sky_color[1], s_ui_sky_color[2] };
	cb.bounceBoost = s_ui_bounce_boost;
	cb.skyBrightness = s_ui_sky_brightness;
	cb.hasSky = s_sky.is_visible();
	cb.max_t = s_ui_max_t;
	cb.furnace = s_ui_furnace;
	cb.outputMask = output_mask;
	cb.writeImage = get_active_denoiser() == nullptr;
	cb.jitter = get_jitter();
	cb.lightCount = s_lights.get_surface_light_count();
	if (s_ui_light_ranges)
		cb.lightSampling |= LightSampling_Ranges;
	if (s_ui_light_tiles && s_light_tiles.has_prev())
		cb.lightSampling |= LightSampling_Tiles;
	cb.prevViewProj = s_light_tiles.get_prev_viewproj();
	cb.unseenLightWeight = s_ui_unseen_light_weight;
	cb.lightCandidates = static_cast<uint32_t>(std::max(s_ui_light_candidates, 1));
	if (s_ui_furnace)
	{
		cb.sunIntensity = 0.0f;
		cb.bounceBoost = 0.0f;
	}

	auto get_srv = [&](scopedresourceview &srv)
	{
		return srv.handle().handle ? srv.handle() : s_empty_srv.handle();
	};
	auto get_srv2 = [&](resource_view &srv)
	{
		return srv.handle ? srv : s_empty_srv.handle();
	};

	sampler samplers[] = {
		s_texture_sampler
	};

	resource_view srvs[] = {
		get_srv2(s_attachments_srv),
		get_srv2(s_instance_data_srv),
		get_srv2(spec_srv),
		get_srv(s_samples_srv),
		get_srv2(lights_srv),
		get_srv2(mesh_lights_srv),
		s_light_tiles.get_prev_srv(),
		get_srv2(light_triangles_srv),
		get_srv2(sky_srv),
		get_srv2(light_profiles_srv),
	};

	resource_view uavs[2 + TraceOutput_Count] = {
		s_output_uav.handle(),
	};
	uavs[1 + TraceOutput_Count] = s_light_tiles.get_uav();
	for (uint32_t i = 0; i < TraceOutput_Count; i++)
	{
		// every slot needs a valid view. the shader doesn't touch the ones that are not in the mask
		const resource_view uav = s_trace_output_uavs[i].handle();
		uavs[1 + i] = uav.handle ? uav : s_output_uav.handle();
	}

	//update descriptors
	descriptor_set_update updates[] = {
		{
			.count = ARRAYSIZE(samplers),
			.type = descriptor_type::sampler,
			.descriptors = samplers, // bind sampler
		},
		{
			.count = ARRAYSIZE(tlas_srvs),
			.type = descriptor_type::acceleration_structure,
			.descriptors = tlas_srvs, // bind tlas srvs
		},
		{
			.count = ARRAYSIZE(srvs),
			.type = descriptor_type::shader_resource_view,
			.descriptors = srvs, // bind srvs
		},
		{
			.count = ARRAYSIZE(uavs),
			.type = descriptor_type::unordered_access_view,
			.descriptors = uavs, // bind output uav
		}
	};

	auto dispatch = [&](pipeline pass)
	{
		s_d3d12cmdlist->bind_pipeline_layout(pipeline_stage::compute_shader, s_pipeline_layout);
		s_d3d12cmdlist->bind_pipeline(pipeline_stage::compute_shader, pass);
		uint32_t param_index = 0;
		for (param_index = 0; param_index < ARRAYSIZE(updates); param_index++)
		{
			if (((uint64_t *)updates[param_index].descriptors)[0] != 0)
				s_d3d12cmdlist->push_descriptors(shader_stage::compute, s_pipeline_layout, param_index, updates[param_index]);
		}

		s_d3d12cmdlist->push_constants(shader_stage::compute, s_pipeline_layout, param_index, 0, sizeof(RtConstants) / sizeof(int), &cb);

		const uint32_t groupX = (width + 7) / 8;
		const uint32_t groupY = (height + 7) / 8;
		s_d3d12cmdlist->dispatch(groupX, groupY, 1);
	};

	// calls draw for each draw of the smoke, with its constants and what else it needs bound
	auto for_each_smoke_draw = [&](shader_stage stage, auto draw_func)
	{
		// the smoke doesn't use the light tiles, so its light takes their place
		resource_view smoke_uavs[ARRAYSIZE(uavs)];
		std::copy(std::begin(uavs), std::end(uavs), smoke_uavs);
		smoke_uavs[1 + TraceOutput_Count] = s_smoke_light_uav.handle();

		uint32_t param_index = 0;
		for (param_index = 0; param_index < ARRAYSIZE(updates); param_index++)
		{
			descriptor_set_update update = updates[param_index];
			if (update.type == descriptor_type::unordered_access_view)
				update.descriptors = smoke_uavs;
			if (((uint64_t *)update.descriptors)[0] != 0)
				s_d3d12cmdlist->push_descriptors(stage, s_pipeline_layout, param_index, update);
		}

		// the root signature has no space for more constants, so these replace some that the smoke doesn't use
		RtConstants smoke_cb = cb;
		smoke_cb.prevViewProj = get_active_viewproj();
		smoke_cb.pathCount = 0; // where the light of the draw starts
		for (const bvh_manager::SmokeDraw &draw : s_bvh_manager.get_smoke_draws())
		{
			if (smoke_cb.pathCount + draw.index_count > MaxSmokeIndices)
				break;

			static_assert(sizeof(smoke_cb.pad) == sizeof(draw.instance_id));
			memcpy(&smoke_cb.pad, &draw.instance_id, sizeof(smoke_cb.pad));
			s_d3d12cmdlist->push_constants(stage, s_pipeline_layout, param_index, 0, sizeof(smoke_cb) / sizeof(int), &smoke_cb);
			draw_func(draw);
			smoke_cb.pathCount += draw.index_count;
		}
	};

	auto draw_smoke = [&]()
	{
		render_pass_render_target_desc rt_desc = {
			.view = s_output_rtv.handle(),
		};
		s_d3d12cmdlist->begin_render_pass(1, &rt_desc, nullptr);
		const viewport viewport = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
		s_d3d12cmdlist->bind_viewports(0, 1, &viewport);
		const rect scissor_rect = { 0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height) };
		s_d3d12cmdlist->bind_scissor_rects(0, 1, &scissor_rect);

		s_d3d12cmdlist->bind_pipeline_layout(pipeline_stage::all_graphics, s_pipeline_layout);
		s_d3d12cmdlist->bind_pipeline(pipeline_stage::all_graphics, s_smoke_pipeline);
		for_each_smoke_draw(shader_stage::all_graphics, [](const bvh_manager::SmokeDraw &draw) {
			s_d3d12cmdlist->draw(draw.index_count, 1, 0, 0); // the shader reads the indices
		});
		s_d3d12cmdlist->end_render_pass();
	};

	timing::start_timer(s_d3d12cmdlist, s_rt_timer);
	dispatch(s_pipeline);
	timing::stop_timer(s_d3d12cmdlist, s_rt_timer);
	s_light_tiles.end_frame(s_d3d12cmdlist, get_active_viewproj());

	run_denoiser(width, height);

	// always time this too. it comes before the glow, because the sparks are mostly in front of the smoke
	timing::start_timer(s_d3d12cmdlist, s_smoke_timer);
	timing::start_timer(s_d3d12cmdlist, s_smoke_light_timer);
	if (should_draw_smoke())
	{
		s_d3d12cmdlist->bind_pipeline_layout(pipeline_stage::compute_shader, s_pipeline_layout);
		s_d3d12cmdlist->bind_pipeline(pipeline_stage::compute_shader, s_smoke_light_pipeline);
		for_each_smoke_draw(shader_stage::compute, [](const bvh_manager::SmokeDraw &draw) {
			s_d3d12cmdlist->dispatch(draw.index_count / 6, 1, 1); // one group for each puff
		});
		s_d3d12cmdlist->barrier(s_smoke_light.handle(), resource_usage::unordered_access, resource_usage::unordered_access);
	}
	timing::stop_timer(s_d3d12cmdlist, s_smoke_light_timer);
	if (should_draw_smoke())
	{
		const resource written[] = { s_output.handle(), s_trace_outputs[TraceOutput_HitDistance].handle() };
		const resource_usage uav_state[] = { resource_usage::unordered_access, resource_usage::unordered_access };
		const resource_usage draw_state[] = { resource_usage::render_target, resource_usage::unordered_access };
		s_d3d12cmdlist->barrier(ARRAYSIZE(written), written, uav_state, draw_state);
		draw_smoke();
		s_d3d12cmdlist->barrier(s_output.handle(), resource_usage::render_target, resource_usage::unordered_access);
	}
	timing::stop_timer(s_d3d12cmdlist, s_smoke_timer);

	// always time this too. it comes before the fog, which is also in front of the light flares
	timing::start_timer(s_d3d12cmdlist, s_glow_timer);
	if (should_draw_glow())
	{
		const resource written[] = { s_output.handle(), s_trace_outputs[TraceOutput_HitDistance].handle() };
		const resource_usage uav_state[] = { resource_usage::unordered_access, resource_usage::unordered_access };
		s_d3d12cmdlist->barrier(ARRAYSIZE(written), written, uav_state, uav_state);
		dispatch(s_glow_pipeline);
		s_d3d12cmdlist->barrier(s_output.handle(), resource_usage::unordered_access, resource_usage::unordered_access);
	}
	timing::stop_timer(s_d3d12cmdlist, s_glow_timer);

	draw_fog(width, height, tlas_srv, {
		.lights = get_srv2(lights_srv),
		.mesh_lights = get_srv2(mesh_lights_srv),
		.light_triangles = get_srv2(light_triangles_srv),
		.profiles = get_srv2(light_profiles_srv),
		.sky = get_srv2(sky_srv),
	});

	// always time this too
	timing::start_timer(s_d3d12cmdlist, s_rain_timer);
	if (should_draw_rain())
	{
		const resource written[] = { s_output.handle(), s_trace_outputs[TraceOutput_HitDistance].handle() };
		const resource_usage uav_state[] = { resource_usage::unordered_access, resource_usage::unordered_access };
		s_d3d12cmdlist->barrier(ARRAYSIZE(written), written, uav_state, uav_state);
		dispatch(s_rain_pipeline);
	}
	timing::stop_timer(s_d3d12cmdlist, s_rain_timer);
	s_light_triangles.end_frame(s_d3d12cmdlist);

	s_material_editor.update({
		.cmd_list = s_d3d12cmdlist,
		.tlas = tlas_srvs,
		.inv_viewproj = cb.viewMatrix,
		.view_pos = getViewPos(),
		.width = width,
		.height = height,
		.instance_draws = s_bvh_manager.get_instance_draws(),
	});
	s_skinning.end_frame(s_d3d12cmdlist);

	s_d3d12cmdlist->barrier(s_output.handle(), resource_usage::unordered_access, resource_usage::shader_resource);
}

void blit(uint32_t width, uint32_t height, resource_desc target_desc, resource target)
{
	// debug layer causes a crash when binding the unwrapped render target
	if (s_d3d_debug_enabled)
		return;

	resource_view rtv;
	{
		resource_view_desc rtv_desc(target_desc.texture.format);
		s_d3d12device->create_resource_view(target, resource_usage::render_target, rtv_desc, &rtv);
		scopedresourceview delayfree(s_d3d12device, rtv);
	}

	s_d3d12cmdlist->bind_pipeline(pipeline_stage::all_graphics, s_blit_pipeline);

	render_pass_render_target_desc rt_desc = {
		.view = rtv,
	};
	s_d3d12cmdlist->begin_render_pass(1, &rt_desc, nullptr);

	descriptor_set_update updates[] = {
	   {
		   .count = 1,
		   .type = descriptor_type::shader_resource_view,
		   .descriptors = &s_output_srv, // bind output of trace pass
	   },
	};
	s_d3d12cmdlist->push_descriptors(shader_stage::pixel, s_blit_layout, 0, updates[0]);

	// debug views and the furnace test are shown as they are
	const Denoiser *denoiser = get_active_denoiser();
	const bool show_raw = s_ui_show_debug != DebugView_None || s_ui_furnace || (denoiser && denoiser->shows_debug_view());
	BlitConstants cb = {};
	cb.exposure = show_raw ? 1.0f : exp2f(s_ui_exposure);
	cb.toneMap = !show_raw && s_ui_tone_map;
	s_d3d12cmdlist->push_constants(shader_stage::pixel, s_blit_layout, 1, 0, sizeof(cb) / sizeof(int), &cb);

	const viewport viewport = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
	s_d3d12cmdlist->bind_viewports(0, 1, &viewport);
	const rect scissor_rect = { 0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height) };
	s_d3d12cmdlist->bind_scissor_rects(0, 1, &scissor_rect);

	s_d3d12cmdlist->draw(3, 1, 0, 0);

	s_d3d12cmdlist->end_render_pass();
}

void on_tech_render(effect_runtime *runtime, effect_technique technique, command_list *cmd_list, resource_view rtv, resource_view rtv_srgb)
{
	//const auto tech = reinterpret_cast<const technique *>(technique.handle);



	// check name, grab resources, submit commandlist
}

bool on_tech_pass_render(effect_runtime *runtime, effect_technique technique, command_list *cmd_list, size_t pass_index)
{
	PROFILE_SCOPE("rtAddon::on_tech_pass_render");

	if (!s_ui_enable)
	{
		return false;
	}

	size_t nameLength = 0;
	runtime->get_technique_name(technique, 0, &nameLength);
	nameLength += 1;

	std::string name;
	name.resize(nameLength);
	runtime->get_technique_name(technique, name.data(), &nameLength);

	//make sure this is the right technique
	if (strstr(name.c_str(), "Raytracing") == nullptr)
	{
		return false;
	}

	//we replace the "dummy" technique pass at index 0
	if (pass_index != 0)
	{
		//update the pass uniforms 1st before returning
		auto full = runtime->find_uniform_variable("Simple.fx", "g_showRtResult");

		// don't display the rt results if no 3d scene is being rendered or we're not enabled
		const bool showRtResult = s_frame_state.got_viewproj && s_ui_show_rt && s_ui_enable;
		runtime->set_uniform_value_bool(full, &showRtResult, 1);
		return false;
	}

	descriptor_set outputs;
	span<const resource> resources;
	runtime->get_technique_pass_storage(technique, pass_index, &outputs);
	runtime->get_technique_pass_resources(technique, pass_index, &resources);

	if (resources.size() == 0)
		return false;

	update_rt();

	if (s_tlas.scene.handle() == 0)
	{
		return false;
	}

	// don't do the trace/blit if we're not displaying
	if ((s_ui_show_rt) == false)
	{
		s_skinning.end_frame(s_d3d12cmdlist);

		// if we skip "rendering", we still need to flush the d3d12 command list
		uint64_t signal = 0, fence = 0;
		s_d3d12cmdqueue->flush_immediate_command_list(&signal, &fence);
		s_bvh_manager.on_submit(fence, signal);
		return true;
	}

	resource output_target = resources[0];

	resource res12 = lock_resource(runtime->get_device(), s_d3d12cmdqueue, output_target);
	{
		resource_desc src_desc = s_d3d12device->get_resource_desc(res12);

		uint32_t width, height;
		runtime->get_screenshot_width_and_height(&width, &height);
		do_trace(width, height, src_desc);
		blit(width, height, src_desc, res12);
	}

	uint64_t signal = 0, fence = 0;
	s_d3d12cmdqueue->flush_immediate_command_list(&signal, &fence);
	s_bvh_manager.on_submit(fence, signal);

	ID3D12Fence *fence12 = reinterpret_cast<ID3D12Fence *>(fence);
	unlock_resource(runtime->get_device(), signal, fence12, output_target);

	timing::set_fence(fence, signal);

	//return true to skip the reshade runtime from drawing the pass
	return true;
}

static void draw_light_db(reshade::api::effect_runtime *)
{
	// starts with the values in lightdb.json, and F11 goes back to them
	lightdb::Sun &sun = lightdb::get_sun();
	ImGui::SliderFloat("Sun Azimuth: ", &sun.azimuth, 0.0f, 360.0f);
	ImGui::SliderFloat("Sun Elevation: ", &sun.elevation, -90.0f, 90.0f);
	ImGui::InputFloat("Sun Intensity: ", &sun.intensity, 0.1f, 0.5f);
	ImGui::InputFloat("Sun Radius: ", &sun.radius, 0.05f, 0.5f);

	bool lights_changed = ImGui::SliderFloat3("Sky Color", s_ui_sky_color, 0.0f, 0.3f);
	lights_changed |= ImGui::Checkbox("Sky Tint Of The Game", &s_ui_sky_tint);
	lights_changed |= ImGui::SliderFloat("Sky Brightness", &s_ui_sky_brightness, 0.0f, 10.0f);
	lights_changed |= ImGui::Checkbox("Local Lights", &s_ui_local_lights);
	// otherwise, a lamp only shines after the game has drawn it once
	if (ImGui::Checkbox("Lamps From Level File", &s_ui_level_lamps))
	{
		s_lights.enable_level_lamps(s_ui_level_lamps);
		lights_changed = true;
	}
	// a level or F11 loads the one of the light db again
	lights_changed |= ImGui::SliderFloat("Exposure (EV100, higher is darker)", &lightdb::get_exposure(), -4.0f, 16.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::Text("white is %.1f cd/m2", lightdb::get_white_luminance());
	lights_changed |= ImGui::SliderFloat("Local Light Brightness", &s_ui_local_light_brightness, 0.0f, 10.0f);
	// how the lights for the reservoir are picked: by a quick estimate of every light, or evenly without looking at them
	if (ImGui::Checkbox("Random Light Candidates", &s_ui_random_lights))
		s_reload_shaders = true;
	// one random light from each range of the list, instead of evenly spaced ones
	if (s_ui_random_lights)
	{
		lights_changed |= ImGui::Checkbox("Random Light Per Range", &s_ui_light_ranges);
		// prefer lights that reached the same part of the screen in the last frame
		lights_changed |= ImGui::Checkbox("Prefer Visible Lights", &s_ui_light_tiles);
		// how often the other lights get picked, compared to the visible ones. 1 is the same as not preferring any
		if (s_ui_light_tiles)
			lights_changed |= ImGui::SliderFloat("Weight Of Other Lights", &s_ui_unseen_light_weight, 0.001f, 1.0f, "%.3f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
	}
	const int max_candidates = s_ui_random_lights ? 32 : 8;
	s_ui_light_candidates = std::min(s_ui_light_candidates, max_candidates);
	lights_changed |= ImGui::SliderInt("Light Candidates", &s_ui_light_candidates, 1, max_candidates, "%d", ImGuiSliderFlags_AlwaysClamp);
	lights_changed |= ImGui::SliderFloat("Skip Shadow Rays Below", &s_ui_dim_light, 0.0f, 0.2f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	// this also shows or hides the fog of the game, which is in the history of the denoiser
	lights_changed |= ImGui::Checkbox("Fog", &s_ui_fog);
	bool fog_changed = false;
	if (s_ui_fog)
	{
		// starts with the values in lightdb.json, same as the sun
		HeightFog &fog = lightdb::get_height_fog();
		fog_changed |= ImGui::SliderFloat("Fog Density", &fog.density, 0.0f, 0.2f, "%.4f", ImGuiSliderFlags_Logarithmic);
		fog_changed |= ImGui::SliderFloat3("Fog Color", &fog.color.x, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		fog_changed |= ImGui::DragFloat("Fog Height", &fog.height, 0.5f, -1e5f, 1e5f, "%.1f");
		fog_changed |= ImGui::SliderFloat("Fog Falloff", &fog.falloff, 1.0f, 1000.0f, "%.1f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
		fog_changed |= ImGui::SliderFloat("Fog Forward Scattering", &fog.forward, -0.95f, 0.95f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		fog_changed |= ImGui::SliderFloat("Fog Back Scattering", &fog.back, -0.95f, 0.95f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		fog_changed |= ImGui::SliderFloat("Fog Back Share", &fog.back_share, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		fog_changed |= ImGui::Checkbox("Fog Shadow Rays", &s_ui_fog_shadows);
		fog_changed |= ImGui::Checkbox("Fog Half Size", &s_ui_fog_half_size);
	}
	if (fog_changed)
		s_light_fog.reset();
	if (lights_changed)
	{
		s_light_fog.reset();
		// the old light would take seconds to fade out of the history
		s_denoiser_has_history = false;
	}
	ImGui::Text("rain: %.2f, wetness: %.2f", s_weather.rain, s_weather.wetness);
	ImGui::Text("covered places: %zu", s_covered_places.size());
	ImGui::Checkbox("Dry Under Roofs", &s_ui_dry_under_roofs);
	ImGui::Checkbox("Wetness Of The Game", &s_ui_game_wetness);
	if (!s_ui_game_wetness)
		ImGui::SliderFloat("Wetness", &s_ui_wetness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (ImGui::Checkbox("Force Rain", &s_ui_force_rain))
		game_weather::force_rain(s_ui_force_rain);
	ImGui::Text("level: %s, lamps in its file: %zu, lights now: %zu", lightdb::get_level().c_str(), s_lights.get_level_lamp_count(), s_lights.get_lights().size());
	for (const RtLight &light : s_lights.get_lights())
	{
		if (light.type == Light_Disc)
			ImGui::Text("disc at %.2f %.2f %.2f, direction %.2f %.2f %.2f, radius %.2f",
				light.pos.x, light.pos.y, light.pos.z, light.dir.x, light.dir.y, light.dir.z, light.radius);
		else if (light.type == Light_Rect)
			ImGui::Text("rect at %.2f %.2f %.2f, direction %.2f %.2f %.2f, size %.2f x %.2f",
				light.pos.x, light.pos.y, light.pos.z, light.dir.x, light.dir.y, light.dir.z, 2.0f * light.half_length, 2.0f * light.half_width);
		else if (light.type == Light_Mesh)
			ImGui::Text("mesh at %.2f %.2f %.2f, radius %.2f, area %.4f", light.pos.x, light.pos.y, light.pos.z, light.radius, light.area);
	}
}

static void draw_ui(reshade::api::effect_runtime *)
{
	ImGui::Checkbox("Enable", &s_ui_enable);
	ImGui::Checkbox("Pause", &s_ui_pause);

	ImGui::SliderFloat("ViewFov: ", &s_ui_fov, 0, 90.0f);

	bool use_game_camera = s_ui_use_game_camera;
	ImGui::Checkbox("UseGameCamera", &s_ui_use_game_camera);
	ImGui::Checkbox("Show Rt result", &s_ui_show_rt);

	const XMVECTOR view_pos = getViewPos();
	ImGui::Text("camera at %.2f %.2f %.2f", XMVectorGetX(view_pos), XMVectorGetY(view_pos), XMVectorGetZ(view_pos));

	if (s_keyframes.is_replaying())
	{
		ImGui::Text("replay: keyframe %u of %u, F9 stops", uint32_t(s_keyframes.get_replay_index() + 1), uint32_t(s_keyframes.get_count()));
	}
	else
	{
		ImGui::Text("%u keyframes, F8 adds one, F9 replays them", uint32_t(s_keyframes.get_count()));
		ImGui::SameLine();
		if (ImGui::Button("Remove Last"))
			s_keyframes.remove_last();
	}

	ImGui::Checkbox("Render Before UI", &s_ui_render_before_ui);

	ImGui::SliderInt("DrawCallBegin: ", &s_ui_drawCallBegin, 0, s_frame_state.draw_count);
	ImGui::SliderInt("DrawCallEnd: ", &s_ui_drawCallEnd, 0, s_frame_state.draw_count);

	// debug view elements
	{
		const char *debug_views[] = {
			"none", "instanceid", "normals", "uvs", "color", "mtrl", "texture", "motion",
			"pt diffuse", "pt specular", "pt base color", "pt emission", "pt normal", "pt hit distance", "pt motion",
		};
		static_assert(ARRAYSIZE(debug_views) == DebugView_Count);

		static const char *selected_debug = debug_views[0];
		if (ImGui::BeginCombo("Draw Debug", selected_debug))
		{
			for (int n = 0; n < ARRAYSIZE(debug_views); n++)
			{
				CONST bool is_selected = (selected_debug == debug_views[n]); // You can store your selection however you want, outside or inside your objects
				if (ImGui::Selectable(debug_views[n], is_selected))
				{
					selected_debug = debug_views[n];
					s_ui_show_debug = n;
				}

				if (is_selected)
				{
					ImGui::SetItemDefaultFocus();   // You may set the initial focus when opening the combo (scrolling + for keyboard navigation support)
					s_ui_show_debug = n;
				}

			}
			ImGui::EndCombo();
		}
		if (ImGui::BeginTable("channel_table", 5))
		{
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			if (ImGui::RadioButton("R", s_ui_debug_channel == 0))
			{
				s_ui_debug_channel = 0;
			}
			ImGui::TableNextColumn();
			if (ImGui::RadioButton("G", s_ui_debug_channel == 1))
			{
				s_ui_debug_channel = 1;
			}
			ImGui::TableNextColumn();
			if (ImGui::RadioButton("B", s_ui_debug_channel == 2))
			{
				s_ui_debug_channel = 2;
			}
			ImGui::TableNextColumn();
			if (ImGui::RadioButton("A", s_ui_debug_channel == 3))
			{
				s_ui_debug_channel = 3;
			}
			ImGui::TableNextColumn();
			if (ImGui::RadioButton("RGB", s_ui_debug_channel == 4))
			{
				s_ui_debug_channel = 4;
			}
			ImGui::EndTable();
		}
	}	

	{
		const char *names[ARRAYSIZE(s_denoisers)];
		for (int i = 0; i < ARRAYSIZE(s_denoisers); i++)
			names[i] = s_denoisers[i] ? s_denoisers[i]->name() : "None";

		const int prev_denoiser = s_ui_denoiser;
		if (ImGui::Combo("Denoiser", &s_ui_denoiser, names, ARRAYSIZE(names)) && prev_denoiser != s_ui_denoiser)
		{
			if (s_denoisers[prev_denoiser])
				s_denoisers[prev_denoiser]->free();
			s_denoiser_has_history = false;
		}
		if (s_denoisers[s_ui_denoiser])
			s_denoisers[s_ui_denoiser]->draw_ui();
	}

	ImGui::SliderFloat("Exposure", &s_ui_exposure, -5.0f, 5.0f);
	ImGui::Checkbox("Tone Mapping", &s_ui_tone_map);

	ImGui::Checkbox("Write All Denoiser Outputs", &s_ui_write_all_outputs);
	ImGui::Checkbox("Enable Transparent", &s_ui_transparent_enable);
	ImGui::Checkbox("Animate Characters", &s_ui_animate_characters);

	// energy check: nothing should be brighter than the background.
	// closed areas get darker when paths run out, raise the path count to rule that out
	if (ImGui::Checkbox("Furnace Test", &s_ui_furnace))
	{
		s_denoiser_has_history = false;
	}

	int path_count = s_ui_pathtrace_path_count;
	ImGui::SliderInt("Pathtrace path count: ", &s_ui_pathtrace_path_count, 1, 10);
	ImGui::SliderInt("Pathtrace iter count: ", &s_ui_pathtrace_iter_count, 1, 10);
	ImGui::InputFloat("Pathtrace bounce boost", &s_ui_bounce_boost, 0.1f, 0.5f);
	ImGui::InputFloat("Max Ray Distance", &s_ui_max_t, 1.0f, 10.0f);

	float timer = timing::get_timer_value(s_rt_timer);
	ImGui::Text("trace: %.2fms", timer);
	ImGui::Text("light triangles: %.2fms", timing::get_timer_value(s_light_triangles_timer));
	ImGui::Text("sky: %.2fms", timing::get_timer_value(s_sky_timer));
	ImGui::Text("denoise: %.2fms", timing::get_timer_value(s_denoiser_timer));
	ImGui::Text("fog: %.2fms", timing::get_timer_value(s_fog_timer));
	ImGui::Text("rain: %.2fms", timing::get_timer_value(s_rain_timer));
	ImGui::Text("smoke: %.2fms (light: %.2fms)", timing::get_timer_value(s_smoke_timer), timing::get_timer_value(s_smoke_light_timer));
	ImGui::Text("glow: %.2fms", timing::get_timer_value(s_glow_timer));
	ImGui::Text("animation: %.2fms, %u meshes, %u vertices",
		timing::get_timer_value(s_animation_timer), s_skinning.get_mesh_count(), s_skinning.get_vertex_count());

	if (path_count != s_ui_pathtrace_path_count || use_game_camera != s_ui_use_game_camera)
	{
		s_denoiser_has_history = false;
	}
}

static void draw_material_editor(reshade::api::effect_runtime *runtime)
{
	s_material_editor.draw_ui(runtime);
}

static void on_init_runtime(effect_runtime *runtime)
{
	reshade::config_get_value(runtime, "APP", "EnableGraphicsDebugLayer", s_d3d_debug_enabled);
	reshade::config_get_value(runtime, "RT-ADDON", "ShowRtEnable", s_ui_show_rt);
	reshade::config_get_value(runtime, "RT-ADDON", "PathLength", s_ui_pathtrace_path_count);
	reshade::config_get_value(runtime, "RT-ADDON", "PathSampleCount", s_ui_pathtrace_iter_count);

	uint32_t width;
	uint32_t height;
	runtime->get_screenshot_width_and_height(&width, &height);

	s_camera.init(60.0f * math::DegToRad, width / float(height));
	s_camera.place(XMVectorSet(0.0f, 0.0f, 5.0f, 0.0f));
	s_camera.move_forward(-7.0f);
}

static void do_init()
{
	s_bvh_manager.init();

	// the build copies the file from the source directory, so changes have to be saved there too
	const std::filesystem::path source_path = std::filesystem::path(__FILE__).replace_filename("mtrldb.json");
	mtrldb::load_db("mtrldb.json", source_path.is_absolute() ? source_path.string() : "");
	lightdb::load_db("lightdb.json");
	game_material_table::load("GLOBAL/GLOBALB.BUN");
}

static void do_shutdown()
{
	s_tlas.scene.free();
	s_tlas.glow.free();
	s_light_tiles.free();
	s_light_triangles.free();
	s_light_fog.free();
	s_sky.free();
	s_skinning.free();
	s_output.free();

	s_output_uav.free();
	s_output_srv.free();

	for (uint32_t i = 0; i < TraceOutput_Count; i++)
	{
		s_trace_outputs[i].free();
		s_trace_output_uavs[i].free();
		s_trace_output_srvs[i].free();
	}

	for (Denoiser *denoiser : s_denoisers)
	{
		if (denoiser)
			denoiser->free();
	}
	s_material_editor.free();
	s_lights.free();

	s_bvh_manager.destroy();

	s_empty_buffer.free();
	s_empty_srv.free();
	s_smoke_light.free();
	s_smoke_light_uav.free();

	s_dynamic_resources.clear();
	s_content_hashes.clear();
	s_shadow_resources.clear();

	timing::destroy(s_d3d12device);

	// all resource frees must happen before this as they will add to the deferred delete list
	// otherwise the delete order doesn't matter (resources vs srvs)
	doDeferredDeletesAll();
}

extern "C" __declspec(dllexport) const char *NAME = "Rt Addon";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Provide ray tracing functionality.";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID)
{
	switch (fdwReason)
    {
    case DLL_PROCESS_ATTACH:
		if (!reshade::register_addon(hModule))
			return FALSE;
		reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::register_event<reshade::addon_event::init_device>(on_init_device);
		reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
		reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::register_event<reshade::addon_event::init_command_queue>(on_init_command_queue);
		reshade::register_event<reshade::addon_event::destroy_command_queue>(on_destroy_command_queue);
		reshade::register_event<reshade::addon_event::init_resource>(on_init_resource);
		reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
		reshade::register_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
		reshade::register_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
		reshade::register_event<reshade::addon_event::map_texture_region>(on_map_texture_region);
		reshade::register_event<reshade::addon_event::unmap_texture_region>(on_unmap_texture_region);
		reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
		reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
		reshade::register_event<reshade::addon_event::draw>(on_draw);
		reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::register_event<reshade::addon_event::bind_pipeline_states>(on_bind_pipeline_states);
		reshade::register_event<reshade::addon_event::bind_index_buffer>(on_bind_index_buffer);
		reshade::register_event<reshade::addon_event::bind_vertex_buffers>(on_bind_vertex_buffers);
		reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
		reshade::register_event<reshade::addon_event::push_constants>(on_push_constants);
		reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
		reshade::register_event<reshade::addon_event::reshade_present>(on_present);
		reshade::register_event<reshade::addon_event::reshade_render_technique_pass>(on_tech_pass_render);
		reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_runtime);
		reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_cmd_list);
		reshade::register_event<reshade::addon_event::execute_command_list>(on_execute_cmd_list);

		reshade::register_overlay(nullptr, draw_ui);
		reshade::register_overlay("Material Editor", draw_material_editor);
		reshade::register_overlay("Light DB", draw_light_db);

		do_init();
		level_detection::init();
		game_car::init();
		register_state_tracking();
		break;
    case DLL_PROCESS_DETACH:
		level_detection::shutdown();
		do_shutdown();
		unregister_state_tracking();

		reshade::unregister_addon(hModule);
        break;
    }
    return TRUE;
}

