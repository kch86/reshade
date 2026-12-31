#include <imgui/imgui.h> // has to come before reshade.hpp
#include "nrd_denoiser.h"
#include "camera.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

#include <nrd/Include/NRD.h>
#include "Shaders/NrdShared.h"
#include "timing.h"

using namespace reshade::api;
using namespace DirectX;

// order of the path tracer outputs in t0 and up
static constexpr TraceOutput s_inputs[] = {
	TraceOutput_Diffuse,
	TraceOutput_Specular,
	TraceOutput_NormalRoughness,
	TraceOutput_BaseColorMetalness,
	TraceOutput_Emission,
	TraceOutput_Motion,
	TraceOutput_HitDistance,
	TraceOutput_ReflectionMotion,
};
static constexpr uint32_t s_input_count = ARRAYSIZE(s_inputs);
static constexpr uint32_t s_own_srv_count = s_input_count + 4; // and the outputs of NRD, and the average emission
static constexpr uint32_t s_own_uav_count = 8;

// the most that REBLUR_DIFFUSE_SPECULAR and RELAX_DIFFUSE_SPECULAR use in one pass
static constexpr uint32_t s_nrd_srv_count = 18;
// our own version of RELAX_TemporalAccumulation has one more after them, see nrd/Shaders
static constexpr uint32_t s_reflection_motion_slot = s_nrd_srv_count;
static constexpr uint32_t s_nrd_uav_count = 7;

// parameters of the pipeline layout for NRD
enum : uint32_t
{
	NrdParam_Srvs,
	NrdParam_Uavs,
	NrdParam_Constants,
	NrdParam_Samplers,
};

static constexpr nrd::Identifier s_identifier = 0;

// timing::flush keeps the cpu at most two frames ahead
static constexpr uint32_t s_constants_copies = 3;
static constexpr uint32_t s_constants_alignment = 256; // of d3d12
static constexpr uint32_t s_max_dispatches = 64; // the first frame has the most, because it clears all textures
static constexpr uint32_t s_constants_stride = 1024; // of one dispatch
static constexpr uint32_t s_constants_copy_size = s_max_dispatches * s_constants_stride;

// the timers can't be freed, so both methods use the same ones
static constexpr uint32_t s_max_pass_times = 24;
static uint32_t s_pass_timers[s_max_pass_times];
static bool s_has_pass_timers = false;

static format convert_format(nrd::Format fmt)
{
	switch (fmt)
	{
		case nrd::Format::R8_UNORM: return format::r8_unorm;
		case nrd::Format::R8_UINT: return format::r8_uint;
		case nrd::Format::RG8_UNORM: return format::r8g8_unorm;
		case nrd::Format::RGBA8_UNORM: return format::r8g8b8a8_unorm;
		case nrd::Format::R16_UNORM: return format::r16_unorm;
		case nrd::Format::R16_UINT: return format::r16_uint;
		case nrd::Format::R16_SFLOAT: return format::r16_float;
		case nrd::Format::RG16_SFLOAT: return format::r16g16_float;
		case nrd::Format::RGBA16_SFLOAT: return format::r16g16b16a16_float;
		case nrd::Format::R32_UINT: return format::r32_uint;
		case nrd::Format::R32_SFLOAT: return format::r32_float;
		case nrd::Format::R10_G10_B10_A2_UNORM: return format::r10g10b10a2_unorm;
		case nrd::Format::R11_G11_B10_UFLOAT: return format::r11g11b10_float;
		default:
			ThrowIfFailed(false, L"NRD uses a texture format that is missing in convert_format\n");
			return format::unknown;
	}
}

static void check(nrd::Result result)
{
	ThrowIfFailed(result == nrd::Result::SUCCESS, L"NRD call failed\n");
}

// NRD names a shader like "REBLUR_Blur.cs.hlsl|NRD_SIGNAL=NRD_SIGNAL_BOTH|MODE_5X5=1". the file is REBLUR_Blur_MODE_5X5_1.cso.
// NRD_SIGNAL and NRD_MODE are left out, because they never change. see the NrdShader items in RtAddin.vcxproj
static std::string get_shader_file(const std::string &identifier)
{
	std::string file = identifier.substr(0, identifier.find('.'));

	for (size_t pos = identifier.find('|'); pos != std::string::npos; pos = identifier.find('|', pos + 1))
	{
		std::string define = identifier.substr(pos + 1, identifier.find('|', pos + 1) - pos - 1);
		if (define.rfind("NRD_SIGNAL=", 0) == 0 || define.rfind("NRD_MODE=", 0) == 0)
			continue;

		std::replace(define.begin(), define.end(), '=', '_');
		file += '_' + define;
	}

	return "nrd/" + file + ".cso";
}

uint32_t NrdDenoiser::required_outputs() const
{
	uint32_t mask = 0;
	for (TraceOutput input : s_inputs)
		mask |= 1u << input;
	return mask;
}

void NrdDenoiser::load(device *device)
{
	m_device = device;

	// there are many shaders, so only load them when they are used
	for (pipeline *own : { &m_prepare_pipeline, &m_resolve_pipeline })
	{
		if (own->handle)
			device->destroy_pipeline(*own);
		*own = {};
	}
	for (const auto &nrd_pipeline : m_nrd_pipelines)
		device->destroy_pipeline(nrd_pipeline.second);
	m_nrd_pipelines.clear();
}

void NrdDenoiser::create_layouts()
{
	const pipeline_layout_param own_params[] = {
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = s_own_srv_count, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = s_own_uav_count, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(constant_range{ .binding = 0, .count = sizeof(NrdConstants) / sizeof(int), .visibility = shader_stage::compute }),
	};
	ThrowIfFailed(m_device->create_pipeline_layout(ARRAYSIZE(own_params), own_params, &m_own_layout));

	const nrd::InstanceDesc &desc = *nrd::GetInstanceDesc(*m_instance);
	ThrowIfFailed(desc.descriptorPoolDesc.perSetTexturesMaxNum <= s_nrd_srv_count && desc.descriptorPoolDesc.perSetStorageTexturesMaxNum <= s_nrd_uav_count);
	ThrowIfFailed(desc.constantBufferMaxDataSize <= s_constants_stride && desc.samplersNum == ARRAYSIZE(m_samplers));

	const uint32_t resource_space = desc.resourcesSpaceIndex;
	const uint32_t constant_space = desc.constantBufferAndSamplersSpaceIndex;
	const pipeline_layout_param nrd_params[] = {
		pipeline_layout_param(descriptor_range{ .binding = 0, .dx_register_index = desc.resourcesBaseRegisterIndex, .dx_register_space = resource_space,
			.count = s_nrd_srv_count + 1, .visibility = shader_stage::compute, .type = descriptor_type::shader_resource_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .dx_register_index = desc.resourcesBaseRegisterIndex, .dx_register_space = resource_space,
			.count = s_nrd_uav_count, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .dx_register_index = desc.constantBufferRegisterIndex, .dx_register_space = constant_space,
			.count = 1, .visibility = shader_stage::compute, .type = descriptor_type::constant_buffer }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .dx_register_index = desc.samplersBaseRegisterIndex, .dx_register_space = constant_space,
			.count = ARRAYSIZE(m_samplers), .visibility = shader_stage::compute, .type = descriptor_type::sampler }),
	};
	ThrowIfFailed(m_device->create_pipeline_layout(ARRAYSIZE(nrd_params), nrd_params, &m_nrd_layout));

	for (uint32_t i = 0; i < desc.samplersNum; i++)
	{
		sampler_desc sampler;
		sampler.filter = desc.samplers[i] == nrd::Sampler::NEAREST_CLAMP ? filter_mode::min_mag_mip_point : filter_mode::min_mag_mip_linear;
		ThrowIfFailed(m_device->create_sampler(sampler, &m_samplers[i]));
	}
}

pipeline NrdDenoiser::create_pipeline(pipeline_layout layout, const std::string &file_name)
{
	std::ifstream file("Shaders/" + file_name, std::ios::binary);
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
	ThrowIfFailed(m_device->create_pipeline(layout, 1, &object, &result));
	return result;
}

pipeline NrdDenoiser::get_nrd_pipeline(const char *shader_identifier)
{
	const std::string file = get_shader_file(shader_identifier);

	const auto it = m_nrd_pipelines.find(file);
	if (it != m_nrd_pipelines.end())
		return it->second;

	const pipeline result = create_pipeline(m_nrd_layout, file);
	m_nrd_pipelines[file] = result;
	return result;
}

void NrdDenoiser::create_texture(Texture &texture, format fmt, uint32_t width, uint32_t height)
{
	const resource_desc desc(width, height, 1, 1, fmt, 1, memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::shader_resource);

	resource res;
	ThrowIfFailed(m_device->create_resource(desc, nullptr, resource_usage::unordered_access, &res));
	texture.res = scopedresource(m_device, res);
	texture.state = resource_usage::unordered_access;
	texture.written = false;

	resource_view srv, uav;
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::shader_resource, resource_view_desc(fmt), &srv));
	ThrowIfFailed(m_device->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(fmt), &uav));
	texture.srv = scopedresourceview(m_device, srv);
	texture.uav = scopedresourceview(m_device, uav);

	m_texture_size += format_slice_pitch(fmt, format_row_pitch(fmt, width), height);
}

void NrdDenoiser::create_instance(uint32_t width, uint32_t height)
{
	free();

	const nrd::DenoiserDesc denoiser = {
		s_identifier,
		m_method == Method::Reblur ? nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR : nrd::Denoiser::RELAX_DIFFUSE_SPECULAR,
	};
	nrd::InstanceCreationDesc creation = {};
	creation.denoisers = &denoiser;
	creation.denoisersNum = 1;
	check(nrd::CreateInstance(creation, m_instance));

	if (!m_nrd_layout.handle)
		create_layouts();

	const nrd::InstanceDesc &desc = *nrd::GetInstanceDesc(*m_instance);

	auto create_pool = [&](std::vector<Texture> &pool, const nrd::TextureDesc *descs, uint32_t count) {
		pool = std::vector<Texture>(count);
		for (uint32_t i = 0; i < count; i++)
		{
			const uint32_t factor = descs[i].downsampleFactor;
			create_texture(pool[i], convert_format(descs[i].format), (width + factor - 1) / factor, (height + factor - 1) / factor);
		}
	};
	create_pool(m_permanent_textures, desc.permanentPool, desc.permanentPoolSize);
	create_pool(m_transient_textures, desc.transientPool, desc.transientPoolSize);

	m_user_textures = std::vector<Texture>(static_cast<size_t>(nrd::ResourceType::MAX_NUM));
	auto create_user = [&](nrd::ResourceType type, format fmt) {
		create_texture(m_user_textures[static_cast<size_t>(type)], fmt, width, height);
	};
	create_user(nrd::ResourceType::IN_VIEWZ, format::r32_float);
	create_user(nrd::ResourceType::IN_NORMAL_ROUGHNESS, format::r10g10b10a2_unorm);
	create_user(nrd::ResourceType::IN_MV, format::r16g16b16a16_float);
	create_user(nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST, format::r16g16b16a16_float);
	create_user(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, format::r16g16b16a16_float);
	create_user(nrd::ResourceType::IN_DISOCCLUSION_THRESHOLD_MIX, format::r8_unorm);
	create_user(nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST, format::r16g16b16a16_float);
	create_user(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, format::r16g16b16a16_float);

	for (Texture &texture : m_average_emission)
		create_texture(texture, format::r16g16b16a16_float, width, height);
	create_texture(m_reflection_motion, format::r16g16b16a16_float, width, height);

	const resource_desc constants_desc(uint64_t(s_constants_copies) * s_constants_copy_size, memory_heap::cpu_to_gpu, resource_usage::constant_buffer);
	resource constants;
	ThrowIfFailed(m_device->create_resource(constants_desc, nullptr, resource_usage::cpu_access, &constants));
	m_constants = scopedresource(m_device, constants);

	m_width = width;
	m_height = height;
}

void NrdDenoiser::free()
{
	if (m_instance)
		nrd::DestroyInstance(*m_instance);
	m_instance = nullptr;

	// the textures free themselves
	m_user_textures.clear();
	m_permanent_textures.clear();
	m_transient_textures.clear();
	for (Texture &texture : m_average_emission)
		texture = {};
	m_reflection_motion = {};
	m_texture_size = 0;
	m_constants.free();
	m_pass_times.clear();
	m_width = m_height = 0;
}

NrdDenoiser::Texture &NrdDenoiser::get_texture(const nrd::ResourceDesc &desc)
{
	switch (desc.type)
	{
		case nrd::ResourceType::PERMANENT_POOL: return m_permanent_textures[desc.indexInPool];
		case nrd::ResourceType::TRANSIENT_POOL: return m_transient_textures[desc.indexInPool];
		default: return m_user_textures[static_cast<size_t>(desc.type)];
	}
}

// NRD wants the view and the projection on their own, and without the rounding errors of a matrix inversion
NrdDenoiser::Camera NrdDenoiser::get_camera(const DenoiserFrame &frame)
{
	const XMVECTOR *rows = frame.viewproj.r;
	const XMVECTOR pos = frame.view_pos;
	auto dot = [](XMVECTOR a, XMVECTOR b) { return XMVectorGetX(XMVector3Dot(a, b)); };
	// result for a point, of a row of a matrix
	auto transform = [&](XMVECTOR row, XMVECTOR point) { return dot(row, point) + XMVectorGetW(row); };

	// w is the view depth. x and y are at a right angle to it, unless the projection is off center
	const float scale = 1.0f / XMVectorGetX(XMVector3Length(rows[3]));
	const XMVECTOR forward = XMVectorScale(rows[3], scale);
	const XMVECTOR right = XMVector3Normalize(XMVectorSubtract(rows[0], XMVectorScale(forward, dot(rows[0], forward))));
	const XMVECTOR up = XMVector3Normalize(XMVectorSubtract(rows[1], XMVectorScale(forward, dot(rows[1], forward))));

	// both are column major, for column vectors
	Camera camera = {};
	auto set = [](float (&matrix)[16], int row, int column, float value) { matrix[column * 4 + row] = value; };

	const XMVECTOR axes[] = { right, up, forward };
	for (int i = 0; i < 3; i++)
	{
		set(camera.world_to_view, i, 0, XMVectorGetX(axes[i]));
		set(camera.world_to_view, i, 1, XMVectorGetY(axes[i]));
		set(camera.world_to_view, i, 2, XMVectorGetZ(axes[i]));
		set(camera.world_to_view, i, 3, -dot(axes[i], pos));
	}
	set(camera.world_to_view, 3, 3, 1.0f);

	set(camera.view_to_clip, 0, 0, dot(rows[0], right) * scale);
	set(camera.view_to_clip, 0, 2, dot(rows[0], forward) * scale);
	set(camera.view_to_clip, 1, 1, dot(rows[1], up) * scale);
	set(camera.view_to_clip, 1, 2, dot(rows[1], forward) * scale);
	set(camera.view_to_clip, 2, 2, dot(rows[2], forward) * scale);
	set(camera.view_to_clip, 2, 3, transform(rows[2], pos) * scale);
	set(camera.view_to_clip, 3, 2, 1.0f);

	XMStoreFloat3(&camera.dir, forward);
	return camera;
}

void NrdDenoiser::apply_settings(const DenoiserFrame &frame, const Camera &camera, bool reset)
{
	const Camera &prev_camera = reset ? camera : m_prev_camera;

	nrd::CommonSettings common = {};
	memcpy(common.worldToViewMatrix, camera.world_to_view, sizeof(common.worldToViewMatrix));
	memcpy(common.viewToClipMatrix, camera.view_to_clip, sizeof(common.viewToClipMatrix));
	memcpy(common.worldToViewMatrixPrev, prev_camera.world_to_view, sizeof(common.worldToViewMatrixPrev));
	memcpy(common.viewToClipMatrixPrev, prev_camera.view_to_clip, sizeof(common.viewToClipMatrixPrev));

	for (float &scale : common.motionVectorScale)
		scale = 1.0f;
	common.isMotionVectorInWorldSpace = true;

	for (uint16_t *size : { common.resourceSize, common.resourceSizePrev, common.rectSize, common.rectSizePrev })
	{
		size[0] = static_cast<uint16_t>(frame.width);
		size[1] = static_cast<uint16_t>(frame.height);
	}

	common.denoisingRange = NRD_DENOISING_RANGE;
	common.disocclusionThreshold = m_disocclusion_threshold;
	common.disocclusionThresholdAlternate = m_see_through_threshold;
	common.isDisocclusionThresholdMixAvailable = true;
	common.splitScreen = m_split_screen;
	common.enableValidation = m_validation;
	common.frameIndex = m_frame_index++;
	common.accumulationMode = reset ? nrd::AccumulationMode::RESTART : nrd::AccumulationMode::CONTINUE;
	check(nrd::SetCommonSettings(*m_instance, common));

	const uint32_t max_history = static_cast<uint32_t>(std::max(m_max_history, 1));
	const uint32_t max_fast_history = std::min(static_cast<uint32_t>(std::max(m_max_fast_history, 1)), max_history);
	// the path tracer only samples one lobe per path, so one of the hit distances is always missing
	const auto hit_distance_mode = m_hit_distance_area == 0 ? nrd::HitDistanceReconstructionMode::AREA_3X3 : nrd::HitDistanceReconstructionMode::AREA_5X5;

	if (m_method == Method::Reblur)
	{
		nrd::ReblurSettings settings = {};
		settings.maxAccumulatedFrameNum = std::min(max_history, nrd::REBLUR_MAX_HISTORY_FRAME_NUM);
		settings.maxFastAccumulatedFrameNum = max_fast_history;
		settings.maxStabilizedFrameNum = static_cast<uint32_t>(std::max(m_max_stabilized_history, 0));
		settings.historyFixFrameNum = std::min(settings.historyFixFrameNum, max_fast_history - 1);
		settings.diffusePrepassBlurRadius = m_diffuse_prepass_radius;
		settings.specularPrepassBlurRadius = m_specular_prepass_radius;
		settings.maxBlurRadius = m_max_blur_radius;
		settings.minMaterialForDiffuse = 0.0f; // compare all material ids
		settings.minMaterialForSpecular = 0.0f;
		settings.hitDistanceReconstructionMode = hit_distance_mode;
		settings.enableAntiFirefly = m_antifirefly;
		check(nrd::SetDenoiserSettings(*m_instance, s_identifier, &settings));
	}
	else
	{
		nrd::RelaxSettings settings = {};
		settings.diffuseMaxAccumulatedFrameNum = std::min(max_history, nrd::RELAX_MAX_HISTORY_FRAME_NUM);
		settings.specularMaxAccumulatedFrameNum = settings.diffuseMaxAccumulatedFrameNum;
		settings.diffuseMaxFastAccumulatedFrameNum = max_fast_history;
		settings.specularMaxFastAccumulatedFrameNum = max_fast_history;
		settings.historyFixFrameNum = std::min(settings.historyFixFrameNum, max_fast_history - 1);
		settings.diffusePrepassBlurRadius = m_diffuse_prepass_radius;
		settings.specularPrepassBlurRadius = m_specular_prepass_radius;
		settings.atrousIterationNum = static_cast<uint32_t>(std::clamp(m_atrous_iterations, 2, 8));
		settings.minMaterialForDiffuse = 0.0f;
		settings.minMaterialForSpecular = 0.0f;
		settings.hitDistanceReconstructionMode = hit_distance_mode;
		settings.enableAntiFirefly = m_antifirefly;
		check(nrd::SetDenoiserSettings(*m_instance, s_identifier, &settings));
	}
}

// adds the barrier that the next pass needs to flush_barriers
void NrdDenoiser::use_texture(Texture &texture, resource_usage usage)
{
	const bool is_write = usage == resource_usage::unordered_access;

	// a write after another write has to wait for it too
	if (texture.state != usage || (is_write && texture.written))
	{
		m_barrier_resources.push_back(texture.res.handle());
		m_barrier_old.push_back(texture.state);
		m_barrier_new.push_back(usage);
	}
	texture.state = usage;
	texture.written = is_write;
}

void NrdDenoiser::flush_barriers(command_list *cmd_list)
{
	if (!m_barrier_resources.empty())
		cmd_list->barrier(static_cast<uint32_t>(m_barrier_resources.size()), m_barrier_resources.data(), m_barrier_old.data(), m_barrier_new.data());

	m_barrier_resources.clear();
	m_barrier_old.clear();
	m_barrier_new.clear();
}

void NrdDenoiser::start_pass(command_list *cmd_list, const char *pass_name)
{
	if (!m_time_passes || m_pass_times.size() >= s_max_pass_times)
		return;

	const uint32_t timer = s_pass_timers[m_pass_times.size()];
	m_pass_times.push_back({ pass_name, timer });
	timing::start_timer(cmd_list, timer);
}

void NrdDenoiser::stop_pass(command_list *cmd_list)
{
	if (m_time_passes && !m_pass_times.empty())
		timing::stop_timer(cmd_list, m_pass_times.back().timer);
}

// prepare writes the inputs of NRD, resolve makes the final image from its outputs
void NrdDenoiser::run_own_pass(const DenoiserFrame &frame, const Camera &camera, bool reset, bool prepare)
{
	pipeline &pass_pipeline = prepare ? m_prepare_pipeline : m_resolve_pipeline;
	if (!pass_pipeline.handle)
		pass_pipeline = create_pipeline(m_own_layout, prepare ? "Nrd_prepare.cso" : "Nrd_resolve.cso");

	const nrd::ReblurHitDistanceParameters hit_distance_params; // the same defaults as in ReblurSettings

	NrdConstants cb = {};
	cb.invViewProj = get_inverse_viewproj_at_camera(frame.viewproj, frame.view_pos);
	cb.prevViewProj = m_prev_viewproj;
	cb.viewPos = frame.view_pos;
	cb.viewDir = camera.dir;
	// slow camera moves have to be followed, or they would add up to a blur too
	const bool camera_moved = memcmp(&cb.prevViewProj, &frame.viewproj, sizeof(frame.viewproj)) != 0;
	cb.stillDistance = camera_moved ? 0.005f : 0.05f;
	cb.hitDistParams = { hit_distance_params.A, hit_distance_params.B, hit_distance_params.C };
	cb.relax = m_method == Method::Relax;
	cb.showValidation = m_validation;
	cb.reset = reset;
	cb.maxHistory = std::max(m_max_history, 1);
	cb.frameIndex = m_frame_index;
	for (uint32_t i = 0; i < SWITCHED_LAMPS_COUNT; i++)
		cb.switchedLamps[i] = DirectX::XMLoadFloat4(&frame.switched_lamps[i]);

	auto get_user = [&](nrd::ResourceType type) -> Texture & { return m_user_textures[static_cast<size_t>(type)]; };

	std::vector<resource_view> srvs, uavs;
	for (TraceOutput input : s_inputs)
		srvs.push_back(frame.outputs[input]);

	if (prepare)
	{
		for (nrd::ResourceType type : { nrd::ResourceType::IN_VIEWZ, nrd::ResourceType::IN_NORMAL_ROUGHNESS, nrd::ResourceType::IN_MV,
			nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST, nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, nrd::ResourceType::IN_DISOCCLUSION_THRESHOLD_MIX })
		{
			Texture &texture = get_user(type);
			use_texture(texture, resource_usage::unordered_access);
			uavs.push_back(texture.uav.handle());
		}

		Texture &new_emission = m_average_emission[m_average_emission_index];
		use_texture(new_emission, resource_usage::unordered_access);
		uavs.push_back(new_emission.uav.handle());

		use_texture(m_reflection_motion, resource_usage::unordered_access);
		uavs.push_back(m_reflection_motion.uav.handle());

		// the ones in between belong to resolve, but the whole table has to be set
		Texture &prev_emission = m_average_emission[1 - m_average_emission_index];
		use_texture(prev_emission, resource_usage::shader_resource);
		srvs.resize(s_own_srv_count - 1, srvs[0]);
		srvs.push_back(prev_emission.srv.handle());
	}
	else
	{
		for (nrd::ResourceType type : { nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST, nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, nrd::ResourceType::OUT_VALIDATION })
		{
			if (type == nrd::ResourceType::OUT_VALIDATION && !m_validation)
				continue;

			Texture &texture = get_user(type);
			use_texture(texture, resource_usage::shader_resource);
			srvs.push_back(texture.srv.handle());
		}

		Texture &emission = m_average_emission[m_average_emission_index];
		use_texture(emission, resource_usage::shader_resource);
		srvs.resize(s_own_srv_count - 1, srvs[0]);
		srvs.push_back(emission.srv.handle());

		uavs.resize(s_own_uav_count, frame.target);
	}

	const descriptor_set_update updates[] = {
		{
			.count = static_cast<uint32_t>(srvs.size()),
			.type = descriptor_type::shader_resource_view,
			.descriptors = srvs.data(),
		},
		{
			.count = static_cast<uint32_t>(uavs.size()),
			.type = descriptor_type::unordered_access_view,
			.descriptors = uavs.data(),
		},
	};

	start_pass(frame.cmd_list, prepare ? "Prepare (ours)" : "Resolve (ours)");
	flush_barriers(frame.cmd_list);

	frame.cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, m_own_layout);
	frame.cmd_list->bind_pipeline(pipeline_stage::compute_shader, pass_pipeline);
	for (uint32_t i = 0; i < ARRAYSIZE(updates); i++)
		frame.cmd_list->push_descriptors(shader_stage::compute, m_own_layout, i, updates[i]);
	frame.cmd_list->push_constants(shader_stage::compute, m_own_layout, ARRAYSIZE(updates), 0, sizeof(cb) / sizeof(int), &cb);

	frame.cmd_list->dispatch((frame.width + 7) / 8, (frame.height + 7) / 8, 1);
	stop_pass(frame.cmd_list);
}

void NrdDenoiser::run_nrd_passes(const DenoiserFrame &frame)
{
	const nrd::DispatchDesc *dispatches = nullptr;
	uint32_t dispatch_count = 0;
	check(nrd::GetComputeDispatches(*m_instance, &s_identifier, 1, dispatches, dispatch_count));
	ThrowIfFailed(dispatch_count <= s_max_dispatches);

	const nrd::InstanceDesc &desc = *nrd::GetInstanceDesc(*m_instance);

	m_constants_frame = (m_constants_frame + 1) % s_constants_copies;
	const uint64_t constants_start = uint64_t(m_constants_frame) * s_constants_copy_size;
	uint8_t *constants;
	ThrowIfFailed(m_device->map_buffer_region(m_constants.handle(), constants_start, s_constants_copy_size, map_access::write_only, reinterpret_cast<void **>(&constants)));

	frame.cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, m_nrd_layout);
	const descriptor_set_update samplers = {
		.count = ARRAYSIZE(m_samplers),
		.type = descriptor_type::sampler,
		.descriptors = m_samplers,
	};
	frame.cmd_list->push_descriptors(shader_stage::compute, m_nrd_layout, NrdParam_Samplers, samplers);

	uint32_t constants_index = 0;
	for (uint32_t i = 0; i < dispatch_count; i++)
	{
		const nrd::DispatchDesc &dispatch = dispatches[i];

		std::vector<resource_view> srvs, uavs;
		for (uint32_t k = 0; k < dispatch.resourcesNum; k++)
		{
			const nrd::ResourceDesc &resource = dispatch.resources[k];
			Texture &texture = get_texture(resource);
			ThrowIfFailed(texture.res.handle().handle != 0, L"NRD uses a texture that create_instance doesn't make\n");

			if (resource.descriptorType == nrd::DescriptorType::TEXTURE)
			{
				use_texture(texture, resource_usage::shader_resource);
				srvs.push_back(texture.srv.handle());
			}
			else
			{
				use_texture(texture, resource_usage::unordered_access);
				uavs.push_back(texture.uav.handle());
			}
		}

		const char *shader = desc.pipelines[dispatch.pipelineIndex].shaderIdentifier;
		if (strncmp(shader, "RELAX_TemporalAccumulation", 26) == 0)
		{
			use_texture(m_reflection_motion, resource_usage::shader_resource);
			// the whole table has to be set
			srvs.resize(s_reflection_motion_slot, srvs[0]);
			srvs.push_back(m_reflection_motion.srv.handle());
		}

		// the clears only happen in the first frame, and would use up the timers
		const bool is_clear = strncmp(dispatch.name, "Clear", 5) == 0;
		if (!is_clear)
		{
			// the names look like "REBLUR_DiffuseSpecular - Blur"
			const char *separator = strstr(dispatch.name, " - ");
			start_pass(frame.cmd_list, separator ? separator + 3 : dispatch.name);
		}
		flush_barriers(frame.cmd_list);

		frame.cmd_list->bind_pipeline(pipeline_stage::compute_shader, get_nrd_pipeline(shader));

		if (!srvs.empty())
		{
			frame.cmd_list->push_descriptors(shader_stage::compute, m_nrd_layout, NrdParam_Srvs, {
				.count = static_cast<uint32_t>(srvs.size()),
				.type = descriptor_type::shader_resource_view,
				.descriptors = srvs.data(),
			});
		}
		frame.cmd_list->push_descriptors(shader_stage::compute, m_nrd_layout, NrdParam_Uavs, {
			.count = static_cast<uint32_t>(uavs.size()),
			.type = descriptor_type::unordered_access_view,
			.descriptors = uavs.data(),
		});

		if (dispatch.constantBufferDataSize != 0 && (i == 0 || !dispatch.constantBufferDataMatchesPreviousDispatch))
		{
			const uint32_t offset = constants_index++ * s_constants_stride;
			memcpy(constants + offset, dispatch.constantBufferData, dispatch.constantBufferDataSize);

			const buffer_range range = {
				.buffer = m_constants.handle(),
				.offset = constants_start + offset,
				.size = (dispatch.constantBufferDataSize + s_constants_alignment - 1) / s_constants_alignment * s_constants_alignment,
			};
			frame.cmd_list->push_descriptors(shader_stage::compute, m_nrd_layout, NrdParam_Constants, {
				.count = 1,
				.type = descriptor_type::constant_buffer,
				.descriptors = &range,
			});
		}

		frame.cmd_list->dispatch(dispatch.gridWidth, dispatch.gridHeight, 1);
		if (!is_clear)
			stop_pass(frame.cmd_list);
	}

	m_device->unmap_buffer_region(m_constants.handle());
}

void NrdDenoiser::denoise(const DenoiserFrame &frame)
{
	bool reset = frame.reset;
	if (m_width != frame.width || m_height != frame.height)
	{
		create_instance(frame.width, frame.height);
		reset = true;
	}

	Texture &validation = m_user_textures[static_cast<size_t>(nrd::ResourceType::OUT_VALIDATION)];
	if (m_validation && !validation.res.handle().handle)
		create_texture(validation, format::r8g8b8a8_unorm, frame.width, frame.height);

	m_pass_times.clear();
	if (m_time_passes && !s_has_pass_timers)
	{
		// reading a timer that never ran is an error, and there can be fewer passes than timers
		for (uint32_t &timer : s_pass_timers)
		{
			timer = timing::alloc_timer_handle();
			timing::start_timer(frame.cmd_list, timer);
			timing::stop_timer(frame.cmd_list, timer);
		}
		s_has_pass_timers = true;
	}

	const Camera camera = get_camera(frame);
	apply_settings(frame, camera, reset);
	m_prev_camera = camera;
	m_average_emission_index = 1 - m_average_emission_index;

	run_own_pass(frame, camera, reset, true);
	run_nrd_passes(frame);
	run_own_pass(frame, camera, reset, false);

	m_prev_viewproj = frame.viewproj;
}

void NrdDenoiser::draw_ui()
{
	const bool is_reblur = m_method == Method::Reblur;

	ImGui::SliderInt("Max History Frames", &m_max_history, 1, is_reblur ? nrd::REBLUR_MAX_HISTORY_FRAME_NUM : nrd::RELAX_MAX_HISTORY_FRAME_NUM);
	// a second history that reacts faster. the main one is limited to colors close to it
	ImGui::SliderInt("Max Fast History Frames", &m_max_fast_history, 1, 63);
	if (is_reblur)
		ImGui::SliderInt("Max Stabilized Frames", &m_max_stabilized_history, 0, nrd::REBLUR_MAX_HISTORY_FRAME_NUM); // 0 turns the pass off

	// in pixels
	ImGui::SliderFloat("Diffuse Pre-Blur", &m_diffuse_prepass_radius, 0.0f, 100.0f);
	ImGui::SliderFloat("Specular Pre-Blur", &m_specular_prepass_radius, 0.0f, 100.0f);
	if (is_reblur)
		ImGui::SliderFloat("Blur Radius", &m_max_blur_radius, 0.0f, 100.0f);
	else
		ImGui::SliderInt("A-Trous Passes", &m_atrous_iterations, 2, 8);

	const char *areas[] = { "3x3", "5x5" };
	ImGui::Combo("Hit Distance Search", &m_hit_distance_area, areas, ARRAYSIZE(areas));
	ImGui::Checkbox("Firefly Filter", &m_antifirefly);

	// how far the depth can be off to still count as the same surface, relative to the size of the view there
	ImGui::SliderFloat("Depth Tolerance", &m_disocclusion_threshold, 0.001f, 0.05f, "%.3f");
	ImGui::SliderFloat("Depth Tolerance (See-Through)", &m_see_through_threshold, 0.01f, 1.0f);

	ImGui::SliderFloat("Noisy Part of the Screen", &m_split_screen, 0.0f, 1.0f);
	ImGui::Checkbox("Show NRD Validation", &m_validation);
	ImGui::Checkbox("Time Each Pass", &m_time_passes);

	ImGui::Text("textures: %.1f MB", m_texture_size / (1024.0 * 1024.0));
	if (m_time_passes)
	{
		for (const PassTime &pass : m_pass_times)
			ImGui::Text("%s: %.2fms", pass.name.c_str(), timing::get_timer_value(pass.timer));
	}
}
