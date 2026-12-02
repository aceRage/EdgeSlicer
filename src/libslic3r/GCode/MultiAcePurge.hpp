#pragma once

// U1 multiACE (docs/wiki/U1-multiACE.md): the flush length of a filament swap, sent to multiACE+ from the slicer's
// flushing volumes. multiACE is separate software with its own licence; EdgeSlicer only writes its documented G-code
// command and contains none of its code.
//
// The command, as multiACE's engine interface documents it: "ACE_SET_PURGE LENGTH=<mm>" sets the flush length for the
// upcoming swap (0-200 mm of filament; LENGTH=0 means multiACE's stock default, not "no flush"), and
// "ACE_SET_PURGE RESET=1" goes back to the length set on the printer. A host sets the length before a swap and resets it
// after. Whether the printer honours these per-swap lengths is multiACE's own purge-matrix setting.
//
// The slicer does not know which spool multiACE loads, but it knows the colour pair: on the multiACE printer preset each
// tool prints on the head physical_extruder_map names (multi mode: slot N of every changer feeds head N), so a change to
// tool T swaps head H from the tool H printed last to T. That pair's flushing volume (flush_volumes_matrix x
// flush_multiplier, mm3) over the incoming filament's cross-section is the length. Nothing is written for a head's first
// tool (nothing known to flush), for a head that already holds the tool, or for a zero volume.

#include <map>
#include <string>
#include <vector>

namespace Slic3r {

class PrintConfig;

namespace MultiAcePurge {

// multiACE's range for LENGTH.
constexpr int MAX_LENGTH_MM = 200;

// Whole millimetres of filament of `diameter` that hold `volume_mm3`, clamped to 1..MAX_LENGTH_MM; 0 when there is nothing
// to flush (volume or diameter not positive). Never 0 for a positive volume: LENGTH=0 would ask for the stock 80 mm.
int length_mm(double volume_mm3, double diameter);

std::string set_length_line(int length_mm); // "ACE_SET_PURGE LENGTH=<n>\n"
std::string reset_line();                   // "ACE_SET_PURGE RESET=1\n"

// Whether this print sends flush lengths: a printer with virtual tools (has_virtual_tools) and the printer option
// multiace_purge_from_flush_volumes on.
bool enabled(const PrintConfig &config);

// Per print: which tool each head printed last.
class Tracker
{
public:
    void clear() { m_held.clear(); }

    // A change to `tool` (0-based filament / tool). Returns the ACE_SET_PURGE LENGTH line to write before the tool change,
    // or an empty string, and records `tool` as the one its head holds from now on. Call it for every tool change while
    // `enabled(config)`, the first tool of the print included.
    std::string before_toolchange(const PrintConfig &config, int tool);

    // The tool `head` printed last, -1 when none yet.
    int held(int head) const;

private:
    std::map<int, int> m_held; // head -> tool
};

} // namespace MultiAcePurge
} // namespace Slic3r
