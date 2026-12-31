#pragma once

#include "denoiser.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace nrd
{
	struct Instance;
	struct DispatchDesc;
	struct ResourceDesc;
}

// NVIDIA Real-time Denoisers (deps/nrd). blurs the diffuse and specular light over time and between pixels, together in the same passes.
// converts the path tracer outputs to the inputs of NRD, runs its compute shaders, and puts the image together again
class NrdDenoiser : public Denoiser
{
public:
	enum class Method
	{
		Reblur, // blurs in a radius that shrinks with the length of the history
		Relax, // blurs with a-trous wavelets, guided by the variance
	};

	NrdDenoiser(Method method) : m_method(method) {}

	const char *name() const override { return m_method == Method::Reblur ? "NRD REBLUR" : "NRD RELAX"; }
	uint32_t required_outputs() const override;
	bool shows_debug_view() const override { return m_validation; }
	void load(reshade::api::device *device) override;
	void denoise(const DenoiserFrame &frame) override;
	void draw_ui() override;
	void free() override;

private:
	struct Texture
	{
		scopedresource res;
		scopedresourceview srv, uav;
		reshade::api::resource_usage state = reshade::api::resource_usage::unordered_access;
		bool written = false; // since the last barrier
	};

	// the matrices are in the layout of nrd::CommonSettings
	struct Camera
	{
		float world_to_view[16];
		float view_to_clip[16];
		DirectX::XMFLOAT3 dir;
	};

	struct PassTime
	{
		std::string name;
		uint32_t timer;
	};

	static Camera get_camera(const DenoiserFrame &frame);

	void create_layouts();
	void create_instance(uint32_t width, uint32_t height);
	void create_texture(Texture &texture, reshade::api::format format, uint32_t width, uint32_t height);
	reshade::api::pipeline create_pipeline(reshade::api::pipeline_layout layout, const std::string &file_name);
	reshade::api::pipeline get_nrd_pipeline(const char *shader_identifier);
	Texture &get_texture(const nrd::ResourceDesc &desc);

	void apply_settings(const DenoiserFrame &frame, const Camera &camera, bool reset);
	void use_texture(Texture &texture, reshade::api::resource_usage usage);
	void flush_barriers(reshade::api::command_list *cmd_list);
	void run_own_pass(const DenoiserFrame &frame, const Camera &camera, bool reset, bool prepare);
	void run_nrd_passes(const DenoiserFrame &frame);
	void start_pass(reshade::api::command_list *cmd_list, const char *pass_name);
	void stop_pass(reshade::api::command_list *cmd_list);

	const Method m_method;
	reshade::api::device *m_device = nullptr;

	// all shaders of NRD share a layout, and so do our own two
	reshade::api::pipeline_layout m_nrd_layout = {};
	reshade::api::pipeline_layout m_own_layout = {};
	reshade::api::pipeline m_prepare_pipeline = {};
	reshade::api::pipeline m_resolve_pipeline = {};
	std::unordered_map<std::string, reshade::api::pipeline> m_nrd_pipelines; // by the name of the file
	reshade::api::sampler m_samplers[2] = {};

	nrd::Instance *m_instance = nullptr;
	uint32_t m_width = 0, m_height = 0;
	uint32_t m_frame_index = 0;
	Camera m_prev_camera = {};
	DirectX::XMMATRIX m_prev_viewproj = {};
	Texture m_average_emission[2]; // of see-through surfaces, for the last and for this frame
	uint32_t m_average_emission_index = 0; // the one for this frame
	Texture m_reflection_motion; // of the mirror images, only RELAX uses it

	std::vector<Texture> m_user_textures; // inputs and outputs, by nrd::ResourceType
	std::vector<Texture> m_permanent_textures;
	std::vector<Texture> m_transient_textures;
	uint64_t m_texture_size = 0; // of all of them, in bytes

	// one part for each frame that the gpu can still be working on
	scopedresource m_constants;
	uint32_t m_constants_frame = 0;

	std::vector<reshade::api::resource> m_barrier_resources;
	std::vector<reshade::api::resource_usage> m_barrier_old, m_barrier_new;

	std::vector<PassTime> m_pass_times;

	// settings
	int m_max_history = 30;
	int m_max_fast_history = 6;
	int m_max_stabilized_history = 63;
	int m_hit_distance_area = 1; // index into 3x3, 5x5
	float m_diffuse_prepass_radius = 30.0f;
	float m_specular_prepass_radius = 50.0f;
	float m_max_blur_radius = 30.0f;
	int m_atrous_iterations = 5;
	bool m_antifirefly = true;
	float m_disocclusion_threshold = 0.01f;
	float m_see_through_threshold = 0.2f;
	float m_split_screen = 0.0f;
	bool m_validation = false;
	bool m_time_passes = false;
};
