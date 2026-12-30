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
float4 sample_map(uint id, bool is_srgb, float2 uv)
{
	Texture2D<float4> map = ResourceDescriptorHeap[id];
	uint width, height;
	map.GetDimensions(width, height);

	const int2 last = int2(width, height) - 1;
	const float2 pos = uv * float2(width, height) - 0.5;
	const int2 base = int2(floor(pos));
	float4 texels[4];
	for (int i = 0; i < 4; i++)
	{
		texels[i] = map.Load(int3(clamp(base + int2(i & 1, i >> 1), 0, last), 0));
		if (is_srgb)
			texels[i].rgb = to_srgb_from_linear(texels[i].rgb);
	}

	const float2 f = pos - floor(pos);
	return lerp(lerp(texels[0], texels[1], f.x), lerp(texels[2], texels[3], f.x), f.y);
}

// the same as the three pixel shaders that the game runs over its picture before the bloom, on srgb values too
float3 apply_filter(float3 color)
{
	const SkyFilter filter = g_constants.filter;
	float grey = dot(color, float3(0.3, 0.59, 0.11));
	if (filter.gainMap != SKY_NO_TEXTURE)
	{
		const float4 map_r = sample_map(filter.gainMap, filter.gainMapIsSrgb, float2(grey, color.r));
		const float4 map_gb = sample_map(filter.gainMap, filter.gainMapIsSrgb, color.gb);
		// alpha is how much of the color stays
		color = saturate(lerp(float3(map_r.r, map_gb.gb), color, map_r.a));
		grey = saturate(lerp(map_r.a, map_r.r, map_r.a));
	}

	color = saturate(color + saturate(1.0 - (max(color.r, color.g) - color.b)) * filter.tint);
	// the last pass gets blue from another map
	if (filter.rampMap != SKY_NO_TEXTURE)
		color.b = sample_map(filter.rampMap, filter.rampMapIsSrgb, color.gb).b;
	color = lerp(color, grey, filter.desaturation);

	return color;
}

groupshared uint gs_triangle_count;
groupshared uint gs_triangles[SKY_MAX_TRIANGLES];

struct Triangle
{
	uint3 indices;
	float3 v0, v1, v2;
};

Triangle load_triangle(RtInstanceAttachments att, uint index)
{
	ByteAddressBuffer vb = ResourceDescriptorHeap[att.vb.id];

	Triangle tri;
	tri.indices = fetchIndices(att, index);
	tri.v0 = vb.Load<float3>(tri.indices.x * att.vb.stride + att.vb.offset);
	tri.v1 = vb.Load<float3>(tri.indices.y * att.vb.stride + att.vb.offset);
	tri.v2 = vb.Load<float3>(tri.indices.z * att.vb.stride + att.vb.offset);
	return tri;
}

// true if no direction of the cone can hit the triangle. each edge and the origin make a plane, and all hits are on its inner side
bool is_outside(Triangle tri, float3 axis, float sin_angle)
{
	const float side = sign(dot(tri.v0, cross(tri.v1, tri.v2)));
	const float3 distances = side * float3(
		dot(axis, normalize(cross(tri.v0, tri.v1))),
		dot(axis, normalize(cross(tri.v1, tri.v2))),
		dot(axis, normalize(cross(tri.v2, tri.v0))));
	return any(distances < -sin_angle);
}

float3 get_texel_dir(float2 texel)
{
	uint width, height;
	g_sky.GetDimensions(width, height);
	return get_sky_dir((texel + 0.5) / float2(width, height));
}

// lists the triangles that this group of texels can see, so not every texel has to test all of them
void find_triangles(uint2 group, uint thread)
{
	const float2 first = group * SKY_GROUP_SIZE;
	const float last = SKY_GROUP_SIZE - 1;
	const float3 axis = get_texel_dir(first + 0.5 * last);
	float sin_angle = 0.0;
	for (uint i = 0; i < 4; i++)
		sin_angle = max(sin_angle, length(cross(axis, get_texel_dir(first + last * float2(i & 1, i >> 1)))));
	sin_angle += 1e-3; // the test of the texels has some tolerance too

	for (uint t = thread; t < min(g_constants.triangleCount, SKY_MAX_TRIANGLES); t += SKY_GROUP_SIZE * SKY_GROUP_SIZE)
	{
		if (!is_outside(load_triangle(g_constants.attachments, t), axis, sin_angle))
		{
			uint slot;
			InterlockedAdd(gs_triangle_count, 1, slot);
			gs_triangles[slot] = t;
		}
	}
}

// the pixel shaders of the game do their math on srgb values, and so does everything here. returns the color and how much it covers
float4 get_dome_color(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	const float2 uv = fetchUvs(att, indices, baries);
	float4 color = fetchTexture(att, uv, 0.0);
	color.rgb = to_srgb_from_linear(color.rgb);
	if (g_constants.fadeTexture != SKY_NO_TEXTURE)
	{
		Texture2D<float4> fade_texture = ResourceDescriptorHeap[g_constants.fadeTexture];
		float4 fade_color = fade_texture.SampleLevel(g_texture_sampler, uv, 0.0);
		fade_color.rgb = to_srgb_from_linear(fade_color.rgb);
		color = lerp(fade_color, color, g_constants.fadeWeight);
	}

	// the game doubles the vertex colors
	color = saturate(color * 2.0 * fetchVertexColor(att, indices, baries));
	color.rgb = lerp(color.rgb, g_constants.fogColor, g_constants.fogAmount);
	return color;
}

[numthreads(SKY_GROUP_SIZE, SKY_GROUP_SIZE, 1)]
void draw_sky(uint3 tid : SV_DispatchThreadID, uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	if (thread == 0)
		gs_triangle_count = 0;
	GroupMemoryBarrierWithGroupSync();
	find_triangles(group.xy, thread);
	GroupMemoryBarrierWithGroupSync();

	const float3 dir = get_texel_dir(tid.xy);
	const RtInstanceAttachments att = g_constants.attachments;

	float4 dome = 0.0;
	for (uint i = 0; i < gs_triangle_count; i++)
	{
		const Triangle tri = load_triangle(att, gs_triangles[i]);
		float2 baries;
		if (intersect_triangle(dir, tri.v0, tri.v1, tri.v2, baries))
		{
			dome = get_dome_color(att, tri.indices, baries);
			break;
		}
	}

	float3 color = dome.rgb;
	if (g_constants.blend != SkyBlend_Opaque)
	{
		const float3 below = to_srgb_from_linear(g_sky[tid.xy].rgb);
		color = g_constants.blend == SkyBlend_Alpha ? lerp(below, dome.rgb, dome.a) : saturate(below + dome.rgb);
	}

	if (g_constants.filter.enabled)
		color = apply_filter(color);

	g_sky[tid.xy] = float4(to_linear_from_srgb(color), 1.0);
}
