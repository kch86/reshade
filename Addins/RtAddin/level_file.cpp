#include "level_file.h"
#include "hash.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>

using DirectX::XMFLOAT3;
using DirectX::XMFLOAT4X4;

namespace level_file
{
	namespace
	{
		// the file is a list of chunks: id, size of the data, data. chunks with the highest bit in their id have more chunks inside
		enum ChunkId : uint32_t
		{
			Chunk_Scenery = 0x80034100, // the objects of one part of the track
			Chunk_SceneryModels = 0x00034102,
			Chunk_SceneryObjects = 0x00034103,
			Chunk_Breakables = 0x00034027,

			Chunk_MeshList = 0x80134000,
			Chunk_Mesh = 0x80134010,
			Chunk_MeshHeader = 0x00134011,
			Chunk_MeshTextures = 0x00134012,
			Chunk_MeshData = 0x80134100,
			Chunk_MeshDataHeader = 0x00134900,
			Chunk_MeshVertices = 0x00134b01,
			Chunk_MeshParts = 0x00134b02,
			Chunk_MeshIndices = 0x00134b03,

			Chunk_TexturePack = 0xb3300000,
			Chunk_TextureHeaders = 0xb3310000,
			Chunk_TextureInfos = 0x33310004,
			Chunk_TextureContents = 0xb3320000,
			Chunk_TextureData = 0x33320002,
			Chunk_TextureAnimation = 0xb0300100,
			Chunk_TextureAnimationFrames = 0x30300103,
		};

		struct Data
		{
			const uint8_t *ptr = nullptr;
			size_t size = 0;

			template<typename T>
			T get(size_t offset) const
			{
				if (offset > size || size - offset < sizeof(T))
					throw std::runtime_error("a chunk is too small");
				T value;
				memcpy(&value, ptr + offset, sizeof(T));
				return value;
			}
		};

		// most chunks start with some filler to align their data
		Data skip_filler(Data data)
		{
			constexpr uint32_t Filler = 0x11111111;
			while (data.size >= sizeof(Filler) && data.get<uint32_t>(0) == Filler)
			{
				data.ptr += sizeof(Filler);
				data.size -= sizeof(Filler);
			}
			return data;
		}

		// calls func(id, data) for each chunk
		template<typename Func>
		void for_each_chunk(const Data &data, Func &&func)
		{
			for (size_t offset = 0; offset + 8 <= data.size;)
			{
				const uint32_t id = data.get<uint32_t>(offset);
				const uint32_t size = data.get<uint32_t>(offset + 4);
				offset += 8;
				if (size > data.size - offset)
					throw std::runtime_error("a chunk is larger than the one around it");
				func(id, Data{ data.ptr + offset, size });
				offset += size;
			}
		}

		// these are the structs of the game, with only the members that are needed
		struct ModelLayout
		{
			static constexpr size_t Size = 68;
			static constexpr size_t Name = 0;
			static constexpr size_t NameSize = 24;
			static constexpr size_t Keys = 32; // of its meshes, from near to far. 0 if there are fewer
		};
		struct ObjectLayout
		{
			static constexpr size_t Size = 64;
			static constexpr size_t BoxMin = 0;
			static constexpr size_t BoxMax = 12;
			static constexpr size_t Model = 24;
			static constexpr size_t Flags = 26;
			static constexpr size_t Position = 32;
			static constexpr size_t Axes = 44; // fixed point
		};
		struct BreakableLayout
		{
			static constexpr size_t HeaderSize = 16;
			static constexpr size_t Size = 112;
			static constexpr size_t Key = 8; // of its mesh
			static constexpr size_t Position = 96;
		};
		struct MeshPartLayout
		{
			static constexpr size_t Size = 60;
			static constexpr size_t IndexCount = 12;
			static constexpr size_t Texture = 28; // number in the list of textures
			static constexpr size_t IndexOffset = 52;
			static constexpr size_t Flags = 56;

			static constexpr uint8_t Flag_Reflects = 0x40;
		};
		struct TextureLayout
		{
			static constexpr size_t Size = 124;
			static constexpr size_t Name = 36; // hash
			static constexpr size_t DataOffset = 48;
			static constexpr size_t PaletteOffset = 52;
			static constexpr size_t DataSize = 56;
			static constexpr size_t Width = 68;
			static constexpr size_t Height = 70;
			static constexpr size_t Format = 74;
			static constexpr size_t MipCount = 78;
			static constexpr size_t AlphaTest = 85; // 1 if there is one. 2 for a gloss map or blending
			static constexpr size_t Blend = 86;
		};

		struct Breakable
		{
			uint32_t mesh;
			XMFLOAT3 position;
		};

		struct Reader
		{
			Level level;
			std::unordered_map<uint32_t, uint32_t> mesh_numbers; // from the key of a mesh
			std::vector<Breakable> breakables;

			uint32_t find_mesh(uint32_t key) const
			{
				const auto found = mesh_numbers.find(key);
				return found != mesh_numbers.end() ? found->second : Object::NoMesh;
			}

			void read_mesh(const Data &chunk)
			{
				Data header, textures, data_header, vertices, parts, indices;
				for_each_chunk(chunk, [&](uint32_t id, const Data &data) {
					if (id == Chunk_MeshHeader)
						header = skip_filler(data);
					else if (id == Chunk_MeshTextures)
						textures = data;
					else if (id == Chunk_MeshData)
						for_each_chunk(data, [&](uint32_t data_id, const Data &part) {
							if (data_id == Chunk_MeshDataHeader)
								data_header = skip_filler(part);
							else if (data_id == Chunk_MeshVertices)
								vertices = skip_filler(part);
							else if (data_id == Chunk_MeshParts)
								parts = skip_filler(part);
							else if (data_id == Chunk_MeshIndices)
								indices = skip_filler(part);
						});
				});
				if (header.size == 0 || vertices.size == 0 || indices.size == 0)
					return;

				// several parts of the track can bring the same mesh
				const uint32_t key = header.get<uint32_t>(16);
				if (mesh_numbers.contains(key))
					return;

				const uint32_t vertex_count = data_header.get<uint32_t>(52);
				if (vertex_count == 0 || vertices.size % vertex_count != 0 || vertices.size / vertex_count < sizeof(XMFLOAT3))
					throw std::runtime_error("a mesh has an unknown format");

				Mesh mesh;
				mesh.vertex_hash = hash::hash(vertices.ptr, vertices.size);
				mesh.index_hash = hash::hash(indices.ptr, indices.size);
				mesh.vertex_stride = static_cast<uint32_t>(vertices.size / vertex_count);
				mesh.vertices.assign(vertices.ptr, vertices.ptr + vertices.size);
				mesh.indices.resize(indices.size / sizeof(uint16_t));
				memcpy(mesh.indices.data(), indices.ptr, mesh.indices.size() * sizeof(uint16_t));
				if (std::ranges::any_of(mesh.indices, [&](uint16_t index) { return index >= vertex_count; }))
					throw std::runtime_error("a mesh has an index that is too large");

				for (size_t offset = 0; offset + MeshPartLayout::Size <= parts.size; offset += MeshPartLayout::Size)
				{
					const size_t texture = size_t(parts.get<uint8_t>(offset + MeshPartLayout::Texture)) * 8;
					const MeshPart part = {
						.index_offset = parts.get<uint32_t>(offset + MeshPartLayout::IndexOffset),
						.index_count = parts.get<uint32_t>(offset + MeshPartLayout::IndexCount),
						.texture = texture + 8 <= textures.size ? textures.get<uint32_t>(texture) : 0,
						.reflects = (parts.get<uint8_t>(offset + MeshPartLayout::Flags) & MeshPartLayout::Flag_Reflects) != 0,
					};
					if (uint64_t(part.index_offset) + part.index_count > mesh.indices.size())
						throw std::runtime_error("a part of a mesh has too many indices");
					mesh.parts.push_back(part);
				}

				mesh_numbers[key] = static_cast<uint32_t>(level.meshes.size());
				level.meshes.push_back(std::move(mesh));
			}

			void read_scenery(const Data &scenery)
			{
				Data models, objects;
				for_each_chunk(scenery, [&](uint32_t id, const Data &data) {
					if (id == Chunk_SceneryModels)
						models = skip_filler(data);
					else if (id == Chunk_SceneryObjects)
						objects = skip_filler(data);
				});

				for (size_t offset = 0; offset + ObjectLayout::Size <= objects.size; offset += ObjectLayout::Size)
				{
					const size_t model = objects.get<uint16_t>(offset + ObjectLayout::Model) * ModelLayout::Size;
					if (model + ModelLayout::Size > models.size)
						continue;

					Object object = {};
					for (size_t i = 0; i < object.meshes.size(); i++)
						object.meshes[i] = find_mesh(models.get<uint32_t>(model + ModelLayout::Keys + i * sizeof(uint32_t)));
					if (std::ranges::all_of(object.meshes, [](uint32_t mesh) { return mesh == Object::NoMesh; }))
						continue;

					const std::string_view name(reinterpret_cast<const char *>(models.ptr + model + ModelLayout::Name), ModelLayout::NameSize);
					object.backdrop = name.starts_with("PAN_") || name.starts_with("SKYDOME");
					object.flags = objects.get<uint16_t>(offset + ObjectLayout::Flags);
					object.box_min = objects.get<XMFLOAT3>(offset + ObjectLayout::BoxMin);
					object.box_max = objects.get<XMFLOAT3>(offset + ObjectLayout::BoxMax);

					const XMFLOAT3 position = objects.get<XMFLOAT3>(offset + ObjectLayout::Position);
					for (size_t axis = 0; axis < 3; axis++)
					{
						for (size_t row = 0; row < 3; row++)
							object.world.m[row][axis] = objects.get<int16_t>(offset + ObjectLayout::Axes + (axis * 3 + row) * sizeof(int16_t)) / 8192.0f;
					}
					object.world.m[0][3] = position.x;
					object.world.m[1][3] = position.y;
					object.world.m[2][3] = position.z;
					object.world.m[3][3] = 1.0f;
					level.objects.push_back(object);
				}
			}

			void read_breakables(const Data &chunk)
			{
				const Data data = skip_filler(chunk);
				for (size_t offset = BreakableLayout::HeaderSize; offset + BreakableLayout::Size <= data.size; offset += BreakableLayout::Size)
				{
					breakables.push_back({
						.mesh = find_mesh(data.get<uint32_t>(offset + BreakableLayout::Key)),
						.position = data.get<XMFLOAT3>(offset + BreakableLayout::Position),
					});
				}
			}

			// the file doesn't say which object a breakable is, but both have exactly the same place
			void mark_breakables()
			{
				std::unordered_multimap<uint32_t, XMFLOAT3> places;
				for (const Breakable &breakable : breakables)
				{
					if (breakable.mesh != Object::NoMesh)
						places.emplace(breakable.mesh, breakable.position);
				}

				for (Object &object : level.objects)
				{
					object.breakable = std::ranges::any_of(object.meshes, [&](uint32_t mesh) {
						const auto [begin, end] = places.equal_range(mesh);
						return std::any_of(begin, end, [&](const auto &place) {
							constexpr float MaxDist = 0.1f;
							return std::abs(place.second.x - object.world.m[0][3]) < MaxDist &&
								std::abs(place.second.y - object.world.m[1][3]) < MaxDist &&
								std::abs(place.second.z - object.world.m[2][3]) < MaxDist;
						});
					});
				}
			}

			void read_texture_animation(const Data &chunk)
			{
				for_each_chunk(chunk, [&](uint32_t id, const Data &data) {
					if (id != Chunk_TextureAnimationFrames)
						return;
					for (size_t offset = 0; offset + 16 <= data.size; offset += 16)
						level.animated_textures.insert(data.get<uint32_t>(offset));
				});
			}

			// the offset is where the file has the chunk
			void read_textures(const Data &pack, uint64_t pack_offset)
			{
				Data infos, contents;
				for_each_chunk(pack, [&](uint32_t id, const Data &data) {
					if (id != Chunk_TextureHeaders && id != Chunk_TextureContents)
						return;
					for_each_chunk(data, [&](uint32_t inner_id, const Data &inner) {
						if (inner_id == Chunk_TextureInfos)
							infos = inner;
						else if (inner_id == Chunk_TextureData)
							contents = inner;
					});
				});
				if (infos.size == 0 || contents.size == 0)
					return;

				constexpr uint64_t Alignment = 128;
				const uint64_t start = (pack_offset + (contents.ptr - pack.ptr) + Alignment - 1) / Alignment * Alignment;
				const uint64_t end = pack_offset + (contents.ptr - pack.ptr) + contents.size;
				for (size_t offset = 0; offset + TextureLayout::Size <= infos.size; offset += TextureLayout::Size)
				{
					const Texture texture = {
						.offset = start + infos.get<uint32_t>(offset + TextureLayout::DataOffset),
						.palette_offset = start + infos.get<uint32_t>(offset + TextureLayout::PaletteOffset),
						.size = infos.get<uint32_t>(offset + TextureLayout::DataSize),
						.width = infos.get<uint16_t>(offset + TextureLayout::Width),
						.height = infos.get<uint16_t>(offset + TextureLayout::Height),
						.mip_count = infos.get<uint8_t>(offset + TextureLayout::MipCount),
						.format = infos.get<Texture::Format>(offset + TextureLayout::Format),
						.blend = infos.get<Texture::Blend>(offset + TextureLayout::Blend),
						.alpha_test = infos.get<uint8_t>(offset + TextureLayout::AlphaTest) == 1,
					};
					if (texture.offset + texture.size > end)
						throw std::runtime_error("a texture is larger than the chunk around it");
					// several parts of the track can bring the same texture
					level.textures.emplace(infos.get<uint32_t>(offset + TextureLayout::Name), texture);
				}
			}
		};
	}

	Level read(const std::string &path)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file)
			throw std::runtime_error("can't open the file");
		const uint64_t file_size = std::filesystem::file_size(path);

		// the objects refer to the meshes, which can come later in the file
		struct Chunk
		{
			uint32_t id;
			uint32_t size;
			uint64_t offset;
		};
		std::vector<Chunk> chunks;
		for (uint64_t offset = 0; offset + 8 <= file_size;)
		{
			uint32_t header[2];
			file.seekg(offset);
			if (!file.read(reinterpret_cast<char *>(header), sizeof(header)))
				throw std::runtime_error("can't read the file");
			offset += sizeof(header);
			if (header[1] > file_size - offset)
				throw std::runtime_error("a chunk is larger than the file");
			chunks.push_back({ .id = header[0], .size = header[1], .offset = offset });
			offset += header[1];
		}

		std::vector<uint8_t> buffer;
		const auto read_chunks = [&](uint32_t id, auto &&func) {
			for (const Chunk &chunk : chunks)
			{
				if (chunk.id != id)
					continue;
				buffer.resize(chunk.size);
				file.seekg(chunk.offset);
				if (!file.read(reinterpret_cast<char *>(buffer.data()), buffer.size()))
					throw std::runtime_error("can't read the file");
				func(Data{ buffer.data(), buffer.size() }, chunk.offset);
			}
		};

		Reader reader;
		read_chunks(Chunk_MeshList, [&](const Data &list, uint64_t) {
			for_each_chunk(list, [&](uint32_t id, const Data &data) {
				if (id == Chunk_Mesh)
					reader.read_mesh(data);
			});
		});
		read_chunks(Chunk_Scenery, [&](const Data &data, uint64_t) { reader.read_scenery(data); });
		read_chunks(Chunk_Breakables, [&](const Data &data, uint64_t) { reader.read_breakables(data); });
		read_chunks(Chunk_TextureAnimation, [&](const Data &data, uint64_t) { reader.read_texture_animation(data); });
		read_chunks(Chunk_TexturePack, [&](const Data &data, uint64_t offset) { reader.read_textures(data, offset); });
		reader.mark_breakables();
		return std::move(reader.level);
	}
}
