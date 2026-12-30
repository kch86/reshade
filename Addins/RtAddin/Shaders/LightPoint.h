#ifndef LIGHT_POINT_HLSL
#define LIGHT_POINT_HLSL

// random points on the lights. the shader that includes this has to declare these before:
//   g_mesh_lights, g_light_triangles: see RtMeshLight and RtLightTriangle

#include "RtShared.h"
#include "Math.h"
#include "Sampling.h"

// point on a light. a direction for the sun
struct LightPoint
{
	float3 pos;
	float solid_angle; // of the whole light if the point was picked by solid angle, 0 if it was picked by area

	// for meshes
	float3 normal;
	float3 emission;
	float triangle_area;
};

LightPoint sample_mesh(RtLight source, float2 random)
{
	const RtMeshLight mesh = g_mesh_lights[source.mesh_index];

	// every triangle has the same chance
	const float scaled = random.x * mesh.triangle_count;
	const uint triangle_index = min(uint(scaled), mesh.triangle_count - 1);
	random.x = saturate(scaled - triangle_index);
	const RtLightTriangle light_triangle = g_light_triangles[mesh.first_triangle + triangle_index];

	// even over the triangle
	const float root = sqrt(random.x);
	const float2 baries = float2(root * (1.0 - random.y), root * random.y);

	const float3 n = cross(light_triangle.edge0, light_triangle.edge1);
	const float double_area = length(n);

	LightPoint result;
	result.solid_angle = 0.0;
	result.pos = light_triangle.pos + light_triangle.edge0 * baries.x + light_triangle.edge1 * baries.y;
	result.normal = n / max(double_area, 1e-12);
	result.triangle_area = 0.5 * double_area;
	result.emission = light_triangle.emission * mesh.triangle_count;
	return result;
}

// even over the area
float3 sample_rect(RtLight source, float2 random)
{
	const float2 side = (random * 2.0 - 1.0) * float2(source.half_length, source.half_width);
	return source.pos + source.axis * side.x + cross(source.dir, source.axis) * side.y;
}

// from the center of the disc, also for the sun
float3 sample_disc(RtLight source, float2 random)
{
	const float2 xy = sample_disk(random) * source.radius;
	const float3x3 basis = create_basis_fast(source.dir);
	return basis[0] * xy.x + basis[1] * xy.y;
}

float3 get_rect_color(RtLight source, float3 pos)
{
	const float side = dot(pos - source.pos, cross(source.dir, source.axis)) / source.half_width;
	return max(source.color + source.glow * clamp(side, -1.0, 1.0), 0.0);
}

#endif
