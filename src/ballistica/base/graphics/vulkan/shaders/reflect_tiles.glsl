// Released under the MIT License. See LICENSE for details.
//
// The 8x8 pixel tiles the reflection trace and its combine cover (see
// ray_reflections_vk.cc). Included by reflect_tiles.comp and
// reflect.rgen, with TILES_ACCESS defined; not compiled by itself.

const int kTileSize = 8;

layout(std430, set = 0, binding = 10) TILES_ACCESS buffer Tiles {
  // The indirect trace: 8 wide, 8 high per tile.
  uint trace_width;
  uint trace_height;
  uint trace_depth;
  uint unused;
  // The combine's indirect draw: an instance per tile.
  uint vertex_count;
  uint instance_count;
  uint first_vertex;
  uint first_instance;
  // Room for all tiles, twice: first the listed ones (x, and y in the high
  // half), then for each of the target's tiles, by row, which info images
  // may hold history there (bits 0 and 1).
  uint tiles[];
};
