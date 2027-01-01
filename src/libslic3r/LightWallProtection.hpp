#ifndef slic3r_LightWallProtection_hpp_
#define slic3r_LightWallProtection_hpp_

#include <string>
#include <vector>

// Light wall protection for "Flush into objects' infill" (flush_light_wall_*).
//
// A light wall lets a dark colour flushed into the infill right behind it shine through. Where a region's walls are
// printed in a light filament, the sparse infill area within the set depth of the walls becomes a solid concentric band
// in the walls' filament, and that band never takes a flush. The infill further in takes flushes as before.
//
// The rule (light walls by the brightness of the filament's colour, a band of a fixed depth behind them) is the one
// Creality Print 8 describes for its "purge into object skeleton"; the code here is EdgeSlicer's own.
//
// How it runs:
//   Print::apply()                        light_wall_band_depths(): which regions of an object get a band, and how deep
//   PrintObject::prepare_infill()         prepare_light_wall_bands(): LayerRegion::light_wall_band, the band's area
//   group_fills() (Fill/Fill.cpp)         cuts the band out of the sparse infill
//   ExtrusionEntityCollection::light_wall_band   tells the tool ordering, the G-code and the flushing about it

namespace Slic3r {

class Print;
class PrintObject;

// Brightness of a filament colour ("#RRGGBB" or "#RRGGBBAA"), 0 black to 1 white: 0.2126 R + 0.7152 G + 0.0722 B on the
// values as written. Negative when the text is no colour.
double filament_color_brightness(const std::string &color);

// Per printing region of the object, the depth of its band in mm, 0 for none. Empty when no region has one: with the
// setting or flushing into infill off, or when nothing on the plate can be flushed into infill.
std::vector<double> light_wall_band_depths(const Print &print, const PrintObject &object);

} // namespace Slic3r

#endif // slic3r_LightWallProtection_hpp_
