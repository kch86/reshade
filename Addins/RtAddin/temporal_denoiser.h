#pragma once

#include "denoiser.h"

// averages each surface over time. follows moving objects and the camera, but does no spatial filtering
class TemporalDenoiser : public Denoiser
{
public:
	const char *name() const override { return "Temporal"; }
	uint32_t required_outputs() const override;
	bool wants_jitter() const override { return m_jitter; }
	bool shows_debug_view() const override { return m_show_motion; }
	void load(reshade::api::device *device) override;
	void denoise(const DenoiserFrame &frame) override;
	void draw_ui() override;
	void free() override;

private:
	struct Texture
	{
		scopedresource res;
		scopedresourceview srv, uav;
	};

	// one side is read while the other is written, and they swap every frame
	struct History
	{
		Texture radiance; // everything but the specular light. a: number of accumulated frames
		Texture distance; // from the camera
		Texture specular; // same as radiance. reflections move in a different way than the surface
	};

	void create_textures(uint32_t width, uint32_t height);

	reshade::api::device *m_device = nullptr;
	reshade::api::pipeline_layout m_layout = {};
	reshade::api::pipeline m_pipeline = {};

	History m_history[2];
	uint32_t m_current = 0;
	uint32_t m_width = 0, m_height = 0;
	uint32_t m_frame_index = 0; // only for random numbers

	DirectX::XMMATRIX m_prev_viewproj;
	DirectX::XMVECTOR m_prev_view_pos;

	int m_max_history = 128;
	int m_max_moving_history = 32;
	bool m_jitter = true;
	float m_firefly_limit = 16.0f;
	bool m_show_motion = false;
};
