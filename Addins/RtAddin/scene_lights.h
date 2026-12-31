#pragma once

#include <DirectXMath.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "brake_lights.h"
#include "bvh_manager.h"
#include "game_car.h"
#include "lightdb.h"
#include "Shaders/FogShared.h"
#include "Shaders/RtShared.h"

// all lights of the current frame. the lamps belong to geometry of the game
class SceneLights
{
public:
	// the part of the buffers that a draw uses
	struct Mesh
	{
		reshade::api::device *device;
		reshade::api::resource vb;
		reshade::api::resource ib;
		uint64_t vb_offset; // of the first vertex position, in bytes
		uint64_t ib_offset; // of the first index, in bytes
		uint64_t vb_size; // of the whole buffer, in bytes
		uint32_t vertex_stride;
		uint32_t index_stride;
		uint32_t index_count;
	};

	// adds the lights of a draw to this frame. get_mesh() is only called for draws that have lights
	template<typename GetMesh>
	void on_draw(const mtrldb::DrawKey &key, const DirectX::XMMATRIX &wvp, GetMesh &&get_mesh)
	{
		m_matches.clear();
		lightdb::find_lights(key, m_matches);
		if (!m_matches.empty())
			add_draw(key, wvp, get_mesh());
	}
	// same for 4 vertices in the space of the world that can be part of a neon tube. see light_placement::find_neon_tube
	template<typename GetVertex>
	void on_draw_quad(const mtrldb::DrawKey &key, GetVertex &&get_vertex)
	{
		m_matches.clear();
		lightdb::find_lights(key, m_matches);
		light_placement::NeonTube tube;
		if (!m_matches.empty() && light_placement::find_neon_tube(get_vertex, tube))
			add_neon_tube(tube);
	}
	// a red glow that the game draws in front of a lamp of a car
	void add_tail_glow(const light_placement::Vec3 &center) { m_tail_glows.push_back(center); }
	// call this once all draws of the frame are known, before the materials are used
	void find_braking_cars();
	// makes a red lamp brighter if its car brakes, or turns it off if it's a third brake light and the car doesn't. the
	// transform goes to the space of the world, and movement is how far the lamp moved since the last frame
	void apply_brakes(reshade::api::device *device, const BlasBuildDesc &geometry, const DirectX::XMMATRIX &world, float movement, Material &mtrl);
	// spheres around the lamps that got brighter or darker with the brakes in this frame, a: radius. first the ones at the sides of
	// the cars, then the ones in the middle. apply_brakes finds them
	const auto &get_switched_lamps() const { return m_switched_lamps; }
	void add_sun(const DirectX::XMFLOAT3 &direction, float intensity, float radius);
	// adds the lights of all draws. call this once all draws of the frame are known. the brightness scales all of them,
	// and white_luminance is what the shaders get as 1.
	// the car is the one of the player, or null if there is none
	void add_local_lights(const DirectX::XMMATRIX &viewproj, const DirectX::XMVECTOR &camera_pos, const game_car::Place *car, float brightness, float white_luminance);
	// adds the emissive meshes, either those that are lights everywhere or those that are only lights for the fog
	void add_mesh_lights(reshade::api::device *device, const std::vector<bvh_manager::MeshLight> &meshes, float brightness, bool only_fog);
	// call this after adding the lights for the path tracer. the ones that are added later only shine on the fog
	void end_surface_lights() { m_surface_light_count = static_cast<uint32_t>(m_lights.size()); }
	// removes all lights, but keeps the draws
	void remove_lights() { m_lights.clear(); m_mesh_lights.clear(); m_surface_light_count = 0; }
	// call this at the start of a frame
	void clear();
	void reload();
	// call this when the game loads another level. reads the places of its lamps from the file, see level_detection
	void set_level(const std::string &stream_file);
	// the lamps from the file. without them, only the ones that the game has drawn are lit
	void enable_level_lamps(bool enable) { m_use_level_lamps = enable; clear_persistent_lights(); }
	size_t get_level_lamp_count() const { return m_level_lamps.size(); }
	void free();

	// null if there are no lights
	reshade::api::resource_view upload(reshade::api::device *device);
	reshade::api::resource_view upload_mesh_lights(reshade::api::device *device);
	// a texture array with all profiles of the light db
	reshade::api::resource_view upload_profiles(reshade::api::command_list *cmd_list);
	const std::vector<RtLight> &get_lights() const { return m_lights; }
	// the first lights of the list are for the path tracer, see end_surface_lights
	uint32_t get_surface_light_count() const { return m_surface_light_count; }
	const std::vector<RtMeshLight> &get_mesh_lights() const { return m_mesh_lights; }

private:
	// a light in the space of its mesh
	struct Placement
	{
		light_placement::Vec3 pos;
		light_placement::Vec3 dir;
		light_placement::Vec3 axis;
		float half_length = 0.0f;
		float half_width = 0.0f;
		float disc_radius = 0.0f;

		// for car lamps
		light_placement::Vec3 glow_pos;
		float glow_radius = 0.0f;
	};
	using Placements = std::vector<Placement>;

	struct Draw
	{
		lightdb::LightDef light;
		const Placements *placements; // null if there is only the one below
		Placement placement;
		DirectX::XMMATRIX wvp;
		bool is_world = false; // the matrix only goes to the space of the world
	};

	// the lamps of the player's car. some cameras don't show the car, but its lamps are still on
	struct CarDraw
	{
		Draw draw;
		DirectX::XMFLOAT3 offset; // from the place of the car to the origin of the mesh, along the axes of the mesh
	};
	// remembers the lamps of the car if the game has drawn them in this frame. otherwise, it adds them to the
	// draws, where the car is now
	void update_car(const DirectX::XMMATRIX &viewproj, const game_car::Place &car);

	void add_draw(const mtrldb::DrawKey &key, const DirectX::XMMATRIX &wvp, const Mesh &mesh);
	void add_neon_tube(const light_placement::NeonTube &tube);
	// a sphere around a mesh and the area of its triangles, in the space of the mesh
	struct MeshBounds
	{
		light_placement::Vec3 center;
		float radius = 0.0f;
		float half_width = 0.0f; // along y, across a car
		float area = 0.0f;
	};
	// a red lamp of a car, to find the ones that were switched
	struct CarLamp
	{
		const MeshBounds *mesh;
		light_placement::Vec3 center;
		brake_lights::Lamp state;
	};
	void find_switched_lamp(const CarLamp &lamp, float movement, bool is_middle);

	struct PersistentLight
	{
		RtLight light;
		float pers_dist;
		float white_luminance; // that the light was divided by. the exposure can change while the lamp is out of view
	};
	// the game doesn't draw lamps that are out of view, but they still light what is in view. adds a light that stays until the
	// camera is farther away than its persistent distance
	void add_persistent_light(const RtLight &light, float pers_dist, float white_luminance);

	const MeshBounds &get_bounds(reshade::api::device *device, const BlasBuildDesc &geometry);
	static MeshBounds find_bounds(reshade::api::device *device, const BlasBuildDesc &geometry);

	static Placements find_placements(const lightdb::LightDef &light, const Mesh &mesh);
	template<typename GetVertex>
	static Placements find_placements(const lightdb::LightDef &light, const std::vector<uint32_t> &indices, GetVertex &&get_vertex);

	// a lamp from the files of the level
	struct LevelLamp
	{
		uint32_t light; // in m_level_lights
		Placement placement;
		DirectX::XMFLOAT4X4 world;
		DirectX::XMFLOAT3 pos; // of the light
	};
	void load_level_lamps();

	void clear_persistent_lights() { m_persistent_lights.clear(); m_car_draws.clear(); }

	std::string m_stream_file;
	std::vector<lightdb::LightDef> m_level_lights;
	std::vector<LevelLamp> m_level_lamps;
	bool m_use_level_lamps = true;

	std::vector<const lightdb::LightDef *> m_matches; // only used in on_draw
	std::vector<Draw> m_draws;
	std::vector<light_placement::Vec3> m_tail_glows;
	std::vector<brake_lights::BrakingCar> m_braking_cars;
	std::vector<CarLamp> m_car_lamps;
	std::vector<CarLamp> m_prev_car_lamps; // of the last frame
	DirectX::XMFLOAT4 m_switched_lamps[SWITCHED_LAMPS_COUNT] = {};
	std::vector<CarDraw> m_car_draws;
	std::vector<RtLight> m_lights;
	std::vector<PersistentLight> m_persistent_lights;
	std::unordered_map<uint64_t, Placements> m_placements; // by the contents of the mesh and how to place the lights
	std::vector<RtMeshLight> m_mesh_lights;
	uint32_t m_surface_light_count = 0;
	std::unordered_map<uint64_t, MeshBounds> m_mesh_bounds; // by the buffers of the mesh
	bvh_manager::FrameUploadBuffer m_buffer;
	bvh_manager::FrameUploadBuffer m_mesh_buffer;
	scopedresource m_profiles;
	scopedresourceview m_profiles_srv;
	uint32_t m_profiles_version = 0; // of the light db that they are from
};
