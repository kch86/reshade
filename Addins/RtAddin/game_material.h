#pragma once

#include <algorithm>
#include <cmath>

// works out pbr values from the material constants of the game's car shader
namespace game_material
{
	// the parts of the constants that say something about the kind of material
	struct Constants
	{
		float diffuse[3]; // where the surface faces the camera
		float strength; // of the reflections where the surface faces the camera, the shader keeps it in the alpha of diffuse
		float specular[3];
		float specular_power;
		float env_power;
	};

	struct Metal
	{
		bool is_metal = false;
		float roughness = 0.0f;
		float coat_roughness = 0.0f; // 0 if there is no clear coat
	};

	// from the exponent of the highlight, larger is sharper. this is a conversion by look: the exponent is a contrast curve on
	// light that is blurred already, not that of a blinn-phong lobe, which would give (2 / (n + 2))^0.25
	inline float get_roughness(float specular_power)
	{
		return 2.0f / (std::max(specular_power, 0.0f) + 2.0f);
	}

	// the game reflects its environment map equally sharp on everything. this exponent fades it by the viewing angle, and it is
	// high on parts that look polished, so use it for how smooth the top layer is
	inline float get_coat_roughness(float env_power)
	{
		const float s = std::clamp(1.0f - env_power, 0.0f, 1.0f);
		return std::max(s * s, 0.05f);
	}

	// metals have a white highlight at full brightness, and unlike most paints they don't lose it where they face the camera.
	// this isn't enough to tell them from all paints, so only ask for parts that can't be paint
	inline Metal find_metal(const Constants &c)
	{
		const float min_specular = std::min({ c.specular[0], c.specular[1], c.specular[2] });
		if (min_specular < 0.9f || c.strength < 0.8f || c.env_power < 0.8f)
			return {};

		Metal metal = { .is_metal = true, .roughness = get_roughness(c.specular_power), .coat_roughness = get_coat_roughness(c.env_power) };
		if (std::max({ c.diffuse[0], c.diffuse[1], c.diffuse[2] }) < 0.05f)
		{
			// nothing but reflections, so this is a bare polished metal, or a mirror
			metal.roughness = metal.coat_roughness;
			metal.coat_roughness = 0.0f;
		}
		return metal;
	}
}
