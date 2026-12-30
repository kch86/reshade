#include <imgui/imgui.h> // has to come before reshade.hpp
#include <reshade.hpp>
#include "material_editor.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <utility>

#include "Shaders/PickShared.h"
#include "game_material_table.h"
#include "hash.h"

using namespace reshade::api;
using namespace DirectX;

static constexpr uint32_t s_hits_size = (1 + PICK_MAX_HITS) * sizeof(uint32_t);

// the gpu is at most two traced frames behind, see timing::flush
static constexpr uint32_t s_readback_delay = 3;

static const char *get_type_name(MaterialType type)
{
	for (const auto &[name, value] : mtrldb::get_material_types())
	{
		if (value == type)
			return name;
	}
	return "unknown";
}

// the roughness comes from the game while the checkbox is off
static bool draw_roughness(const char *label, std::optional<float> &roughness)
{
	ImGui::PushID(label);

	bool fixed = roughness.has_value();
	bool changed = ImGui::Checkbox("##fixed", &fixed);
	if (changed)
		roughness = fixed ? std::optional<float>(0.5f) : std::nullopt;

	ImGui::SameLine();
	ImGui::BeginDisabled(!fixed);
	float value = roughness.value_or(0.0f);
	if (ImGui::SliderFloat(label, &value, 0.0f, 1.0f, fixed ? "%.2f" : "from the game", ImGuiSliderFlags_AlwaysClamp))
	{
		roughness = value;
		changed = true;
	}
	ImGui::EndDisabled();

	ImGui::PopID();
	return changed;
}

static bool draw_type_combo(const char *label, int &index)
{
	const auto &types = mtrldb::get_material_types();

	bool changed = false;
	if (ImGui::BeginCombo(label, types[index].first))
	{
		for (int i = 0; i < static_cast<int>(types.size()); i++)
		{
			if (ImGui::Selectable(types[i].first, i == index) && i != index)
			{
				index = i;
				changed = true;
			}
		}
		ImGui::EndCombo();
	}
	return changed;
}

static std::string get_label(const MaterialEditor::DrawInfo &info)
{
	const mtrldb::MaterialDef *material = mtrldb::find_material(info.key);

	// where the type comes from
	const char *source = "auto";
	if (material)
		source = material->glass_from_blend && info.blend ? "db, blend" : "db";

	char label[192];
	snprintf(label, sizeof(label), "[%s] %s%s%s, %u triangles, texture %ux%u",
		source, get_type_name(info.type), material ? ", " : "", material ? material->name.c_str() : "",
		info.key.index_count / 3, info.texture_width, info.texture_height);
	return label;
}

static int get_type_index(MaterialType type)
{
	const auto &types = mtrldb::get_material_types();
	for (int i = 0; i < static_cast<int>(types.size()); i++)
	{
		if (types[i].second == type)
			return i;
	}
	return 0;
}

// fields that are known for the draw
static uint32_t get_available_fields(const mtrldb::DrawKey &key)
{
	uint32_t fields = 0;
	if (key.vs != 0)
		fields |= mtrldb::MatchField_vs;
	if (key.ps != 0)
		fields |= mtrldb::MatchField_ps;
	if (key.constants != 0)
		fields |= mtrldb::MatchField_constants;
	if (key.vb != 0 && key.ib != 0)
		fields |= mtrldb::MatchField_vb | mtrldb::MatchField_ib | mtrldb::MatchField_index_range;
	if (key.texture != 0)
		fields |= mtrldb::MatchField_texture;
	return fields;
}

// " (name)" if the shader has one in the material db
static std::string get_shader_suffix(uint64_t hash)
{
	const std::string name = mtrldb::get_shader_name(hash);
	return name.empty() ? name : " (" + name + ")";
}

static std::string get_fields_text(uint32_t fields, const mtrldb::DrawKey &key)
{
	static constexpr std::pair<mtrldb::MatchField, const char *> names[] = {
		{ mtrldb::MatchField_index_range, "index range" },
		{ mtrldb::MatchField_texture, "texture" },
		{ mtrldb::MatchField_vb, "vb" },
		{ mtrldb::MatchField_ib, "ib" },
		{ mtrldb::MatchField_constants, "constants" },
		{ mtrldb::MatchField_ps, "ps" },
		{ mtrldb::MatchField_vs, "vs" },
	};

	std::string text;
	for (const auto &[field, name] : names)
	{
		if ((fields & field) != 0)
			text += (text.empty() ? "" : ", ") + std::string(name);
		if ((fields & field) != 0 && field == mtrldb::MatchField_vs)
			text += get_shader_suffix(key.vs);
		if ((fields & field) != 0 && field == mtrldb::MatchField_ps)
			text += get_shader_suffix(key.ps);
	}
	return text;
}

uint32_t MaterialEditor::on_draw(const DrawInfo &info)
{
	// blended and opaque parts can get different types from the same entry
	// the texture is left out, because animated ones would get a new id for every image
	const uint64_t id_data[] = {
		info.key.vs, info.key.ps, info.key.vb, info.key.ib, info.key.constants,
		(uint64_t(info.key.index_offset) << 32) | info.key.index_count, info.blend
	};

	const auto [iter, is_new] = m_draw_ids.try_emplace(hash::hash(id_data, sizeof(id_data)), static_cast<uint32_t>(m_draws.size()) + 1);
	if (is_new)
		m_draws.emplace_back();

	m_draws[iter->second - 1] = { .info = info, .last_frame = m_frame };
	return iter->second;
}

bool MaterialEditor::is_visible(const Draw &draw) const
{
	// a bit of slack, or things that blink would jump around in the list
	return draw.last_frame + 60 >= m_frame;
}

uint32_t MaterialEditor::get_highlighted_draw() const
{
	// blink, so that the material can be seen too
	return is_open() && (m_frame / 15) % 2 == 0 ? m_selected : NoDraw;
}

void MaterialEditor::load(device *device)
{
	m_device = device;

	std::ifstream file("Shaders/Pick.cso", std::ios::binary);
	const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

	shader_desc shader = {
		.code = code.data(),
		.code_size = code.size(),
	};
	pipeline_subobject objects[] = {
		{
			.type = pipeline_subobject_type::compute_shader,
			.count = 1,
			.data = &shader,
		}
	};

	pipeline_layout_param params[] = {
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 2, .visibility = shader_stage::compute, .type = descriptor_type::acceleration_structure }),
		pipeline_layout_param(descriptor_range{ .binding = 0, .count = 1, .visibility = shader_stage::compute, .type = descriptor_type::unordered_access_view }),
		pipeline_layout_param(constant_range{ .binding = 0, .count = sizeof(PickConstants) / sizeof(int), .visibility = shader_stage::compute }),
	};

	pipeline_layout new_layout;
	pipeline new_pipeline;
	ThrowIfFailed(device->create_pipeline_layout(ARRAYSIZE(params), params, &new_layout));
	ThrowIfFailed(device->create_pipeline(new_layout, ARRAYSIZE(objects), objects, &new_pipeline));

	if (m_layout.handle)
	{
		device->destroy_pipeline_layout(m_layout);
		device->destroy_pipeline(m_pipeline);
	}

	m_layout = new_layout;
	m_pipeline = new_pipeline;
}

void MaterialEditor::free()
{
	m_hits_uav.free();
	m_hits.free();
	m_readback.free();
	m_pick_pending = false;
}

void MaterialEditor::create_buffers()
{
	resource hits, readback;
	ThrowIfFailed(m_device->create_resource(
		resource_desc(s_hits_size, memory_heap::gpu_only, resource_usage::unordered_access | resource_usage::copy_source),
		nullptr, resource_usage::unordered_access, &hits));
	m_hits = scopedresource(m_device, hits);

	resource_view uav;
	ThrowIfFailed(m_device->create_resource_view(
		hits, resource_usage::unordered_access, resource_view_desc(format::r32_uint, 0, s_hits_size / sizeof(uint32_t)), &uav));
	m_hits_uav = scopedresourceview(m_device, uav);

	ThrowIfFailed(m_device->create_resource(
		resource_desc(s_hits_size, memory_heap::gpu_to_cpu, resource_usage::copy_dest),
		nullptr, resource_usage::copy_dest, &readback));
	m_readback = scopedresource(m_device, readback);
}

void MaterialEditor::start_pick(const Frame &frame, uint32_t x, uint32_t y)
{
	if (m_hits.handle().handle == 0)
		create_buffers();

	PickConstants cb = {};
	cb.invViewProj = frame.inv_viewproj;
	cb.viewPos = frame.view_pos;
	cb.pixel = { x, y };
	cb.size = { frame.width, frame.height };

	const resource_view uav = m_hits_uav.handle();
	const descriptor_set_update updates[] = {
		{
			.count = static_cast<uint32_t>(frame.tlas.size()),
			.type = descriptor_type::acceleration_structure,
			.descriptors = frame.tlas.data(),
		},
		{
			.count = 1,
			.type = descriptor_type::unordered_access_view,
			.descriptors = &uav,
		},
	};

	frame.cmd_list->bind_pipeline_layout(pipeline_stage::compute_shader, m_layout);
	frame.cmd_list->bind_pipeline(pipeline_stage::compute_shader, m_pipeline);
	for (uint32_t i = 0; i < ARRAYSIZE(updates); i++)
		frame.cmd_list->push_descriptors(shader_stage::compute, m_layout, i, updates[i]);
	frame.cmd_list->push_constants(shader_stage::compute, m_layout, ARRAYSIZE(updates), 0, sizeof(cb) / sizeof(int), &cb);
	frame.cmd_list->dispatch(1, 1, 1);

	frame.cmd_list->barrier(m_hits.handle(), resource_usage::unordered_access, resource_usage::copy_source);
	frame.cmd_list->copy_buffer_region(m_hits.handle(), 0, m_readback.handle(), 0, s_hits_size);
	frame.cmd_list->barrier(m_hits.handle(), resource_usage::copy_source, resource_usage::unordered_access);

	// the instance ids are only valid for this frame
	m_pick_instance_draws = frame.instance_draws;
	m_pick_frame = m_frame;
	m_pick_pending = true;
}

void MaterialEditor::read_pick()
{
	m_pick_pending = false;

	uint32_t hits[1 + PICK_MAX_HITS] = {};
	void *data = nullptr;
	if (!m_device->map_buffer_region(m_readback.handle(), 0, s_hits_size, map_access::read_only, &data))
		return;
	memcpy(hits, data, sizeof(hits));
	m_device->unmap_buffer_region(m_readback.handle());

	m_picked.clear();
	for (uint32_t i = 0; i < hits[0] && i < PICK_MAX_HITS; i++)
	{
		const uint32_t instance = hits[1 + i];
		const uint32_t draw = instance < m_pick_instance_draws.size() ? m_pick_instance_draws[instance] : NoDraw;

		// the draws of the first frame after opening the editor don't have an id yet
		if (draw != NoDraw && std::find(m_picked.begin(), m_picked.end(), draw) == m_picked.end())
			m_picked.push_back(draw);
	}

	select(m_picked.empty() ? NoDraw : m_picked[0]);
}

void MaterialEditor::update(const Frame &frame)
{
	m_frame++;

	if (m_pick_pending)
	{
		if (m_frame - m_pick_frame >= s_readback_delay)
			read_pick();
	}
	else if (m_clicked && m_click_x < frame.width && m_click_y < frame.height)
	{
		start_pick(frame, m_click_x, m_click_y);
	}
	m_clicked = false;
}

void MaterialEditor::select(uint32_t draw)
{
	m_selected = draw;
	m_message.clear();
	if (draw == NoDraw)
		return;

	const DrawInfo &info = m_draws[draw - 1].info;
	m_name[0] = '\0';
	m_type = get_type_index(info.type);
	m_metalness = 0.0f;
	m_roughness.reset();

	// the constants cover the same part on every car. everything else doesn't have them
	m_fields = info.key.constants != 0
		? mtrldb::MatchField_constants
		: get_available_fields(info.key) & (mtrldb::MatchField_vb | mtrldb::MatchField_ib | mtrldb::MatchField_index_range);
}

void MaterialEditor::draw_ui(effect_runtime *runtime)
{
	m_open = true;
	m_ui_frame = m_frame;

	m_typing = ImGui::GetIO().WantTextInput;

	// clicks on the overlay itself don't count
	if (runtime->is_mouse_button_pressed(1) && !ImGui::GetIO().WantCaptureMouse)
	{
		runtime->get_mouse_cursor_position(&m_click_x, &m_click_y);
		m_clicked = true;
	}

	ImGui::Text("Right click an object to select it");

	const bool unsaved = mtrldb::has_unsaved_changes();
	ImGui::BeginDisabled(!unsaved);
	if (ImGui::Button("Save"))
		m_message = mtrldb::save_db();
	ImGui::EndDisabled();
	ImGui::SameLine();
	if (ImGui::Button(unsaved ? "Discard Changes" : "Reload File"))
		m_message = mtrldb::reload_db() ? "" : "can't load the file, see the log";
	if (unsaved)
	{
		ImGui::SameLine();
		ImGui::Text("unsaved changes");
	}
	if (!m_message.empty())
		ImGui::TextWrapped("%s", m_message.c_str());

	if (m_picked.size() > 1)
	{
		ImGui::Text("Under the mouse, from front to back:");
		for (size_t i = 0; i < m_picked.size(); i++)
		{
			const std::string label = get_label(m_draws[m_picked[i] - 1].info) + "##picked" + std::to_string(i);
			if (ImGui::Selectable(label.c_str(), m_picked[i] == m_selected))
				select(m_picked[i]);
		}
	}

	if (m_selected != NoDraw)
		draw_selection();

	draw_list();
}

void MaterialEditor::draw_selection()
{
	const Draw draw = m_draws[m_selected - 1];
	const DrawInfo &info = draw.info;

	ImGui::Separator();
	ImGui::Text("type: %s%s", get_type_name(info.type), info.blend ? ", blended" : "");
	ImGui::Text("%u triangles, texture %ux%u", info.key.index_count / 3, info.texture_width, info.texture_height);

	if (info.key.constants != 0)
	{
		const game_material_table::Material *game_material = game_material_table::find_material(info.constants);
		ImGui::Text("game material: %s", game_material ? game_material->names[0].c_str() : "unknown");
		if (game_material && game_material->names.size() > 1)
		{
			ImGui::SameLine();
			ImGui::Text("(or %u others)", uint32_t(game_material->names.size() - 1));
			if (ImGui::IsItemHovered())
			{
				// the game has the same values for all of them
				std::string text;
				for (const std::string &name : game_material->names)
					text += name + "\n";
				ImGui::SetTooltip("%s", text.c_str());
			}
		}
	}

	if (ImGui::TreeNode("Hashes"))
	{
		ImGui::Text("vs %llu%s", info.key.vs, get_shader_suffix(info.key.vs).c_str());
		ImGui::Text("ps %llu%s", info.key.ps, get_shader_suffix(info.key.ps).c_str());
		ImGui::Text("vb %llu", info.key.vb);
		ImGui::Text("ib %llu", info.key.ib);
		ImGui::Text("index offset %u, count %u", info.key.index_offset, info.key.index_count);
		ImGui::Text("texture %llu", info.key.texture);
		ImGui::Text("constants %llu", info.key.constants);
		ImGui::TreePop();
	}
	if (info.key.constants != 0 && ImGui::TreeNode("Material Constants"))
	{
		static constexpr const char *names[] = { "diffuse", "specular", "specular power", "env power", "min spec" };
		static_assert(ARRAYSIZE(names) == ARRAYSIZE(info.constants.values));
		for (int i = 0; i < ARRAYSIZE(names); i++)
		{
			const float *v = info.constants.values[i];
			ImGui::Text("%s: %.3f %.3f %.3f %.3f", names[i], v[0], v[1], v[2], v[3]);
		}
		const DirectX::XMFLOAT4 &range = info.diffuse_range;
		ImGui::Text("diffuse range (not in the hash): %.3f %.3f %.3f %.3f", range.x, range.y, range.z, range.w);
		ImGui::TreePop();
	}

	if (const mtrldb::MaterialDef *material = mtrldb::find_material(info.key))
	{
		const size_t index = material - mtrldb::get_materials().data();

		uint32_t fields = 0;
		for (const mtrldb::Match &match : material->matches)
		{
			// the matches are tried in this order too
			if (match.matches(info.key))
				fields = std::max(fields, match.fields);
		}
		ImGui::Text("entry: %s (by %s)", material->name.c_str(), get_fields_text(fields, info.key).c_str());

		// everything else that uses the entry changes too
		mtrldb::MaterialDef edited = *material;
		int type = get_type_index(edited.type);
		bool changed = draw_type_combo("Entry Type", type);
		edited.type = mtrldb::get_material_types()[type].second;
		changed |= ImGui::Checkbox("Glass From Blend", &edited.glass_from_blend);
		changed |= ImGui::SliderFloat("Entry Metalness", &edited.metalness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		changed |= draw_roughness("Entry Roughness", edited.roughness);
		changed |= ImGui::SliderFloat("Entry Coat Roughness", &edited.coat_roughness, 0.0f, 1.0f, edited.coat_roughness > 0.0f ? "%.2f" : "no clear coat", ImGuiSliderFlags_AlwaysClamp);
		changed |= ImGui::SliderFloat("Entry Paint Coat Roughness", &edited.paint_coat_roughness, 0.0f, 1.0f, edited.paint_coat_roughness > 0.0f ? "%.3f" : "not from the game", ImGuiSliderFlags_AlwaysClamp);
		changed |= ImGui::Checkbox("Detect Metal", &edited.detect_metal);
		if (edited.type == Material_Emissive || edited.type == Material_Standard_Additive)
			changed |= ImGui::DragFloat("Entry Emission", &edited.emission, 0.02f, 0.0f, 1000.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (edited.type == Material_Emissive)
		{
			changed |= ImGui::DragFloat("Entry Cast Light", &edited.cast_light, 0.5f, 0.0f, 10000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
			changed |= ImGui::DragFloat("Entry Brake Light", &edited.brake_light, 0.02f, 0.0f, 100.0f, edited.brake_light > 0.0f ? "%.2f" : "not a brake light", ImGuiSliderFlags_AlwaysClamp);
		}
		if (edited.type == Material_Rain)
			changed |= ImGui::SliderFloat("Entry Opacity", &edited.opacity, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (edited.type == Material_Standard)
		{
			// scales on top of the texture, only used while driving
			changed |= ImGui::SliderFloat("Entry Dry Roughness", &edited.dry_roughness, 0.0f, 4.0f, "x%.2f", ImGuiSliderFlags_AlwaysClamp);
			changed |= ImGui::SliderFloat("Entry Wet Roughness", &edited.wet_roughness, 0.0f, 4.0f, "x%.2f", ImGuiSliderFlags_AlwaysClamp);
			changed |= ImGui::SliderFloat("Entry Wet Color", &edited.wet_color, 0.0f, 1.0f, edited.wet_color < 1.0f ? "%.2f" : "same as dry", ImGuiSliderFlags_AlwaysClamp);
		}
		if (changed)
			m_message = mtrldb::set_material(index, edited);
		else if (ImGui::Button("Remove Entry"))
			mtrldb::remove_material(index);
	}
	else
	{
		ImGui::Text("entry: none");
	}

	draw_new_entry(draw);
}

void MaterialEditor::draw_new_entry(const Draw &draw)
{
	if (!ImGui::TreeNodeEx("New Entry", ImGuiTreeNodeFlags_DefaultOpen))
		return;

	const mtrldb::DrawKey &key = draw.info.key;

	ImGui::InputText("Name", m_name, sizeof(m_name));
	draw_type_combo("Type", m_type);
	ImGui::SliderFloat("Metalness", &m_metalness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	draw_roughness("Roughness", m_roughness);

	ImGui::Text("Match On");
	const uint32_t available = get_available_fields(key);
	auto field_checkbox = [&](const char *label, uint32_t fields, bool enabled = true) {
		ImGui::BeginDisabled(!enabled || (available & fields) != fields);
		bool checked = (m_fields & fields) == fields;
		if (ImGui::Checkbox(label, &checked))
			m_fields = checked ? m_fields | fields : m_fields & ~fields;
		ImGui::EndDisabled();
	};
	field_checkbox("Material Constants", mtrldb::MatchField_constants);
	field_checkbox("Mesh", mtrldb::MatchField_vb | mtrldb::MatchField_ib);
	// the range needs to know the buffer
	const bool has_mesh = (m_fields & mtrldb::MatchField_ib) != 0;
	if (!has_mesh)
		m_fields &= ~mtrldb::MatchField_index_range;
	field_checkbox("Only This Part Of The Mesh", mtrldb::MatchField_index_range, has_mesh);
	field_checkbox("Texture", mtrldb::MatchField_texture);
	field_checkbox(("Vertex Shader" + get_shader_suffix(key.vs) + "###vs").c_str(), mtrldb::MatchField_vs);
	field_checkbox(("Pixel Shader" + get_shader_suffix(key.ps) + "###ps").c_str(), mtrldb::MatchField_ps);

	const mtrldb::Match match = { .key = key, .fields = m_fields };
	uint32_t count = 0;
	if (m_fields != 0)
	{
		for (const Draw &other : m_draws)
			count += is_visible(other) && match.matches(other.info.key);
	}
	ImGui::Text("matches %u draws on screen", count);

	ImGui::BeginDisabled(m_fields == 0 || m_name[0] == '\0');
	if (ImGui::Button("Add Entry"))
	{
		mtrldb::MaterialDef material;
		material.name = m_name;
		material.type = mtrldb::get_material_types()[m_type].second;
		material.metalness = m_metalness;
		material.roughness = m_roughness;
		material.matches.push_back(match);
		m_message = mtrldb::set_material(mtrldb::get_materials().size(), material);
	}
	ImGui::EndDisabled();

	ImGui::TreePop();
}

void MaterialEditor::draw_list()
{
	ImGui::Separator();

	uint32_t visible = 0;
	uint32_t without_entry = 0;
	for (const Draw &draw : m_draws)
	{
		if (is_visible(draw))
		{
			visible++;
			without_entry += mtrldb::find_material(draw.info.key) == nullptr;
		}
	}
	ImGui::Text("%u draws on screen, %u without an entry", visible, without_entry);
	ImGui::Checkbox("Only Without An Entry", &m_only_without_entry);

	if (ImGui::BeginChild("draws", ImVec2(0.0f, 300.0f), true, 0))
	{
		// the ones without an entry come first
		for (const bool with_entry : { false, true })
		{
			if (with_entry && m_only_without_entry)
				break;

			for (uint32_t i = 0; i < m_draws.size(); i++)
			{
				const Draw &draw = m_draws[i];
				if (!is_visible(draw) || (mtrldb::find_material(draw.info.key) != nullptr) != with_entry)
					continue;

				const std::string label = get_label(draw.info) + "##draw" + std::to_string(i);
				if (ImGui::Selectable(label.c_str(), m_selected == i + 1))
				{
					m_picked.clear();
					select(i + 1);
				}
			}
		}
	}
	ImGui::EndChild();
}
