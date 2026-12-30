// the smoke uses the scene, lights and rays of the path tracer
#include "Raytracing_inline.hlsl"

// the smoke of the tires. the game draws it as a few dozen puffs, each a quad that faces the camera. they are blended over the final
// image like in the game, because up to 19 of them cover a pixel, each with its own normal and depth, which a denoiser can't follow.
// the light is only found at a few points of each puff, so its cost doesn't depend on how much of the screen they cover. there are no
// random numbers, because nothing would average the noise

// the brightest lights get a shadow ray. the others are shadowed by the average of these
#define SMOKE_SHADOW_RAYS 4
// points on each emissive mesh
#define SMOKE_MESH_SAMPLES 4
// angle that each ray to the surfaces around the smoke stands for. their textures are blurred by it, or the light would flicker
#define SMOKE_RAY_WIDTH 1.0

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

// all lights that arrive at a point, with shadows. the normal is 0 for smoke
float3 get_smoke_lights(float3 pos, float3 normal)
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
	for (uint s = 0; s < SMOKE_SHADOW_RAYS && weights[s] > 0.0; s++)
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
	if (total_weight > 0.0)
		visible += others * visible_weight / total_weight;

	return visible;
}

// light that white smoke at this position sends to the camera. smoke sends the light evenly in all directions
float3 get_smoke_radiance(float3 pos)
{
	float3 radiance = get_smoke_lights(pos, 0.0) / (4.0 * M_PI);

	// what the smoke sees around it: the sky, or the light that the road, walls and cars reflect. these are three axes at right
	// angles, so they are spread evenly
	const float3 axes[] = { float3(0.8165, 0.0, 0.5774), float3(-0.4082, 0.7071, 0.5774), float3(-0.4082, -0.7071, 0.5774) };
	for (uint d = 0; d < 6; d++)
	{
		RayDesc ray;
		ray.TMin = 1e-5;
		ray.TMax = g_constants.max_t;
		ray.Origin = pos;
		ray.Direction = d < 3 ? axes[d] : -axes[d - 3];

		// glass is not in this mask
		const RayHit hit = trace_ray_closest_any<VisitorShadow>(g_rtScene, ray, InstanceMask_opaque_alphatest);
		if (hit.hitT < 0.0)
		{
			radiance += get_sky(ray.Direction) / 6.0;
			continue;
		}

		// emissive surfaces are left out. most of them are in the light list already, and the others are too small for so few rays
		Material mtrl;
		Surface surface;
		fetchMaterialAndSurface(ray, hit, SMOKE_RAY_WIDTH, mtrl, surface);
		radiance += diffuse_reflectance(mtrl.base_color, mtrl.metalness) / M_PI * get_smoke_lights(surface.pos, surface.shading_normal) / 6.0;
	}
	return radiance;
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

SmokeVertex smoke_vs(uint id : SV_VertexID)
{
	const RtInstanceAttachments att = g_attachments_buffer[get_smoke_instance()];
	const uint corner = id % 3;
	const uint3 indices = fetchIndices(att, id / 3);

	SmokeVertex result = (SmokeVertex)0;
	result.world_pos = fetch_smoke_pos(att, indices[corner]);

	// two triangles are a puff
	const uint quad = id / 6;
	float3 center = 0.0;
	for (uint t = 0; t < 2; t++)
	{
		const uint3 quad_indices = fetchIndices(att, quad * 2 + t);
		for (uint v = 0; v < 3; v++)
			center += fetch_smoke_pos(att, quad_indices[v]) / 6.0;
	}

	// the game leaves puffs that are gone in the buffer, without any size
	const float size = distance(result.world_pos, center);
	if (size < 1e-3)
		return result;

	// there is no depth buffer, so the depth only has to be valid in front of the camera
	const float4 clip = mul(float4(result.world_pos, 1.0), g_constants.prevViewProj); // the one of this frame, see draw_smoke
	result.position = float4(clip.xy, 0.5 * clip.w, clip.w);

	const float3 baries = float3(corner == 0, corner == 1, corner == 2);
	result.uv = fetch_smoke_uv(att, indices[corner]);
	// doubled like all vertex colors of the game
	result.color = has_baked_color(att) ? 2.0 * fetchVertexColor(att, indices, baries.yz) : 1.0;

	// the texture is only thick in the middle, and the corners are often in the ground
	result.light = get_smoke_radiance(lerp(center, result.world_pos, 0.4));
	return result;
}

float4 smoke_ps(SmokeVertex input) : SV_Target
{
	// only what is in front of the surface
	const float hit_distance = g_outHitDistance[uint2(input.position.xy)];
	if (hit_distance >= 0.0 && distance(input.world_pos, g_constants.viewPos) > hit_distance)
		discard;

	const uint instance = get_smoke_instance();
	const RtInstanceData data = g_instance_data_buffer[instance];
	const RtInstanceAttachments att = g_attachments_buffer[instance];

	float4 tex = 1.0;
	if (att.tex0.id != 0x7FFFFFFF)
	{
		Texture2D<float4> tex0 = ResourceDescriptorHeap[att.tex0.id];
		tex = tex0.Sample(g_texture_sampler, input.uv);
	}

	float3 albedo = tex.rgb * to_linear_from_srgb(data.diffuse.rgb) * pow(max(input.color.rgb, 0.0), 2.2);
	albedo /= max(1.0, max(albedo.r, max(albedo.g, albedo.b)));

	float3 radiance = input.light * albedo;
	if (instance_is_highlighted(data))
		radiance += float3(1.0, 0.35, 0.0);

	return float4(radiance, saturate(tex.a * data.diffuse.a * saturate(input.color.a)));
}
