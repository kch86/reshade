#include "PickShared.h"
#include "Raytracing.h"

// finds the instances under a pixel for the material editor

RaytracingAccelerationStructure g_rtScene : register(t0);
RaytracingAccelerationStructure g_rtGlow : register(t1); // additive surfaces and smoke

RWBuffer<uint> g_hits : register(u0); // number of hits, followed by their instance ids from front to back

cbuffer constants : register(b0)
{
	PickConstants g_constants;
}

[numthreads(1, 1, 1)]
void pick(uint3 tid : SV_DispatchThreadID)
{
	const float2 d = ((float2(g_constants.pixel) + 0.5) / float2(g_constants.size)) * 2.0 - 1.0;
	const float4 far_pos = mul(float4(d.x, -d.y, 1.0, 1.0), g_constants.invViewProj);

	RayDesc ray;
	ray.Origin = g_constants.viewPos.xyz;
	ray.Direction = normalize(far_pos.xyz / far_pos.w);
	ray.TMin = 1e-5;
	ray.TMax = 1e5;

	uint count = 0;
	uint last_instance = 0xffffffff;

	// smooth objects can have a few surfaces behind each other, so allow more rays than hits
	for (uint i = 0; i < PICK_MAX_HITS * 4 && count < PICK_MAX_HITS; i++)
	{
		// everything counts as opaque, so that glass and smoke can be picked too
		RayHit hit = trace_ray_closest_opaque(g_rtScene, ray);
		const RayHit glow_hit = trace_ray_closest_opaque(g_rtGlow, ray);
		if (glow_hit.hitT >= 0.0 && (hit.hitT < 0.0 || glow_hit.hitT < hit.hitT))
			hit = glow_hit;
		if (hit.hitT < 0.0)
			break;

		if (hit.instanceId != last_instance)
		{
			last_instance = hit.instanceId;
			g_hits[1 + count] = hit.instanceId;
			count++;
		}

		ray.TMin = hit.hitT * 1.00001 + 1e-4;
	}

	g_hits[0] = count;
}
