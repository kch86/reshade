#pragma once

// NRD includes this from ShaderMake, to look up the shaders that are embedded in its library. ours are .cso files,
// so only the type for the names of the shader permutations is needed

namespace ShaderMake
{
	struct ShaderConstant
	{
		const char *name;
		const char *value;
	};
}
