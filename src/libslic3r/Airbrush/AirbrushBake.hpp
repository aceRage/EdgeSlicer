#ifndef slic3r_Airbrush_AirbrushBake_hpp_
#define slic3r_Airbrush_AirbrushBake_hpp_

// Airbrush P1 (tests/design_airbrush_paint.md, section 3.3; decisions D4-D8, D15, D16): turning the
// smooth colour field into ordinary `paint_color` MMU paint, and what that paint will cost.
//
// The bake is the only place grain exists. For every facet it subdivides to a leaf a quarter of the
// grain across, groups the leaves into GRAIN CELLS (a g x g square in the plane of the facet's
// dominant axis), averages the field over each cell and decides the whole cell at once, so a speck
// is never smaller than one grain cell. The decision, per cell:
//
//   * Low band (walls and slopes only, D4): the field smoothed over low_pass_mm picks the nearest
//     step of a mix ladder (mix_steps steps, 25% each by default) between the part's own filament
//     and the dominant slot - a mixed filament the slicer prints as layer alternation.
//   * High band: what the ladder step does not explain is dithered against an ordered blue-noise
//     threshold (D6) into pure specks of each slot, or of the background. Stable: one cell's
//     decision depends only on the field near it, the seed and the cell's position.
//   * Tops and bottoms (|normal.z| >= flat_cos) never get mix steps: only the last layer shows,
//     so a step there prints as whichever layer happened to be last (P0 photo 03). They get specks
//     only, at the same grain as walls (owner 2026-12-13, #1445). The P0 top floor of 0.8 mm
//     (min_grain_top_mm) is no longer applied: below it a top got 0.8 mm cells decided by majority,
//     which turned a soft spray over a dome into square blocks. Specks finer than the P0 card's
//     0.8 mm can pit a top skin; the owner accepted that risk.
//   * Every face clamps the grain to min_grain_wall_mm (0.6 mm by default, the global minimum once
//     airbrush_apply_nozzle_floors() has run).
//
// Merging (D16): leaves where the field decides "background" keep the paint that was there before
// the airbrush. The field's BakeRecord remembers which triangles the airbrush wrote and what they
// carried before, so a re-bake starts from that "under" paint and never from its own old specks.
// Triangles the airbrush does not touch are copied bit for bit.

#include "AirbrushField.hpp"

#include <functional>
#include <string>

namespace Slic3r {

class ModelVolume;

namespace Airbrush {

// Above about this coverage specks stop reading as separate dots and read as a tone (P0, walls and
// slopes at 0.12 mm layers). A hint for the UI; the bake does not change behaviour at it.
static constexpr float AIRBRUSH_TONE_COVERAGE = 0.35f;
inline bool coverage_reads_as_tone(float coverage) { return coverage > AIRBRUSH_TONE_COVERAGE; }

// P0 defaults (D5 retune, 2026-10-30).
static constexpr float AIRBRUSH_DEFAULT_GRAIN_MM  = 1.0f;
static constexpr float AIRBRUSH_MIN_GRAIN_WALL_MM = 0.6f;
static constexpr float AIRBRUSH_MIN_GRAIN_TOP_MM  = 0.8f;
static constexpr int   AIRBRUSH_DEFAULT_MIX_STEPS = 4;
// The most leaves one bake may evaluate; past it the leaf size grows (the grain is unaffected).
static constexpr size_t AIRBRUSH_MAX_LEAVES = 8000000;
static constexpr int    AIRBRUSH_MAX_DEPTH  = 7;

struct AirbrushBakeParams
{
    float    grain_mm          = AIRBRUSH_DEFAULT_GRAIN_MM;
    float    min_grain_wall_mm = AIRBRUSH_MIN_GRAIN_WALL_MM;
    // No longer applied by the bake (#1445: tops take the wall grain). Kept so parameter strings
    // written before and after read and compare the same.
    float    min_grain_top_mm  = AIRBRUSH_MIN_GRAIN_TOP_MM;
    // A facet with |normal.z| >= flat_cos (30 degrees from horizontal by default) is a top or a
    // bottom: specks only, no mix steps.
    float    flat_cos          = 0.866f;
    // Mix ladder steps between the part's filament and a slot; < 2 disables the ladder.
    int      mix_steps         = AIRBRUSH_DEFAULT_MIX_STEPS;
    // Radius of the low band (the tone the ladder renders), in mm.
    float    low_pass_mm       = 1.5f;
    // Grain cells covered less than this are background.
    float    min_coverage      = 0.02f;
    // One seed per volume; "reroll" changes it.
    uint32_t seed              = 0;
    // The volume's own filament (1-based), the "A" end of every mix ladder. 0 disables the ladder.
    int      base_filament     = 0;
    // P3 (item B): the "Printer Nozzle Diameter" the part was painted for, in mm; 0 = Auto (the
    // printer selected when it was baked). Painting only: it sets the floors above through
    // airbrush_floors_for_nozzle() and the panel's hint. Slicing always uses the real nozzle.
    // Written only when set, so a P1/P2 string is unchanged.
    float    design_nozzle_mm  = 0.f;
    // P3 (item A4, scale): mesh mm -> print mm of the part when it was baked (the cube root of the
    // instance x volume scale). Grain, floors and low band are print sizes, so the bake works with
    // them divided by this; scaling a part re-bakes it with the new value. Written only when not 1.
    float    print_scale       = 1.f;

    std::string to_string() const;
    static bool from_string(const std::string &s, AirbrushBakeParams &out);
    bool        operator==(const AirbrushBakeParams &r) const { return to_string() == r.to_string(); }
};

// The grain a facet actually gets.
struct EffectiveGrain
{
    float grain_mm      = AIRBRUSH_DEFAULT_GRAIN_MM;
    // Always false since #1445 (tops take the requested grain). Until then: a top asked for a grain
    // below its floor got min_grain_top_mm cells decided by majority. Kept for API compatibility.
    bool  tone_fallback = false;
};
EffectiveGrain effective_grain(const AirbrushBakeParams &params, bool flat);

// ---- nozzle-aware grain floors (P3, item B) -----------------------------------------------------
// The grain slider goes down to AIRBRUSH_MIN_GRAIN_MM for every nozzle (a 0.2 mm nozzle with thin
// lines can print far finer specks than a 0.4). What a nozzle can print cleanly scales with its
// diameter from the P0 card (0.4 mm nozzle: walls >= 0.6 mm, tops >= 0.8 mm):
//   walls and slopes: 1.5 x nozzle  - below it the panel warns (specks may merge in slicing), the
//                                     bake still honours the grain;
//   tops and bottoms: 2 x nozzle    - the P0 card's top floor. Informational only since #1445: the
//                                     bake honours the grain on tops too (owner 2026-12-13).
// A 0.4 mm nozzle gives exactly the P0 constants.
static constexpr float AIRBRUSH_MIN_GRAIN_MM        = 0.1f;
static constexpr float AIRBRUSH_REFERENCE_NOZZLE_MM = 0.4f;
struct AirbrushFloors
{
    float nozzle_mm = AIRBRUSH_REFERENCE_NOZZLE_MM;
    float wall_mm   = AIRBRUSH_MIN_GRAIN_WALL_MM;
    float top_mm    = AIRBRUSH_MIN_GRAIN_TOP_MM;
};
// <= 0 (unknown) means the reference 0.4 mm nozzle.
AirbrushFloors airbrush_floors_for_nozzle(float nozzle_mm);
// The nozzle a bake should use: the explicit design nozzle when set, else `printer_nozzle_mm`.
float airbrush_design_nozzle(const AirbrushBakeParams &params, float printer_nozzle_mm);
// Bake parameters for `grain_mm` painted for `nozzle_mm`: the grain clamp is the global minimum
// (the grain is honoured everywhere); min_grain_top_mm is still set to the nozzle's (unused).
void airbrush_apply_nozzle_floors(AirbrushBakeParams &params, float nozzle_mm);
// True when `grain_mm` is finer than the nozzle prints cleanly on walls (the panel's hint and the
// slice-time warning).
bool airbrush_grain_below_floor(float grain_mm, float nozzle_mm);

// The mix ladder: the state id (a mixed filament) that prints `step` of `steps` of filament_b over
// filament_a, or <= 0 when there is none. P1 asks; creating the mixed filaments is P4.
using LadderLookup = std::function<int(int filament_a, int filament_b, int step, int steps)>;

struct AirbrushBakeStats
{
    size_t leaves_evaluated   = 0;
    size_t leaves_airbrushed  = 0;   // leaves the field decided (not background)
    size_t leaves_speck       = 0;   // ... as a pure slot filament
    size_t leaves_mix         = 0;   // ... as a mix ladder step
    size_t triangles_owned    = 0;
    size_t grain_cells        = 0;
    size_t grain_cells_tone   = 0;   // cells above AIRBRUSH_TONE_COVERAGE
    size_t mix_on_flat_leaves = 0;   // always 0; counted so the tests can pin the rule
    // Always false since #1445 (no top floor any more); kept so the tablet's bake stats (paint_v1
    // spray answer) keep their shape. It was true when tops were raised to a floor and majority-decided.
    bool   top_tone_fallback  = false;
    float  grain_wall_mm      = 0.f;
    float  grain_top_mm       = 0.f;
    // Touch-ups (fix/airbrush-keep-touchups): triangles whose paint other tools changed since the
    // last bake, and the leaves on them that kept the other tool's paint.
    size_t triangles_touched_up = 0;
    size_t leaves_kept          = 0;
};

// Paint edited with other tools since the last bake (fill, smart fill, brush, eraser...), for
// airbrush_bake() to keep. `before` is the whole painting as the last bake left it (the airbrush's
// own result on the triangles it owned), `after` the painting now, both on the mesh being baked.
// Wherever the two differ the paint was touched up, and the bake keeps the touch-up:
//   * a leaf the new spray does not decide (background) keeps the touch-up;
//   * a leaf the new spray decides the same way as the last bake keeps the touch-up (the spray did
//     not change there, the touch-up is newer);
//   * with `new_spray_wins` (the field carries strokes made since the last bake), a leaf the new
//     spray decides differently from the last bake takes the new spray (it is newer than the
//     touch-up: spraying over a filled area paints on top of the fill). Without it - a re-bake
//     for a parameter change (grain, seed), a scale or a mesh edit - touch-ups always win, so
//     re-dithering never lands specks on them.
// Triangles where `before` and `after` agree bit for bit are baked exactly as without touch-ups.
struct TouchUps
{
    const TriangleSelector::TriangleSplittingData *before = nullptr;
    const TriangleSelector::TriangleSplittingData *after  = nullptr;
    bool                                           new_spray_wins = false;
};

struct AirbrushBakeResult
{
    bool                                    ok = false;
    std::string                             error;
    TriangleSelector::TriangleSplittingData painting;
    BakeRecord                              record;
    AirbrushBakeStats                       stats;
};

// Bake `field` over `its`. `current` is the volume's painting now; where the field's record is
// valid for this mesh, the triangles it owns are first put back to their "under" paint. A record
// made on a mesh with another facet count is refused (ok = false): the old specks in `current`
// could not be told apart from real paint, so the caller must go through
// airbrush_rebake_after_mesh_edit() instead.
AirbrushBakeResult airbrush_bake(const indexed_triangle_set                     &its,
                                 const AirbrushField                            &field,
                                 const TriangleSelector::TriangleSplittingData &current,
                                 const AirbrushBakeParams                       &params,
                                 const LadderLookup                             &ladder = {},
                                 const TouchUps                                 &touchups = {});

// The painting as the field's last bake left it on a mesh of `facets` triangles: `current` with the
// record's owned triangles put back to what the airbrush wrote there (BakeRecord::baked). For a
// record written before `baked` existed, `current` itself while it is still in sync. False when
// there is no valid record for this mesh, or a legacy record whose paint was edited.
bool airbrush_previous_bake(const AirbrushField &field, size_t facets, const TriangleSelector::TriangleSplittingData &current,
                            TriangleSelector::TriangleSplittingData &out);

// The reference airbrush_bake() keeps touch-ups against: airbrush_previous_bake(), or for a legacy
// record whose paint was edited, the last bake made again from `committed` (the field as it was
// baked, with its stored parameters) over `current`. False when neither is possible.
bool airbrush_touchup_reference(const indexed_triangle_set &its, const AirbrushField &committed,
                                const TriangleSelector::TriangleSplittingData &current, const LadderLookup &ladder,
                                TriangleSelector::TriangleSplittingData &out);

// True when two paintings differ on any triangle (bit for bit per triangle subtree).
bool airbrush_paintings_differ(const TriangleSelector::TriangleSplittingData &a, const TriangleSelector::TriangleSplittingData &b);

// Has the volume's paint been touched up with other tools on the airbrush's own triangles since the
// last bake? ("Reset to spray" in the panel would drop those edits.) A legacy record that is out of
// sync counts as touched up.
bool airbrush_has_touchups(const ModelVolume &volume);

// What to do when the volume's paint was edited since the last bake by something that does not know
// about the field (design 3.7: another slicer, or the plain brush on an airbrushed facet).
enum class OnForeignPaintEdit {
    // Do nothing and return false.
    Refuse,
    // Re-bake from the field: the edits on the airbrush's own facets are replaced by the paint that
    // was there before the airbrush; edits elsewhere are kept ("Reset to spray").
    Overwrite,
    // Re-bake and keep the edits (TouchUps above). The default since fix/airbrush-keep-touchups.
    Keep,
};

// The convenience the GUI (P2) and the tests use: bake volume.airbrush_field into
// volume.mmu_segmentation_facets and store the new record and params on a copy of the field.
// False (and nothing changed) when the volume has no field, the bake failed, or the paint was edited
// elsewhere and `on_edit` is Refuse.
bool airbrush_bake_volume(ModelVolume &volume, const AirbrushBakeParams &params, const LadderLookup &ladder = {},
                          AirbrushBakeStats *stats = nullptr, OnForeignPaintEdit on_edit = OnForeignPaintEdit::Keep,
                          bool new_spray_wins = false);

// Is the volume's painting still the one the field's last bake produced (D16)? False when someone
// edited the paint without the airbrush, or the field was never baked.
bool airbrush_paint_in_sync(const ModelVolume &volume);

// D15: the volume's mesh changed. `old_its` / `old_paint` are the mesh and painting before the edit,
// `old_to_new` maps old mesh space to the new one (identity for an edit that kept positions: repair,
// remesh, simplify, a cut). Moves the field with the mesh, carries the paint that was there before the
// airbrush onto the new mesh (TriangleSelector::remap_painting) and re-bakes on top of it.
bool airbrush_rebake_after_mesh_edit(ModelVolume &volume, const indexed_triangle_set &old_its,
                                     const TriangleSelector::TriangleSplittingData &old_paint, const Transform3d &old_to_new,
                                     const AirbrushBakeParams &params, const LadderLookup &ladder = {}, AirbrushBakeStats *stats = nullptr);

// ---- P3 (item A4): mesh edits outside the gizmo -------------------------------------------------
// The ladder the mesh-edit hooks below bake with. libslic3r has no project; the GUI registers a
// provider (the project's mixed filaments) once. Without one, mix steps are skipped.
void         set_ladder_provider(std::function<LadderLookup()> provider);
LadderLookup default_ladder();

// The paint as it was under the airbrush: `paint` with the record's owned triangles put back to
// their under-paint (record valid for `facets` triangles), else `paint` itself.
TriangleSelector::TriangleSplittingData airbrush_paint_under(const AirbrushField &field, size_t facets,
                                                            const TriangleSelector::TriangleSplittingData &paint);

// `volume` now holds a mesh made from `old_its` (cut, boolean, repair, scale, external edit),
// `old_to_new` maps old mesh space into the new mesh space, `field` is the field that was on the
// old mesh and `old_paint` its paint. Carries the field over (transformed) and re-bakes it with the
// parameters it was baked with, over `base` - the new mesh's paint without the old specks; null
// takes the old under-paint remapped onto the new mesh. Returns false and leaves the field off the
// volume when the field covers nothing of the new mesh or the bake fails.
bool airbrush_carry_field(ModelVolume &volume, const AirbrushField &field, const indexed_triangle_set &old_its,
                          const TriangleSelector::TriangleSplittingData &old_paint, const Transform3d &old_to_new,
                          const TriangleSelector::TriangleSplittingData *base = nullptr);

// A volume whose mesh was replaced in place (positions kept): repair, remesh, round edges.
// `old_mesh` / `old_paint` are what the volume had before. No-op without a field.
// The print scale of a part (instance 0 x volume, cube root of the determinant).
float airbrush_print_scale(const ModelVolume &volume);
// The part was scaled (instance or volume): re-bake it when its print scale moved by more than 0.5%,
// so specks keep their printed size. False when nothing was done (no field, same scale, or paint
// edited elsewhere - the gizmo then offers the re-bake).
bool airbrush_rebake_after_scale(ModelVolume &volume);

bool airbrush_after_mesh_replaced(ModelVolume &volume, const indexed_triangle_set &old_its,
                                  const TriangleSelector::TriangleSplittingData &old_paint);

// ---- P3 (item A1): filament remap ---------------------------------------------------------------
// The colour gizmo remapped the filaments (`state_map[old] = new`, the paint already rewritten into
// `new_paint`). Returns the field with its slots, record under-paint and base filament remapped and
// its record hash taken from `new_paint`, so the remap does not read as a foreign edit; null when
// the field needs no change.
std::shared_ptr<AirbrushField> airbrush_remap_field(const AirbrushField &field, const TriangleMesh &mesh,
                                                    const EnforcerBlockerStateMap &state_map,
                                                    const TriangleSelector::TriangleSplittingData &new_paint);

// ---- the cost estimate (D8) ---------------------------------------------------------------------

struct AirbrushCostParams
{
    double first_layer_height = 0.2;
    double layer_height       = 0.2;
    // The volume's own filament (1-based): present on every layer the part spans.
    int    base_filament      = 1;
    // Purge per change, mm^3, before the multiplier (the profile's flush volume) and its multiplier.
    double flush_mm3          = 280.;
    double flush_multiplier   = 1.;
    double density_g_cm3      = 1.24;
    double swap_seconds       = 60.;
    // Which physical filament a painted state prints on a layer (a mixed filament alternates its
    // components). Default: the state itself.
    std::function<int(int state, int layer)> resolve;
};

struct AirbrushCost
{
    int    layers           = 0;
    int    multi_tool_layers = 0;   // layers printing more than one filament
    int    swaps            = 0;
    double purge_mm3        = 0.;
    double purge_g          = 0.;
    double swap_seconds     = 0.;
    // Per layer, the filaments printed there (ascending).
    std::vector<std::vector<int>> filaments_per_layer;
};

// Swaps, purge and swap time for a painted volume printed alone. `trafo` places the mesh on the bed
// (z = 0 is the bed). A swap is counted whenever the next filament needed differs from the one
// loaded: each layer starts with the filament the previous layer ended on when it needs it, which is
// what the slicer's tool ordering does (P0: one change per two-colour layer, never two).
AirbrushCost airbrush_estimate_cost(const indexed_triangle_set &its, const TriangleSelector::TriangleSplittingData &painting,
                                    const AirbrushCostParams &params, const Transform3d &trafo = Transform3d::Identity());

// The swap model on its own: `per_layer[l]` lists the filaments layer l prints (any order, duplicates
// allowed). airbrush_estimate_cost() ends here; the P2 cost meter also uses it to merge parts.
AirbrushCost airbrush_cost_from_layers(std::vector<std::vector<int>> per_layer, const AirbrushCostParams &params);

// Several parts of one object printed together: the union of their filaments on each layer, then one
// swap count. All parts must have been estimated with the same layer heights and the same bed z.
AirbrushCost airbrush_merge_costs(const std::vector<AirbrushCost> &parts, const AirbrushCostParams &params);

// D8: the cost meter warns (never caps) above these.
static constexpr double AIRBRUSH_WARN_PURGE_G      = 50.;
static constexpr double AIRBRUSH_WARN_SWAP_SECONDS = 2. * 3600.;
struct AirbrushCostWarning
{
    bool purge = false;
    bool time  = false;
    bool any() const { return purge || time; }
};
AirbrushCostWarning airbrush_cost_warning(const AirbrushCost &cost, double purge_g_limit = AIRBRUSH_WARN_PURGE_G,
                                          double swap_seconds_limit = AIRBRUSH_WARN_SWAP_SECONDS);

} // namespace Airbrush
} // namespace Slic3r

#endif // slic3r_Airbrush_AirbrushBake_hpp_
