#include "RtShared.h"
#include "Color.h"
#include "Material.h"
#include "Sampling.h"
#include "Raytracing.h"

#define SAMPLE_SPEUCULAR_GGX 1
#define INTEGRATED_TRANSMISSION 1
#define OPAQUE_TRANSPARENCY 1

struct Shade
{
	float3 diffuse_radiance;
	float3 specular_radiance;
	float3 specular_reflectance;
	float3 diffuse_reflectance;
	float attenuation;
};

struct ShadeRayResult
{
	Surface surface;
	Shade shade;
	Material mtrl;
	float3 radiance;
};

sampler g_cube_sampler : register(s0, space0);

RaytracingAccelerationStructure g_rtScene : register(t0, space0);
StructuredBuffer<RtInstanceAttachments> g_attachments_buffer : register(t0, space1);
StructuredBuffer<RtInstanceData> g_instance_data_buffer : register(t1, space1);
TextureCube<float3> g_spec_cube : register(t2, space1);
Buffer<float> g_sample_buffer : register(t3, space1);

RWTexture2D<float4> g_rtOutput : register(u0);
RWTexture2D<float2> g_hitHistory : register(u1);

// path tracer outputs, see TraceOutput. these are raw values for this frame only: nothing is accumulated, clamped,
// demodulated or packed for a specific denoiser. diffuse + specular + emission is the noisy image.
// all of them describe the first surface that is hit, which can be glass
RWTexture2D<float4> g_outDiffuse : register(u2);
RWTexture2D<float4> g_outSpecular : register(u3);
RWTexture2D<unorm float4> g_outNormalRoughness : register(u4);
RWTexture2D<unorm float4> g_outBaseColorMetalness : register(u5);
RWTexture2D<float3> g_outEmission : register(u6);
RWTexture2D<float4> g_outMotion : register(u7);
RWTexture2D<float> g_outHitDistance : register(u8);

cbuffer constants : register(b0)
{
	RtConstants g_constants;
}

//template <typename T> T load_buffer_elem_t(uint handle, uint byteOffset)
//{
//	//T result = byteBufferUniform(g_bindingsOffset.bindingsOffset).Load<T>(0);
//	T result = ResourceDescriptorHeap[handle].Load<T>(byteOffset);
//	return result;
//}
uint load_buffer_elem(uint handle, uint byteOffset)
{
	Buffer<uint> b = ResourceDescriptorHeap[handle];
	uint result = b.Load(byteOffset);

	return result;
}

uint load_buffer_elem_nonuniform(uint handle, uint byteOffset)
{
	Buffer<uint> b = ResourceDescriptorHeap[NonUniformResourceIndex(handle)];
	uint result = b.Load(byteOffset);

	return result;
}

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

uint3 fetchIndices(RtInstanceAttachments att, uint primitive_id)
{
	// we declare the buffer with the right format so it will decode 16 and 32-bit indices
	Buffer<uint> ib = ResourceDescriptorHeap[NonUniformResourceIndex(att.ib.id)];

	uint3 indices = uint3(
		ib[primitive_id * 3 + 0 + att.ib.offset], //offset for the ib is in elements
		ib[primitive_id * 3 + 1 + att.ib.offset],
		ib[primitive_id * 3 + 2 + att.ib.offset]);

	return indices;
}

float3 fetchGeometryNormal(RtInstanceAttachments att, uint3 indices, float3x3 transform)
{
	float3 n;

	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.vb.id)];

	uint stride = att.vb.stride;
	float3 v0 = vb.Load<float3>(indices.x * stride + att.vb.offset);
	float3 v1 = vb.Load<float3>(indices.y * stride + att.vb.offset);
	float3 v2 = vb.Load<float3>(indices.z * stride + att.vb.offset);

	n = normalize(cross((v1 - v0), (v2 - v0)));

	n = mul(transform, n);
	return normalize(n);
}

float3 fetchShadingNormal(RtInstanceAttachments att, uint3 indices, float2 baries, float3x3 transform, float3 geomNormal)
{
	float3 n;

	// if there isn't a valid normal stream, fallback to triangle normal
	if (att.norm.id == 0x7FFFFFFF)
	{
		n = geomNormal;
	}
	else
	{
		// since vb streams are interleaved, this needs to be a byte address buffer
		ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.norm.id)];

		uint stride = att.norm.stride;
		float3 n0 = vb.Load<float3>(indices.x * stride + att.norm.offset);
		float3 n1 = vb.Load<float3>(indices.y * stride + att.norm.offset);
		float3 n2 = vb.Load<float3>(indices.z * stride + att.norm.offset);

		n = n0 * (1.0 - baries.y - baries.x) + n1 * baries.x + n2 * baries.y;
		n = mul(transform, n);
		n = normalize(n);
	}

	return n;
}

float2 fetchUvs(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	if (att.uv.id == 0x7FFFFFFF)
	{
		return 1.0.xx;
	}

	// since vb streams are interleaved, this needs to be a byte address buffer
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.uv.id)];

	uint stride = att.uv.stride;
	float2 u0 = vb.Load<float2>(indices.x * stride + att.uv.offset);
	float2 u1 = vb.Load<float2>(indices.y * stride + att.uv.offset);
	float2 u2 = vb.Load<float2>(indices.z * stride + att.uv.offset);

	float2 uv = u0 * (1.0 - baries.y - baries.x) + u1 * baries.x + u2 * baries.y;
	uv = frac(uv);

	return uv;
}

float4 fetchTexture(RtInstanceAttachments att, float2 uv)
{
	if (att.tex0.id == 0x7FFFFFFF)
	{
		return 1.0.xxxx;
	}

	Texture2D<float4> tex0 = ResourceDescriptorHeap[NonUniformResourceIndex(att.tex0.id)];

	uint width, height;
	tex0.GetDimensions(width, height);

	// uv is in [0, 1], clamp since uv == 1 would read past the last texel
	uint2 index = min(uint2(uv * float2(width, height)), uint2(width, height) - 1);

	float4 texcolor = tex0[index];
	texcolor.rgb = to_linear_from_srgb(texcolor.rgb);

	return texcolor;
}

float4 fetchVertexColor(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	if (att.col.id == 0x7FFFFFFF)
	{
		return 0.0.xxxx;
	}

	// since vb streams are interleaved, this needs to be a byte address buffer
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.col.id)];

	float4 c = 1.0;

	uint stride = att.col.stride;
	if (att.col.format == 87)
	{
		float4 c0 = bgra_unorm_to_float(vb.Load(indices.x * stride + att.col.offset));
		float4 c1 = bgra_unorm_to_float(vb.Load(indices.y * stride + att.col.offset));
		float4 c2 = bgra_unorm_to_float(vb.Load(indices.z * stride + att.col.offset));

		c = saturate(c0 * (1.0 - baries.y - baries.x) + c1 * baries.x + c2 * baries.y);
	}
	else
	{
		float3 c0 = vb.Load<float3>(indices.x * stride + att.col.offset);
		float3 c1 = vb.Load<float3>(indices.y * stride + att.col.offset);
		float3 c2 = vb.Load<float3>(indices.z * stride + att.col.offset);

		c.rgb = saturate(c0 * (1.0 - baries.y - baries.x) + c1 * baries.x + c2 * baries.y);
	}
	
	return c;
}

MaterialType fetchVertexMtrl(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	if (att.mtrl.id == 0x7FFFFFFF)
	{
		return Material_Standard;
	}

	// since vb streams are interleaved, this needs to be a byte address buffer
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.mtrl.id)];

	float4 c = 1.0;

	// don't support vertex material blending for now
	// verts have 8-bit data packed into 32-bits
	// so divide vert index by 4 and then shift remainder into the uint
	// mod 4 * 8 since we want to shift by 8-bit groups
	uint stride = att.mtrl.stride;
	const uint packedMtrl = vb.Load<uint>((indices.x / 4) * stride + att.mtrl.offset);
	const uint mtrl = (packedMtrl >> ((indices.x % 4) * 8)) & 0xf;

	return (MaterialType)mtrl;
}

Material fetchMaterial(uint instance_id, float2 uv, uint3 indices, float2 baries)
{
	RtInstanceData data = g_instance_data_buffer[instance_id];
	RtInstanceAttachments att = g_attachments_buffer[instance_id];

	const bool is_opaque = instance_is_opaque(data);

	float4 textureAlbedo = fetchTexture(att, uv);

	// not sure what to do with this yet
	// they seem to use this for baked gi

	const float3 baseColorTint = to_linear_from_srgb(data.diffuse.rgb);

	if (data.mtrl == Material_Headlight)
	{
		//tex is used to cancel out the diffuse term...

		// only do this for headlight glass
		float opacity = pow(textureAlbedo.a * data.diffuse.a, 5.0);
		textureAlbedo.rgb = lerp(textureAlbedo.rgb, baseColorTint, opacity);
	}

	float3 combined_base = textureAlbedo.rgb * baseColorTint;

	float opacity = data.diffuse.a * textureAlbedo.a;

	// some textures have zero color as their color which is not physically accurate
	//combined_base = max(0.05, combined_base);

	// handling for emissive materials
	float3 emissive = data.emissive.xyz;
	if (data.mtrl == Material_Emissive)
	{
		emissive += combined_base;
	}

	Material mtrl;
	mtrl.tint = baseColorTint;
	mtrl.base_color = combined_base;
	mtrl.emissive = emissive;
	mtrl.metalness = 0.0;
	mtrl.opacity = opacity;
	mtrl.opaque = instance_is_opaque(data);
	mtrl.type = data.mtrl;

	float roughness = data.roughness.x;

	if (mtrl.opaque)
	{
		// this usually helps roughness
		// the ground uses alpha for puddles, but the cars seem to benefit too

		// don't let the stard enviro get too glossy
		float roughness_scale = textureAlbedo.a;
		roughness_scale = data.mtrl == Material_Standard ? max(roughness_scale, 0.1) : roughness_scale;
		roughness *= roughness_scale;
	}
	else
	{
		// only do this for glass?
		roughness = lerp(roughness, 1.0, mtrl.opacity);
	}

	// there's a bug somewhere with either 0.0 or 1.0 roughness
	// clamp to [.1, .9]
	mtrl.roughness = clamp(roughness, 0.05, 0.95);

	if (g_constants.furnace)
	{
		mtrl.tint = 1.0;
		mtrl.base_color = 1.0;
		mtrl.emissive = 0.0;
	}

	return mtrl;
}

void fetchMaterialAndSurface(RayDesc ray, RayHit hit, out Material mtrl, out Surface surface)
{
	const uint instanceId = hit.instanceId;
	const uint primitiveIndex = hit.primitiveId;
	const float2 baries = hit.barycentrics;
	const float3x3 transform = (float3x3)hit.transform;

	RtInstanceAttachments att = g_attachments_buffer[instanceId];
	const uint3 indices = fetchIndices(att, primitiveIndex);
	const float2 uvs = fetchUvs(att, indices, baries);
	const float3 geomNormal = fetchGeometryNormal(att, indices, transform);
	const float3 shadingNormal = fetchShadingNormal(att, indices, baries, transform, geomNormal);

	mtrl = fetchMaterial(instanceId, uvs, indices, baries);

	surface.pos = get_ray_hitpoint(ray, hit);

	// using committedTriangleFrontFace is causing weird compilation issues on amd, calculate backface here
	const bool backface = dot(ray.Direction, geomNormal) < 0.0;
	surface.geom_normal = backface ? geomNormal : -geomNormal;
	surface.shading_normal = backface ? shadingNormal : -shadingNormal;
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

struct Visitor
{
	static Rng rng;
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
		fetchMaterialAndSurface(ray, hit, mtrl, surface);
		surface = (Surface)0; //we won't use this so hint to the compiler to discard

		const float opacity = mtrl.opacity;

		if (opaque)
		{
			if (opacity > 0.0)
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

struct VisitorShadow
{
	static RayCandidate visit(RayDesc ray, RayHit hit)
	{
		RtInstanceData data = g_instance_data_buffer[hit.instanceId];

		Material mtrl;
		Surface surface;
		fetchMaterialAndSurface(ray, hit, mtrl, surface);
		surface = (Surface)0; //we won't use this so hint to the compiler to discard

		const float opacity = mtrl.opacity;

		if (opacity > 0.0)
		{
			return RayCandidate::init( true, 1.0 );
		}

		return RayCandidate::init( false, 1.0 );
	}
};

Shade shadeSurface(Surface surface, Material mtrl, float3 V)
{
	Light light;
	light.dir = g_constants.sunDirection;
	// sunIntensity is the radiance leaving a white diffuse surface that faces the sun.
	// the matching irradiance is pi times that, which cancels the 1/pi in the diffuse brdf
	light.color = float3(1.0.xxx) * g_constants.sunIntensity * M_PI;

	float NoL = dot(surface.shading_normal, light.dir);

	Brdf brdf;
	brdf.V = V;
	brdf.L = light.dir;
	brdf.N = surface.shading_normal;
	brdf.H = normalize(brdf.L + brdf.V);
	brdf.n_dot_l = saturate(NoL);
	brdf.l_dot_h = saturate(dot(brdf.L, brdf.H));
	brdf.n_dot_h = saturate(dot(brdf.N, brdf.H));
	brdf.n_dot_v = saturate(dot(brdf.N, brdf.V));
	brdf.roughness = mtrl.roughness;
	brdf.alpha = pow2(brdf.roughness);
	brdf.alpha2 = pow2(brdf.alpha);
	brdf.diffuse_reflectance = diffuse_reflectance(mtrl.base_color, mtrl.metalness) * diffuse_transmission(mtrl, brdf.N, brdf.V);
	brdf.specular_f0 = specular_f0(mtrl.base_color, mtrl.metalness);

	const float3 spec_f90 = specular_f90(brdf.specular_f0);
	brdf.F = f_schlick(brdf.specular_f0, spec_f90, brdf.l_dot_h);

	const float diffuse = diffuse_brdf_burley(brdf);
	const float3 specular = specular_brdf_ggx(brdf);

	const float3 light_intensity = brdf.n_dot_l * light.color;

	Shade shade;
	shade.diffuse_reflectance = brdf.diffuse_reflectance;
	shade.specular_reflectance = brdf.F;
	shade.diffuse_radiance = light_intensity * diffuse * shade.diffuse_reflectance;
	shade.specular_radiance = light_intensity * specular;
	shade.attenuation = NoL;

	return shade;
}

ShadeRayResult shade_ray(RayDesc ray, RayHit hit, Material mtrl, Surface surface, inout Rng rng, bool shadow = true)
{
	const float3 to_view = normalize(ray.Origin - surface.pos);

	// do lighting
	Shade shade = shadeSurface(surface, mtrl, to_view);

	// launch shadow ray
	if(shade.attenuation > 0.0 && shadow)
	{
		float3x3 basis = create_basis_fast(g_constants.sunDirection); // TODO: move to CB
		const float2 xy = sample_disk(rng.gen()) * g_constants.sunRadius;
		float3 sunDirection = normalize(basis[0] * xy.x + basis[1] * xy.y + basis[2]);

		ray.Direction = normalize(sunDirection);
		ray.Origin = get_ray_origin_offset(ray, surface);

		hit = trace_ray_occlusion_any<VisitorShadow>(g_rtScene, ray, InstanceMask_opaque_alphatest);

		if (hit.hitT >= 0.0)
		{
			shade.diffuse_radiance = 0.0;
			shade.specular_radiance = 0.0;
		}
	}

	ShadeRayResult result;
	result.radiance = shade.diffuse_radiance + shade.specular_radiance;
	result.shade = shade;
	result.surface = surface;
	result.mtrl = mtrl;

	return result;
}

ShadeRayResult shade_ray(RayDesc ray, RayHit hit, inout Rng rng)
{
	// fetch data
	Material mtrl;
	Surface surface;
	fetchMaterialAndSurface(ray, hit, mtrl, surface);

	return shade_ray(ray, hit, mtrl, surface, rng);
}

float3 get_sky(float3 dir)
{
	if (g_constants.furnace)
		return 1.0;

	const float3 high = float3(0.1, 0.1, 0.25);
	const float3 low = float3(0.2, 0.2, 0.25);
	return lerp(low, high, saturate(dir.z)) * 1.0;
}

// highest roughness that a rough bounce can force onto the surfaces that follow it
#define PATH_REGULARIZATION_ROUGHNESS 0.5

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
		path_roughness = 1.0;
		ray_dir = get_diffuse_ray(rng.gen(), surface.geom_normal);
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

	for (uint vertex = 1; vertex < g_constants.pathCount; vertex++)
	{
		const float3 V = -ray.Direction;

		rng.set_dim(vertex);

		bool is_specular = true; // light through glass counts as specular
#if INTEGRATED_TRANSMISSION
		bool is_transmission = false;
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
			const bool is_reflection = rng.gen().x < reflect_pdf;
			is_transmission = !is_reflection;

			const float3 glass_tint = saturate(shade.mtrl.tint * 2.0 + 0.2);
			transmission = glass_tint * Tp;
		}
		else if (shade.mtrl.type == Material_Standard_Additive)
		{
			reflect_pdf = get_luminance(shade.mtrl.base_color);
			is_transmission = rng.gen().x > reflect_pdf;
		}

		if (is_transmission)
		{
			float3 N = -shade.surface.shading_normal;
			ray.Origin = get_ray_origin_offset(ray, shade.surface.pos, N);
			ray = get_refraction_ray(ray, shade.surface, shade.mtrl, V, throughput, rng);
			throughput *= rcp(1.0 - reflect_pdf);
			throughput *= transmission;
		}
		else
#endif
		{
			ray.Origin = get_ray_origin_offset(ray, shade.surface);
			ray.Direction = get_indirect_ray(shade.surface, shade.mtrl, shade.shade, V, throughput, path_roughness, is_specular, rng);
			throughput *= rcp(reflect_pdf);
		}

		Visitor::rng = rng;
		RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, get_ray_mask());
		rng._seed = Visitor::rng._seed; // do not reuse numbers the visitor consumed

		if (vertex == 1)
		{
			result.is_specular = is_specular;
			result.hitT = hit.hitT < 0.0 ? g_constants.max_t : hit.hitT;
		}

		if (hit.hitT < 0.0)
		{
			//TODO: sample a skybox
			total_radiance += throughput * get_sky(ray.Direction);
			break;
		}

		fetchMaterialAndSurface(ray, hit, shade.mtrl, shade.surface);

		// a sharp sun highlight seen through a rough bounce is almost never sampled and shows up as fireflies.
		// blur it instead. mirror-like bounces keep path_roughness low, so highlights in reflections stay sharp
		shade.mtrl.roughness = max(shade.mtrl.roughness, min(path_roughness, PATH_REGULARIZATION_ROUGHNESS));

		shade = shade_ray(ray, hit, shade.mtrl, shade.surface, rng);

		//shade = shade_ray(ray, hit, rng);
		total_radiance += throughput * shade.mtrl.emissive;

		bounce_boost += g_constants.bounceBoost * vertex;
		total_radiance += throughput * shade.radiance * bounce_boost;

		// russian roulette. if expected lum is low, randomly kill
		// even though not all paths take this, it does help perf
		{
			// clamp to 1, otherwise paths with throughput > 1 always survive but still get scaled down
			const float kill = saturate(get_luminance(throughput));
			if (rng.gen().x >= kill)
				break;

			// mul throughput by the pdf of the decision
			throughput *= rcp(kill);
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

		fetchMaterialAndSurface(ray, hit, shade.mtrl, shade.surface);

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
			ShadeRayResult shade_local = shade_ray(ray, hit, shade.mtrl, shade.surface, rng);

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
		g_outNormalRoughness[index] = float4(encode_normal(pixel.normal), pixel.roughness, pixel.see_through ? 1.0 : 0.0);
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

[numthreads(8, 8, 1)]
void ray_gen(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_rtOutput.GetDimensions(width, height);

	float3 rayorigin = g_constants.viewPos.xyz;
	float3 raydir = 0.0;
	{
		//get far end of the ray

		float2 d = ((((float2)tid.xy + 0.5) / float2(width, height)) * 2.f - 1.f);
		float4 ndc = float4(d.x, -d.y, 1.0, 1.0);
		float4 worldpos = mul(ndc, g_constants.viewMatrix);
		worldpos.xyz /= worldpos.w;

		raydir = normalize(worldpos.xyz - rayorigin);
	}

	RayDesc ray;
	ray.TMin = 1e-5;
	ray.TMax = g_constants.max_t;
	ray.Origin = rayorigin;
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
		RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, get_ray_mask());
		rng._seed = Visitor::rng._seed; // do not reuse numbers the visitor consumed

		PixelOutput pixel = (PixelOutput)0;
		pixel.hit_distance = hit.hitT;
		pixel.normal = float3(0.0, 0.0, 1.0);
		pixel.motion.a = 1.0; // the background doesn't move

		if (hit.hitT >= 0.0)
		{
			ShadeRayResult shade = shade_ray(ray, hit, rng);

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
			pixel.see_through = (!shade.mtrl.opaque && !is_glass) || hit.minT < hit.hitT;

			const RtInstanceData data = g_instance_data_buffer[hit.instanceId];
			const float3 hitpos = get_ray_hitpoint(ray, hit);
			const float3 prev_hitpos = mul(data.toWorldPrevT, float4(hitpos, 1.0));
			pixel.motion = float4(hitpos - prev_hitpos, instance_has_prev(data) ? 1.0 : 0.0);
		}
		else
		{
			if (g_constants.furnace)
				pixel.emission = get_sky(ray.Direction);

			//sample sky?
			//radiance = g_spec_cube.SampleLevel(g_cube_sampler, ray.Direction, 0);
		}

		write_pixel_output(tid.xy, pixel);

		if (view_output)
		{
			g_rtOutput[tid.xy] = float4(apply_debug_channel(get_pixel_output_view(pixel)), 1.0);
			return;
		}

		float3 radiance = pixel.diffuse.rgb + pixel.specular.rgb + pixel.emission;
		const float3 mv = pixel.motion.xyz;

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
				fetchMaterialAndSurface(trans_ray, trans_hit, shade.mtrl, shade.surface);

				float3 transparent = 0.0;

				shade = shade_ray(trans_ray, trans_hit, shade.mtrl, shade.surface, rng);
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

#if 0
		// variance clamping
		float3 m1 = rgb_to_ycocg(radiance);
		float3 m2 = m1 * m1;
		for (int y = -1; y <= 1; y++)
		{
			for (int x = -1; x <= 1; x++)
			{
				int2 index = clamp(int2(tid.xy) + int2(x, y), 0.xx, int2(width-1, height-1));

				float3 c = rgb_to_ycocg(g_rtOutput[index].rgb);
				m1 += c;
				m2 += c * c;
			}
		}

		const float velocityConfidenceFactor = saturate(1.0 - length(mv) / 2.0);
		const float varianceGamma = lerp(0.75, 4.0, velocityConfidenceFactor * velocityConfidenceFactor);

		const float3 mean = m1 * (1.0/9.0);
		const float3 variance = sqrt(m2 * (1.0 / 9.0) - mean * mean) * varianceGamma;

		const float3 minC = float3(mean - variance);
		const float3 maxC = float3(mean + variance);

		float4 prevRadiance = g_rtOutput[tid.xy];
		prevRadiance.rgb = clamp(prevRadiance.rgb, ycocg_to_rgb(minC), ycocg_to_rgb(maxC));

		//TODO: load into groupshared, change to group shared barrier
		DeviceMemoryBarrierWithGroupSync();

		const float prevHitT = g_hitHistory[tid.xy];

		const bool hitInvalidate = abs(hit.hitT - prevHitT) > 0.1;
		const bool motionInvalidate = dot(mv, mv) > 0.1;
		const bool reset = g_constants.frameIndex == 0;// || motionInvalidate || hitInvalidate;

		float weight = reset ? 0.0 : velocityConfidenceFactor * prevRadiance.a;
		radiance = lerp(radiance, prevRadiance.rgb, weight);
		weight = saturate(1.0 / 2.0 - weight);
#else // !variance clamping
		const float prevHitT = g_hitHistory[tid.xy].x;
		const float prevMv = g_hitHistory[tid.xy].y;

#if INTEGRATED_TRANSMISSION || OPAQUE_TRANSPARENCY
		const float hitT = hit.minT;
#else
		const float hitT = hit.hitT;
#endif
		const float hit_diff = abs(hit.minT - hit.hitT);
		const float hit_thresh = hit_diff > 0.5 ? 100.0 : 2.1;
		// subtract .1 to account for loss of precision in the storage
		const float hit_weight = saturate((abs(hitT - prevHitT) - .1) / hit_thresh);

		// divide by maximum accepted mv length (8 cm)
		const float motion_len2 = dot(mv, mv);
		const float motion_weight = saturate(motion_len2 / 0.08);

		const float hit_lerp = (motion_len2 + prevMv ) > 0.0 ? 1.0 : 0.5;

		const float4 prevRadiance = g_rtOutput[tid.xy];
		const float time_weight = 1.0f / (1.0f + (1.0f / prevRadiance.a));

		float weight = 0.0;
		weight = time_weight;
		weight = lerp(weight, hit_lerp, hit_weight);
		weight = lerp(weight, 1.0, motion_weight);

		const bool reset = g_constants.frameIndex == 0;
		weight = reset ? 1.0 : saturate(weight);
		radiance = lerp(prevRadiance.rgb, radiance, weight);
#endif // variance clamping

		g_rtOutput[tid.xy] = float4(radiance, weight);
		g_hitHistory[tid.xy] = float2(hitT, motion_len2);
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
				float4 texcolor = fetchTexture(att, uvs);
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
