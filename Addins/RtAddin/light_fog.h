#pragma once

#include <DirectXMath.h>
#include <reshade.hpp>

#include "raytracing.h"
#include "Shaders/RtShared.h"

// fog in the cones of the lights: marches through them and adds the result to the final image after the denoiser.
// see Shaders/Fog_march.hlsl and Shaders/Fog_resolve.hlsl
class LightFog
{
public:
	struct Frame
	{
		reshade::api::command_list *cmd_list = nullptr;
		uint32_t width = 0;
		uint32_t height = 0;

		reshade::api::resource_view tlas = {};
		reshade::api::resource_view volumes = {}; // RtFogVolumes
		uint32_t volume_count = 0;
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

		float strength = 1.0f;
	};

	// creates the pipelines again when it is called again
	void load(reshade::api::device *device);
	void draw(const Frame &frame);
	// the next frame starts without a history. call this when there is no fog, or when it changed
	void reset() { m_has_history = false; }
	void free();

private:
	struct Pass
	{
		reshade::api::pipeline_layout layout = {};
		reshade::api::pipeline pipeline = {};
	};
	struct Texture
	{
		scopedresource res;
		scopedresourceview srv, uav;
	};

	void create_textures(uint32_t width, uint32_t height);

	reshade::api::device *m_device = nullptr;
	Pass m_march;
	Pass m_resolve;

	Texture m_fog; // of this frame
	Texture m_history[2]; // one is read while the other is written, and they swap every frame
	uint32_t m_current = 0;
	uint32_t m_width = 0, m_height = 0;
	uint32_t m_frame_index = 0; // only for random numbers
	bool m_has_history = false;
	DirectX::XMMATRIX m_prev_viewproj = DirectX::XMMatrixIdentity();
};
