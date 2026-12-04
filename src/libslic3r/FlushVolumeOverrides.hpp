#ifndef slic3r_FlushVolumeOverrides_hpp_
#define slic3r_FlushVolumeOverrides_hpp_

#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

// Edge: flushing volumes a printer maker measured for some colour pairs on one printer model. They replace the
// computed flushing volume (FlushVolCalculator) for those pairs. Both colours are first snapped to the nearest
// colour of the table's palette (CIEDE2000), so "black to white" covers near-blacks and near-whites too.
//
// Data: resources/flush/printer_flush_overrides.json. The Elegoo Centauri Carbon 2 numbers and the colour palette
// are the values ElegooSlicer ships for that printer (ElegooSlicer, AGPL-3.0, resources/profiles/Elegoo/flush);
// this lookup is written for EdgeSlicer and copies no ElegooSlicer code.
class FlushVolumeOverrides
{
public:
    struct Rgb
    {
        unsigned char r{0}, g{0}, b{0};
    };

    // The table in resources_dir()/flush/printer_flush_overrides.json, read once.
    static const FlushVolumeOverrides &instance();

    // Reads a table from JSON text; false (and an empty table) when the text is not a valid table.
    bool load_json(const std::string &text);
    bool empty() const { return m_rules.empty(); }

    // The measured volume (mm3) for a change from `from` to `to` on `printer_model`, if the table has one.
    std::optional<int> lookup(const std::string &printer_model, const Rgb &from, const Rgb &to) const;

    // Index of the palette colour nearest to `c`, or -1 with no palette.
    int nearest_palette_colour(const Rgb &c) const;

private:
    struct Entry
    {
        int from{-1}, to{-1}; // palette indices
        int volume{0};
    };
    struct Rule
    {
        std::vector<std::string> printer_models;
        std::vector<Entry>       entries;
    };
    std::vector<Rgb>  m_palette;
    std::vector<Rule> m_rules;
};

} // namespace Slic3r

#endif // slic3r_FlushVolumeOverrides_hpp_
