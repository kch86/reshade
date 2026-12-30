#ifndef SCENE_MATERIAL_HLSL
#define SCENE_MATERIAL_HLSL

// reads the geometry, textures and material of whatever a ray hits, and converts the data of the game to pbr.
// the shader that includes this has to declare these before:
//   g_attachments_buffer, g_instance_data_buffer: data of all instances
//   g_constants: RtConstants
//   g_texture_sampler: trilinear, wraps

#include "RtShared.h"
#include "Color.h"
#include "Material.h"
#include "Raytracing.h"

//template <typename T> T load_buffer_elem_t(uint handle, uint byteOffset)
//{
//	//T result = byteBufferUniform(g_bindingsOffset.bindingsOffset).Load<T>(0);
//	T result = ResourceDescriptorHeap[handle].Load<T>(byteOffset);
//	return result;
//}
uint load_buffer_elem(uint handle, uint byteOffset)
{
	Buffer<uint> b = ResourceDescriptorHeap[handle];
	uint result = b.Load(byteOffset);

	return result;
}

uint load_buffer_elem_nonuniform(uint handle, uint byteOffset)
{
	Buffer<uint> b = ResourceDescriptorHeap[NonUniformResourceIndex(handle)];
	uint result = b.Load(byteOffset);

	return result;
}

uint3 fetchIndices(RtInstanceAttachments att, uint primitive_id)
{
	// we declare the buffer with the right format so it will decode 16 and 32-bit indices
	Buffer<uint> ib = ResourceDescriptorHeap[NonUniformResourceIndex(att.ib.id)];

	uint3 indices = uint3(
		ib[primitive_id * 3 + 0 + att.ib.offset], //offset for the ib is in elements
		ib[primitive_id * 3 + 1 + att.ib.offset],
		ib[primitive_id * 3 + 2 + att.ib.offset]);

	return indices;
}

float3 fetchGeometryNormal(RtInstanceAttachments att, uint3 indices, float3x3 transform)
{
	float3 n;

	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.vb.id)];

	uint stride = att.vb.stride;
	float3 v0 = vb.Load<float3>(indices.x * stride + att.vb.offset);
	float3 v1 = vb.Load<float3>(indices.y * stride + att.vb.offset);
	float3 v2 = vb.Load<float3>(indices.z * stride + att.vb.offset);

	n = normalize(cross((v1 - v0), (v2 - v0)));

	n = mul(transform, n);
	return normalize(n);
}

float3 fetchShadingNormal(RtInstanceAttachments att, uint3 indices, float2 baries, float3x3 transform, float3 geomNormal)
{
	float3 n;

	// if there isn't a valid normal stream, fallback to triangle normal
	if (att.norm.id == 0x7FFFFFFF)
	{
		n = geomNormal;
	}
	else
	{
		// since vb streams are interleaved, this needs to be a byte address buffer
		ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.norm.id)];

		uint stride = att.norm.stride;
		float3 n0 = vb.Load<float3>(indices.x * stride + att.norm.offset);
		float3 n1 = vb.Load<float3>(indices.y * stride + att.norm.offset);
		float3 n2 = vb.Load<float3>(indices.z * stride + att.norm.offset);

		n = n0 * (1.0 - baries.y - baries.x) + n1 * baries.x + n2 * baries.y;
		n = mul(transform, n);
		n = normalize(n);
	}

	return n;
}

float2 fetchUvs(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	if (att.uv.id == 0x7FFFFFFF)
	{
		return 1.0.xx;
	}

	// since vb streams are interleaved, this needs to be a byte address buffer
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.uv.id)];

	uint stride = att.uv.stride;
	float2 u0 = vb.Load<float2>(indices.x * stride + att.uv.offset);
	float2 u1 = vb.Load<float2>(indices.y * stride + att.uv.offset);
	float2 u2 = vb.Load<float2>(indices.z * stride + att.uv.offset);

	float2 uv = u0 * (1.0 - baries.y - baries.x) + u1 * baries.x + u2 * baries.y;
	uv = frac(uv);

	return uv;
}

// added to the mip of the camera rays, negative is sharper
#define CAMERA_MIP_BIAS (-1.0)

// the mip where the pixel covers about the area of one texel. cone_width is the width of the pixel at the distance of the hit.
// on a tilted surface, the pixel is long and narrow. the mip for its long side would be too blurry, and the jitter of the rays
// already averages along it
// Akenine-Moller et al., Texture Level of Detail Strategies for Real-Time Ray Tracing, in Ray Tracing Gems
float get_ray_cone_mip(RtInstanceAttachments att, uint3 indices, float3x3 transform, float3 ray_dir, float cone_width)
{
	if (att.tex0.id == 0x7FFFFFFF || att.uv.id == 0x7FFFFFFF)
	{
		return 0.0;
	}

	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.vb.id)];
	const float3 v0 = vb.Load<float3>(indices.x * att.vb.stride + att.vb.offset);
	const float3 v1 = vb.Load<float3>(indices.y * att.vb.stride + att.vb.offset);
	const float3 v2 = vb.Load<float3>(indices.z * att.vb.stride + att.vb.offset);
	const float3 normal = cross(mul(transform, v1 - v0), mul(transform, v2 - v0));

	ByteAddressBuffer uvb = ResourceDescriptorHeap[NonUniformResourceIndex(att.uv.id)];
	const float2 u0 = uvb.Load<float2>(indices.x * att.uv.stride + att.uv.offset);
	const float2 u1 = uvb.Load<float2>(indices.y * att.uv.stride + att.uv.offset);
	const float2 u2 = uvb.Load<float2>(indices.z * att.uv.stride + att.uv.offset);

	Texture2D<float4> tex0 = ResourceDescriptorHeap[NonUniformResourceIndex(att.tex0.id)];
	float width, height;
	tex0.GetDimensions(width, height);

	// both are twice the area
	const float2 e0 = (u1 - u0) * float2(width, height);
	const float2 e1 = (u2 - u0) * float2(width, height);
	const float texel_area = abs(e0.x * e1.y - e0.y * e1.x);
	const float area = max(abs(dot(normal, ray_dir)), 1e-12); // as seen by the ray

	return max(0.5 * log2(texel_area * cone_width * cone_width / area) + CAMERA_MIP_BIAS, 0.0);
}

float4 fetchTexture(RtInstanceAttachments att, float2 uv, float mip)
{
	if (att.tex0.id == 0x7FFFFFFF)
	{
		return 1.0.xxxx;
	}

	Texture2D<float4> tex0 = ResourceDescriptorHeap[NonUniformResourceIndex(att.tex0.id)];

	// the view is srgb, so the color is linear before it gets filtered. the mip is limited to the ones that the texture has
	return tex0.SampleLevel(g_texture_sampler, uv, mip);
}

float4 fetchVertexColor(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	if (att.col.id == 0x7FFFFFFF)
	{
		return 0.0.xxxx;
	}

	// since vb streams are interleaved, this needs to be a byte address buffer
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.col.id)];

	float4 c = 1.0;

	uint stride = att.col.stride;
	if (att.col.format == 87)
	{
		float4 c0 = bgra_unorm_to_float(vb.Load(indices.x * stride + att.col.offset));
		float4 c1 = bgra_unorm_to_float(vb.Load(indices.y * stride + att.col.offset));
		float4 c2 = bgra_unorm_to_float(vb.Load(indices.z * stride + att.col.offset));

		c = saturate(c0 * (1.0 - baries.y - baries.x) + c1 * baries.x + c2 * baries.y);
	}
	else
	{
		float3 c0 = vb.Load<float3>(indices.x * stride + att.col.offset);
		float3 c1 = vb.Load<float3>(indices.y * stride + att.col.offset);
		float3 c2 = vb.Load<float3>(indices.z * stride + att.col.offset);

		c.rgb = saturate(c0 * (1.0 - baries.y - baries.x) + c1 * baries.x + c2 * baries.y);
	}
	
	return c;
}

MaterialType fetchVertexMtrl(RtInstanceAttachments att, uint3 indices, float2 baries)
{
	if (att.mtrl.id == 0x7FFFFFFF)
	{
		return Material_Standard;
	}

	// since vb streams are interleaved, this needs to be a byte address buffer
	ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(att.mtrl.id)];

	float4 c = 1.0;

	// don't support vertex material blending for now
	// verts have 8-bit data packed into 32-bits
	// so divide vert index by 4 and then shift remainder into the uint
	// mod 4 * 8 since we want to shift by 8-bit groups
	uint stride = att.mtrl.stride;
	const uint packedMtrl = vb.Load<uint>((indices.x / 4) * stride + att.mtrl.offset);
	const uint mtrl = (packedMtrl >> ((indices.x % 4) * 8)) & 0xf;

	return (MaterialType)mtrl;
}

// geometry without normals gets all of its lighting from the vertex colors. for everything else, the game doesn't use them
bool has_baked_color(RtInstanceAttachments att)
{
	return att.col.id != 0x7FFFFFFF && att.norm.id == 0x7FFFFFFF;
}

// n_dot_v blends the two colors of car parts
Material fetchMaterial(uint instance_id, float2 uv, float mip, uint3 indices, float2 baries, float n_dot_v)
{
	RtInstanceData data = g_instance_data_buffer[instance_id];
	RtInstanceAttachments att = g_attachments_buffer[instance_id];

	const bool is_opaque = instance_is_opaque(data);

	float4 textureAlbedo = fetchTexture(att, uv, mip);

	// not sure what to do with this yet
	// they seem to use this for baked gi

	float3 diffuse = data.diffuse.rgb;
	if (is_opaque)
	{
		// car parts have two colors, one where it faces the camera and one at the edges. the game blends them before the
		// gamma curve too
		diffuse = max(diffuse + data.diffuse_range.rgb * n_dot_v, 0.0);
	}
	const float3 baseColorTint = to_linear_from_srgb(diffuse);

	if (data.mtrl == Material_Headlight)
	{
		//tex is used to cancel out the diffuse term...

		// only do this for headlight glass
		float opacity = pow(textureAlbedo.a * data.diffuse.a, 5.0);
		textureAlbedo.rgb = lerp(textureAlbedo.rgb, baseColorTint, opacity);
	}

	float3 combined_base = textureAlbedo.rgb * baseColorTint;

	// the color of the metal in paint is the diffuse color
	if (data.metalness > 0.0 && data.mtrl != Material_Coat && data.mtrl != Material_Retroreflective)
	{
		// the textures are made for diffuse lighting without gamma correction. their linear color is far darker than
		// what real metals reflect (0.5 to 0.9), so take the value in the texture as the reflectance
		const float3 metal_base = saturate(to_srgb_from_linear(textureAlbedo.rgb) * data.specular.rgb);
		combined_base = lerp(combined_base, metal_base, data.metalness);
	}

	if (is_opaque && data.mtrl != Material_Emissive)
	{
		// the colors of car parts go up to 2 in the game, because its textures are about 0.5. a brighter one
		// can't reflect more light than it gets. this keeps the hue
		combined_base /= max(1.0, max(combined_base.r, max(combined_base.g, combined_base.b)));
	}

	float opacity = data.diffuse.a * textureAlbedo.a;

	// some textures have zero color as their color which is not physically accurate
	//combined_base = max(0.05, combined_base);

	// handling for emissive materials
	float3 emissive = data.emissive.xyz;
	if (data.mtrl == Material_Emissive)
	{
		float3 glow = combined_base * data.emissive.a;
		if (has_baked_color(att))
		{
			// nothing lights it, so the vertex colors are not baked light here but part of its color. the game doubles them
			glow *= pow(2.0 * fetchVertexColor(att, indices, baries).rgb, 2.2);
		}
		emissive += glow;
	}

	if (data.mtrl == Material_Retroreflective && has_baked_color(att))
	{
		// the game fakes it with bright vertex colors, so they are its color and not baked light
		combined_base *= pow(2.0 * fetchVertexColor(att, indices, baries).rgb, 2.2);
		combined_base /= max(1.0, max(combined_base.r, max(combined_base.g, combined_base.b)));
	}

	if (!is_opaque && data.mtrl != Material_Glass && data.mtrl != Material_Headlight && has_baked_color(att))
	{
		// smoke and glow quads fade out with their vertex colors
		opacity *= saturate(2.0 * fetchVertexColor(att, indices, baries).a);
	}

	// additive surfaces add their color to what is behind them and reflect nothing
	if (data.mtrl == Material_Standard_Additive)
	{
		float3 glow = combined_base * data.emissive.a;
		if (has_baked_color(att))
			glow *= pow(2.0 * fetchVertexColor(att, indices, baries).rgb, 2.2);
		emissive += glow;
		combined_base = 0.0;
	}

	Material mtrl;
	mtrl.tint = baseColorTint;
	mtrl.base_color = combined_base;
	mtrl.emissive = emissive;
	mtrl.metalness = data.metalness;
	mtrl.base_metalness = 0.0;
	mtrl.base_roughness = 0.0;
	mtrl.opacity = opacity;
	mtrl.opaque = instance_is_opaque(data);
	mtrl.type = data.mtrl;
	mtrl.is_mesh_light = instance_is_mesh_light(data);

	float roughness = data.roughness.x;

	if (instance_has_fixed_roughness(data))
	{
		// use it as it is
	}
	else if (mtrl.opaque)
	{
		// this usually helps roughness
		// the ground uses alpha for puddles, but the cars seem to benefit too

		// don't let the stard enviro get too glossy
		float roughness_scale = textureAlbedo.a;
		roughness_scale = data.mtrl == Material_Standard ? max(roughness_scale, 0.1) : roughness_scale;
		roughness *= roughness_scale;
	}
	else
	{
		// only do this for glass?
		roughness = lerp(roughness, 1.0, mtrl.opacity);
	}

	// there's a bug somewhere with either 0.0 or 1.0 roughness
	// clamp to [.1, .9]
	mtrl.roughness = clamp(roughness, 0.05, 0.95);

	const float coat_roughness = data.diffuse_range.a;
	if (is_opaque && coat_roughness > 0.0)
	{
		// the clear coat is not a metal, only what is under it
		mtrl.base_metalness = mtrl.metalness;
		mtrl.base_roughness = mtrl.roughness;
		mtrl.metalness = 0.0;
		mtrl.roughness = clamp(coat_roughness, 0.05, 0.95);
	}

	// the glass of the lights is black, with its pattern in alpha: clear parts are at 119, frosted lines go up to 255
	mtrl.transmission_roughness = 0.0;
	if (data.mtrl == Material_Headlight)
	{
		const float clear_alpha = 120.0 / 255.0;
		const float max_frost_roughness = 0.7;
		mtrl.transmission_roughness = max_frost_roughness * saturate((textureAlbedo.a - clear_alpha) / (1.0 - clear_alpha));
	}

	if (g_constants.furnace)
	{
		mtrl.tint = 1.0;
		mtrl.base_color = 1.0;
		mtrl.emissive = 0.0;
	}

	return mtrl;
}

// cone_angle is the angle between two pixels for the rays of the camera, and 0 for all others. those just use mip 1
void fetchMaterialAndSurface(RayDesc ray, RayHit hit, float cone_angle, out Material mtrl, out Surface surface)
{
	const uint instanceId = hit.instanceId;
	const uint primitiveIndex = hit.primitiveId;
	const float2 baries = hit.barycentrics;
	const float3x3 transform = (float3x3)hit.transform;

	RtInstanceAttachments att = g_attachments_buffer[instanceId];
	const uint3 indices = fetchIndices(att, primitiveIndex);
	const float2 uvs = fetchUvs(att, indices, baries);
	const float3 geomNormal = fetchGeometryNormal(att, indices, transform);
	const float3 shadingNormal = fetchShadingNormal(att, indices, baries, transform, geomNormal);

	float mip = 1.0;
	if (cone_angle > 0.0)
		mip = get_ray_cone_mip(att, indices, transform, ray.Direction, cone_angle * hit.hitT);

	mtrl = fetchMaterial(instanceId, uvs, mip, indices, baries, abs(dot(shadingNormal, ray.Direction)));

	surface.pos = get_ray_hitpoint(ray, hit);

	// using committedTriangleFrontFace is causing weird compilation issues on amd, calculate backface here
	const bool backface = dot(ray.Direction, geomNormal) < 0.0;
	surface.geom_normal = backface ? geomNormal : -geomNormal;
	surface.shading_normal = backface ? shadingNormal : -shadingNormal;
}

#endif //SCENE_MATERIAL_HLSL
