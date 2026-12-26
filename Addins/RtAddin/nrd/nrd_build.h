#pragma once

// included before everything else in the source files of NRD, see RtAddin.vcxproj

// the shaders are .cso files
#define NRD_EMBEDS_DXBC_SHADERS 0
#define NRD_EMBEDS_DXIL_SHADERS 0
#define NRD_EMBEDS_SPIRV_SHADERS 0

// only for vulkan
#define SPIRV_SREG_OFFSET 0
#define SPIRV_BREG_OFFSET 0
#define SPIRV_UREG_OFFSET 0
#define SPIRV_TREG_OFFSET 0

// MathLib only needs these for faster trigonometry
#define ML_SVML_AVAILABLE 0

#include <stdint.h>
#include <stdio.h>
#include <emmintrin.h>

#if defined(_M_IX86) || defined(__i386__)
// MathLib uses these two, but they only exist in 64 bit
static inline int64_t _mm_cvtsi128_si64(__m128i v)
{
	int64_t result;
	_mm_storel_epi64(reinterpret_cast<__m128i *>(&result), v);
	return result;
}

static inline __m128i _mm_cvtsi64_si128(int64_t v)
{
	return _mm_loadl_epi64(reinterpret_cast<const __m128i *>(&v));
}
#endif
