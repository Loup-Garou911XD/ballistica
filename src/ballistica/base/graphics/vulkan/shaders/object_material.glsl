// Released under the MIT License. See LICENSE for details.
//
// The object program's material and light math, for draws (object.frag)
// and for what reflection rays hit (hit_material.glsl and reflect.comp).
// Included, not compiled by itself. Callers sample the textures and pass
// in the values, as rays need theirs from other places.

// What terms added after the base color scale by: premultiplied draws
// have a base color already scaled by alpha, so those terms must be too.
float ObjectAddScale(float alpha, float premultiplied) {
  return mix(1.0, alpha, premultiplied);
}

// Recolors c where the colorize mask says so, by one color per channel.
vec4 ObjectColorize(vec4 c, vec3 mask, vec4 r, vec4 g, vec4 b) {
  return c * ((vec4(1.0 - mask.r) + r * mask.r)
              * (vec4(1.0 - mask.g) + g * mask.g)
              * (vec4(1.0 - mask.b) + b * mask.b));
}

// An opaque draw's color c under a light/shadow texture value (0.5 is
// neutral).
vec4 ObjectLit(vec4 c, vec4 ls) { return c * (2.0 * ls) + (ls - 0.5); }

// What the draw's cube map adds, from its reflection color and a sample.
vec3 ObjectReflection(vec3 reflect_color, vec3 cube, float add_k) {
  return reflect_color * cube * add_k;
}

// Keep in step with LightGPU in ray_lights_vk.cc.
struct Light {
  // Position and blob size (light reaches half of that).
  vec4 pos_size;
  // Color in light/shadow texture units, and where shadow rays stop
  // short of the center.
  vec4 color_core;
  // x: brightness on objects relative to terrain.
  vec4 extra;
};

// What a light adds to the light/shadow texture value at a point with
// normal n; false (and 0) for nothing. The blob texture's falloff (fit
// to within about 0.01) over horizontal distance, as the blobs had it
// (over 3D distance, lights hovering a little off the ground lost most
// of their light), times how squarely the surface faces the light
// compared with flat ground (wrapped, so surfaces side-on keep some and
// the far side goes dark). face: whether to count facing. on_object:
// whether the surface takes the object light texture (lights dimmer)
// rather than the terrain's.
bool LightTerm(Light light, vec3 at, vec3 n, bool face, bool on_object,
               out vec3 term) {
  vec3 to_light = light.pos_size.xyz - at;
  float reach = 0.5 * light.pos_size.w;
  float t = length(to_light.xz) / reach;
  float d = length(to_light);
  term = vec3(0.0);
  bool reaches = !(t >= 1.0 || d < 1e-4);
  if (reaches) {
    float t2 = t * t;
    float falloff = 0.94 * exp(-3.4 * t) * (1.0 - t2 * t2);
    // Relative to flat ground's, so ground gets just what the blob gave
    // it and facing only darkens what turns away. Within the core (a
    // light inside its carrier, like the Chosen One's or a shield's) it
    // fades out: the light glows on the carrier as the blob did.
    vec3 l = to_light / d;
    float facing =
        face ? min(max(dot(n, l) + 0.5, 0.0) / max(l.y + 0.5, 0.05), 1.0)
             : 1.0;
    float core = light.color_core.w;
    facing = mix(1.0, facing, smoothstep(0.5 * core, core, d));
    float scale = on_object ? light.extra.x : 1.0;
    term = light.color_core.rgb * (falloff * facing * scale);
  }
  return reaches;
}
