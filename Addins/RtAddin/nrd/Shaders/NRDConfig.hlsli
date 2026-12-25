// build options of NRD (deps/nrd). NRD's own build generates this file with CMake, we compile its sources directly.
// both NRD's shaders and its c++ code include it, so everything has to be rebuilt after a change
#define NRD_NORMAL_ENCODING 2 // r10g10b10a2 with a material id
#define NRD_ROUGHNESS_ENCODING 1 // linear roughness
#define NRD_SUPPORTS_VIEWPORT_OFFSET 0
#define NRD_SUPPORTS_CHECKERBOARD 0
#define NRD_SUPPORTS_HISTORY_CONFIDENCE 0
#define NRD_SUPPORTS_DISOCCLUSION_THRESHOLD_MIX 1
#define NRD_SUPPORTS_ANTIFIREFLY 1
#define NRD_SUPPORTS_QUAD_INTRINSICS 1
#define REBLUR_PERFORMANCE_MODE 0
