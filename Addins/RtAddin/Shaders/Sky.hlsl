#include "SkyShared.h"
#include "Sky.h"

// draws one of the domes that the sky of the game is made of into the sky texture. this only runs when the sky changes.
// the game draws them in the same order, and without a depth test

// SceneMaterial.h needs these two, but they aren't used here
StructuredBuffer<RtInstanceAttachments> g_attachments_buffer : register(t0);
StructuredBuffer<RtInstanceData> g_instance_data_buffer : register(t1);

RWTexture2D<float4> g_sky : register(u0);

sampler g_texture_sampler : register(s0);

cbuffer constants : register(b0)
{
	SkyConstants g_constants;
}

// needs the buffers and constants above
#include "SceneMaterial.h"

// where the line from the origin to dir goes through the triangle. Moeller and Trumbore, Fast, Minimum Storage Ray-Triangle Intersection
bool intersect_triangle(float3 dir, float3 v0, float3 v1, float3 v2, out float2 baries)
{
	const float3 e1 = v1 - v0;
	const float3 e2 = v2 - v0;
	const float3 p = cross(dir, e2);
	const float3 q = cross(-v0, e1);
	const float inv_det = rcp(dot(e1, p));

	baries = float2(dot(-v0, p), dot(dir, q)) * inv_det;
	const float t = dot(e2, q) * inv_det;

	// no gaps between the triangles
	const float epsilon = 1e-4;
	return t > 0.0 && all(baries >= -epsilon) && baries.x + baries.y <= 1.0 + epsilon;
}

// bilinear, clamps at the edges
float4 sample_gain_map(float2 uv)
{
	Texture2D<float4> map = ResourceDescriptorHeap[g_constants.filter.gainMap];
	uint width, height;
	map.GetDimensions(width, height);

	const int2 last = int2(width, height) - 1;
	const float2 pos = uv * float2(width, height) - 0.5;
	const int2 base = int2(floor(pos));
	float4 texels[4];
	for (int i = 0; i < 4; i++)
	{
		texels[i] = map.Load(int3(clamp(base + int2(i & 1, i >> 1), 0, last), 0));
		if (g_constants.filter.gainMapIsSrgb)
			texels[i].rgb = to_srgb_from_linear(texels[i].rgb);
	}

	const float2 f = pos - floor(pos);
	return lerp(lerp(texels[0], texels[1], f.x), lerp(texels[2], texels[3], f.x), f.y);
}

// the same as the three pixel shaders that the game runs over its picture before the bloom. they work on the srgb values
float3 apply_filter(float3 color)
{
	const SkyFilter filter = g_constants.filter;
	color = saturate(to_srgb_from_linear(color));

	float grey = dot(color, float3(0.3, 0.59, 0.11));
	if (filter.gainMap != SKY_NO_GAIN_MAP)
	{
		const float4 map_r = sample_gain_map(float2(grey, color.r));
		const float4 map_gb = sample_gain_map(color.gb);
		// alpha is how much of the color stays
		color = saturate(lerp(float3(map_r.r, map_gb.gb), color, map_r.a));
		grey = saturate(lerp(map_r.a, map_r.r, map_r.a));
	}

	color = saturate(color + saturate(1.0 - (max(color.r, color.g) - color.b)) * filter.tint);
	color = lerp(color, grey, filter.desaturation);

	return to_linear_from_srgb(color);
}

[numthreads(SKY_GROUP_SIZE, SKY_GROUP_SIZE, 1)]
void draw_sky(uint3 tid : SV_DispatchThreadID)
{
	uint width, height;
	g_sky.GetDimensions(width, height);
	const float3 dir = get_sky_dir((float2(tid.xy) + 0.5) / float2(width, height));

	const RtInstanceAttachments att = g_constants.attachments;
	ByteAddressBuffer vb = ResourceDescriptorHeap[att.vb.id];

	float4 color = 0.0;
	for (uint i = 0; i < g_constants.triangleCount; i++)
	{
		const uint3 indices = fetchIndices(att, i);
		const float3 v0 = vb.Load<float3>(indices.x * att.vb.stride + att.vb.offset);
		const float3 v1 = vb.Load<float3>(indices.y * att.vb.stride + att.vb.offset);
		const float3 v2 = vb.Load<float3>(indices.z * att.vb.stride + att.vb.offset);

		float2 baries;
		if (intersect_triangle(dir, v0, v1, v2, baries))
		{
			color = fetchTexture(att, fetchUvs(att, indices, baries), 0.0);
			// the game doubles the vertex colors
			const float4 vertex_color = 2.0 * fetchVertexColor(att, indices, baries);
			color.rgb *= pow(vertex_color.rgb, 2.2);
			color.a *= saturate(vertex_color.a);
			break;
		}
	}

	if (g_constants.blend == SkyBlend_Alpha)
		color.rgb = lerp(g_sky[tid.xy].rgb, color.rgb, color.a);
	else if (g_constants.blend == SkyBlend_Additive)
		color.rgb += g_sky[tid.xy].rgb;

	if (g_constants.filter.enabled)
		color.rgb = apply_filter(color.rgb);

	g_sky[tid.xy] = float4(color.rgb, 1.0);
}
