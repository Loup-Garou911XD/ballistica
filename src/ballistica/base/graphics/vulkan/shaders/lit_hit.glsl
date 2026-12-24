// Released under the MIT License. See LICENSE for details.
//
// Lighting what a ray hit, for ray generation shaders. Included, not
// compiled by itself, after ray_hit.glsl, object_material.glsl and
// reflect_payload.glsl and the includer's own scene (acceleration
// structure), lights (the frame's) and payload.

// What light hits get.
struct HitLight {
  vec3 to_sun;
  // What the sun's shadow multiplies colors by.
  float sun_shade;
  // How many of the frame's lights shine on them.
  int lights;
  // The sun's shadow falls on every hit, not just those that take the
  // light textures.
  bool shadow_all;
};

// Whether the sun is blocked from a hit's surface. Notes in the payload if
// what blocks it moved, as that shadow will too.
bool SunBlocked(vec3 origin, vec3 to_sun) {
  rayQueryEXT q;
  rayQueryInitializeEXT(
      q, scene, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, 0xFF,
      origin, 0.0, to_sun, 100.0);
  while (rayQueryProceedEXT(q)) {
  }
  if (rayQueryGetIntersectionTypeEXT(q, true)
      != gl_RayQueryCommittedIntersectionTriangleEXT) {
    return false;
  }
  uint row = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(q, true));
  if ((instances[row].flags & kInstanceMoving) != 0u) {
    payload.flags |= kReflectHitMoving;
  }
  return true;
}

// The payload's hit at `at` as the scene shows it: the frame's lights
// (without their shadows) and the sun's shadow on its material. The
// frame's ambient light is the light textures' neutral value. Those
// textures aren't read here, so blob shadows and lights don't show.
// `far` is how far the light traveled from there to the camera.
vec3 LitHit(vec3 at, float far, HitLight light) {
  vec3 color = payload.color;
  bool light_shadow = (payload.flags & kReflectHitLightShadow) != 0u;
  if (light_shadow) {
    vec3 ls = vec3(0.5);
    for (int i = 0; i < light.lights; i++) {
      vec3 term;
      LightTerm(lights[i], at, payload.normal, true,
                (payload.flags & kReflectHitObjectLight) != 0u, term);
      ls += term;
    }
    color = ObjectLit(vec4(color, 1.0), vec4(ls, 1.0)).rgb;
  }
  if (light.sun_shade < 1.0 && (light_shadow || light.shadow_all)) {
    // Off the surface as object.frag's shadow rays start.
    if (SunBlocked(at + payload.normal * (0.01 + 0.002 * far),
                   light.to_sun)) {
      color *= light.sun_shade;
    }
  }
  return color + payload.add;
}
