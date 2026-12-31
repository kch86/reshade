#include "SkinningShared.h"

// bends the vertices of animated characters like the vertex shader of the game (worldbone.efx), so they can go into a BLAS

Buffer<float4> g_poses : register(t0); // the bone matrices of all characters

RWBuffer<float> g_vertices : register(u0); // see SKINNING_VERTEX_FLOATS

cbuffer constants : register(b0)
{
	SkinningConstants g_constants;
}

[numthreads(SKINNING_GROUP_SIZE, 1, 1)]
void skin(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= g_constants.vertexCount)
		return;

	ByteAddressBuffer vb = ResourceDescriptorHeap[g_constants.vertexBuffer];
	const uint offset = tid.x * g_constants.vertexStride;
	const float3 position = vb.Load<float3>(offset + g_constants.positionOffset);
	const float3 normal = vb.Load<float3>(offset + g_constants.normalOffset);
	const float3 weights = vb.Load<float3>(offset + g_constants.weightsOffset);
	const uint3 bones = min(uint3(vb.Load<float3>(offset + g_constants.bonesOffset)), SKINNING_MAX_BONES - 1); // the game stores them as floats

	float3x4 transform = 0.0;
	for (uint i = 0; i < 3; i++)
	{
		const uint row = g_constants.firstPoseRow + bones[i] * SKINNING_BONE_ROWS;
		transform += weights[i] * float3x4(g_poses[row], g_poses[row + 1], g_poses[row + 2]);
	}

	const float3 skinned_position = mul(transform, float4(position, 1.0));
	// the game only uses the first bone for the normal. with all of them, it fits to the bent surface.
	// the path tracer normalizes it
	const float3 skinned_normal = mul((float3x3)transform, normal);

	const uint first = tid.x * SKINNING_VERTEX_FLOATS;
	for (uint c = 0; c < 3; c++)
	{
		g_vertices[first + c] = skinned_position[c];
		g_vertices[first + 3 + c] = skinned_normal[c];
	}
}
