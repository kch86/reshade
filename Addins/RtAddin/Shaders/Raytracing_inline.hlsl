#include "RtShared.h"
#include "Color.h"
#include "Material.h"
#include "Sampling.h"
#include "Raytracing.h"
#include "Sky.h"

#define SAMPLE_SPEUCULAR_GGX 1
#define INTEGRATED_TRANSMISSION 1
#define OPAQUE_TRANSPARENCY 1

sampler g_texture_sampler : register(s0, space0);

RaytracingAccelerationStructure g_rtScene : register(t0, space0);
StructuredBuffer<RtInstanceAttachments> g_attachments_buffer : register(t0, space1);
StructuredBuffer<RtInstanceData> g_instance_data_buffer : register(t1, space1);
TextureCube<float3> g_spec_cube : register(t2, space1);
Buffer<float> g_sample_buffer : register(t3, space1);
StructuredBuffer<RtLight> g_lights : register(t4, space1);
StructuredBuffer<RtMeshLight> g_mesh_lights : register(t5, space1);
StructuredBuffer<RtLightTriangle> g_light_triangles : register(t7, space1);
Texture2D<float3> g_sky : register(t8, space1);
Texture2DArray<float> g_light_profiles : register(t9, space1);

RWTexture2D<float4> g_rtOutput : register(u0);

// path tracer outputs, see TraceOutput. these are raw values for this frame only: nothing is accumulated, clamped,
// demodulated or packed for a specific denoiser. diffuse + specular + emission is the noisy image.
// all of them describe the first surface that is hit, which can be glass
RWTexture2D<float4> g_outDiffuse : register(u1);
RWTexture2D<float4> g_outSpecular : register(u2);
RWTexture2D<unorm float4> g_outNormalRoughness : register(u3);
RWTexture2D<unorm float4> g_outBaseColorMetalness : register(u4);
RWTexture2D<float3> g_outEmission : register(u5);
RWTexture2D<float4> g_outMotion : register(u6);
RWTexture2D<float> g_outHitDistance : register(u7);

cbuffer constants : register(b0)
{
	RtConstants g_constants;
}

// needs the buffers and constants above
#include "SceneMaterial.h"

uint MurmurMix(uint Hash)
{
	Hash ^= Hash >> 16;
	Hash *= 0x85ebca6b;
	Hash ^= Hash >> 13;
	Hash *= 0xc2b2ae35;
	Hash ^= Hash >> 16;
	return Hash;
}

float3 IntToColor(uint Index)
{
	uint Hash = MurmurMix(Index);

	float3 Color = float3
		(
			(Hash >> 0) & 255,
			(Hash >> 8) & 255,
			(Hash >> 16) & 255
			);

	return Color * (1.0f / 255.0f);
}

float3 instanceIdToColor(uint id)
{
	return IntToColor(id);
}

float3 get_ray_origin_offset(RayDesc ray, Surface surface)
{
	return get_ray_origin_offset(ray, surface.pos, surface.geom_normal);
}

uint get_ray_mask()
{
	#if INTEGRATED_TRANSMISSION || OPAQUE_TRANSPARENCY
		return InstanceMask_all;
	#else
		return InstanceMask_opaque_alphatest;
	#endif
}

// everything up to this is cut out. the game has the same limit for all of its alpha tests
#define CUTOUT_OPACITY (95.0 / 255.0)

struct Visitor
{
	static Rng rng;
	static float cone_angle; // see fetchMaterialAndSurface
	static RayCandidate visit(RayDesc ray, RayHit hit)
	{
		// adding this is a repro
		/*if (g_constants.debugView != DebugView_None)
			return true;*/

#if INTEGRATED_TRANSMISSION == 0 && OPAQUE_TRANSPARENCY == 0
		if (g_constants.transparentEnable == false)
			return RayCandidate::init( true, 1.0 );
#endif

		RtInstanceData data = g_instance_data_buffer[hit.instanceId];

#if OPAQUE_TRANSPARENCY
		const bool opaque = instance_is_opaque(data);
#else
		const bool opaque = true;
#endif

		Material mtrl;
		Surface surface;
		fetchMaterialAndSurface(ray, hit, cone_angle, mtrl, surface);
		surface = (Surface)0; //we won't use this so hint to the compiler to discard

		const float opacity = mtrl.opacity;

		if (opaque)
		{
			if (opacity > CUTOUT_OPACITY)
			{
				return RayCandidate::init( true, 1.0 );
			}
		}
		else
		{
#if INTEGRATED_TRANSMISSION
			// if glass or headlight just make sure we're not 100% transparent
			if (data.mtrl == Material_Glass || data.mtrl == Material_Headlight)
			{
				if (opacity > 0.0)
				{
					return RayCandidate::init( true, 1.0 );
				}
			}
			else
#endif
			{
				// else treat as opaque and roll the dice
				if (opacity > rng.gen().x)
				{
					return RayCandidate::init( true, opacity );
				}
			}
		}		

		return RayCandidate::init( false, opacity );
	}
};
Rng Visitor::rng;
float Visitor::cone_angle = 0.0;

struct VisitorShadow
{
	static RayCandidate visit(RayDesc ray, RayHit hit)
	{
		RtInstanceData data = g_instance_data_buffer[hit.instanceId];

		Material mtrl;
		Surface surface;
		fetchMaterialAndSurface(ray, hit, 0.0, mtrl, surface);
		surface = (Surface)0; //we won't use this so hint to the compiler to discard

		const float opacity = mtrl.opacity;

		if (opacity > CUTOUT_OPACITY)
		{
			return RayCandidate::init( true, 1.0 );
		}

		return RayCandidate::init( false, 1.0 );
	}
};

// goes through all of the rain in front of a surface
struct VisitorRain
{
	static float cone_angle;
	static float transmittance;
	static RayHit closest;
	static RayCandidate visit(RayDesc ray, RayHit hit)
	{
		Material mtrl;
		Surface surface;
		fetchMaterialAndSurface(ray, hit, cone_angle, mtrl, surface);

		transmittance *= 1.0 - saturate(mtrl.opacity);
		if (mtrl.opacity > 0.0 && (closest.hitT < 0.0 || hit.hitT < closest.hitT))
			closest = hit;

		return RayCandidate::init(false, mtrl.opacity);
	}
};
float VisitorRain::cone_angle = 0.0;
float VisitorRain::transmittance = 1.0;
RayHit VisitorRain::closest;

#include "SceneLights.h"
#if RANDOM_LIGHTS
#include "LightTiles.h"
#endif

struct ShadeRayResult
{
	Surface surface;
	Shade shade;
	Material mtrl;
	float3 radiance;
	uint visible_light; // see sample_lights
	RayDesc light_ray; // same
};

// the light is without its shadow, the caller has to trace the light_ray
ShadeRayResult shade_ray_unshadowed(RayDesc ray, RayHit hit, Material mtrl, Surface surface, uint light_candidates, uint4 likely_lights, float3 throughput, inout Rng rng)
{
	const float3 to_view = normalize(ray.Origin - surface.pos);

	uint visible_light;
	RayDesc light_ray;
	Shade shade = sample_lights(ray, mtrl, surface, to_view, light_candidates, likely_lights, throughput, visible_light, light_ray, rng);

	// the bounces need these even if there is no light
	const float n_dot_v = saturate(dot(surface.shading_normal, to_view));
	const float3 f0 = specular_f0(mtrl.base_color, mtrl.metalness);
	shade.diffuse_reflectance = diffuse_reflectance(mtrl.base_color, mtrl.metalness) * diffuse_transmission(mtrl, surface.shading_normal, to_view);
	shade.specular_reflectance = f_schlick(f0, specular_f90(f0), n_dot_v);

	ShadeRayResult result;
	result.radiance = shade.diffuse_radiance + shade.specular_radiance;
	result.shade = shade;
	result.surface = surface;
	result.mtrl = mtrl;
	result.visible_light = visible_light;
	result.light_ray = light_ray;

	return result;
}

ShadeRayResult shade_ray(RayDesc ray, RayHit hit, Material mtrl, Surface surface, uint light_candidates, uint4 likely_lights, float3 throughput, inout Rng rng)
{
	ShadeRayResult result = shade_ray_unshadowed(ray, hit, mtrl, surface, light_candidates, likely_lights, throughput, rng);
	if (result.visible_light != NO_LIGHT && !light_ray_is_free(result.light_ray))
	{
		result.radiance = 0.0;
		result.shade.diffuse_radiance = 0.0;
		result.shade.specular_radiance = 0.0;
		result.visible_light = NO_LIGHT;
	}
	return result;
}

ShadeRayResult shade_ray(RayDesc ray, RayHit hit, float cone_angle, uint4 likely_lights, inout Rng rng)
{
	// fetch data
	Material mtrl;
	Surface surface;
	fetchMaterialAndSurface(ray, hit, cone_angle, mtrl, surface);

	return shade_ray(ray, hit, mtrl, surface, MAX_LIGHT_CANDIDATES, likely_lights, 1.0, rng);
}

float3 get_sky(float3 dir)
{
	if (g_constants.furnace)
		return 1.0;
	if (!g_constants.hasSky)
		return g_constants.skyColor;

	float2 size;
	g_sky.GetDimensions(size.x, size.y);
	return g_sky.SampleLevel(g_texture_sampler, get_sky_uv(dir, size), 0.0) * g_constants.skyBrightness;
}

// highest roughness that a rough bounce can force onto the surfaces that follow it
#define PATH_REGULARIZATION_ROUGHNESS 0.7
// a path is diffuse from then on, so its reflections only need diffuse rays
bool is_diffuse_path(float path_roughness)
{
	return path_roughness >= PATH_REGULARIZATION_ROUGHNESS;
}

// how often a path can go through the glass of a light without using up one of its bounces. it needs one to get to the
// reflector and one to get out again, otherwise it ends inside of the light and the reflector is black
#define MAX_FREE_GLASS_PASSES 2

float3 get_indirect_ray(Surface surface, Material mtrl, Shade shade, float3 V, inout float3 throughput, inout float path_roughness, out bool is_specular, inout Rng rng)
{
	// do multiple importance sampling
	// choose spec or diffuse ray based on estimated specular strength

	float3 ray_dir = 0.0;
#if SAMPLE_SPEUCULAR_GGX
	const float brdf_prob = estimate_specular_probability_ross(mtrl, surface.shading_normal, V);

	is_specular = rng.gen().x < brdf_prob;
	if (is_specular)
	{
		//specular ray
		throughput *= rcp(brdf_prob);

		// do anisotropic ray generation
		SpecularRay spec_ray = get_specular_ray_vndf_ggx(rng.gen(), mtrl, surface.shading_normal, V);
		throughput *= spec_ray.weight;
		path_roughness = max(path_roughness, mtrl.roughness);
		ray_dir = spec_ray.dir;
	}
	else
	{
		//diffuse ray
		throughput *= rcp(1.0 - brdf_prob);
		throughput *= shade.diffuse_reflectance; // includes 1-F, NoL cancels with the cosine pdf

		// the chance to pick the metal is its part of the light, so it cancels out
		if (mtrl.base_metalness > 0.0 && rng.gen().x < mtrl.base_metalness)
		{
			const SpecularRay metal_ray = get_base_metal_ray(rng.gen(), mtrl, surface.shading_normal, V);
			throughput *= metal_ray.weight;
			path_roughness = max(path_roughness, mtrl.base_roughness);
			ray_dir = metal_ray.dir;
		}
		else
		{
			path_roughness = 1.0;
			ray_dir = get_diffuse_ray(rng.gen(), surface.geom_normal);
		}
	}
#else
	const float brdf_prob = estimate_specular_probability_simple(mtrl);

	ray_dir = get_diffuse_ray(rng.gen(), surface.geom_normal);
	is_specular = rng.gen().x < brdf_prob;
	if (is_specular)
	{
		//specular ray
		throughput *= rcp(brdf_prob);

		// do anisotropic ray generation
		SpecularRay spec_ray = get_specular_ray_simple(V, surface.shading_normal, ray_dir, mtrl.roughness, shade.specular_reflectance);
		throughput *= spec_ray.weight;
		path_roughness = max(path_roughness, mtrl.roughness);
		ray_dir = spec_ray.dir;
	}
	else
	{
		//diffuse ray
		throughput *= rcp(1.0 - brdf_prob);
		throughput *= shade.diffuse_reflectance; // includes 1-F, NoL cancels with the cosine pdf
		path_roughness = 1.0;
	}
#endif

	return ray_dir;
}

RayDesc get_refraction_ray(RayDesc ray, Surface surface, Material mtrl, float3 V, inout float3 throughput, inout Rng rng)
{
	const float ior_air = 1.00029;
	const float ior_glass = 1.55;
	const float eta = ior_air / ior_glass;
	const float glass_thickness = 0.003;
	const float3 glass_tint = saturate(mtrl.tint * 2.0 + 0.2);

	// glass is a single, double sided surface
	ray.Direction = refract(-V, surface.shading_normal, eta);

	float cosa = abs(dot(ray.Direction, surface.shading_normal));
	//float d = min(0.01, glass_thickness / max(cosa, 0.05));
	float d = glass_thickness / max(cosa, 0.05);

	// for glass close to a surface, this could go under the beneath surface
	ray.Origin += ray.Direction * d;

	ray.Direction = refract(ray.Direction, surface.shading_normal, 1.0 / eta);

	return ray;
}

// light leaving the primary surface, split by the lobe that reflected it. does not include emission
struct PathResult
{
	float3 diffuse;
	float3 specular;
	float hitT;			// distance from the primary surface to the next hit
	bool is_specular;	// lobe that hitT belongs to
};

PathResult path_trace(RayDesc ray, ShadeRayResult primaryShade, inout Rng rng)
{
	PathResult result;
	result.diffuse = primaryShade.shade.diffuse_radiance;
	result.specular = primaryShade.shade.specular_radiance;
	result.hitT = 0.0;
	result.is_specular = false;

	// light that arrives after the first bounce
	float3 total_radiance = 0.0;
	float3 throughput = 1.0;
	float path_roughness = 0.0;

	float bounce_boost = 1.0;

	ShadeRayResult shade = primaryShade;

	uint path_count = g_constants.pathCount;

	// false if sample_lights already added the light of the meshes that this ray can hit
	bool sees_mesh_lights = true;

	// light of the last surface that still needs its shadow ray. that is only traced once the next ray is known, because the
	// surface and its material don't have to be kept in registers for it then
	float3 light_radiance = 0.0;
	RayDesc light_ray = ray;

	for (uint vertex = 1; ; vertex++)
	{
		const bool is_last = vertex >= path_count;
		bool is_specular = true; // light through glass counts as specular
		bool is_transmission = false;
		if (!is_last)
		{
			const float3 V = -ray.Direction;

			rng.set_dim(vertex);

#if INTEGRATED_TRANSMISSION
			float reflect_pdf = 1.0;
			float3 transmission = 1.0;
			if (shade.mtrl.type == Material_Glass || shade.mtrl.type == Material_Headlight)
			{
				const float ior_air = 1.00029;
				const float ior_glass = 1.55;
				const float eta = ior_air / ior_glass;

				const float NoV = abs(dot(normalize(shade.surface.shading_normal), V));
				const float Rp = f_dialectric(eta, NoV); // reflectance prob
				const float Tp = 1.0 - Rp; // transmission prob

				reflect_pdf = Rp / (Rp + Tp);
				// glass only reflects a few percent, so few paths would find a bright light in the reflection, and it gets grainy.
				// this only changes how often each way is picked. both divide by their chance further down, which cancels it out,
				// and how much is reflected still comes from fresnel: 5% is every second path at a tenth of the strength instead
				// of every 20th at full strength. it is only worth it for the first surface that the camera sees
				if (vertex == 1)
					reflect_pdf = max(reflect_pdf, 0.5);
				const bool is_reflection = rng.gen().x < reflect_pdf;
				is_transmission = !is_reflection;

				const float3 glass_tint = saturate(shade.mtrl.tint * 2.0 + 0.2);
				transmission = glass_tint * Tp;
			}
			else if (shade.mtrl.type == Material_Standard_Additive)
			{
				// it only glows, everything behind it stays visible
				reflect_pdf = 0.0;
				is_transmission = true;
			}

			if (is_transmission)
			{
				float3 N = -shade.surface.shading_normal;
				ray.Origin = get_ray_origin_offset(ray, shade.surface.pos, N);
				ray = get_refraction_ray(ray, shade.surface, shade.mtrl, V, throughput, rng);

				if (shade.mtrl.transmission_roughness > 0.0)
				{
					// frosted glass scatters what goes through. same approximation as in get_specular_ray_simple
					ray.Direction = normalize(lerp(ray.Direction, get_diffuse_ray(rng.gen(), N), pow2(shade.mtrl.transmission_roughness)));
					path_roughness = max(path_roughness, shade.mtrl.transmission_roughness);
				}
				throughput *= rcp(1.0 - reflect_pdf);
				throughput *= transmission;

				if (shade.mtrl.type == Material_Headlight && path_count < g_constants.pathCount + MAX_FREE_GLASS_PASSES)
					path_count++;
			}
			else
#endif
			{
				ray.Origin = get_ray_origin_offset(ray, shade.surface);
				const bool is_glass = shade.mtrl.type == Material_Glass || shade.mtrl.type == Material_Headlight;
				if (is_diffuse_path(path_roughness) && !is_glass)
				{
					// all of the light that the surface reflects, or metals would turn black
					throughput *= ambient_brdf(shade.mtrl, shade.surface.shading_normal, V);
					ray.Direction = get_diffuse_ray(rng.gen(), shade.surface.geom_normal);
					is_specular = false;
				}
				else
				{
					ray.Direction = get_indirect_ray(shade.surface, shade.mtrl, shade.shade, V, throughput, path_roughness, is_specular, rng);
				}
				throughput *= rcp(reflect_pdf);
				sees_mesh_lights = is_specular && shade.mtrl.roughness < MESH_LIGHT_MIN_ROUGHNESS;
			}
		}

		if (any(light_radiance > 0.0) && light_ray_is_free(light_ray))
			total_radiance += light_radiance;
		if (is_last)
			break;

		Visitor::rng = rng;
		// only the rays of the camera skip the rain, see the rain pass
		RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, get_ray_mask() | InstanceMask_rain);
		rng._seed = Visitor::rng._seed; // do not reuse numbers the visitor consumed

		if (vertex == 1)
		{
			result.is_specular = is_specular;
			result.hitT = hit.hitT < 0.0 ? g_constants.max_t : hit.hitT;
		}

		// rects have no geometry that the ray could hit
		if (!is_transmission && sees_mesh_lights)
		{
			total_radiance += throughput * get_reflected_rects(ray, hit.hitT);
		}

		if (hit.hitT < 0.0)
		{
			total_radiance += throughput * get_sky(ray.Direction);
			break;
		}

		fetchMaterialAndSurface(ray, hit, 0.0, shade.mtrl, shade.surface);

		// a sharp sun highlight seen through a rough bounce is almost never sampled and shows up as fireflies.
		// blur it instead. mirror-like bounces keep path_roughness low, so highlights in reflections stay sharp
		shade.mtrl.roughness = max(shade.mtrl.roughness, min(path_roughness, PATH_REGULARIZATION_ROUGHNESS));
		shade.mtrl.base_roughness = max(shade.mtrl.base_roughness, min(path_roughness, PATH_REGULARIZATION_ROUGHNESS));

		shade = shade_ray_unshadowed(ray, hit, shade.mtrl, shade.surface, BOUNCE_LIGHT_CANDIDATES, 0, throughput, rng);

		//shade = shade_ray(ray, hit, rng);
		// the light of glow quads comes from the light db. paths from rough surfaces would add it again, as noise
		const bool has_other_light = shade.mtrl.is_mesh_light || shade.mtrl.type == Material_Standard_Additive;
		if (sees_mesh_lights || !has_other_light)
			total_radiance += throughput * shade.mtrl.emissive;
		if (shade.mtrl.type != Material_Headlight)
			total_radiance += throughput * get_lamp_glow(shade.mtrl, shade.surface, -ray.Direction);

		bounce_boost += g_constants.bounceBoost * vertex;
		light_radiance = throughput * (shade.shade.diffuse_radiance + shade.shade.specular_radiance) * bounce_boost;
		light_ray = shade.light_ray;

		// russian roulette. if expected lum is low, randomly kill
		// even though not all paths take this, it does help perf
		{
			// clamp to 1, otherwise paths with throughput > 1 always survive but still get scaled down
			const float kill = saturate(get_luminance(throughput));
			if (rng.gen().x >= kill)
				path_count = 0; // only its shadow ray is left

			// mul throughput by the pdf of the decision. it can only be 0 if the path ends here
			throughput *= rcp(max(kill, 1e-6));
		}
	}

	if (result.is_specular)
		result.specular += total_radiance;
	else
		result.diffuse += total_radiance;

	return result;
}

float3 trace_transparent(RayDesc ray, ShadeRayResult primaryShade, bool is_reflection, uint additional_bounces, inout Rng rng)
{
	float3 total_radiance = 0.0;
	float3 transmittance = 1.0;
	float bounce_boost = 1.0;

	const float ior_air = 1.00029;
	const float ior_glass = 1.55;
	const float eta = ior_air / ior_glass;
	const float glass_thickness = 0.003;
	const float3 glass_tint = saturate(primaryShade.mtrl.tint * 2.0 + 0.2);

	const bool primary_is_headlight = primaryShade.mtrl.type == Material_Headlight;

	ShadeRayResult shade = primaryShade;

	const uint total_pathcount = g_constants.pathCount + additional_bounces;
	for (uint vertex = 0; vertex < total_pathcount; vertex++)
	{
		const float3 V = -ray.Direction;
		float NoV = abs(dot(shade.surface.shading_normal, V));
		float F = f_dialectric(eta, NoV);

		if (vertex == 0)
			transmittance *= is_reflection ? F : 1.0 - F;
		else
			is_reflection = rng.gen().x < F;

		float3 N = is_reflection ? shade.surface.shading_normal : -shade.surface.shading_normal;
		ray.Origin = get_ray_origin_offset(ray, shade.surface.pos, N);
		ray.Direction = reflect(-V, shade.surface.shading_normal);

		if (!is_reflection)
		{
			// glass is a single, double sided surface
			ray.Direction = refract(-V, shade.surface.shading_normal, eta);

			float cosa = abs(dot(ray.Direction, shade.surface.shading_normal));
			//float d = min(0.01, glass_thickness / max(cosa, 0.05));
			float d = glass_thickness / max(cosa, 0.05);

			// for glass close to a surface, this could go under the beneath surface
			ray.Origin += ray.Direction * d;

			ray.Direction = refract(ray.Direction, shade.surface.shading_normal, 1.0 / eta);

			transmittance *= glass_tint;
		}
		
		// decide which geo to look at
		// if we're on the last path vertex, just try get the ray to escape, only look at transparents
		// else include both transparents and opaque
		const uint instance_mask = vertex == total_pathcount - 1 && !is_reflection ? InstanceMask_transparent : InstanceMask_all;

		RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, instance_mask);

		if (hit.hitT < 0.0)
		{
			total_radiance += transmittance * get_sky(ray.Direction);
			break;
		}

		fetchMaterialAndSurface(ray, hit, 0.0, shade.mtrl, shade.surface);

		// 1st opaque hit inside a headlight is a reflector
		// TODO: only do this if the primary surface was headlight glass
		const bool is_reflector = primary_is_headlight && dot(shade.mtrl.tint, 1.0) < 0.01 && shade.mtrl.opacity > 0.5;
		if (shade.mtrl.opaque)
		{
			if (is_reflector)
			{
				//WIP... good? bad?
				shade.mtrl.metalness = 1.0;
			}
			ShadeRayResult shade_local = shade_ray(ray, hit, shade.mtrl, shade.surface, BOUNCE_LIGHT_CANDIDATES, 0, 1.0, rng);

			// need better ambient estimate....
			const float3 ambient = 0.5 * shade.mtrl.base_color * ambient_brdf(shade.mtrl, shade.surface.shading_normal, V);
			float3 L = shade_local.radiance + shade_local.mtrl.emissive + ambient;

			if (is_reflector)
			{
				total_radiance += transmittance * shade_local.radiance;
			}
			else
			{
				total_radiance += transmittance * L;
				break;
			}			
		}
	}

	return total_radiance;
}

// everything the path tracer knows about a pixel. see TraceOutput for the meaning, these are not packed yet
struct PixelOutput
{
	float4 diffuse;
	float4 specular;
	float3 normal;
	float roughness;
	float3 base_color;
	float metalness;
	float3 emission;
	float4 motion;
	float hit_distance;
	bool see_through;
	bool glass;
};

bool needs_output(TraceOutput output)
{
	return (g_constants.outputMask & (1u << output)) != 0;
}

void write_pixel_output(uint2 index, PixelOutput pixel)
{
	if (needs_output(TraceOutput_Diffuse))
		g_outDiffuse[index] = pixel.diffuse;
	if (needs_output(TraceOutput_Specular))
		g_outSpecular[index] = pixel.specular;
	if (needs_output(TraceOutput_NormalRoughness))
		g_outNormalRoughness[index] = float4(encode_normal(pixel.normal), pixel.roughness, pixel.see_through ? 1.0 : pixel.glass ? 1.0 / 3.0 : 0.0);
	if (needs_output(TraceOutput_BaseColorMetalness))
		g_outBaseColorMetalness[index] = float4(sqrt(saturate(pixel.base_color)), pixel.metalness);
	if (needs_output(TraceOutput_Emission))
		g_outEmission[index] = pixel.emission;
	if (needs_output(TraceOutput_Motion))
		g_outMotion[index] = pixel.motion;
	if (needs_output(TraceOutput_HitDistance))
		g_outHitDistance[index] = pixel.hit_distance;
}

float4 get_pixel_output_view(PixelOutput pixel)
{
	const float distance_scale = 1.0 / 20.0;
	const bool hit = pixel.hit_distance >= 0.0;

	switch (g_constants.debugView)
	{
		case DebugView_Diffuse:
			return float4(pixel.diffuse.rgb, pixel.diffuse.a * distance_scale);
		case DebugView_Specular:
			return float4(pixel.specular.rgb, pixel.specular.a * distance_scale);
		case DebugView_BaseColor:
			return float4(pixel.base_color, pixel.metalness);
		case DebugView_Emission:
			return float4(pixel.emission, 0.0);
		case DebugView_ShadingNormal:
			return hit ? float4(pixel.normal * 0.5 + 0.5, pixel.roughness) : 0.0;
		case DebugView_HitDistance:
			return hit ? pixel.hit_distance * distance_scale : 0.0;
		case DebugView_MotionValid:
			return float4(pixel.motion.a > 0.0 ? abs(pixel.motion.xyz) / 2.0 : float3(1.0, 0.0, 0.0), pixel.motion.a);
		default:
			return 0.0;
	}
}

float3 apply_debug_channel(float4 value)
{
	switch (g_constants.debugChannel)
	{
		case 0: return value.rrr;
		case 1: return value.ggg;
		case 2: return value.bbb;
		case 3: return value.aaa;
		default: return value.rgb;
	}
}

// pixel is the position in the image, in pixels
float3 get_camera_ray_dir(float2 pixel, float2 size)
{
	//get far end of the ray
	const float2 d = (pixel / size) * 2.0 - 1.0;
	const float4 worldpos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.viewMatrix);

	return normalize(worldpos.xyz / worldpos.w);
}

void trace_pixel(uint2 tid)
{
	uint width, height;
	g_rtOutput.GetDimensions(width, height);

	const float2 pixel_pos = float2(tid) + 0.5 + g_constants.jitter;
	const float3 raydir = get_camera_ray_dir(pixel_pos, float2(width, height));
	// the angle is so small that this is the same
	const float cone_angle = length(get_camera_ray_dir(pixel_pos + float2(0.0, 1.0), float2(width, height)) - raydir);

	RayDesc ray;
	ray.TMin = 1e-5;
	ray.TMax = g_constants.max_t;
	ray.Origin = g_constants.viewPos;
	ray.Direction = raydir;

	const bool view_output = g_constants.debugView >= DebugView_Diffuse && g_constants.debugView < DebugView_Count;
	if (g_constants.debugView == DebugView_None || view_output)
	{
		Rng rng;
		rng.init(tid.xy, g_constants.frameIndex, RngType::Pcg);
		rng.set_sample_offset(g_constants.frameIndex * 32);

#ifdef COMPARE_RNG
		if (tid.x > (width / 2))
		{
			rng.init(tid.xy, g_constants.frameIndex, RngType::Halton);
			rng.set_dim(0);
			rng.set_sample_offset(g_constants.frameIndex * 32);
			rng.set_buffer(g_sample_buffer);
		}		
#endif

		// send a primary ray, ignoring transparent geo, but include alpha-tested geo
		Visitor::rng = rng;
		Visitor::cone_angle = cone_angle;
		RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, get_ray_mask());
		Visitor::cone_angle = 0.0;
		rng._seed = Visitor::rng._seed; // do not reuse numbers the visitor consumed

		PixelOutput pixel = (PixelOutput)0;
		pixel.hit_distance = hit.hitT;
		pixel.normal = float3(0.0, 0.0, 1.0);
		pixel.motion.a = 1.0; // the background doesn't move

		if (hit.hitT >= 0.0)
		{
			const RtInstanceData data = g_instance_data_buffer[hit.instanceId];
			const float3 hitpos = get_ray_hitpoint(ray, hit);
			const float3 prev_hitpos = mul(data.toWorldPrevT, float4(hitpos, 1.0));

			uint4 likely_lights = 0;
#if RANDOM_LIGHTS
			likely_lights = get_prev_tile_lights(prev_hitpos, rng.gen(), uint2(width, height));
#endif
			ShadeRayResult shade = shade_ray(ray, hit, cone_angle, likely_lights, rng);
#if RANDOM_LIGHTS
			if (shade.visible_light != NO_LIGHT)
				add_tile_light(shade.visible_light);
#endif

			// the hit distances are averaged over the samples that chose the lobe
			float diffuse_count = 0.0;
			float specular_count = 0.0;
			for (uint i = 0; i < g_constants.iterCount; i++)
			{
				const PathResult path = path_trace(ray, shade, rng);
				pixel.diffuse.rgb += path.diffuse;
				pixel.specular.rgb += path.specular;

				if (path.hitT > 0.0)
				{
					if (path.is_specular)
					{
						pixel.specular.a += path.hitT;
						specular_count += 1.0;
					}
					else
					{
						pixel.diffuse.a += path.hitT;
						diffuse_count += 1.0;
					}
				}
			}
			pixel.diffuse.rgb = max(0.0, pixel.diffuse.rgb / float(g_constants.iterCount));
			pixel.specular.rgb = max(0.0, pixel.specular.rgb / float(g_constants.iterCount));
			pixel.diffuse.a /= max(1.0, diffuse_count);
			pixel.specular.a /= max(1.0, specular_count);

			pixel.emission = shade.mtrl.emissive;
			pixel.normal = shade.surface.shading_normal;
			pixel.roughness = shade.mtrl.roughness;
			pixel.base_color = shade.mtrl.base_color;
			pixel.metalness = shade.mtrl.metalness;

			// glass is always hit, everything else that is not opaque rolls the dice in the visitor
			const bool is_glass = shade.mtrl.type == Material_Glass || shade.mtrl.type == Material_Headlight;
			pixel.glass = is_glass;
			pixel.see_through = (!shade.mtrl.opaque && !is_glass) || hit.minT < hit.hitT;

			pixel.motion = float4(hitpos - prev_hitpos, instance_has_prev(data) ? 1.0 : 0.0);

			// denoisers don't accumulate the emission, so this doesn't leave a trail
			if (instance_is_highlighted(data))
				pixel.emission += float3(1.0, 0.35, 0.0);
		}
		else
		{
			pixel.emission = get_sky(ray.Direction);
		}

		write_pixel_output(tid.xy, pixel);

		if (view_output)
		{
			g_rtOutput[tid.xy] = float4(apply_debug_channel(get_pixel_output_view(pixel)), 1.0);
			return;
		}

		float3 radiance = pixel.diffuse.rgb + pixel.specular.rgb + pixel.emission;

		//trace transparent
#if INTEGRATED_TRANSMISSION == 0 && OPAQUE_TRANSPARENCY == 0
		if(g_constants.transparentEnable)
		{
			RayHit primaryHit = hit;
			if (primaryHit.hitT < 0.0)
			{
				primaryHit.hitT = 1000.0;
			}

			RayDesc trans_ray = ray;
			trans_ray.TMax = primaryHit.hitT;

			// trace transparent only, exclude alpha-test
			RayHit trans_hit = trace_ray_closest_transparent<Visitor>(g_rtScene, trans_ray, InstanceMask_transparent);
			if (trans_hit.hitT >= 0.0)
			{
				ShadeRayResult shade = (ShadeRayResult)0;
				fetchMaterialAndSurface(trans_ray, trans_hit, cone_angle, shade.mtrl, shade.surface);

				float3 transparent = 0.0;

				shade = shade_ray(trans_ray, trans_hit, shade.mtrl, shade.surface, MAX_LIGHT_CANDIDATES, 0, 1.0, rng);
				transparent += shade.radiance;
				transparent += trace_transparent(trans_ray, shade, true, 2, rng);
				transparent += trace_transparent(trans_ray, shade, false, 2, rng);

				// replace the radiance with our radiance
				radiance = transparent;

				// replace the hit with the 1st glass surface hit
				hit = trans_hit;
			}			
		}
#endif

		if (g_constants.writeImage)
			g_rtOutput[tid.xy] = float4(radiance, 1.0);
	}
	else
	{
		RayHit hit = trace_ray_closest_opaque(g_rtScene, ray);

		float4 value = float4(0.0, 0.0, 0.0, 1.0);

		if (hit.hitT >= 0.0)
		{
			const uint instanceId = hit.instanceId;
			const uint primitiveIndex = hit.primitiveId;
			const float2 baries = hit.barycentrics;
			const float3x3 transform = (float3x3)hit.transform;
			RtInstanceAttachments att = g_attachments_buffer[instanceId];

			if (g_constants.debugView == DebugView_InstanceId)
			{
				value.rgb = instanceIdToColor(instanceId);
			}
			else if (g_constants.debugView == DebugView_Normals)
			{
				const uint3 indices = fetchIndices(att, primitiveIndex);
				const float3 geomNormal = fetchGeometryNormal(att, indices, transform);
				value.rgb = fetchShadingNormal(att, indices, baries, transform, geomNormal);
				value.rgb = value.rgb * 0.5 + 0.5;
			}
			else if (g_constants.debugView == DebugView_Uvs)
			{
				const uint3 indices = fetchIndices(att, primitiveIndex);
				float2 uvs = fetchUvs(att, indices, baries);
				value.rgb = float3(uvs, 0.0);
			}
			else if (g_constants.debugView == DebugView_Texture)
			{
				const uint3 indices = fetchIndices(att, primitiveIndex);
				float2 uvs = fetchUvs(att, indices, baries);
				const float mip = get_ray_cone_mip(att, indices, transform, ray.Direction, cone_angle * hit.hitT);
				float4 texcolor = fetchTexture(att, uvs, mip);
				value = texcolor;
			}
			else if (g_constants.debugView == DebugView_Color)
			{
				const uint3 indices = fetchIndices(att, primitiveIndex);

				value = fetchVertexColor(att, indices, baries);
			}
			else if (g_constants.debugView == DebugView_Mtrl)
			{
				const uint3 indices = fetchIndices(att, primitiveIndex);

				const MaterialType mtrl = fetchVertexMtrl(att, indices, baries);

				if (mtrl == Material_Standard)
				{
					value.rgb = float3(1, 0, 0);
				}
				else
				{
					value.rgb = float3(0, 1, 0);
				}
			}
			else if (g_constants.debugView == DebugView_Motion)
			{
				const RtInstanceData data = g_instance_data_buffer[instanceId];

				const float3 hitpos = get_ray_hitpoint(ray, hit);
				const float3 prev_hitpos = mul(data.toWorldPrevT, float4(hitpos, 1.0));
				const float3 mv = hitpos - prev_hitpos;

				value.rgb = abs(mv) / 2.0;
			}
			else 
			{
				value.rgb = 0;
			}

			value.rgb = apply_debug_channel(value);
		}

		g_rtOutput[tid.xy] = float4(value.rgb, 1.0);
	}
}

[numthreads(LIGHT_TILE_SIZE, LIGHT_TILE_SIZE, 1)]
void ray_gen(uint3 tid : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
#if RANDOM_LIGHTS
	begin_light_tile(group_index);
#endif
	trace_pixel(tid.xy);
#if RANDOM_LIGHTS
	end_light_tile(group_id.xy, group_index);
#endif
}

// how much light a drop of water sends in a direction, compared to one that sends the same in all of them. cos_angle is 1 for light
// that goes straight on. most of the light goes through the drop and comes out ahead, only a few percent come back to the lamp.
// fitted to the rays through a sphere of water, see scatter_in_drop, and blurred by a few degrees because real drops wobble
float drop_phase_function(float cos_angle)
{
	return 13.28 * exp(-7.115 * (1.0 - cos_angle)) + 0.0236 + 0.287 * exp(-31.0 * pow2(cos_angle + 0.794));
}

// follows a ray through a sphere of water. picks the ways by how much light takes them, so there is no weight
float3 scatter_in_drop(float3 dir, float2 random_hit, float2 random_way)
{
	const float ior = 1.333;
	const float cos_i = sqrt(1.0 - random_hit.x);
	const float cos_t = sqrt(1.0 - random_hit.x / pow2(ior));
	const float reflected = 0.5 * (pow2((cos_i - ior * cos_t) / (cos_i + ior * cos_t)) + pow2((ior * cos_i - cos_t) / (ior * cos_i + cos_t)));

	const float angle_i = acos(cos_i);
	const float angle_t = acos(cos_t);
	float angle;
	if (random_way.x < reflected)
		angle = M_PI - 2.0 * angle_i; // on the outside
	else if (random_way.x < reflected + pow2(1.0 - reflected))
		angle = 2.0 * (angle_i - angle_t); // straight through
	else
		angle = M_PI + 2.0 * angle_i - 4.0 * angle_t; // once on the inside, like in a rainbow

	const float turn = 2.0 * M_PI * random_hit.y;
	const float3x3 basis = create_basis_fast(dir);
	return normalize(dir * cos(angle) + (basis[0] * cos(turn) + basis[1] * sin(turn)) * sin(angle));
}

// lights that a drop chooses from. it is exact without shadows if there are fewer
#define RAIN_LIGHT_CANDIDATES 16

// light from the lamps that a drop at this position sends to the camera
float3 get_drop_light(RayDesc ray, float3 pos, inout Rng rng)
{
	const uint count = min(g_constants.lightCount, RAIN_LIGHT_CANDIDATES);
	const float2 light_random = rng.gen();

	uint picked = 0;
	float3 picked_light = 0.0;
	float picked_target = 0.0;
	float total = 0.0;
	for (uint i = 0; i < count; i++)
	{
		const float2 random = rng.gen();
		const uint index = min(uint((i + random.x) / count * g_constants.lightCount), g_constants.lightCount - 1);
		const Light light = get_light_of_type(index, g_lights[index].type, light_random, pos);

		const float3 scattered = light.color * drop_phase_function(dot(light.sample_dir, ray.Direction)) / (4.0 * M_PI);
		const float target = get_luminance(scattered);
		if (!(target > 0.0))
			continue;

		total += target;
		if (random.y * total < target)
		{
			picked = index;
			picked_light = scattered;
			picked_target = target;
		}
	}
	if (picked_target <= 0.0)
		return 0.0;

	Surface surface = (Surface)0;
	surface.pos = pos;
	const RtLight source = g_lights[picked];
	if (!light_ray_is_free(get_light_ray(ray, surface, source, get_light_point(source, light_random, pos))))
		return 0.0;

	return picked_light * total / picked_target * g_constants.lightCount / count;
}

// light from everything else that a drop sends to the camera
float3 get_drop_background(RayDesc ray, float3 pos, inout Rng rng)
{
	const float2 random_hit = rng.gen();
	ray.Origin = pos;
	ray.Direction = scatter_in_drop(ray.Direction, random_hit, rng.gen());
	ray.TMax = g_constants.max_t;

	Visitor::rng = rng;
	const RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, get_ray_mask());
	rng._seed = Visitor::rng._seed; // do not reuse numbers the visitor consumed
	if (hit.hitT < 0.0)
		return get_sky(ray.Direction);

	const ShadeRayResult shade = shade_ray(ray, hit, 0.0, 0, rng);
	// get_drop_light already has the light of these
	const bool has_other_light = shade.mtrl.is_mesh_light || shade.mtrl.type == Material_Standard_Additive;
	return shade.radiance + (has_other_light ? 0.0 : shade.mtrl.emissive);
}

// blends the rain over the final image. a drop is only in a pixel for a single frame, so a denoiser can't average it. it would
// also throw away the history of what is behind each drop
[numthreads(8, 8, 1)]
void rain(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_rtOutput.GetDimensions(width, height);
	if (tid.x >= width || tid.y >= height)
		return;

	const float2 size = float2(width, height);
	const float2 pixel_pos = float2(tid.xy) + 0.5 + g_constants.jitter;
	const float hit_distance = g_outHitDistance[tid.xy];

	RayDesc ray;
	ray.TMin = 1e-5;
	ray.TMax = hit_distance < 0.0 ? g_constants.max_t : hit_distance;
	ray.Origin = g_constants.viewPos;
	ray.Direction = get_camera_ray_dir(pixel_pos, size);

	const float cone_angle = length(get_camera_ray_dir(pixel_pos + float2(0.0, 1.0), size) - ray.Direction);
	VisitorRain::cone_angle = cone_angle;
	VisitorRain::transmittance = 1.0;
	VisitorRain::closest = (RayHit)0;
	VisitorRain::closest.hitT = -1.0;
	trace_ray_closest_any<VisitorRain>(g_rtScene, ray, InstanceMask_rain);
	if (VisitorRain::closest.hitT < 0.0)
		return;

	// all drops in the pixel get the light of the closest one. nothing averages the frames, so all pixels of a drop use the same
	// random numbers. it would look grainy otherwise. each drop is a quad
	Rng rng;
	rng.init(uint2(VisitorRain::closest.primitiveId / 2, 0), g_constants.frameIndex, RngType::Pcg);

	const float3 pos = get_ray_hitpoint(ray, VisitorRain::closest);
	const float3 light = get_drop_light(ray, pos, rng);
	const float3 radiance = light + get_drop_background(ray, pos, rng);

	const float3 background = g_rtOutput[tid.xy].rgb;
	g_rtOutput[tid.xy] = float4(lerp(radiance, background, VisitorRain::transmittance), 1.0);
}
