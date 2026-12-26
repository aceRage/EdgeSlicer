#ifndef slic3r_SupportFilament_hpp_
#define slic3r_SupportFilament_hpp_

// Which filament prints the support of a layer. The tool ordering schedules it and the G-code export prints with it, so
// both ask here. On the dual-nozzle Bambu printers (H2D / H2C / X2D) a free ("don't care", filament 0) support is only
// given to a filament whose nozzle reaches it, and a flush only goes into parts the new filament's nozzle reaches.

#include "../BoundingBox.hpp"
#include "../Point.hpp"
#include "../Polygon.hpp"

#include <set>
#include <vector>

namespace Slic3r {

class ExtrusionEntity;
class ExtrusionEntityCollection;
class LayerTools;
class Print;
class PrintObject;
struct PrintInstance;
class SupportLayer;

// What each nozzle reaches of the support and of the parts, for the printers where that differs per nozzle.
class SupportReach
{
public:
    // The nozzle of a filament comes from the print's filament map as it is now: after the grouping of an automatic map.
    explicit SupportReach(const Print &print);

    // False on every printer whose nozzles all reach the same: nothing below may change its support then.
    bool     active() const { return !m_areas.empty(); }
    unsigned all_extruders() const { return (1u << m_areas.size()) - 1u; }
    // 0-based.
    int      extruder_of(unsigned int filament) const;

    // Bit e: extruder e reaches every line of these parts of the layer's support_fills, on every copy of `object` (the one
    // printed: objects of the same shape share their layers, and layer.object() is only one of them).
    unsigned extruders_reaching(const PrintObject &object, const SupportLayer &layer, bool base, bool interface_part) const;
    // The same for one of the layer's collections of its own (SupportLayer::interface_by_extruder).
    unsigned extruders_reaching(const PrintObject &object, const SupportLayer &layer, const ExtrusionEntityCollection &fills) const;
    bool     reaches(unsigned int filament, const PrintObject &object, const SupportLayer &layer, bool base, bool interface_part) const
    {
        return ((this->extruders_reaching(object, layer, base, interface_part) >> this->extruder_of(filament)) & 1u) != 0;
    }

    // The filament's nozzle reaches every line of this part of the copy, on a layer at print_z.
    bool     reaches(unsigned int filament, const PrintInstance &copy, double print_z, const ExtrusionEntity &entity) const
    {
        return this->extruder_reaches(this->extruder_of(filament), copy, print_z, entity);
    }
    bool     extruder_reaches(int extruder, const PrintInstance &copy, double print_z, const ExtrusionEntity &entity) const;
    // Every nozzle reaches everything in this box (object coordinates) on the copy, up to print_z.
    bool     all_reach(const PrintInstance &copy, double print_z, const BoundingBox &box) const;

private:
    // Plate-local, grown by the tolerance.
    struct Area
    {
        Polygons    polygons;
        BoundingBox box;
        bool        rectangle = false;
        double      height    = 0.; // 0 = no limit of its own
    };
    unsigned extruders_reaching(const PrintObject &object, const SupportLayer &layer, const Points &points) const;

    std::vector<Area> m_areas;
    std::vector<int>  m_filament_extruder; // 0-based
    int               m_master_extruder = 0;
};

// 0-based filaments of a layer's support_fills; -1 = none.
struct SupportFilaments
{
    unsigned int base_filament      = (unsigned int) -1;
    unsigned int interface_filament = (unsigned int) -1;
    // False: no filament of the layer the free parts may be printed with has a nozzle that reaches them.
    bool         reached = true;
    // Only when some nozzle does not reach the free parts: the extruders that do (bits), and the layer's filaments that
    // may print them, the first choice first. Neither depends on the filament map.
    unsigned                  reaching = 0;
    std::vector<unsigned int> may_print;
};

// `layer_filaments`: the filaments scheduled on the layer (0-based), the first one first. A free part is given to one of
// them: the one it always was, unless that one's nozzle does not reach it and another one's does.
SupportFilaments support_layer_filaments(const Print &print, const PrintObject &object, const SupportLayer &support_layer,
                                         const LayerTools &layer_tools, const std::vector<unsigned int> &layer_filaments,
                                         const SupportReach &reach);

// The filament (0-based) that prints a part whose own filament is not among the layer's: the last one, or the last whose
// nozzle reaches the part on every copy of `object`.
unsigned int last_reaching_filament(const Print &print, const PrintObject &object, double print_z, const ExtrusionEntity &part,
                                    const std::vector<unsigned int> &layer_filaments);

// Adds the filaments that print support with a filament of their own (support filament, interface filament, filament
// matching) out of an extruder's reach to that extruder's set, for the grouping of an automatic map. Not a filament that
// would be left without an extruder: the grouping drops all limits of such a one, those of its walls too. A manual map is
// the user's: nothing is added then.
void add_support_geometric_unprintables(const Print &print, std::vector<std::set<int>> &unprintable_by_extruder);

// What the tool ordering was planned with and a moved copy changes: extruders_reaching() of every layer's support, over all
// objects, and the place of every copy that takes flushes and that not every nozzle reaches. Empty when every nozzle reaches
// all of it.
std::vector<unsigned int> tool_ordering_reach(const Print &print);

} // namespace Slic3r

#endif // slic3r_SupportFilament_hpp_
