#pragma once

#include <vector>

#include <DirectXMath.h>
#include <reshade.hpp>

#include "raytracing.h"
#include "Shaders/FogShared.h"

// fog around the lights, or a fog everywhere that all lights shine on: marches through it and adds the result to the final image
// after the denoiser. see Shaders/Fog_march.hlsl, Shaders/Fog_height.hlsl and Shaders/Fog_resolve.hlsl
class LightFog
{
public:
	struct Frame
	{
		reshade::api::command_list *cmd_list = nullptr;
		uint32_t width = 0;
		uint32_t height = 0;

		reshade::api::resource_view tlas = {};
		bool is_height_fog = false; // or fog volumes

		// RtFogVolumes, or RtLights for the height fog
		reshade::api::resource_view lights = {};
		uint32_t light_count = 0;
		reshade::api::resource_view light_profiles = {}; // see SceneLights::upload_profiles
		reshade::api::sampler sampler = {}; // bilinear

		// TraceOutput_HitDistance, in the unordered_access state
		reshade::api::resource hit_distance = {};
		reshade::api::resource_view hit_distance_srv = {};

		// final image, in the unordered_access state
		reshade::api::resource target = {};
		reshade::api::resource_view target_uav = {};

		DirectX::XMMATRIX viewproj;
		DirectX::XMVECTOR view_pos;
		DirectX::XMFLOAT2 jitter = { 0.0f, 0.0f }; // same as in DenoiserFrame
		const std::vector<RtLight> *scene_lights = nullptr; // all of them, to see if one moves

		float strength = 1.0f; // only for the volumes

		// only for the height fog
		HeightFog height_fog = {};
		reshade::api::resource_view mesh_lights = {};
		reshade::api::resource_view light_triangles = {};
		reshade::api::resource_view sky = {}; // see Sky
		bool has_sky = false;
		DirectX::XMFLOAT3 sky_color = {}; // see FogConstants
		bool shadows = true;
		bool half_size = true; // march one of 4 pixels
	};

	// creates the pipelines again when it is called again
	void load(reshade::api::device *device);
	void draw(const Frame &frame);
	// the next frame starts without a history. call this when there is no fog, or when it changed. draw() does it for another size
	void reset() { m_has_history = false; }
	void free();

private:
	struct Pass
	{
		reshade::api::pipeline_layout layout = {};
		reshade::api::pipeline pipeline = {};
	};
	struct LightPos
	{
		uint32_t type; // LightType
		DirectX::XMFLOAT3 pos;
	};
	struct Texture
	{
		scopedresource res;
		scopedresourceview srv, uav;
	};

	void create_textures(uint32_t width, uint32_t height, uint32_t scale);
	// compares with the last frame, and remembers this one
	bool has_camera_moved(const Frame &frame);
	bool have_lights_moved(const std::vector<RtLight> &lights);

	reshade::api::device *m_device = nullptr;
	Pass m_march; // of the volumes
	Pass m_height_march;
	Pass m_resolve; // of the volumes
	Pass m_height_resolve;

	Texture m_fog; // of this frame
	Texture m_history[2]; // one is read while the other is written, and they swap every frame
	Texture m_surface[2]; // distance of the surfaces behind the fog of m_history
	uint32_t m_current = 0;
	uint32_t m_width = 0, m_height = 0;
	uint32_t m_scale = 0; // see FogConstants
	uint32_t m_frame_index = 0; // only for random numbers
	bool m_has_history = false;
	DirectX::XMMATRIX m_prev_viewproj = DirectX::XMMatrixIdentity();
	DirectX::XMVECTOR m_prev_view_pos = DirectX::XMVectorZero();
	std::vector<LightPos> m_prev_lights;
};
