#include "level_lamps.h"
#include "level_file.h"

#include <cstring>

namespace level_lamps
{
	using level_file::Object;
	using light_placement::Vec3;

	std::vector<Lamp> find(std::istream &file)
	{
		const level_file::Level level = level_file::read(file);
		std::vector<Lamp> lamps;
		// the lamps of each mesh, there can be more than one
		std::vector<std::vector<size_t>> mesh_lamps(level.meshes.size());
		std::vector<const lightdb::LightDef *> lights;
		for (size_t i = 0; i < level.meshes.size(); i++)
		{
			const level_file::Mesh &mesh = level.meshes[i];
			for (const level_file::MeshPart &part : mesh.parts)
			{
				mtrldb::DrawKey key;
				key.vb = mesh.vertex_hash;
				key.ib = mesh.index_hash;
				key.index_offset = part.index_offset;
				key.index_count = part.index_count;
				lights.clear();
				lightdb::find_level_lights(key, part.texture, lights);
				if (lights.empty())
					continue;

				const level_file::MeshData data = level_file::read_mesh(file, mesh);
				Lamp lamp;
				for (uint32_t index = 0; index < part.index_count; index++)
				{
					Vec3 pos;
					memcpy(&pos, &data.vertices[size_t(data.indices[part.index_offset + index]) * mesh.vertex_stride], sizeof(pos));
					lamp.indices.push_back(index);
					lamp.vertices.push_back(pos);
				}
				for (const lightdb::LightDef *light : lights)
				{
					lamp.light = *light;
					mesh_lamps[i].push_back(lamps.size());
					lamps.push_back(lamp);
				}
			}
		}

		for (const Object &object : level.objects)
		{
			if ((object.flags & Object::Flag_Optional) != 0)
				continue;

			// the far versions of a lamp have the light at the same place
			for (uint32_t mesh : object.meshes)
			{
				if (mesh == Object::NoMesh || mesh_lamps[mesh].empty())
					continue;
				for (size_t lamp : mesh_lamps[mesh])
					lamps[lamp].worlds.push_back(object.world);
				break;
			}
		}

		std::erase_if(lamps, [](const Lamp &lamp) { return lamp.worlds.empty(); });
		return lamps;
	}
}
