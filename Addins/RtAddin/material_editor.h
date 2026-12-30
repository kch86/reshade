#pragma once

#include <DirectXMath.h>
#include <reshade_api.hpp>

#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "materialdb.h"
#include "raytracing.h"

// overlay to look at the material of the objects in the scene, and to change their entries in the material db.
// nothing is recorded and no gpu work is done while it's closed
class MaterialEditor
{
public:
	// a draw as the material db sees it
	struct DrawInfo
	{
		mtrldb::DrawKey key;
		mtrldb::MaterialConstants constants;
		DirectX::XMFLOAT4 diffuse_range = {}; // not part of the hash of the constants
		uint32_t texture_width = 0;
		uint32_t texture_height = 0;
		bool blend = false;
		MaterialType type = {}; // after the blend state detection
	};

	static constexpr uint32_t NoDraw = 0;

	// draw_ui is only called while the tab is visible
	bool is_open() const { return m_open && m_frame - m_ui_frame <= 2; }

	// true while the keyboard is used for the ui
	bool is_typing() const { return is_open() && m_typing; }

	// returns an id for the draw that stays the same between frames
	uint32_t on_draw(const DrawInfo &info);

	// draw that should be highlighted in this frame
	uint32_t get_highlighted_draw() const;

	// (re)loads the shader
	void load(reshade::api::device *device);
	void free();

	struct Frame
	{
		reshade::api::command_list *cmd_list;
		std::span<const reshade::api::resource_view, 2> tlas; // see bvh_manager::Tlas. the same one twice if there is no glow
		DirectX::XMMATRIX inv_viewproj;
		DirectX::XMVECTOR view_pos;
		uint32_t width;
		uint32_t height;
		const std::vector<uint32_t> &instance_draws; // draw id of each instance in the tlas
	};
	// call once per traced frame. finds the draws under the mouse
	void update(const Frame &frame);

	void draw_ui(reshade::api::effect_runtime *runtime);

private:
	struct Draw
	{
		DrawInfo info;
		uint32_t last_frame;
	};

	void create_buffers();
	void start_pick(const Frame &frame, uint32_t x, uint32_t y);
	void read_pick();

	bool is_visible(const Draw &draw) const;
	void select(uint32_t draw);
	void draw_selection();
	void draw_new_entry(const Draw &draw);
	void draw_list();

	bool m_open = false;
	bool m_typing = false;
	uint32_t m_frame = 0;
	uint32_t m_ui_frame = 0; // last frame with an open ui

	std::vector<Draw> m_draws; // the id is the index + 1
	std::unordered_map<uint64_t, uint32_t> m_draw_ids;

	uint32_t m_selected = NoDraw;
	std::vector<uint32_t> m_picked; // draws under the mouse, from front to back
	bool m_only_without_entry = true;

	// for the new entry
	char m_name[64] = {};
	int m_type = 0;
	float m_metalness = 0.0f;
	std::optional<float> m_roughness;
	uint32_t m_fields = 0;
	std::string m_message;

	reshade::api::device *m_device = nullptr;
	reshade::api::pipeline_layout m_layout = {};
	reshade::api::pipeline m_pipeline = {};
	scopedresource m_hits;
	scopedresourceview m_hits_uav;
	scopedresource m_readback;

	bool m_clicked = false;
	uint32_t m_click_x = 0;
	uint32_t m_click_y = 0;
	bool m_pick_pending = false;
	uint32_t m_pick_frame = 0;
	std::vector<uint32_t> m_pick_instance_draws;
};
