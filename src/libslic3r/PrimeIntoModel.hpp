#ifndef slic3r_PrimeIntoModel_hpp_
#define slic3r_PrimeIntoModel_hpp_

#include <cstddef>
#include <string>
#include <vector>

// Priming a tool changer's filament in the model, without a prime tower.
//
// With the prime tower off and "Flush into objects' infill" on, a tool that was just picked up first prints sparse infill
// that its layer prints anyway, until its prime volume (prime_volume, what the tower would take) is through the nozzle. Its
// other extrusions, the visible walls among them, come after that. No line is added and no density changes. With "Flush into
// objects' support" on as well, support is used too; that option is on by default, so alone it does nothing here.
//
// With "Exclude objects" on, a tool primes only in the copy of an object that it starts its visible lines in anyway (see
// own_first_copy()), so skipping an object leaves every tool as it would be without the priming.
//
// Only on printers whose profile says so (toolchange_prime_in_model, the Snapmaker U1): their tool change waits for the
// temperature by itself, and each tool holds one filament, so a change needs a prime, not a flush of another colour.
//
// Priming in the model instead of on a tower, and the rule which filaments may share a part (filaments_prime_each_other()),
// follow Creality Print 8's "purge into object skeleton" (AGPL-3.0, its Planner.cpp); the code here is EdgeSlicer's own.
//
// How it runs:
//   Print::process()          plan_prime_into_model(), right after the tool ordering of a plate without a tower
//   WipingExtrusions          mark_priming() gives the parts to the incoming tool, as a flush into infill does
//   GCode::process_layer()    prints them first, measures what came out before the first visible line and counts the changes that got less

namespace Slic3r {

class Print;
class PrintConfig;
class ToolOrdering;

struct PrimeIntoModelState
{
    enum class Refusal { None, ByObject, SpiralVase, SmoothTimelapse };

    // The printer can do it, the plate has tool changes and no tower, and "Flush into objects' infill" asks for it.
    bool    requested = false;
    Refusal refusal   = Refusal::None;
    // "Exclude objects" is on: a tool primes only in the copy it starts in.
    bool    own_object_only = false;

    bool    active() const { return requested && refusal == Refusal::None; }
};

// Reads settings only, so Print::apply() may ask too.
PrimeIntoModelState prime_into_model_state(const Print &print);

// Why the plate is refused, for the slicing notice; "" when it is not, or when nobody asked for it.
std::string prime_into_model_refusal_text(const PrimeIntoModelState &state);

// Whether the filaments (0-based) may print parts of each other: one type, neither soluble nor a support material, the
// temperature of each inside the recommended range of both, and nozzles of one size.
bool filaments_prime_each_other(const PrintConfig &config, unsigned int a, unsigned int b);

// Whether a tool change G-code, or its template, asks the printer to prime the tool: SM_PRINT_PREEXTRUDE_FILAMENT. Snapmaker
// U1 firmware does that over the waste bin, and only at the tool's first use in the print, however often it is asked.
bool primes_first_use(const std::string &change_gcode);

// A part of the layer that the incoming tool may print first.
struct PrimingPart
{
    // The order they are taken in. The first three keep the walls before the infill.
    enum Kind {
        Support,          // a support body
        OwnInfill,        // the tool's own infill, behind walls that are printed already (or infill printed before its walls)
        OtherInfill,      // another tool's infill, behind walls that are printed already
        OwnBeforeWalls,   // the tool's own infill, before its own walls: hidden, where the walls are not
    };
    Kind   kind   = Support;
    double volume = 0.; // mm3 as it will be extruded
};

// Which of the parts give at least `need` mm3: by kind, and within a kind the smallest one that is enough, else the largest.
// When all of them together are too little, only the support and the tool's own infill: priming less than needed is no reason
// to put a colour into another tool's infill.
std::vector<size_t> choose_priming_parts(const std::vector<PrimingPart> &parts, double need);

// Marks what each tool primes in, for every tool change of the plate. Does nothing unless the plate's state is active.
void plan_prime_into_model(const Print &print, ToolOrdering &ordering);

// What the plan was made from, besides what re-makes the tool ordering anyway. "" when it is not active.
std::string prime_into_model_signature(const Print &print);

} // namespace Slic3r

#endif // slic3r_PrimeIntoModel_hpp_
