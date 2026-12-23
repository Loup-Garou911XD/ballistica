// Released under the MIT License. See LICENSE for details.
//
// Picking ray directions, for object.frag and reflect.rgen. Included, not
// compiled by itself.

// A value in [0, 1) for a position in pixels (interleaved gradient
// noise). Its values at two offsets move together as the position shifts,
// so a pair of them only makes a good 2D sample as a sequence's start.
float GradientNoise(vec2 p) {
  return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

// Two directions perpendicular to n.
void Basis(vec3 n, out vec3 t, out vec3 b) {
  t = normalize(abs(n.y) < 0.9 ? cross(n, vec3(0.0, 1.0, 0.0))
                               : cross(n, vec3(1.0, 0.0, 0.0)));
  b = cross(n, t);
}

// Where a pixel starts in the R2 sequence.
vec2 SequenceStart(vec2 pixel) {
  return vec2(GradientNoise(pixel), GradientNoise(pixel.yx + 17.0));
}

// The same with nothing in common between neighbors, for where a pattern
// shared across pixels would be seen sliding as the sequence goes on.
vec2 RandomSequenceStart(uvec2 pixel) {
  // PCG2D (Jarzynski and Olano, "Hash Functions for GPU Rendering").
  uvec2 v = pixel * 1664525u + 1013904223u;
  v.x += v.y * 1664525u;
  v.y += v.x * 1664525u;
  v ^= v >> 16u;
  v.x += v.y * 1664525u;
  v.y += v.x * 1664525u;
  v ^= v >> 16u;
  return vec2(v >> 8u) / 16777216.0;
}

// The sequence's sample `i`, in [0, 1)^2: any run of them covers the
// square evenly. The steps are R2's to the nearest odd 1024th, so it
// carries on where a frame index wraps at 1024, whatever the count per
// frame.
vec2 SequenceSample(vec2 start, float i) {
  const vec2 kStep = vec2(773.0, 583.0) / 1024.0;
  return fract(start + fract(i * kStep));
}
