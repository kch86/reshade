// the drops use the scene, lights and rays of the path tracer
#include "Raytracing_inline.hlsl"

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
