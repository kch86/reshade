// the smoke uses the scene, lights and rays of the path tracer
#include "Raytracing_inline.hlsl"

RaytracingAccelerationStructure g_rtGlow : register(t1, space0); // also has the smoke, see bvh_manager::Tlas

// the brightest lights get a shadow ray. the others are shadowed by the average of these
#define SMOKE_SHADOW_RAYS 4
// points on each emissive mesh
#define SMOKE_MESH_SAMPLES 4

// smoke sends more of the light on than back. 0 is the same in all directions
#define SMOKE_ANISOTROPY 0.5

// the light changes slowly inside of smoke, but it is expensive to find. so it's only found on a grid: at the corners of these tiles,
// in slices that get thicker with the distance. everything in between is interpolated
#define TILE_SIZE 16
#define TILE_THREADS (TILE_SIZE * TILE_SIZE)
#define SLICE_COUNT 24 // the memory of a group has no space for more, see s_slice_opacity
#define FIRST_SLICE 0.7 // distance from the camera in meters
#define SLICE_SCALE 1.25 // the last one is at 118 m

// how much of each slice every pixel sees. the opacities of its smoke, without regard to what is in front
groupshared float s_slice_opacity[TILE_THREADS * SLICE_COUNT];
groupshared uint s_used_slices; // one bit each
groupshared float3 s_light[4 * SLICE_COUNT]; // for each corner of the tile

float get_slice_distance(uint slice)
{
	return FIRST_SLICE * pow(SLICE_SCALE, slice);
}

// henyey-greenstein. cos_angle is 1 if the light goes straight on
float smoke_phase_function(float cos_angle)
{
	const float g = SMOKE_ANISOTROPY;
	return (1.0 - g * g) / (4.0 * M_PI * pow(1.0 + g * g - 2.0 * g * cos_angle, 1.5));
}

// one light that the smoke at this point sends to the camera, without shadows. there are no random numbers, because nothing would
// average the noise
float3 get_smoke_light(uint index, float3 pos, float3 view_dir)
{
	const RtLight source = g_lights[index];
	if (source.type == Light_Mesh)
	{
		float3 color = 0.0;
		for (uint i = 0; i < SMOKE_MESH_SAMPLES; i++)
		{
			const Light light = get_light_of_type(index, Light_Mesh, float2((i + 0.5) / SMOKE_MESH_SAMPLES, 0.5), pos);
			color += light.color * smoke_phase_function(dot(light.sample_dir, view_dir));
		}
		return color / SMOKE_MESH_SAMPLES;
	}

	Light light;
	if (source.type == Light_Rect)
		light = get_light_of_type(index, Light_Rect, 0.5, pos);
	else if (source.type == Light_Disc)
		light = get_light_of_type(index, Light_Disc, 0.0, pos);
	else
		light = get_light_of_type(index, Light_Sun, 0.0, pos);
	return light.color * smoke_phase_function(dot(light.sample_dir, view_dir));
}

RayHit get_candidate(RayQuery<RAY_FLAG_CULL_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query)
{
	RayHit hit = (RayHit)0;
	hit.hitT = query.CandidateTriangleRayT();
	hit.instanceId = query.CandidateInstanceID();
	hit.primitiveId = query.CandidatePrimitiveIndex();
	hit.barycentrics = query.CandidateTriangleBarycentrics();
	hit.transform = query.CandidateObjectToWorld3x4();
	return hit;
}

// how much light gets through the smoke on the way to a lamp
float get_smoke_transmittance(RayDesc ray)
{
	RayQuery<RAY_FLAG_CULL_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
	query.TraceRayInline(g_rtGlow, 0, InstanceMask_smoke, ray);

	float transmittance = 1.0;
	while (query.Proceed())
	{
		Material mtrl;
		Surface surface;
		fetchMaterialAndSurface(ray, get_candidate(query), 0.02, mtrl, surface);
		transmittance *= 1.0 - saturate(mtrl.opacity);
	}
	return transmittance;
}

// light that white smoke at this position sends to the camera. the direction points away from the camera
float3 get_smoke_radiance(float3 pos, float3 view_dir)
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
		float3 color = get_smoke_light(i, pos, view_dir);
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
	ray.Direction = view_dir;

	Surface surface = (Surface)0;
	surface.pos = pos;
	float3 radiance = 0.0;
	float total_weight = 0.0;
	float visible_weight = 0.0;
	for (uint s = 0; s < SMOKE_SHADOW_RAYS && weights[s] > 0.0; s++)
	{
		const RtLight source = g_lights[lights[s]];
		const float2 center = source.type == Light_Mesh || source.type == Light_Rect ? 0.5 : 0.0;
		const RayDesc light_ray = get_light_ray(ray, surface, source, get_light_point(source, center, pos));
		total_weight += weights[s];
		if (light_ray_is_free(light_ray))
		{
			const float transmittance = get_smoke_transmittance(light_ray);
			radiance += colors[s] * transmittance;
			visible_weight += weights[s] * transmittance;
		}
	}
	if (total_weight > 0.0)
		radiance += others * visible_weight / total_weight;

	// the sky fills the upper half of the directions
	const float3 sky_dirs[] = { float3(0.8, 0.0, 0.6), float3(-0.8, 0.0, 0.6), float3(0.0, 0.8, 0.6), float3(0.0, -0.8, 0.6) };
	for (uint d = 0; d < 4; d++)
		radiance += get_sky(sky_dirs[d]) * 0.5 / 4.0;
	return radiance;
}

// blends the smoke over the final image. up to 19 quads of it cover a pixel, each with its own normal and depth, which a denoiser
// can't follow. nothing here is random, so there is no noise. the quads of a pixel are mixed by their opacity, so it doesn't matter
// in which order they are found. this has its own shader for the same reason as Glow.hlsl
[numthreads(TILE_SIZE, TILE_SIZE, 1)]
void smoke(uint3 tid : SV_DispatchThreadID, uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	uint width, height;
	g_rtOutput.GetDimensions(width, height);
	const float2 size = float2(width, height);
	const bool on_screen = tid.x < width && tid.y < height;
	const float2 pixel_pos = float2(tid.xy) + 0.5 + g_constants.jitter;

	for (uint slice = 0; slice < SLICE_COUNT; slice++)
		s_slice_opacity[thread * SLICE_COUNT + slice] = 0.0;
	if (thread == 0)
		s_used_slices = 0;
	GroupMemoryBarrierWithGroupSync();

	// find all of the smoke in front of the surface
	float transmittance = 1.0;
	float total_opacity = 0.0;
	float3 albedo_sum = 0.0;
	bool is_highlighted = false;
	if (on_screen)
	{
		const float hit_distance = g_outHitDistance[tid.xy];

		RayDesc ray;
		ray.TMin = 1e-5;
		ray.TMax = hit_distance < 0.0 ? g_constants.max_t : hit_distance;
		ray.Origin = g_constants.viewPos;
		ray.Direction = get_camera_ray_dir(pixel_pos, size);

		const float cone_angle = length(get_camera_ray_dir(pixel_pos + float2(0.0, 1.0), size) - ray.Direction);

		RayQuery<RAY_FLAG_CULL_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
		query.TraceRayInline(g_rtGlow, 0, InstanceMask_smoke, ray);

		uint used_slices = 0;
		while (query.Proceed())
		{
			const RayHit hit = get_candidate(query);

			Material mtrl;
			Surface surface;
			fetchMaterialAndSurface(ray, hit, cone_angle, mtrl, surface);
			const float opacity = saturate(mtrl.opacity);
			if (opacity <= 0.0)
				continue;

			// its color is in the vertices, and doubled like all vertex colors of the game
			const RtInstanceAttachments att = g_attachments_buffer[hit.instanceId];
			float3 albedo = mtrl.base_color;
			if (has_baked_color(att))
				albedo *= pow(2.0 * fetchVertexColor(att, fetchIndices(att, hit.primitiveId), hit.barycentrics).rgb, 2.2);
			albedo /= max(1.0, max(albedo.r, max(albedo.g, albedo.b)));

			// split it between the slices in front and behind
			const float slice_pos = clamp(log(hit.hitT / FIRST_SLICE) / log(SLICE_SCALE), 0.0, SLICE_COUNT - 1.001);
			const uint front = uint(slice_pos);
			const float blend = slice_pos - front;
			s_slice_opacity[thread * SLICE_COUNT + front] += opacity * (1.0 - blend);
			s_slice_opacity[thread * SLICE_COUNT + front + 1] += opacity * blend;
			used_slices |= 3u << front;

			transmittance *= 1.0 - opacity;
			total_opacity += opacity;
			albedo_sum += opacity * albedo;
			is_highlighted = is_highlighted || instance_is_highlighted(g_instance_data_buffer[hit.instanceId]);
		}
		if (used_slices != 0)
			InterlockedOr(s_used_slices, used_slices);
	}
	GroupMemoryBarrierWithGroupSync();

	// each thread finds the light at one point of the grid. the tiles next to this one get the same result for the corners they share
	if (thread < 4 * SLICE_COUNT)
	{
		const uint slice = thread / 4;
		if ((s_used_slices & (1u << slice)) != 0)
		{
			const uint2 corner = (group.xy + uint2(thread & 1, (thread >> 1) & 1)) * TILE_SIZE;
			const float3 dir = get_camera_ray_dir(corner, size);

			// stay in front of the surface. no light gets into the ground or a car, and the smoke next to them would be black
			float dist = get_slice_distance(slice);
			const float surface_distance = g_outHitDistance[min(corner, uint2(width, height) - 1)];
			if (surface_distance >= 0.0)
				dist = min(dist, 0.99 * surface_distance);
			s_light[thread] = get_smoke_radiance(g_constants.viewPos.xyz + dir * dist, dir);
		}
	}
	GroupMemoryBarrierWithGroupSync();

	if (total_opacity <= 0.0)
		return;

	const float2 f = saturate(pixel_pos / TILE_SIZE - float2(group.xy));
	float3 light = 0.0;
	for (uint slice = 0; slice < SLICE_COUNT; slice++)
	{
		const float opacity = s_slice_opacity[thread * SLICE_COUNT + slice];
		if (opacity > 0.0)
		{
			const float3 top = lerp(s_light[4 * slice + 0], s_light[4 * slice + 1], f.x);
			const float3 bottom = lerp(s_light[4 * slice + 2], s_light[4 * slice + 3], f.x);
			light += opacity * lerp(top, bottom, f.y);
		}
	}

	float3 radiance = light / total_opacity * albedo_sum / total_opacity;
	if (is_highlighted)
		radiance += float3(1.0, 0.35, 0.0);

	g_rtOutput[tid.xy] = float4(lerp(radiance, g_rtOutput[tid.xy].rgb, transmittance), 1.0);
}
