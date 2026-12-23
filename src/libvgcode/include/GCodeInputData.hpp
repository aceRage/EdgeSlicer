///|/ Copyright (c) Prusa Research 2023 Enrico Turri @enricoturri1966
///|/
///|/ libvgcode is released under the terms of the AGPLv3 or higher
///|/
#ifndef VGCODE_GCODEINPUTDATA_HPP
#define VGCODE_GCODEINPUTDATA_HPP

#include "PathVertex.hpp"
#include <vector>
#include "Types.hpp"

namespace libvgcode {

struct GCodeInputData
{
    //
    // Whether or not the gcode was generated with spiral vase mode enabled.
    // Required to properly detect fictitious layer changes when spiral vase mode is enabled.
    //
    bool spiral_vase_mode{ false };
    //
    // List of path vertices (gcode moves)
    // See: PathVertex
    //
    std::vector<PathVertex> vertices;
    //
    // Palette for extruders colors
    //
    Palette tools_colors;
    //
    // Palette for color print colors
    //
    Palette color_print_colors;
    //
    // EDGE (Low RAM mode PR 3): travel moves left out of `vertices` (the preview hides travel), as their time per
    // layer and time mode. load() adds them to the total, travel and layer times, so those read as with every
    // travel loaded. Empty when nothing was left out.
    //
    std::vector<std::array<float, TIME_MODES_COUNT>> skipped_travel_layer_times;
    //
    // EDGE: indices into `vertices` of the vertices that start a path right after a left-out travel. No line runs
    // from the vertex before one of these to it: the tool travelled there. Without this the end of one extrusion
    // and the start of the next, now neighbours of the same type, would be drawn as one straight line.
    // Ascending; empty when nothing was left out.
    //
    std::vector<uint32_t> path_breaks;
    //
    // EDGE: time of the start G-code moves (heating, homing, leveling, purge line) per layer and time mode, in
    // practice all on the first layer. The layer times keep it (the layer slider shows the time since the print
    // started), but the Layer Time view leaves it out, so the first layer reads as long as printing it takes.
    // Empty when the G-code has no start G-code moves.
    //
    std::vector<std::array<float, TIME_MODES_COUNT>> prepare_layer_times;
};

} // namespace libvgcode

#endif // VGCODE_BITSET_HPP
