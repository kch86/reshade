#ifndef REFLECTION_MOTION_H
#define REFLECTION_MOTION_H

// a reflection is a mirror image behind the surface, or what is really there behind glass. returns how that image moved in the space
// of the world. hit_motion is from TraceOutput_ReflectionMotion, surface_motion is the one of the mirror
float3 get_image_motion(float4 hit_motion, float3 normal, float3 surface_motion)
{
	if (!is_mirror_image(hit_motion.a))
		return hit_motion.xyz;

	return hit_motion.xyz - 2.0 * normal * dot(normal, hit_motion.xyz - surface_motion);
}

#endif
