// Released under the MIT License. See LICENSE for details.
//
// The 8x8 pixel tiles the reflection trace and its combine cover (see
// ray_reflections_vk.cc). Included by reflect_tiles.comp and
// reflect.comp, with TILES_ACCESS defined; not compiled by itself.

const int kTileSize = 8;
const uint kTraceRow = 64u;

layout(std430, set = 0, binding = 10) TILES_ACCESS buffer Tiles {
  // The trace's indirect dispatch: a group per tile, in rows of kTraceRow
  // (devices may not take more than 65535 groups one way).
  uint trace_columns;
  uint trace_rows;
  uint trace_layers;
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
