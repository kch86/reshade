#include "level_lamps.h"
#include "hash.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unordered_map>

namespace level_lamps
{
	namespace
	{
		using light_placement::Vec3;

		// the file is a list of chunks: id, size of the data, data. chunks with the highest bit in their id have more chunks inside
		enum ChunkId : uint32_t
		{
			Chunk_Scenery = 0x80034100, // the objects of one part of the track
			Chunk_SceneryModels = 0x00034102,
			Chunk_SceneryObjects = 0x00034103,

			Chunk_MeshList = 0x80134000,
			Chunk_Mesh = 0x80134010,
			Chunk_MeshHeader = 0x00134011,
			Chunk_MeshTextures = 0x00134012,
			Chunk_MeshData = 0x80134100,
			Chunk_MeshDataHeader = 0x00134900,
			Chunk_MeshVertices = 0x00134b01,
			Chunk_MeshParts = 0x00134b02,
			Chunk_MeshIndices = 0x00134b03,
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
		struct Model
		{
			static constexpr size_t Size = 68;
			static constexpr size_t Keys = 32; // of its meshes, from near to far. 0 if there are fewer
			static constexpr size_t KeyCount = 3;
		};
		struct Object
		{
			static constexpr size_t Size = 64;
			static constexpr size_t Model = 24;
			static constexpr size_t Flags = 26;
			static constexpr size_t Position = 32;
			static constexpr size_t Axes = 44; // fixed point

			// barriers of races, signs of shops and a few lamps have this flag. the game only shows them at times
			static constexpr uint16_t Flag_Optional = 0x10;
		};
		struct MeshPart
		{
			static constexpr size_t Size = 60;
			static constexpr size_t IndexCount = 12;
			static constexpr size_t Texture = 28; // number in the list of textures
			static constexpr size_t IndexOffset = 52;
		};

		struct Reader
		{
			std::vector<Lamp> lamps;
			// from the key of a mesh to its lamps, there can be more than one. meshes without lamps aren't in here
			std::unordered_map<uint32_t, std::vector<size_t>> mesh_lamps;

			void read_mesh(const Data &mesh)
			{
				Data header, textures, data_header, vertices, parts, indices;
				for_each_chunk(mesh, [&](uint32_t id, const Data &data) {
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

				const uint32_t mesh_key = header.get<uint32_t>(16);
				// several parts of the track can bring the same mesh
				if (mesh_lamps.contains(mesh_key))
					return;

				// the game puts exactly this data into its buffers, so it has the same hashes as the draws
				mtrldb::DrawKey key;
				key.vb = hash::hash(vertices.ptr, vertices.size);
				key.ib = hash::hash(indices.ptr, indices.size);

				for (size_t part = 0; part + MeshPart::Size <= parts.size; part += MeshPart::Size)
				{
					key.index_offset = parts.get<uint32_t>(part + MeshPart::IndexOffset);
					key.index_count = parts.get<uint32_t>(part + MeshPart::IndexCount);
					const size_t texture = size_t(parts.get<uint8_t>(part + MeshPart::Texture)) * 8;
					const uint32_t texture_name = texture + 8 <= textures.size ? textures.get<uint32_t>(texture) : 0;

					std::vector<const lightdb::LightDef *> lights;
					lightdb::find_level_lights(key, texture_name, lights);
					if (lights.empty())
						continue;

					const uint32_t vertex_count = data_header.get<uint32_t>(52);
					if (vertex_count == 0 || vertices.size % vertex_count != 0)
						throw std::runtime_error("a mesh has an unknown format");
					const size_t stride = vertices.size / vertex_count;

					Lamp lamp;
					for (uint32_t i = 0; i < key.index_count; i++)
					{
						const uint16_t index = indices.get<uint16_t>((size_t(key.index_offset) + i) * sizeof(uint16_t));
						lamp.indices.push_back(i);
						lamp.vertices.push_back(vertices.get<Vec3>(index * stride));
					}
					for (const lightdb::LightDef *light : lights)
					{
						lamp.light = *light;
						mesh_lamps[mesh_key].push_back(lamps.size());
						lamps.push_back(lamp);
					}
				}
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

				for (size_t object = 0; object + Object::Size <= objects.size; object += Object::Size)
				{
					const size_t model = objects.get<uint16_t>(object + Object::Model) * Model::Size;
					if (model + Model::Size > models.size || (objects.get<uint16_t>(object + Object::Flags) & Object::Flag_Optional) != 0)
						continue;

					// the far versions of a lamp have the light at the same place
					for (size_t i = 0; i < Model::KeyCount; i++)
					{
						const auto found = mesh_lamps.find(models.get<uint32_t>(model + Model::Keys + i * sizeof(uint32_t)));
						if (found == mesh_lamps.end())
							continue;

						const Vec3 pos = objects.get<Vec3>(object + Object::Position);
						DirectX::XMFLOAT4X4 world = {};
						for (size_t axis = 0; axis < 3; axis++)
						{
							for (size_t row = 0; row < 3; row++)
								world.m[row][axis] = objects.get<int16_t>(object + Object::Axes + (axis * 3 + row) * sizeof(int16_t)) / 8192.0f;
						}
						world.m[0][3] = pos.x;
						world.m[1][3] = pos.y;
						world.m[2][3] = pos.z;
						world.m[3][3] = 1.0f;
						for (size_t lamp : found->second)
							lamps[lamp].worlds.push_back(world);
						break;
					}
				}
			}
		};
	}

	std::vector<Lamp> read(const std::string &path)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file)
			throw std::runtime_error("can't open the file");
		const uint64_t file_size = std::filesystem::file_size(path);

		// half of the file are textures and others that aren't needed, so only read the headers of those
		struct Range
		{
			uint64_t offset;
			uint32_t size;
		};
		std::vector<Range> mesh_lists, sceneries;
		for (uint64_t offset = 0; offset + 8 <= file_size;)
		{
			uint32_t header[2];
			file.seekg(offset);
			if (!file.read(reinterpret_cast<char *>(header), sizeof(header)))
				throw std::runtime_error("can't read the file");
			offset += sizeof(header);
			if (header[1] > file_size - offset)
				throw std::runtime_error("a chunk is larger than the file");
			if (header[0] == Chunk_MeshList)
				mesh_lists.push_back({ offset, header[1] });
			else if (header[0] == Chunk_Scenery)
				sceneries.push_back({ offset, header[1] });
			offset += header[1];
		}

		std::vector<uint8_t> buffer;
		const auto read_range = [&](const Range &range) {
			buffer.resize(range.size);
			file.seekg(range.offset);
			if (!file.read(reinterpret_cast<char *>(buffer.data()), buffer.size()))
				throw std::runtime_error("can't read the file");
			return Data{ buffer.data(), buffer.size() };
		};

		Reader reader;
		for (const Range &range : mesh_lists)
		{
			for_each_chunk(read_range(range), [&](uint32_t id, const Data &data) {
				if (id == Chunk_Mesh)
					reader.read_mesh(data);
			});
		}
		for (const Range &range : sceneries)
			reader.read_scenery(read_range(range));

		std::erase_if(reader.lamps, [](const Lamp &lamp) { return lamp.worlds.empty(); });
		return std::move(reader.lamps);
	}
}
