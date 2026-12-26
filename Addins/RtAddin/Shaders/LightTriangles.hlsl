#include "LightTrianglesShared.h"

// works out the triangles of the mesh lights once per frame. the path tracer samples them for every surface, and reading the
// geometry and the material there needs a lot of registers

StructuredBuffer<RtInstanceAttachments> g_attachments_buffer : register(t0);
StructuredBuffer<RtInstanceData> g_instance_data_buffer : register(t1);
StructuredBuffer<RtMeshLight> g_mesh_lights : register(t2);

RWBuffer<float4> g_triangles : register(u0); // RtLightTriangles

sampler g_texture_sampler : register(s0);

cbuffer constants : register(b0)
{
	LightTrianglesConstants g_constants;
}

// needs the buffers and constants above
#include "SceneMaterial.h"

// the texture can change a lot over the triangle
#define EMISSION_SAMPLES 64

[numthreads(LIGHT_TRIANGLES_GROUP_SIZE, 1, 1)]
void light_triangles(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= g_constants.triangleCount)
		return;

	uint mesh_index = 0;
	while (mesh_index + 1 < g_constants.meshCount && tid.x >= g_mesh_lights[mesh_index + 1].first_triangle)
		mesh_index++;
	const RtMeshLight mesh = g_mesh_lights[mesh_index];

	const RtInstanceAttachments att = g_attachments_buffer[mesh.instance_id];
	const uint3 indices = fetchIndices(att, tid.x - mesh.first_triangle);

	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.vb.id)];
	const float3 v0 = mul(mesh.toWorld, float4(vb.Load<float3>(indices.x * att.vb.stride + att.vb.offset), 1.0));
	const float3 v1 = mul(mesh.toWorld, float4(vb.Load<float3>(indices.y * att.vb.stride + att.vb.offset), 1.0));
	const float3 v2 = mul(mesh.toWorld, float4(vb.Load<float3>(indices.z * att.vb.stride + att.vb.offset), 1.0));

	float3 emission = 0.0;
	for (uint i = 0; i < EMISSION_SAMPLES; i++)
	{
		// evenly spread points (the R2 sequence), mapped to the triangle
		const float2 random = frac(0.5 + (i + 1) * float2(0.7548777, 0.5698403));
		const float root = sqrt(random.x);
		const float2 baries = float2(root * (1.0 - random.y), root * random.y);
		emission += fetchMaterial(mesh.instance_id, fetchUvs(att, indices, baries), 1.0, indices, baries, 1.0).emissive;
	}
	emission /= EMISSION_SAMPLES;

	// in the order of RtLightTriangle
	g_triangles[tid.x * 4 + 0] = float4(v0, 0.0);
	g_triangles[tid.x * 4 + 1] = float4(v1 - v0, 0.0);
	g_triangles[tid.x * 4 + 2] = float4(v2 - v0, 0.0);
	g_triangles[tid.x * 4 + 3] = float4(emission, 0.0);
}
