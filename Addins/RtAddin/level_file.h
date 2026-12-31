#pragma once

#include <DirectXMath.h>
#include <array>
#include <cstdint>
#include <istream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// reads the file with the geometry of a track (stream*.bun). the game only draws what is in view, the file has all of it
namespace level_file
{
	// the part of a mesh that is one draw
	struct MeshPart
	{
		uint32_t index_offset;
		uint32_t index_count;
		uint32_t texture; // hash of its name, 0 if unknown
		bool reflects; // the game draws it with its shaders for roads, which add a mirror image of the city
	};

	struct Mesh
	{
		// the game puts exactly this data into its buffers, so it has the same hashes as the draws
		uint64_t vertex_hash;
		uint64_t index_hash;
		uint64_t vertex_offset; // in the file
		uint64_t index_offset;
		// starts with the position, 3 floats. 24 bytes with color and uv, 36 bytes if there is a normal after the position
		uint32_t vertex_stride;
		uint32_t vertex_count;
		uint32_t index_count;
		std::vector<MeshPart> parts;
	};

	struct MeshData
	{
		std::vector<uint8_t> vertices;
		std::vector<uint16_t> indices; // all of them are valid
	};

	// an object that is somewhere on the track
	struct Object
	{
		enum Flags : uint16_t
		{
			// moves, or the game only shows it at times. trains, signs of shops, start lines and a few lamps for example
			Flag_Optional = 0x10,
			Flag_RaceBarrier = 0x200,
		};
		static constexpr uint32_t NoMesh = ~0u;

		std::array<uint32_t, 3> meshes; // from near to far, in Level::meshes. at least one of them isn't NoMesh
		uint16_t flags;
		bool backdrop; // the sky, or a simple version of the buildings far away. it's in the same place as the real ones
		bool breakable; // falls over when a car hits it
		DirectX::XMFLOAT3 box_min; // in the world
		DirectX::XMFLOAT3 box_max;
		DirectX::XMFLOAT4X4 world; // for column vectors, so the position is in the last column
	};

	struct Texture
	{
		enum class Format : uint8_t
		{
			Palette = 0x08, // 8 bits, and 256 colors with 4 bytes each
			Dxt1 = 0x22,
			Dxt3 = 0x24,
		};
		enum class Blend : uint8_t
		{
			Opaque = 0,
			Alpha = 1,
			Additive = 2,
		};

		uint64_t offset; // in the file
		uint64_t palette_offset;
		uint32_t size; // of all mips
		uint16_t width;
		uint16_t height;
		uint8_t mip_count;
		Format format;
		Blend blend;
		bool alpha_test;
	};

	struct Level
	{
		std::vector<Mesh> meshes;
		std::vector<Object> objects;
		std::unordered_map<uint32_t, Texture> textures; // from the hash of the name
		std::unordered_set<uint32_t> animated_textures; // the game replaces these while it runs
	};

	// takes a moment. works on the other files of the game with textures too, there are just no meshes and objects then.
	// the vertices, indices and pixels stay in the file, because the game needs most of its 2 GB of address space for itself.
	// throws std::runtime_error if the file isn't as expected
	Level read(std::istream &file);
	// the file has to be the one that the mesh is from
	MeshData read_mesh(std::istream &file, const Mesh &mesh);
}
