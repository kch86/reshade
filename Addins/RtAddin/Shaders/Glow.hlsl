// the additive and unlit surfaces use the scene and materials of the path tracer
#include "Raytracing_inline.hlsl"

RaytracingAccelerationStructure g_rtGlow : register(t1, space0); // the additive and unlit surfaces and the smoke, see bvh_manager::Tlas

// the game multiplies the texture with the doubled vertex colors
float3 get_unlit_color(RayHit hit, Material mtrl)
{
	const RtInstanceAttachments att = g_attachments_buffer[hit.instanceId];
	float3 color = mtrl.base_color * g_instance_data_buffer[hit.instanceId].emissive.a;
	if (has_baked_color(att))
		color *= pow(2.0 * fetchVertexColor(att, fetchIndices(att, hit.primitiveId), hit.barycentrics).rgb, 2.2);
	return color;
}

// adds the light of all additive surfaces, such as sparks and light flares, to the final image. the game adds them to what is behind
// them, so they can't be a hit in the path tracer: black parts of their textures would hide it, and stacks of them would use up the
// bounces. their light isn't noisy, so it doesn't need a denoiser.
// unlit surfaces are blended over the image instead, with the color that they have in the game. they only cover what the path tracer
// hit and not the glow, because the hits are not in order.
// this has its own shader because the path tracer is so big that even small additions made it 4 ms slower
[numthreads(8, 8, 1)]
void glow(uint3 tid : SV_DispatchThreadID)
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
	query.TraceRayInline(g_rtGlow, 0, InstanceMask_all, ray);

	float3 light = 0.0;
	// of the unlit surfaces, both as in the game: before the gamma curve
	float transmittance = 1.0;
	float3 unlit_color = 0.0;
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
		if (mtrl.type == Material_Unlit)
		{
			// in linear light, the same opacity would hide much less of what is behind it
			const float opacity = saturate(mtrl.opacity);
			unlit_color = lerp(unlit_color, to_srgb_from_linear(get_unlit_color(hit, mtrl)), opacity);
			transmittance *= 1.0 - opacity;
		}
		else
		{
			light += mtrl.emissive * saturate(mtrl.opacity);
		}

		// same as in the path tracer
		if (instance_is_highlighted(g_instance_data_buffer[hit.instanceId]))
			light += float3(1.0, 0.35, 0.0);
	}

	float3 color = g_rtOutput[tid.xy].rgb;
	if (transmittance < 1.0)
		color = to_linear_from_srgb(to_srgb_from_linear(color) * transmittance + unlit_color);

	if (any(light > 0.0) || transmittance < 1.0)
		g_rtOutput[tid.xy] = float4(color + light, 1.0);
}
