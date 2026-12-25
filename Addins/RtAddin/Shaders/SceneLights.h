#ifndef SCENE_LIGHTS_HLSL
#define SCENE_LIGHTS_HLSL

// picks lights for a surface, and works out how much of their light it reflects.
// the shader that includes this has to declare these before:
//   g_lights, g_mesh_lights, g_light_triangles: all lights of the scene
//   g_rtScene, g_constants
//   VisitorShadow: decides which surfaces block the light
//   get_ray_origin_offset(RayDesc, Surface)

#include "RtShared.h"
#include "Color.h"
#include "Material.h"
#include "Sampling.h"
#include "Raytracing.h"

struct Shade
{
	float3 diffuse_radiance;
	float3 specular_radiance;
	float3 specular_reflectance;
	float3 diffuse_reflectance;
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

	// every triangle has the same chance
	const float scaled = random.x * mesh.triangle_count;
	const uint triangle_index = min(uint(scaled), mesh.triangle_count - 1);
	random.x = saturate(scaled - triangle_index);
	const RtLightTriangle light_triangle = g_light_triangles[mesh.first_triangle + triangle_index];

	// even over the triangle
	const float root = sqrt(random.x);
	const float2 baries = float2(root * (1.0 - random.y), root * random.y);

	const float3 n = cross(light_triangle.edge0, light_triangle.edge1);
	const float double_area = length(n);

	LightPoint result;
	result.solid_angle = 0.0;
	result.pos = light_triangle.pos + light_triangle.edge0 * baries.x + light_triangle.edge1 * baries.y;
	result.normal = n / max(double_area, 1e-12);
	result.triangle_area = 0.5 * double_area;
	result.emission = light_triangle.emission * mesh.triangle_count;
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
	const float3 color = max(source.color + source.glow * clamp(side, -1.0, 1.0), 0.0);

	const float soft_edge = source.area;
	if (soft_edge <= 0.0)
		return color;
	const float along = dot(pos - source.pos, source.axis) / source.half_length;
	const float2 fade = smoothstep(0.0, 1.0, (1.0 - abs(float2(along, side))) / soft_edge);
	// the middle gets brighter, so that all of it together stays the same. the average of each fade is 1 - soft_edge / 2
	return color * fade.x * fade.y / pow2(1.0 - 0.5 * soft_edge);
}

// radiance of the rects that a sharp reflection sees. they are not part of the scene.
// hitT is what the ray hits, or negative
float3 get_reflected_rects(RayDesc ray, float hitT)
{
	float3 radiance = 0.0;
	for (uint i = 0; i < g_constants.lightCount; i++)
	{
		const RtLight source = g_lights[i];
		if (source.type != Light_Rect || source.mirror_glow <= 0.0)
			continue;

		// only the front shines
		const float cos_light = -dot(ray.Direction, source.dir);
		if (cos_light <= 1e-4)
			continue;
		const float t = -dot(source.pos - ray.Origin, source.dir) / cos_light;
		if (t <= 0.0 || (hitT >= 0.0 && t > hitT))
			continue;

		const float3 pos = ray.Origin + ray.Direction * t;
		const float3 offset = pos - source.pos;
		if (abs(dot(offset, source.axis)) > source.half_length || abs(dot(offset, cross(source.dir, source.axis))) > source.half_width)
			continue;

		radiance += get_rect_color(source, pos) * get_spot_falloff(source, -ray.Direction) * source.mirror_glow / (4.0 * source.half_length * source.half_width);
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

	// everything under the clear coat counts as diffuse, the flakes too
	float diffuse = diffuse_brdf_burley(brdf);
	if (mtrl.flakes > 0.0)
		diffuse = lerp(diffuse, flake_brdf(brdf), mtrl.flakes);
	const float3 specular = specular_brdf_ggx(brdf);

	const float3 light_intensity = saturate(dot(brdf.N, light.sample_dir)) * light.color;

	Shade shade;
	shade.diffuse_reflectance = brdf.diffuse_reflectance;
	shade.specular_reflectance = brdf.F;
	shade.diffuse_radiance = light_intensity * diffuse * shade.diffuse_reflectance;
	shade.specular_radiance = light_intensity * specular;

	return shade;
}

// the ray to a point from get_light_point. the surface sees the light if it doesn't hit anything
RayDesc get_light_ray(RayDesc ray, Surface surface, RtLight light, LightPoint light_point)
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

	return ray;
}

bool light_ray_is_free(RayDesc ray)
{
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

// how the candidates are picked: evenly, or by an estimate of all lights. the shader is compiled for both, because having the
// code of both in the same shader is slower
#ifndef RANDOM_LIGHTS
#define RANDOM_LIGHTS 1
#endif

#define MAX_LIGHT_CANDIDATES 8
// for the surfaces after the first one. most of their noise comes from the direction of the bounce
#define BOUNCE_LIGHT_CANDIDATES 2

#define NO_LIGHT 0xffffffff

// the type has to be a constant. each type of light gets its own copy of the code then, which only reads what it needs.
// this looks redundant, but it is a lot faster together with the late shadow rays in path_trace
Light get_light_of_type(uint index, uint type, float2 random, float3 pos)
{
	RtLight source = g_lights[index];
	source.type = type;
	return get_light(source, get_light_point(source, random, pos), pos);
}

// keeps one of the lights that are added to it, by how much light they really add without shadows
struct LightReservoir
{
	Shade shade;			// of the light that was kept
	uint light;
	float target;			// weight of the light that was kept, 0 if there is none
	float total_weight;
	float random;

	void init(float random_number)
	{
		shade = (Shade)0;
		light = 0;
		target = 0.0;
		total_weight = 0.0;
		random = random_number;
	}

	// inverse_probability: how many lights this one stands for
	void add(uint index, float inverse_probability, float2 light_random, Material mtrl, Surface surface, float3 V)
	{
		const RtLight source = g_lights[index];
		Light new_light;
		if (source.type == Light_Mesh)
			new_light = get_light_of_type(index, Light_Mesh, light_random, surface.pos);
		else if (source.type == Light_Rect)
			new_light = get_light_of_type(index, Light_Rect, light_random, surface.pos);
		else if (source.type == Light_Disc)
			new_light = get_light_of_type(index, Light_Disc, light_random, surface.pos);
		else
			new_light = get_light_of_type(index, Light_Sun, light_random, surface.pos);
		if (!any(new_light.color > 0.0) || dot(surface.shading_normal, new_light.sample_dir) <= 0.0)
			return;

		Shade new_shade = shadeSurface(surface, mtrl, V, new_light);
		if (!light_has_highlight(source, mtrl))
			new_shade.specular_radiance = 0.0;
		const float luminance = get_luminance(new_shade.diffuse_radiance + new_shade.specular_radiance);
		if (!(luminance > 0.0))
			return;

		const float new_target = min(luminance, get_max_light_weight());
		const float weight = new_target * inverse_probability;
		total_weight += weight;
		const float probability = weight / total_weight;
		if (random < probability)
		{
			light = index;
			target = new_target;
			shade = new_shade;
			random /= probability;
		}
		else
		{
			random = (random - probability) / (1.0 - probability);
		}
	}
};

// adds a few candidates that are picked by a quick estimate for each light, so this has to go through all of them
void add_estimated_lights(inout LightReservoir reservoir, float2 light_random, float pick_random, Material mtrl, Surface surface, float3 V, uint candidate_count)
{
	const float2 reflectances = float2(
		get_luminance(diffuse_reflectance(mtrl.base_color, mtrl.metalness)), get_luminance(specular_f0(mtrl.base_color, mtrl.metalness)));

	// evenly spaced random numbers, so the candidates are less likely to be the same light
	float randoms[MAX_LIGHT_CANDIDATES];
	uint candidates[MAX_LIGHT_CANDIDATES];
	float weights[MAX_LIGHT_CANDIDATES];
	for (uint c = 0; c < candidate_count; c++)
	{
		randoms[c] = frac(pick_random + float(c) / candidate_count);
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
	if (!(total_weight > 0.0))
		return;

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
		if (!is_repeated)
			reservoir.add(candidates[c], count * total_weight / (weights[c] * candidate_count), light_random, mtrl, surface, V);
	}
}

struct LightPick
{
	uint index;
	float inverse_probability; // how many lights it stands for
};

// one of the candidate_count picks from a list. no light comes up twice, and each one has some chance
LightPick pick_light(uint c, uint candidate_count, uint light_count, float pick_random, inout Rng rng)
{
	LightPick pick;
	if ((g_constants.lightSampling & LightSampling_Ranges) != 0)
	{
		// split the list into ranges, and pick one light from each. they can differ by one light in size
		const uint start = c * light_count / candidate_count;
		const uint size = (c + 1) * light_count / candidate_count - start;
		pick.index = start + min(uint(rng.gen().x * size), size - 1);
		pick.inverse_probability = size;
	}
	else
	{
		// evenly spaced random numbers. the same lights always come up together
		const float random = frac(pick_random + float(c) / candidate_count);
		pick.index = min(uint(random * light_count), light_count - 1);
		pick.inverse_probability = float(light_count) / candidate_count;
	}
	return pick;
}

// position of the nth bit that is set, counted from 0. there have to be more than n of them
uint find_nth_bit(uint mask, uint n)
{
	uint pos = 0;
	for (uint step = 16; step > 0; step /= 2)
	{
		const uint count = countbits(mask & ((1u << step) - 1));
		if (n >= count)
		{
			n -= count;
			mask >>= step;
			pos += step;
		}
	}
	return pos;
}

// the nth light that has its bit set. the lights after the last bit count as set
uint find_nth_light(uint4 mask, uint n)
{
	for (uint i = 0; i < 4; i++)
	{
		const uint count = countbits(mask[i]);
		if (n < count)
			return i * 32 + find_nth_bit(mask[i], n);
		n -= count;
	}
	return 128 + n;
}

// adds random lights. the cost doesn't depend on how many lights there are.
// likely_lights has a bit for each light that probably reaches the surface. most of the candidates come from these, but some
// always come from the others: they may be new, or were just not found yet. every light is in one of the two lists, so none
// comes up twice, and its chance is always known
void add_random_lights(inout LightReservoir reservoir, float2 light_random, float pick_random, Material mtrl, Surface surface, float3 V, uint candidate_count, uint4 likely_lights, inout Rng rng)
{
	const uint light_count = g_constants.lightCount;
	candidate_count = min(candidate_count, light_count);
	// a single candidate can't come from both lists
	if (candidate_count < 2)
		likely_lights = 0;

	const uint4 bit_counts = countbits(likely_lights);
	const uint likely_count = bit_counts.x + bit_counts.y + bit_counts.z + bit_counts.w;
	const uint other_count = light_count - likely_count;
	const uint min_other_picks = min(max(candidate_count / 4, 1), other_count);
	const uint likely_picks = min(likely_count, candidate_count - min_other_picks);

	for (uint c = 0; c < candidate_count; c++)
	{
		const bool is_likely = c < likely_picks;
		LightPick pick;
		if (is_likely)
			pick = pick_light(c, likely_picks, likely_count, pick_random, rng);
		else
			pick = pick_light(c - likely_picks, candidate_count - likely_picks, other_count, pick_random, rng);

		if (likely_count > 0)
			pick.index = find_nth_light(is_likely ? likely_lights : ~likely_lights, pick.index);
		reservoir.add(pick.index, pick.inverse_probability, light_random, mtrl, surface, V);
	}
}

// light from one of the lights, picked at random. this takes a single shadow ray for any number of lights.
// a reservoir streams a few candidates and keeps one of them (resampled importance sampling). on average, this adds up to
// all lights.
// likely_lights: see add_random_lights, 0 if they are not known.
// light is the one that was found, or NO_LIGHT. it only counts if light_ray is free, the caller has to trace that
// throughput: how much of the light from the surface gets to the camera
Shade sample_lights(RayDesc ray, Material mtrl, Surface surface, float3 V, uint candidate_count, uint4 likely_lights, float3 throughput, out uint light, out RayDesc light_ray, inout Rng rng)
{
	light = NO_LIGHT;
	light_ray = ray;

	const float2 light_random = rng.gen();
	// a single light is always picked
	const float2 pick_random = g_constants.lightCount > 1 ? rng.gen() : 0.0;

	LightReservoir reservoir;
	reservoir.init(pick_random.y);

	// additive surfaces only glow
	if (mtrl.type == Material_Standard_Additive)
		return reservoir.shade;

	// the bounces get the same share of the candidates for any number of them
	candidate_count = max(g_constants.lightCandidates * candidate_count / MAX_LIGHT_CANDIDATES, 1);
#if RANDOM_LIGHTS
	add_random_lights(reservoir, light_random, pick_random.x, mtrl, surface, V, candidate_count, likely_lights, rng);
#else
	add_estimated_lights(reservoir, light_random, pick_random.x, mtrl, surface, V, min(candidate_count, MAX_LIGHT_CANDIDATES));
#endif

	Shade shade = reservoir.shade;
	float scale = reservoir.target > 0.0 ? reservoir.total_weight / reservoir.target : 0.0;

	// a lot of the light is too dim to be worth a shadow ray, most of all from the bounces. below the limit, only some of it
	// gets one, and counts for more instead. this keeps the average
	const float brightness = get_luminance(throughput * (shade.diffuse_radiance + shade.specular_radiance)) * scale;
	const float trace_chance = brightness < g_constants.dimLight ? brightness / g_constants.dimLight : 1.0;

	// the point has to be the same as in the reservoir, it is part of the weight
	if (scale > 0.0 && rng.gen().x < trace_chance)
	{
		scale /= trace_chance;
		light = reservoir.light;
		light_ray = get_light_ray(ray, surface, g_lights[reservoir.light], get_light_point(g_lights[reservoir.light], light_random, surface.pos));
	}
	else
	{
		scale = 0.0;
	}
	shade.diffuse_radiance *= scale;
	shade.specular_radiance *= scale;
	return shade;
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

#endif
