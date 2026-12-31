// the smoke uses the scene, lights and rays of the path tracer
#include "Raytracing_inline.hlsl"
#include "Color.h"

// the smoke of the tires. the game draws it as a few dozen puffs, each a quad that faces the camera. they are blended over the final
// image like in the game, because up to 19 of them cover a pixel, each with its own normal and depth, which a denoiser can't follow.
// smoke_light finds the light first, only at a few points of each puff, so its cost doesn't depend on how much of the screen they
// cover. there are no random numbers, because nothing would average the noise

// the brightest lights get a shadow ray. the others are shadowed by the average of these
#define SMOKE_SHADOW_RAYS 4
// points on each emissive mesh
#define SMOKE_MESH_SAMPLES 4
// rays to the sky and the surfaces around the smoke, and how many lights get a shadow ray there
#define SMOKE_BOUNCE_RAYS 16
#define SMOKE_BOUNCE_SHADOW_RAYS 2
// angle that each of them stands for. the textures are blurred by it, or the light would flicker
#define SMOKE_RAY_WIDTH 0.9
// the puffs are flat, and would end in a hard line where they cut the road or a car. they fade out over this distance in front of it
#define SMOKE_FADE_DISTANCE 0.5

// the light that white smoke sends to the camera, for each index of each puff. in place of the light tiles, which the smoke doesn't use
RWBuffer<float4> g_smoke_light : register(u9);

struct SmokeVertex
{
	float4 position : SV_Position;
	float3 world_pos : TEXCOORD0;
	float2 uv : TEXCOORD1;
	float4 color : COLOR0;
	float3 light : TEXCOORD2;
};

uint get_smoke_instance()
{
	return asuint(g_constants.pad); // set for each draw
}

// where the light of this draw starts in g_smoke_light
uint get_smoke_light_start()
{
	return g_constants.pathCount; // set for each draw, the smoke has no paths
}

// smoke has no normal and gets the light from all sides. surfaces only get it from the side of their normal
float3 get_received_light(Light light, float3 normal)
{
	return light.color * (any(normal != 0.0) ? saturate(dot(normal, light.sample_dir)) : 1.0);
}

// one light that arrives at a point, without shadows
float3 get_smoke_light(uint index, float3 pos, float3 normal)
{
	const RtLight source = g_lights[index];
	if (source.type == Light_Mesh)
	{
		float3 color = 0.0;
		for (uint i = 0; i < SMOKE_MESH_SAMPLES; i++)
			color += get_received_light(get_light_of_type(index, Light_Mesh, float2((i + 0.5) / SMOKE_MESH_SAMPLES, 0.5), pos), normal);
		return color / SMOKE_MESH_SAMPLES;
	}
	if (source.type == Light_Rect)
		return get_received_light(get_light_of_type(index, Light_Rect, 0.5, pos), normal);
	if (source.type == Light_Disc)
		return get_received_light(get_light_of_type(index, Light_Disc, 0.0, pos), normal);
	return get_received_light(get_light_of_type(index, Light_Sun, 0.0, pos), normal);
}

// all lights that arrive at a point, with shadows. the normal is 0 for smoke. there can be up to SMOKE_SHADOW_RAYS shadow rays
float3 get_smoke_lights(float3 pos, float3 normal, uint shadow_rays)
{
	float3 colors[SMOKE_SHADOW_RAYS];
	float weights[SMOKE_SHADOW_RAYS];
	uint lights[SMOKE_SHADOW_RAYS];
	for (uint s = 0; s < SMOKE_SHADOW_RAYS; s++)
	{
		colors[s] = 0.0;
		weights[s] = 0.0;
		lights[s] = 0;
	}

	float3 others = 0.0;
	for (uint i = 0; i < g_constants.lightCount; i++)
	{
		float3 color = get_smoke_light(i, pos, normal);
		float weight = get_luminance(color);
		if (!(weight > 0.0))
			continue;

		// keeps the list sorted. what falls off its end is one of the others
		uint light = i;
		for (uint s = 0; s < SMOKE_SHADOW_RAYS; s++)
		{
			if (weight > weights[s])
			{
				const float3 old_color = colors[s];
				const float old_weight = weights[s];
				const uint old_light = lights[s];
				colors[s] = color;
				weights[s] = weight;
				lights[s] = light;
				color = old_color;
				weight = old_weight;
				light = old_light;
			}
		}
		others += color;
	}

	RayDesc ray;
	ray.TMin = 1e-5;
	ray.TMax = g_constants.max_t;
	ray.Origin = pos;
	ray.Direction = float3(0.0, 0.0, 1.0);

	Surface surface = (Surface)0;
	surface.pos = pos;
	surface.geom_normal = normal;
	surface.shading_normal = normal;
	float3 visible = 0.0;
	float total_weight = 0.0;
	float visible_weight = 0.0;
	for (uint s = 0; s < shadow_rays && weights[s] > 0.0; s++)
	{
		const RtLight source = g_lights[lights[s]];
		const float2 center = source.type == Light_Mesh || source.type == Light_Rect ? 0.5 : 0.0;
		total_weight += weights[s];
		if (light_ray_is_free(get_light_ray(ray, surface, source, get_light_point(source, center, pos))))
		{
			visible += colors[s];
			visible_weight += weights[s];
		}
	}
	for (uint s = shadow_rays; s < SMOKE_SHADOW_RAYS; s++)
		others += colors[s];
	if (total_weight > 0.0)
		visible += others * visible_weight / total_weight;

	return visible;
}

// what white smoke gets from one of the directions around it: the sky, or the light that the road, walls and cars reflect. the
// directions are spread evenly, and the result is the share of this one
float3 get_smoke_surroundings(float3 pos, uint direction)
{
	RayDesc ray;
	ray.TMin = 1e-5;
	ray.TMax = g_constants.max_t;
	ray.Origin = pos;
	const float z = 1.0 - (2.0 * direction + 1.0) / SMOKE_BOUNCE_RAYS;
	const float azimuth = direction * 2.3999632; // golden angle
	ray.Direction = float3(sqrt(1.0 - z * z) * float2(cos(azimuth), sin(azimuth)), z);

	// glass is not in this mask
	const RayHit hit = trace_ray_closest_any<VisitorShadow>(g_rtScene, ray, InstanceMask_opaque_alphatest);
	if (hit.hitT < 0.0)
		return get_sky(ray.Direction) / SMOKE_BOUNCE_RAYS;

	// emissive surfaces are left out. most of them are in the light list already, and the others are too small for so few rays
	Material mtrl;
	Surface surface;
	fetchMaterialAndSurface(ray, hit, SMOKE_RAY_WIDTH, mtrl, surface);
	return diffuse_reflectance(mtrl.base_color, mtrl.metalness) / M_PI * get_smoke_lights(surface.pos, surface.shading_normal, SMOKE_BOUNCE_SHADOW_RAYS) / SMOKE_BOUNCE_RAYS;
}

float3 fetch_smoke_pos(RtInstanceAttachments att, uint index)
{
	// the game makes the quads in the space of the world
	ByteAddressBuffer vb = ResourceDescriptorHeap[att.vb.id];
	return vb.Load<float3>(index * att.vb.stride + att.vb.offset);
}

// fetchUvs wraps them, which would turn the right side of the texture into its left side
float2 fetch_smoke_uv(RtInstanceAttachments att, uint index)
{
	if (att.uv.id == 0x7FFFFFFF)
		return 0.5;
	ByteAddressBuffer vb = ResourceDescriptorHeap[att.uv.id];
	return vb.Load<float2>(index * att.uv.stride + att.uv.offset);
}

// two triangles are a puff
struct Puff
{
	uint indices[6];
	float3 corners[6];
	float3 center;

	// the game leaves puffs that are gone in the buffer, without any size
	bool is_visible(uint corner)
	{
		return distance(corners[corner], center) >= 1e-3;
	}
};

Puff fetch_puff(RtInstanceAttachments att, uint index)
{
	Puff puff;
	puff.center = 0.0;
	for (uint i = 0; i < 6; i++)
	{
		puff.indices[i] = fetchIndices(att, index * 2 + i / 3)[i % 3];
		puff.corners[i] = fetch_smoke_pos(att, puff.indices[i]);
		puff.center += puff.corners[i] / 6.0;
	}
	return puff;
}

groupshared float3 s_corner_light[6];
groupshared float3 s_surroundings[SMOKE_BOUNCE_RAYS];

// one group for each puff, and one thread for each direction and corner, so that the few puffs still keep the whole gpu busy.
// the light of the lamps can change a lot within a puff, but what comes from the surroundings is about the same for all of it
[numthreads(6 + SMOKE_BOUNCE_RAYS, 1, 1)]
void smoke_light(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	const Puff puff = fetch_puff(g_attachments_buffer[get_smoke_instance()], group.x);

	if (thread < 6)
	{
		// both triangles share two of the corners
		uint first = 0;
		while (first < thread && puff.indices[first] != puff.indices[thread])
			first++;

		// the texture is only thick in the middle, and the corners are often in the ground. smoke sends the light evenly in all directions
		float3 light = 0.0;
		if (first == thread && puff.is_visible(thread))
			light = get_smoke_lights(lerp(puff.center, puff.corners[thread], 0.4), 0.0, SMOKE_SHADOW_RAYS) / (4.0 * M_PI);
		s_corner_light[thread] = light;
	}
	else
	{
		s_surroundings[thread - 6] = puff.is_visible(0) ? get_smoke_surroundings(puff.center, thread - 6) : 0.0;
	}

	GroupMemoryBarrierWithGroupSync();

	if (thread < 6)
	{
		uint first = 0;
		while (first < thread && puff.indices[first] != puff.indices[thread])
			first++;

		float3 light = s_corner_light[first];
		for (uint i = 0; i < SMOKE_BOUNCE_RAYS; i++)
			light += s_surroundings[i];
		g_smoke_light[get_smoke_light_start() + group.x * 6 + thread] = float4(light, 0.0);
	}
}

SmokeVertex smoke_vs(uint id : SV_VertexID)
{
	const RtInstanceAttachments att = g_attachments_buffer[get_smoke_instance()];
	const Puff puff = fetch_puff(att, id / 6);
	const uint corner = id % 6;

	SmokeVertex result = (SmokeVertex)0;
	result.world_pos = puff.corners[corner];
	if (!puff.is_visible(corner))
		return result;

	// there is no depth buffer, so the depth only has to be valid in front of the camera
	const float4 clip = mul(float4(result.world_pos, 1.0), g_constants.prevViewProj); // the one of this frame, see draw_smoke
	result.position = float4(clip.xy, 0.5 * clip.w, clip.w);

	result.uv = fetch_smoke_uv(att, puff.indices[corner]);
	// doubled like all vertex colors of the game
	result.color = has_baked_color(att) ? 2.0 * fetchVertexColor(att, puff.indices[corner].xxx, 0.0) : 1.0;
	result.light = g_smoke_light[get_smoke_light_start() + id].rgb;
	return result;
}

// the texture of a puff only has 32x32 texels, and a puff can cover half of the screen. bilinear filtering shows them as squares, so
// this uses a cubic b-spline. it only needs 4 bilinear reads
float4 sample_smoke_texture(Texture2D<float4> tex, float2 uv)
{
	if (tex.CalculateLevelOfDetail(g_texture_sampler, uv) > 0.5)
		return tex.Sample(g_texture_sampler, uv);

	float2 size;
	tex.GetDimensions(size.x, size.y);
	const float2 pos = uv * size - 0.5;
	const float2 f = frac(pos);
	const float2 base = floor(pos) + 0.5;

	const float2 w0 = (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0;
	const float2 w1 = (4.0 - 3.0 * f * f * (2.0 - f)) / 6.0;
	const float2 w3 = f * f * f / 6.0;
	const float2 w2 = 1.0 - w0 - w1 - w3;
	const float2 low_weight = w0 + w1;
	const float2 high_weight = w2 + w3;
	const float2 low = (base - 1.0 + w1 / low_weight) / size;
	const float2 high = (base + 1.0 + w3 / high_weight) / size;

	return
		tex.SampleLevel(g_texture_sampler, low, 0.0) * low_weight.x * low_weight.y +
		tex.SampleLevel(g_texture_sampler, float2(high.x, low.y), 0.0) * high_weight.x * low_weight.y +
		tex.SampleLevel(g_texture_sampler, float2(low.x, high.y), 0.0) * low_weight.x * high_weight.y +
		tex.SampleLevel(g_texture_sampler, high, 0.0) * high_weight.x * high_weight.y;
}

float4 smoke_ps(SmokeVertex input) : SV_Target
{
	// only what is in front of the surface
	const float hit_distance = g_outHitDistance[uint2(input.position.xy)];
	const float space = hit_distance < 0.0 ? SMOKE_FADE_DISTANCE : hit_distance - distance(input.world_pos, g_constants.viewPos);
	if (space <= 0.0)
		discard;

	const uint instance = get_smoke_instance();
	const RtInstanceData data = g_instance_data_buffer[instance];
	const RtInstanceAttachments att = g_attachments_buffer[instance];

	float4 tex = 1.0;
	if (att.tex0.id != 0x7FFFFFFF)
	{
		Texture2D<float4> tex0 = ResourceDescriptorHeap[att.tex0.id];
		tex = sample_smoke_texture(tex0, input.uv);
	}

	float3 albedo = tex.rgb * to_linear_from_srgb(data.diffuse.rgb) * pow(max(input.color.rgb, 0.0), 2.2);
	albedo /= max(1.0, max(albedo.r, max(albedo.g, albedo.b)));

	// the opacity in the texture is made for blending colors that are at most white. in the beam of a headlight the smoke is a hundred
	// times brighter than that, and even its thinnest parts would be solid white. so it gets the brightness that it has on the screen
	float3 radiance = tone_map_neutral(input.light * albedo);
	if (instance_is_highlighted(data))
		radiance += float3(1.0, 0.35, 0.0);

	const float opacity = saturate(tex.a * data.diffuse.a * saturate(input.color.a));
	return float4(radiance, opacity * saturate(space / SMOKE_FADE_DISTANCE));
}
