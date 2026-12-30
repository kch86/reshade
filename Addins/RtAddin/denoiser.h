#pragma once

#include <reshade.hpp>
#include <DirectXMath.h>
#include "raytracing.h"
#include "Shaders/RtShared.h"

// everything a denoiser gets for one frame
struct DenoiserFrame
{
	reshade::api::command_list *cmd_list = nullptr;
	uint32_t width = 0;
	uint32_t height = 0;

	// path tracer outputs in the raw format described by TraceOutput. only the ones in required_outputs() are set.
	// these are in the shader_resource state
	reshade::api::resource_view outputs[TraceOutput_Count] = {};

	// final image, in the unordered_access state
	reshade::api::resource_view target = {};

	DirectX::XMMATRIX viewproj;
	DirectX::XMVECTOR view_pos;

	// offset of this frame's primary rays from the pixel center, in pixels. viewproj doesn't include it
	DirectX::XMFLOAT2 jitter = { 0.0f, 0.0f };

	// there is no usable history, for example after a camera cut
	bool reset = false;

	// spheres in the space of the world with lamps that were switched in this frame. a lamp behind glass is in the history of the
	// glass, which has to start again there, or the lamp would fade over many frames. a: radius, 0 if there is none
	DirectX::XMFLOAT4 switched_lamps[SWITCHED_LAMPS_COUNT] = {};
};

// turns the noisy path tracer outputs into the final image.
// each denoiser converts the raw outputs to what it needs itself, the path tracer knows nothing about it
class Denoiser
{
public:
	virtual ~Denoiser() = default;

	virtual const char *name() const = 0;

	// TraceOutputs that the path tracer has to write, one bit each
	virtual uint32_t required_outputs() const = 0;

	// move the primary rays inside the pixel every frame. only useful for denoisers that average over time
	virtual bool wants_jitter() const { return false; }

	// the final image is a debug view, and shouldn't get exposure and tone mapping
	virtual bool shows_debug_view() const { return false; }

	// (re)loads the shaders
	virtual void load(reshade::api::device *device) = 0;
	virtual void denoise(const DenoiserFrame &frame) = 0;
	virtual void draw_ui() {}

	// frees the textures. called when another denoiser is selected, and at shutdown
	virtual void free() = 0;
};
