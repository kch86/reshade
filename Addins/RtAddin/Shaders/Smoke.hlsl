// the smoke uses the scene, lights and rays of the path tracer
#include "Raytracing_inline.hlsl"

RaytracingAccelerationStructure g_rtGlow : register(t1, space0); // also has the smoke, see bvh_manager::Tlas

// the brightest lights get a shadow ray. the others are shadowed by the average of these
#define SMOKE_SHADOW_RAYS 4
// points on each emissive mesh
#define SMOKE_MESH_SAMPLES 4

// one light that arrives at a point, without shadows. there are no random numbers, because nothing would average the noise
float3 get_smoke_light(uint index, float3 pos)
{
	const RtLight source = g_lights[index];
	if (source.type == Light_Mesh)
	{
		float3 color = 0.0;
		for (uint i = 0; i < SMOKE_MESH_SAMPLES; i++)
			color += get_light_of_type(index, Light_Mesh, float2((i + 0.5) / SMOKE_MESH_SAMPLES, 0.5), pos).color;
		return color / SMOKE_MESH_SAMPLES;
	}
	if (source.type == Light_Rect)
		return get_light_of_type(index, Light_Rect, 0.5, pos).color;
	if (source.type == Light_Disc)
		return get_light_of_type(index, Light_Disc, 0.0, pos).color;
	return get_light_of_type(index, Light_Sun, 0.0, pos).color;
}

// light that white smoke at this position sends to the camera
float3 get_smoke_radiance(RayDesc ray, float3 pos)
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
		float3 color = get_smoke_light(i, pos);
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

	Surface surface = (Surface)0;
	surface.pos = pos;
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

	// smoke sends the light evenly in all directions
	float3 radiance = visible / (4.0 * M_PI);

	// the sky fills the upper half of the directions
	const float3 sky_dirs[] = { float3(0.8, 0.0, 0.6), float3(-0.8, 0.0, 0.6), float3(0.0, 0.8, 0.6), float3(0.0, -0.8, 0.6) };
	for (uint d = 0; d < 4; d++)
		radiance += get_sky(sky_dirs[d]) * 0.5 / 4.0;
	return radiance;
}

// blends the smoke over the final image. up to 19 quads of it cover a pixel, each with its own normal and depth, which a denoiser
// can't follow. they are all lit at one point here, so the light isn't noisy and it doesn't matter in which order the quads are found.
// this has its own shader for the same reason as Glow.hlsl
[numthreads(8, 8, 1)]
void smoke(uint3 tid : SV_DispatchThreadID)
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

	RayQuery<RAY_FLAG_CULL_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
	query.TraceRayInline(g_rtGlow, 0, InstanceMask_smoke, ray);

	float transmittance = 1.0;
	float total_opacity = 0.0;
	float distance_sum = 0.0;
	float3 albedo_sum = 0.0;
	bool is_highlighted = false;
	while (query.Proceed())
	{
		RayHit hit = (RayHit)0;
		hit.hitT = query.CandidateTriangleRayT();
		hit.instanceId = query.CandidateInstanceID();
		hit.primitiveId = query.CandidatePrimitiveIndex();
		hit.barycentrics = query.CandidateTriangleBarycentrics();
		hit.transform = query.CandidateObjectToWorld3x4();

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

		transmittance *= 1.0 - opacity;
		total_opacity += opacity;
		distance_sum += opacity * hit.hitT;
		albedo_sum += opacity * albedo;
		is_highlighted = is_highlighted || instance_is_highlighted(g_instance_data_buffer[hit.instanceId]);
	}
	if (total_opacity <= 0.0)
		return;

	const float3 pos = ray.Origin + ray.Direction * (distance_sum / total_opacity);
	float3 radiance = get_smoke_radiance(ray, pos) * albedo_sum / total_opacity;
	if (is_highlighted)
		radiance += float3(1.0, 0.35, 0.0);

	g_rtOutput[tid.xy] = float4(lerp(radiance, g_rtOutput[tid.xy].rgb, transmittance), 1.0);
}
