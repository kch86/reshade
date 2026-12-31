
#ifndef RT_SHARED_H
#define RT_SHARED_H

#if defined(__cplusplus)
#include <DirectXMath.h>

struct Uint3
{
	uint32_t x, y, z;
};

struct Uint2
{
	uint32_t x, y;
};

using float2 = DirectX::XMFLOAT2;
using float3 = DirectX::XMFLOAT3;
using float4 = DirectX::XMVECTOR;
using float4x4 = DirectX::XMMATRIX;
using float3x4 = DirectX::XMFLOAT3X4;
using uint = uint32_t;
using uint2 = Uint2;
using uint3 = Uint3;
#define row_major

#endif

// constant buffers have to be a multiple of 16 bytes. keep their members in groups of 16 bytes too.
// c++ can hide missing members behind its own padding, the shader compiler doesn't
#if defined(__cplusplus)
#define CHECK_CONSTANT_BUFFER(type) static_assert(sizeof(type) % 16 == 0, #type " has to be padded to 16 bytes")
#else
#define CHECK_CONSTANT_BUFFER(type) _Static_assert(sizeof(type) % 16 == 0, "constant buffer has to be padded to 16 bytes")
#endif

enum DebugViewEnum : uint
{
	DebugView_None=0,
	DebugView_InstanceId,
	DebugView_Normals,
	DebugView_Uvs,
	DebugView_Color,
	DebugView_Mtrl,
	DebugView_Texture,
	DebugView_Motion,
	// views of the path tracer outputs. these run the path tracer instead of a single ray
	DebugView_Diffuse,			// alpha: hit distance
	DebugView_Specular,			// alpha: hit distance
	DebugView_BaseColor,		// alpha: metalness
	DebugView_Emission,
	DebugView_ShadingNormal,	// alpha: roughness
	DebugView_HitDistance,
	DebugView_MotionValid,		// red: no match in the last frame
	DebugView_Count,
};

// per pixel outputs of the path tracer. they are only written when something asks for them, see RtConstants::outputMask.
// the path tracer doesn't know who reads them. the reader, such as a denoiser, picks what it needs from this list
enum TraceOutput : uint
{
	TraceOutput_Diffuse = 0,		// rgb: radiance, a: distance to the next hit, 0 if this lobe was not sampled
	TraceOutput_Specular,			// same as diffuse. also holds light that is seen through glass. where the highlight of a light is brighter
									// than the rest, a is the distance to that light
	TraceOutput_NormalRoughness,	// xy: octahedral world space shading normal, z: linear roughness, see encode_normal.
									// a: 1 if a see-through surface such as smoke was hit or passed at random, so the surface can change every frame.
									// 1/3 for glass, where specular also holds the light behind it. see is_see_through and is_glass
	TraceOutput_BaseColorMetalness,	// rgb: square root of the base color, a: metalness. gives the diffuse and specular color
	TraceOutput_Emission,			// rgb: light emitted by the surface, not noisy
	TraceOutput_Motion,				// xyz: world space movement since last frame, a: 1 if it is valid
	TraceOutput_HitDistance,		// distance from the camera, negative if nothing was hit
	TraceOutput_ReflectionMotion,	// xyz: world space movement since last frame of what the distance in specular belongs to.
									// a: 1 if it was reflected, 0 if it was seen through glass. see is_mirror_image
	TraceOutput_Count,
};

// see DenoiserFrame::switched_lamps
#define SWITCHED_LAMPS_COUNT 2

// a of TraceOutput_NormalRoughness, which only has 2 bits
inline bool is_see_through(float a)
{
	return a > 0.8f;
}

inline bool is_glass(float a)
{
	return a > 0.2f && a < 0.5f;
}

// a of TraceOutput_ReflectionMotion
inline bool is_mirror_image(float a)
{
	return a > 0.5f;
}

enum InstanceMask : uint
{
	InstanceMask_opaque = 1 << 0,
	InstanceMask_transparent = 1 << 1,
	InstanceMask_alphatest = 1 << 2,
	InstanceMask_rain = 1 << 4, // the rays of the camera skip it, so it isn't part of all
	InstanceMask_smoke = 1 << 5, // only in the tlas with the glow, see bvh_manager::Tlas

	InstanceMask_opaque_alphatest = (InstanceMask_opaque | InstanceMask_alphatest),
	InstanceMask_all = (InstanceMask_opaque | InstanceMask_transparent | InstanceMask_alphatest),
};

enum MaterialType : uint
{
	Material_Standard = 0,		// standard pbr material
	Material_Standard_Additive, // additive surfaces like particles
	Material_Coat,				// paint: a clear coat over a base with metal flakes, in the diffuse color
	Material_Glass,				// non-headlight glass
	Material_Headlight,			// headlight only
	Material_Emissive,			// interprets albedo as emissive
	Material_Rain,				// drawn on top of the denoised image, see Rain.hlsl
	Material_Retroreflective,	// sends light back to where it came from, like the reflectors of a road
	Material_Smoke,				// drawn on top of the denoised image, see Smoke.hlsl
};

enum InstanceFlag : uint
{
	InstanceFlag_opaque = 1 << 0,
	InstanceFlag_has_prev = 1 << 1, // the instance was also traced last frame, so toWorldPrevT is valid
	InstanceFlag_highlight = 1 << 2, // selected in the material editor
	InstanceFlag_fixed_roughness = 1 << 3, // the roughness is from the material db, so the texture doesn't change it
	InstanceFlag_mesh_light = 1 << 4, // has a RtMeshLight
};

struct RtInstanceAttachElem
{
	uint id;
	uint offset; // in bytes, for buffers this is a multiple of uint
	uint stride; // bytes
	uint format;
};

struct RtInstanceAttachments
{
	RtInstanceAttachElem ib;
	RtInstanceAttachElem vb;
	RtInstanceAttachElem uv;
	RtInstanceAttachElem norm;
	RtInstanceAttachElem col;
	RtInstanceAttachElem mtrl;
	RtInstanceAttachElem tex0;
};

struct RtInstanceData
{
	float4 diffuse;
	float4 specular; // reflectance of metals, scales the texture
	float4 emissive; // a: scale of the texture for emissive materials
	float4 diffuse_range; // rgb: added to the diffuse color of opaque car parts where they face the camera.
							// a: roughness of the clear coat, 0 if there is none
	row_major float3x4 toWorldPrevT;
	float roughness;
	MaterialType mtrl;
	uint flags;
	float metalness; // of the base if there is a clear coat, same as the roughness
};

inline bool instance_is_opaque(RtInstanceData instance)
{
	return (instance.flags & InstanceFlag_opaque) != 0;
}

inline bool instance_has_prev(RtInstanceData instance)
{
	return (instance.flags & InstanceFlag_has_prev) != 0;
}

inline bool instance_is_highlighted(RtInstanceData instance)
{
	return (instance.flags & InstanceFlag_highlight) != 0;
}

inline bool instance_is_mesh_light(RtInstanceData instance)
{
	return (instance.flags & InstanceFlag_mesh_light) != 0;
}

inline bool instance_has_fixed_roughness(RtInstanceData instance)
{
	return (instance.flags & InstanceFlag_fixed_roughness) != 0;
}

enum LightType : uint
{
	Light_Sun = 0,
	Light_Disc, // these are from lightdb.json
	Light_Rect,
	Light_Mesh, // all triangles of an emissive instance, see RtMeshLight
};

#define LIGHT_PROFILE_SIZE 256 // width and height of a light profile, see LightIes.h

// everything that gets sampled with shadow rays. the sun only uses the first two groups and the type
struct RtLight
{
	float3 dir; // that the light faces, or towards the sun
	float radius; // of the sun as an angle, or of a disc

	float3 color; // irradiance straight in front of the light at a distance of 1, or everywhere for the sun.
					// scale of the emission for meshes
	uint type; // LightType

	float3 pos; // center
	float half_length; // of a rect, along the axis

	float3 axis; // of a rect or a profile, at a right angle to dir. it points to the left for the profile of a headlight
	float half_width;

	float cos_inner; // the spot light fades out between these two
	float cos_outer;
	uint mesh_index; // into the RtMeshLights
	float area; // of all triangles of a mesh. for meshes, pos and radius are a sphere around them

	float3 glow_pos; // center of the glass of a car lamp
	float glow_radius; // only parts in this distance glow, 0 if it is not a car lamp

	float3 glow; // radiance of a white part next to the bulb.
				// for a rect, the change of its color from the center to the side at cross(dir, axis)
	float mirror_glow; // radiance of a mirror when looking into the light, relative to glow.
					   // for a rect, how bright it is in sharp reflections, relative to its real brightness

	uint profile; // slice of the light profiles plus 1. 0 if the light has none, then it's a spot light
	float3 fog_scale; // how much of its light shines on the height fog
};

// a triangle of a mesh light, in the space of the world. LightTriangles.hlsl fills these once per frame
struct RtLightTriangle
{
	float3 pos; // of the first corner
	float pad0;

	float3 edge0; // from there to the other two corners
	float pad1;

	float3 edge1;
	float pad2;

	float3 emission; // average of the material over the triangle
	float pad3;
};

// the triangles, textures and emission come from the data of the instance
struct RtMeshLight
{
	row_major float3x4 toWorld;

	uint instance_id;
	uint triangle_count;
	uint first_triangle; // of its RtLightTriangles
	uint pad;
};

// how the random light candidates are picked
enum LightSampling
{
	LightSampling_Ranges = 1, // a random number for each range of the list, instead of evenly spaced ones
	LightSampling_Tiles = 2, // prefer lights that reached the same tile of the screen in the last frame
};

// see LightTiles.h
#define LIGHT_TILE_SIZE 8
#define MAX_TILE_LIGHTS 128 // any further lights always count as unseen

struct RtConstants
{
	float4x4 viewMatrix; // from the screen to the world, relative to the camera

	float3 viewPos;
	float dimLight; // light that is darker than this only gets a shadow ray some of the time

	uint debugView; // DebugViewEnum. sizeof does not work on enums in hlsl
	uint pathCount;
	uint iterCount;
	uint frameIndex;

	float sunIntensity;
	uint lightCount;
	float2 jitter; // offset of the primary rays from the pixel center, in pixels

	float bounceBoost;
	float max_t;
	uint transparentEnable;
	uint debugChannel;

	uint furnace; // white surfaces under uniform white light
	uint outputMask; // which TraceOutputs to write, one bit each
	uint writeImage; // write diffuse + specular + emission to the final image, for when there is no denoiser
	uint lightSampling; // LightSampling flags

	float3 skyColor; // radiance of rays that don't hit anything, if there is no sky
	uint lightCandidates; // lights that the first surface chooses from

	float4x4 prevViewProj; // of the last frame, for the light tiles

	float unseenLightWeight; // how often lights that didn't reach the tile in the last frame get picked, compared to those
							 // that did. it must not be 0, or new lights would never be found
	float skyBrightness; // scale of the sky texture
	uint hasSky; // the game has drawn a sky, see Sky.h
	float pad; // the last space in the root signature, use this for new constants
};
CHECK_CONSTANT_BUFFER(RtConstants);

struct BlitConstants
{
	float exposure; // scale, 1 leaves the image as it is
	uint toneMap;
	float2 pad;
};
CHECK_CONSTANT_BUFFER(BlitConstants);

#endif
