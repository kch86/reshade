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
StructuredBuffer<RtLight> g_lights : register(t4, space1);
StructuredBuffer<RtMeshLight> g_mesh_lights : register(t5, space1);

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

// 1 inside of the inner angle, 0 outside of the outer angle
float get_spot_falloff(RtLight light, float3 dir)
{
	return pow2(smoothstep(light.cos_outer, light.cos_inner, dot(dir, light.dir)));
}

// reflections of emissive meshes are traced below this roughness, and sampled like the other lights above it
#define MESH_LIGHT_MIN_ROUGHNESS 0.3

// point on a light. a direction for the sun
struct LightPoint
{
	float3 pos;
	float solid_angle; // of the whole light if the point was picked by solid angle, 0 if it was picked by area

	// for meshes
	float3 normal;
	float3 emission;
	float triangle_area;
};

LightPoint sample_mesh(RtLight source, float2 random)
{
	const RtMeshLight mesh = g_mesh_lights[source.mesh_index];
	const RtInstanceAttachments att = g_attachments_buffer[mesh.instance_id];

	// every triangle has the same chance
	const float scaled = random.x * mesh.triangle_count;
	const uint triangle_index = min(uint(scaled), mesh.triangle_count - 1);
	random.x = saturate(scaled - triangle_index);

	// even over the triangle
	const float root = sqrt(random.x);
	const float2 baries = float2(root * (1.0 - random.y), root * random.y);

	const uint3 indices = fetchIndices(att, triangle_index);
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.vb.id)];
	const float3 v0 = mul(mesh.toWorld, float4(vb.Load<float3>(indices.x * att.vb.stride + att.vb.offset), 1.0));
	const float3 v1 = mul(mesh.toWorld, float4(vb.Load<float3>(indices.y * att.vb.stride + att.vb.offset), 1.0));
	const float3 v2 = mul(mesh.toWorld, float4(vb.Load<float3>(indices.z * att.vb.stride + att.vb.offset), 1.0));
	const float3 n = cross(v1 - v0, v2 - v0);
	const float double_area = length(n);

	LightPoint result;
	result.solid_angle = 0.0;
	result.pos = v0 + (v1 - v0) * baries.x + (v2 - v0) * baries.y;
	result.normal = n / max(double_area, 1e-12);
	result.triangle_area = 0.5 * double_area;
	result.emission = fetchMaterial(mesh.instance_id, fetchUvs(att, indices, baries), indices, baries).emissive * mesh.triangle_count;
	return result;
}

// picks points evenly over the solid angle that a rect covers. points that are picked by area are very noisy close to the rect.
// "An Area-Preserving Parametrization for Spherical Rectangles", Urena et al. 2013
LightPoint sample_rect_solid_angle(RtLight source, float2 random, float3 pos)
{
	// the space of the rect with pos at the origin. z points away from the rect
	const float3 x = source.axis;
	const float3 y = cross(source.dir, source.axis);
	float3 z = source.dir;
	const float3 to_corner = source.pos - x * source.half_length - y * source.half_width - pos;
	float z0 = dot(to_corner, z);
	if (z0 > 0.0)
	{
		z0 = -z0;
		z = -z;
	}
	const float x0 = dot(to_corner, x);
	const float y0 = dot(to_corner, y);
	const float x1 = x0 + 2.0 * source.half_length;
	const float y1 = y0 + 2.0 * source.half_width;

	// normals of the planes through pos and each side, without their zeros
	const float4 n_z = float4(-y0, x1, y1, -x0) / sqrt(z0 * z0 + float4(y0, x1, y1, x0) * float4(y0, x1, y1, x0));
	const float4 angles = acos(clamp(-n_z * n_z.yzwx, -1.0, 1.0));
	const float k = 2.0 * M_PI - angles.z - angles.w;

	LightPoint result = (LightPoint)0;
	result.solid_angle = max(angles.x + angles.y - k, 0.0);

	const float au = random.x * result.solid_angle + k;
	const float sin_au = sin(au);
	const float fu = (cos(au) * n_z.x - n_z.z) / (abs(sin_au) > 1e-6 ? sin_au : 1e-6);
	const float cu = clamp((fu > 0.0 ? 1.0 : -1.0) / sqrt(fu * fu + n_z.x * n_z.x), -1.0, 1.0);
	const float xu = clamp(-(cu * z0) / max(sqrt(1.0 - cu * cu), 1e-6), x0, x1);

	const float d2 = xu * xu + z0 * z0;
	const float h0 = y0 / sqrt(d2 + y0 * y0);
	const float h1 = y1 / sqrt(d2 + y1 * y1);
	const float hv = lerp(h0, h1, random.y);
	const float yv = hv * hv < 1.0 - 1e-6 ? clamp(hv * sqrt(d2) / sqrt(1.0 - hv * hv), y0, y1) : y1;

	result.pos = pos + x * xu + y * yv + z * z0;
	return result;
}

LightPoint get_light_point(RtLight source, float2 random, float3 pos)
{
	if (source.type == Light_Mesh)
		return sample_mesh(source, random);

	LightPoint result = (LightPoint)0;
	if (source.type == Light_Rect)
	{
		// the solid angle loses its precision when it gets tiny, and picking by area is just as good from there
		const float3 to_light = source.pos - pos;
		if (dot(to_light, to_light) < pow2(8.0 * source.half_length))
			return sample_rect_solid_angle(source, random, pos);

		const float2 side = (random * 2.0 - 1.0) * float2(source.half_length, source.half_width);
		result.pos = source.pos + source.axis * side.x + cross(source.dir, source.axis) * side.y;
		return result;
	}

	const float2 xy = sample_disk(random) * source.radius;
	const float3x3 basis = create_basis_fast(source.dir);
	const float3 offset = basis[0] * xy.x + basis[1] * xy.y;
	result.pos = source.type == Light_Sun ? normalize(source.dir + offset) : source.pos + offset;
	return result;
}

// the light of a car lamp leaves the reflector as a beam, so it doesn't reach the parts of the car right next to the glass.
// they would be extremely bright and noisy otherwise
float get_lamp_fade(RtLight source, float3 pos)
{
	return source.glow_radius > 0.0 ? smoothstep(0.3, 0.8, distance(source.pos, pos)) : 1.0;
}

float3 get_rect_color(RtLight source, float3 pos)
{
	const float side = dot(pos - source.pos, cross(source.dir, source.axis)) / source.half_width;
	return max(source.color + source.glow * clamp(side, -1.0, 1.0), 0.0);
}

// radiance of the rects that a sharp reflection sees. they are not part of the scene.
// hitT is what the ray hits, or negative. rect_distance is how far away the farthest of the rects is
// is_boosted: rects can be brighter than they really are in paint and windows, see "reflection" in lightdb.json
float3 get_reflected_rects(RayDesc ray, Material mtrl, float hitT, bool is_boosted, out float rect_distance)
{
	rect_distance = 0.0;
	float3 radiance = 0.0;
	for (uint i = 0; i < g_constants.lightCount; i++)
	{
		const RtLight source = g_lights[i];
		if (source.type != Light_Rect || source.mirror_glow <= 0.0)
			continue;

		// these are from the environment map
		if (source.mesh_index != 0 && !mtrl.reflects_env)
			continue;

		// only the front shines
		const float cos_light = -dot(ray.Direction, source.dir);
		if (cos_light <= 1e-4)
			continue;
		const float t = -dot(source.pos - ray.Origin, source.dir) / cos_light;
		if (t <= 0.0 || (hitT >= 0.0 && t > hitT))
			continue;

		float3 pos = ray.Origin + ray.Direction * t;
		if (source.mesh_index != 0)
			pos = source.glow_pos - ray.Direction * (dot(source.pos - source.glow_pos, source.dir) / cos_light);
		const float3 offset = pos - source.pos;
		if (abs(dot(offset, source.axis)) > source.half_length || abs(dot(offset, cross(source.dir, source.axis))) > source.half_width)
			continue;

		rect_distance = max(rect_distance, t);
		radiance += get_rect_color(source, pos) * get_spot_falloff(source, -ray.Direction) * (is_boosted ? source.mirror_glow : min(source.mirror_glow, 1.0)) / (4.0 * source.half_length * source.half_width);
	}
	return radiance;
}

// light that arrives at a position from a point on the light, without shadows
Light get_light(RtLight source, LightPoint light_point, float3 pos)
{
	Light light;
	if (source.type == Light_Sun)
	{
		// it is the same everywhere on the sun, so there is no need for more noise
		light.dir = source.dir;
		light.sample_dir = source.dir;
		light.color = source.color;
		light.radius = source.radius;
		return light;
	}

	const float3 to_point = light_point.pos - pos;
	const float distance2 = max(dot(to_point, to_point), 1e-6);
	light.sample_dir = to_point / sqrt(distance2);

	// each point of the light is a spot light. the random points average them over all of it.
	// very close surfaces would only add noise
	const float min_distance = 0.05;

	if (source.type == Light_Mesh)
	{
		// the winding is not known, but if the other side is closed, the shadow ray doesn't get to it
		const float cos_triangle = abs(dot(light.sample_dir, light_point.normal));
		light.color = source.color * light_point.emission * light_point.triangle_area * cos_triangle / max(distance2, pow2(min_distance));
		// highlights only have to fill the gaps between the random points
		light.dir = light.sample_dir;
		light.radius = min(0.5 * sqrt(light_point.triangle_area) / max(sqrt(distance2), min_distance), 1.0);
		return light;
	}

	const float cos_light = saturate(dot(-light.sample_dir, source.dir));
	light.color = source.color * get_lamp_fade(source, pos) * get_spot_falloff(source, -light.sample_dir) * cos_light / max(distance2, pow2(min_distance));

	if (source.type == Light_Rect)
	{
		// the color can change across the width
		light.color *= get_rect_color(source, light_point.pos) / max(source.color, 1e-6);

		// a rect can be long, so its highlight has to come from the random points to have the right shape.
		// they only have to fill the gaps between them
		light.dir = light.sample_dir;
		light.radius = min(source.half_width / max(sqrt(distance2), min_distance), 1.0);

		// all of the points shine with the same radiance. its cosine and distance are part of the solid angle already
		if (light_point.solid_angle > 0.0)
		{
			const float radiance = 1.0 / (4.0 * source.half_length * source.half_width);
			light.color = cos_light > 0.0 ? get_rect_color(source, light_point.pos) * get_spot_falloff(source, -light.sample_dir) * radiance * light_point.solid_angle : 0.0;
		}
		return light;
	}

	// highlights use the whole disc instead of the point. smooth surfaces would rarely find the right point.
	// a disc looks smaller from the side
	const float3 to_center = source.pos - pos;
	const float center_distance = max(length(to_center), 1e-3);
	light.dir = to_center / center_distance;
	light.radius = min(source.radius * sqrt(saturate(dot(-light.dir, source.dir))) / center_distance, 1.0);
	return light;
}

Shade shadeSurface(Surface surface, Material mtrl, float3 V, Light light)
{
	Brdf brdf;
	brdf.V = V;
	brdf.L = light.dir;
	brdf.N = surface.shading_normal;
	brdf.H = normalize(brdf.L + brdf.V);
	brdf.n_dot_l = saturate(dot(brdf.N, brdf.L));
	brdf.l_dot_h = saturate(dot(brdf.L, brdf.H));
	brdf.n_dot_h = saturate(dot(brdf.N, brdf.H));
	brdf.n_dot_v = saturate(dot(brdf.N, brdf.V));
	brdf.roughness = mtrl.roughness;
	brdf.alpha = pow2(brdf.roughness);
	brdf.alpha2 = pow2(brdf.alpha);
	brdf.light_radius = light.radius;
	brdf.diffuse_reflectance = diffuse_reflectance(mtrl.base_color, mtrl.metalness) * diffuse_transmission(mtrl, brdf.N, brdf.V);
	brdf.specular_f0 = specular_f0(mtrl.base_color, mtrl.metalness);

	const float3 spec_f90 = specular_f90(brdf.specular_f0);
	brdf.F = f_schlick(brdf.specular_f0, spec_f90, brdf.l_dot_h);

	const float diffuse = diffuse_brdf_burley(brdf);
	const float3 specular = specular_brdf_ggx(brdf);

	const float3 light_intensity = saturate(dot(brdf.N, light.sample_dir)) * light.color;

	Shade shade;
	shade.diffuse_reflectance = brdf.diffuse_reflectance;
	shade.specular_reflectance = brdf.F;
	shade.diffuse_radiance = light_intensity * diffuse * shade.diffuse_reflectance;
	shade.specular_radiance = light_intensity * specular;

	return shade;
}

// true if nothing is between the surface and a point from get_light_point
bool light_is_visible(RayDesc ray, Surface surface, RtLight light, LightPoint light_point)
{
	ray.Origin = get_ray_origin_offset(ray, surface);
	if (light.type == Light_Sun)
	{
		ray.Direction = light_point.pos;
	}
	else
	{
		const float3 to_light = light_point.pos - ray.Origin;
		ray.TMax = length(to_light);
		ray.Direction = to_light / ray.TMax;
		// the surface of a mesh is in the scene too, so stop right in front of it
		if (light.type == Light_Mesh)
			ray.TMax *= 0.998;
	}

	// glass is not in this mask, so it doesn't block its own lamp
	return trace_ray_occlusion_any<VisitorShadow>(g_rtScene, ray, InstanceMask_opaque_alphatest).hitT < 0.0;
}

// close to a lamp, it would get almost all of the samples even where something blocks it, and the rare samples of the other
// lights would show up as specks. this leaves enough samples for them. anything brighter than this is close to white anyway
float get_max_light_weight()
{
	return 4.0 * max(g_constants.sunIntensity, 1.0);
}

// quick estimate of how much a light adds to a surface without shadows. it only decides how often a light gets picked, so it
// doesn't have to be exact, but it must not be 0 for a light that reaches the surface
float estimate_light(RtLight source, Material mtrl, Surface surface, float3 V, float2 reflectances, bool has_highlight)
{
	const float3 N = surface.shading_normal;

	// the lamps are right behind this glass, and most of their light goes straight through it
	if (source.glow_radius > 0.0 && mtrl.type == Material_Headlight)
		return 0.0;

	float irradiance = get_luminance(source.color);
	float3 L = source.dir;
	float size = source.radius; // as an angle, more or less
	float max_sine = source.radius; // the farthest that a point of the light can be above its center, as seen from the surface
	if (source.type != Light_Sun)
	{
		const float3 to_center = source.pos - surface.pos;
		// nothing of a flat light shines behind it
		if (source.type != Light_Mesh && dot(to_center, source.dir) >= 0.0)
			return 0.0;

		const float extent = max(source.radius, source.half_length);
		const float distance2 = max(dot(to_center, to_center), 1e-6);
		const float soft_distance2 = distance2 + pow2(max(extent, 0.05));
		L = to_center / sqrt(distance2);
		size = extent / sqrt(soft_distance2);
		max_sine = (extent + source.half_width) / sqrt(distance2);

		irradiance /= soft_distance2;
		if (source.type == Light_Mesh)
			irradiance *= source.area * 0.25; // the brightness of the texture is not known here
		else
		{
			const float cos_light = dot(-L, source.dir);
			// all of the light is outside of its spot angles
			if (cos_light < source.cos_outer - 1.5 * max_sine)
				return 0.0;
			// the other points of the light can be at better angles than its center
			irradiance *= max(saturate(cos_light) * get_spot_falloff(source, -L), 0.02 + 0.5 * size) * get_lamp_fade(source, surface.pos);
		}
	}
	// all of it is below the surface
	const float n_dot_l = dot(N, L);
	if (n_dot_l <= -max_sine)
		return 0.0;
	irradiance *= saturate((n_dot_l + size) / (1.0 + size)) + 0.01;

	float reflected = reflectances.x / M_PI;
	// the highlights of rough surfaces are too wide to matter here
	if (has_highlight && mtrl.roughness < 0.6)
	{
		// ggx, blurred by the size of the light
		const float n_dot_h = saturate(dot(N, normalize(L + V)));
		const float alpha2 = saturate(pow2(pow2(mtrl.roughness)) + 0.25 * size * size);
		reflected += reflectances.y * 0.25 * alpha2 / (M_PI * pow2(n_dot_h * n_dot_h * (alpha2 - 1.0) + 1.0));
	}
	return min(irradiance * reflected, get_max_light_weight());
}

// smooth surfaces reflect the visible shape of these lights already, see sees_mesh_lights. random points would only add noise
bool light_has_highlight(RtLight source, Material mtrl)
{
	return (source.type != Light_Mesh && source.type != Light_Rect) || mtrl.roughness >= MESH_LIGHT_MIN_ROUGHNESS;
}

#define MAX_LIGHT_CANDIDATES 8
// for the surfaces after the first one. most of their noise comes from the direction of the bounce
#define BOUNCE_LIGHT_CANDIDATES 2

// light from one of the lights, picked at random. this takes a single shadow ray for any number of lights.
// evaluating all of them is slow, so a reservoir only streams a few candidates, picked by a quick estimate for each light.
// it keeps one of them by how much they really add without shadows (resampled importance sampling). on average, this adds up
// to all lights
Shade sample_lights(RayDesc ray, Material mtrl, Surface surface, float3 V, uint candidate_count, inout Rng rng)
{
	const float2 light_random = rng.gen();
	// a single light is always picked
	const float2 pick_random = g_constants.lightCount > 1 ? rng.gen() : 0.0;

	const float2 reflectances = float2(
		get_luminance(diffuse_reflectance(mtrl.base_color, mtrl.metalness)), get_luminance(specular_f0(mtrl.base_color, mtrl.metalness)));

	// evenly spaced random numbers, so the candidates are less likely to be the same light
	float randoms[MAX_LIGHT_CANDIDATES];
	uint candidates[MAX_LIGHT_CANDIDATES];
	float weights[MAX_LIGHT_CANDIDATES];
	for (uint c = 0; c < candidate_count; c++)
	{
		randoms[c] = frac(pick_random.x + float(c) / candidate_count);
		candidates[c] = 0;
		weights[c] = 0.0;
	}
	float total_weight = 0.0;
	for (uint i = 0; i < g_constants.lightCount; i++)
	{
		const RtLight source = g_lights[i];
		const float weight = estimate_light(source, mtrl, surface, V, reflectances, light_has_highlight(source, mtrl));
		if (!(weight > 0.0))
			continue;

		total_weight += weight;
		const float probability = weight / total_weight;
		for (uint c = 0; c < candidate_count; c++)
		{
			const bool is_picked = randoms[c] < probability;
			candidates[c] = is_picked ? i : candidates[c];
			weights[c] = is_picked ? weight : weights[c];
			randoms[c] = is_picked ? randoms[c] / probability : (randoms[c] - probability) / max(1.0 - probability, 1e-6);
		}
	}

	Shade chosen_shade = (Shade)0;
	// additive surfaces only glow
	if (!(total_weight > 0.0) || mtrl.type == Material_Standard_Additive)
		return chosen_shade;

	uint chosen = 0;
	float chosen_weight = 0.0;
	float total_candidate_weight = 0.0;
	float random = pick_random.y;
	for (uint c = 0; c < candidate_count; c++)
	{
		// evaluate a light only once if it was picked several times
		bool is_repeated = false;
		uint count = 0;
		for (uint other = 0; other < candidate_count; other++)
		{
			const bool is_same = candidates[other] == candidates[c];
			count += is_same;
			is_repeated = is_repeated || (is_same && other < c);
		}
		if (is_repeated)
			continue;

		const RtLight source = g_lights[candidates[c]];
		const Light light = get_light(source, get_light_point(source, light_random, surface.pos), surface.pos);
		if (!any(light.color > 0.0) || dot(surface.shading_normal, light.sample_dir) <= 0.0)
			continue;

		Shade shade = shadeSurface(surface, mtrl, V, light);
		if (!light_has_highlight(source, mtrl))
			shade.specular_radiance = 0.0;
		const float luminance = get_luminance(shade.diffuse_radiance + shade.specular_radiance);
		if (!(luminance > 0.0))
			continue;

		const float target = min(luminance, get_max_light_weight());
		const float weight = target * count * total_weight / (weights[c] * candidate_count);
		total_candidate_weight += weight;
		const float probability = weight / total_candidate_weight;
		if (random < probability)
		{
			chosen = candidates[c];
			chosen_weight = target;
			chosen_shade = shade;
			random /= probability;
		}
		else
		{
			random = (random - probability) / (1.0 - probability);
		}
	}

	// the point has to be the same as above, it is part of the weight
	if (chosen_weight > 0.0 && light_is_visible(ray, surface, g_lights[chosen], get_light_point(g_lights[chosen], light_random, surface.pos)))
	{
		const float scale = total_candidate_weight / chosen_weight;
		chosen_shade.diffuse_radiance *= scale;
		chosen_shade.specular_radiance *= scale;
	}
	else
	{
		chosen_shade.diffuse_radiance = 0.0;
		chosen_shade.specular_radiance = 0.0;
	}
	return chosen_shade;
}

// light that the parts inside of a lamp send to the viewer. the bulb is so close that its real highlights would be
// tiny, while the shape of a reflector makes all of it light up for someone who looks into the light
float3 get_lamp_glow(Material mtrl, Surface surface, float3 V)
{
	float3 radiance = 0.0;
	for (uint i = 0; i < g_constants.lightCount; i++)
	{
		const RtLight local = g_lights[i];
		const float3 to_bulb = local.glow_pos - surface.pos;
		const float distance = length(to_bulb);
		if (distance >= local.glow_radius)
			continue;

		// inverse square, but never brighter than right next to the bulb. it ends at the glow radius
		const float bulb_size = 0.1;
		const float falloff = pow2(1.0 - pow2(distance / local.glow_radius)) / (1.0 + pow2(distance / bulb_size));
		// light also comes from the other parts around the bulb, so nothing in there is fully dark
		const float facing = 0.5 + 0.5 * dot(surface.shading_normal, to_bulb / max(distance, 1e-4));

		const float3 diffuse = diffuse_reflectance(mtrl.base_color, mtrl.metalness) * facing;
		// the reflection of the bulb is blurred a lot, or it would be tiny. the rest of it shows the shape of the reflector
		const float3 reflected = reflect(-V, surface.shading_normal);
		const float bulb_reflection = lerp(0.1, 1.0, pow2(pow2(saturate(dot(reflected, to_bulb / max(distance, 1e-4))))));
		const float3 mirror = specular_f0(mtrl.base_color, mtrl.metalness) * get_spot_falloff(local, V) * bulb_reflection * local.mirror_glow;
		radiance += local.glow * falloff * (diffuse + mirror);
	}
	return radiance;
}

ShadeRayResult shade_ray(RayDesc ray, RayHit hit, Material mtrl, Surface surface, uint light_candidates, inout Rng rng)
{
	const float3 to_view = normalize(ray.Origin - surface.pos);

	Shade shade = sample_lights(ray, mtrl, surface, to_view, light_candidates, rng);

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

	return result;
}

ShadeRayResult shade_ray(RayDesc ray, RayHit hit, inout Rng rng)
{
	// fetch data
	Material mtrl;
	Surface surface;
	fetchMaterialAndSurface(ray, hit, mtrl, surface);

	return shade_ray(ray, hit, mtrl, surface, MAX_LIGHT_CANDIDATES, rng);
}

float3 get_sky(float3 dir)
{
	if (g_constants.furnace)
		return 1.0;

	return g_constants.skyColor;
}

// highest roughness that a rough bounce can force onto the surfaces that follow it
#define PATH_REGULARIZATION_ROUGHNESS 0.5

// limit for the highlights that a single path brings back from a bounce, relative to a white surface in the sun.
// a rough surface rarely finds the highlight of a mirror-like one, and each time shows up as a white speck
#define MAX_INDIRECT_HIGHLIGHT 0.5

// same for all of the light of a bounce. surfaces right next to a lamp are extremely bright, but paths rarely find them
#define MAX_INDIRECT_LIGHT 2.0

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

// reflection of the rects in the first surface. they are far brighter than anything else in the reflection, and paint and
// glass reflect only a few percent. picking the reflection at random would be very noisy, so this always adds it
float3 get_primary_reflection(RayDesc ray, ShadeRayResult primary, inout Rng rng)
{
	const Material mtrl = primary.mtrl;
	if (mtrl.roughness >= MESH_LIGHT_MIN_ROUGHNESS || mtrl.type == Material_Standard_Additive)
		return 0.0;

	const float3 V = -ray.Direction;
	float3 weight;
	if (mtrl.type == Material_Glass || mtrl.type == Material_Headlight)
	{
		const float eta = 1.00029 / 1.55; // air to glass, same as in path_trace
		weight = f_dialectric(eta, abs(dot(primary.surface.shading_normal, V)));
		ray.Direction = reflect(-V, primary.surface.shading_normal);
	}
	else
	{
		const SpecularRay specular = get_specular_ray_vndf_ggx(rng.gen(), mtrl, primary.surface.shading_normal, V);
		weight = specular.weight;
		ray.Direction = specular.dir;
	}
	ray.Origin = get_ray_origin_offset(ray, primary.surface);

	float rect_distance;
	// the glass of the headlights would hide what is behind it
	const bool is_boosted = mtrl.type != Material_Headlight;
	const float3 radiance = get_reflected_rects(ray, mtrl, -1.0, is_boosted, rect_distance);
	if (!any(radiance > 0.0))
		return 0.0;

	// this ray is only needed for the few pixels that see one
	ray.TMax = rect_distance;
	const bool is_blocked = trace_ray_occlusion_any<VisitorShadow>(g_rtScene, ray, InstanceMask_opaque_alphatest).hitT >= 0.0;
	return is_blocked ? 0.0 : weight * radiance;
}

PathResult path_trace(RayDesc ray, ShadeRayResult primaryShade, inout Rng rng)
{
	PathResult result;
	result.diffuse = primaryShade.shade.diffuse_radiance;
	result.specular = primaryShade.shade.specular_radiance;
	result.specular += get_primary_reflection(ray, primaryShade, rng);
	result.hitT = 0.0;
	result.is_specular = false;

	// light that arrives after the first bounce
	float3 total_radiance = 0.0;
	float3 throughput = 1.0;
	float path_roughness = 0.0;

	float bounce_boost = 1.0;

	ShadeRayResult shade = primaryShade;

	uint path_count = g_constants.pathCount;

	// true if the last surfaces were the glass of a lamp. paths that come from a rough surface almost never get in there
	// and would show up as white specks. the light that they miss is in the spot light already
	bool sees_lamp_glow = false;
	bool is_sharp = true;
	// false if sample_lights already added the light of the meshes that this ray can hit
	bool sees_mesh_lights = true;
	// true after a sharp reflection. only those show the rects that have no geometry
	bool sees_rects = false;
	// true if the path only went through surfaces so far, so it still looks at what is behind them
	bool is_straight = true;

	for (uint vertex = 1; vertex < path_count; vertex++)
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

			sees_lamp_glow = is_sharp && (sees_lamp_glow || shade.mtrl.type == Material_Headlight);

			if ((shade.mtrl.type == Material_Headlight || shade.mtrl.type == Material_Standard_Additive) && path_count < g_constants.pathCount + MAX_FREE_GLASS_PASSES)
				path_count++;
		}
		else
#endif
		{
			ray.Origin = get_ray_origin_offset(ray, shade.surface);
			ray.Direction = get_indirect_ray(shade.surface, shade.mtrl, shade.shade, V, throughput, path_roughness, is_specular, rng);
			throughput *= rcp(reflect_pdf);
			is_straight = false;
			is_sharp = is_sharp && is_specular && shade.mtrl.roughness < 0.3;
			sees_lamp_glow = sees_lamp_glow && is_sharp;
			sees_mesh_lights = is_specular && shade.mtrl.roughness < MESH_LIGHT_MIN_ROUGHNESS;
			// get_primary_reflection has them for the first surface
			sees_rects = sees_mesh_lights && vertex > 1;
		}

		Visitor::rng = rng;
		RayHit hit = trace_ray_closest_any<Visitor>(g_rtScene, ray, get_ray_mask());
		rng._seed = Visitor::rng._seed; // do not reuse numbers the visitor consumed

		if (vertex == 1)
		{
			result.is_specular = is_specular;
			result.hitT = hit.hitT < 0.0 ? g_constants.max_t : hit.hitT;
		}

		if (sees_rects)
		{
			float rect_distance;
			float3 reflection = throughput * get_reflected_rects(ray, shade.mtrl, hit.hitT, false, rect_distance);
			// few paths find them after a bounce, so they are limited like the highlights
			reflection *= min(1.0, MAX_INDIRECT_HIGHLIGHT / max(get_luminance(reflection), 1e-6));
			total_radiance += reflection;
		}

		if (hit.hitT < 0.0)
		{
			//TODO: sample a skybox
			// the sky only lights the scene. pixels without a hit are black, so it has to be black through a surface too
			if (!is_straight || g_constants.furnace)
				total_radiance += throughput * get_sky(ray.Direction);
			break;
		}

		fetchMaterialAndSurface(ray, hit, shade.mtrl, shade.surface);

		// a sharp sun highlight seen through a rough bounce is almost never sampled and shows up as fireflies.
		// blur it instead. mirror-like bounces keep path_roughness low, so highlights in reflections stay sharp
		shade.mtrl.roughness = max(shade.mtrl.roughness, min(path_roughness, PATH_REGULARIZATION_ROUGHNESS));

		shade = shade_ray(ray, hit, shade.mtrl, shade.surface, BOUNCE_LIGHT_CANDIDATES, rng);

		//shade = shade_ray(ray, hit, rng);
		if (sees_mesh_lights || !shade.mtrl.is_mesh_light)
			total_radiance += throughput * shade.mtrl.emissive;
		if (sees_lamp_glow && shade.mtrl.type != Material_Headlight)
			total_radiance += throughput * get_lamp_glow(shade.mtrl, shade.surface, -ray.Direction);

		bounce_boost += g_constants.bounceBoost * vertex;
		float3 highlight = throughput * shade.shade.specular_radiance;
		highlight *= min(1.0, MAX_INDIRECT_HIGHLIGHT * max(g_constants.sunIntensity, 1.0) / max(get_luminance(highlight), 1e-6));
		float3 bounce_light = (throughput * shade.shade.diffuse_radiance + highlight) * bounce_boost;
		bounce_light *= min(1.0, MAX_INDIRECT_LIGHT * max(g_constants.sunIntensity, 1.0) / max(get_luminance(bounce_light), 1e-6));
		total_radiance += bounce_light;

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
			ShadeRayResult shade_local = shade_ray(ray, hit, shade.mtrl, shade.surface, BOUNCE_LIGHT_CANDIDATES, rng);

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

		float2 d = ((((float2)tid.xy + 0.5 + g_constants.jitter) / float2(width, height)) * 2.f - 1.f);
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

			// denoisers don't accumulate the emission, so this doesn't leave a trail
			if (instance_is_highlighted(data))
				pixel.emission += float3(1.0, 0.35, 0.0);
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

				shade = shade_ray(trans_ray, trans_hit, shade.mtrl, shade.surface, MAX_LIGHT_CANDIDATES, rng);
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
