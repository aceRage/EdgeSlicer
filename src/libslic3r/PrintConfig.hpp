// Configuration store of Slic3r.
//
// The configuration store is either static or dynamic.
// DynamicPrintConfig is used mainly at the user interface. while the StaticPrintConfig is used
// during the slicing and the g-code generation.
//
// The classes derived from StaticPrintConfig form a following hierarchy.
//
// FullPrintConfig
//    PrintObjectConfig
//        PrintObjectOverflowConfig
//    PrintRegionConfig
//        PrintRegionOverflowConfig
//    PrintConfig
//        GCodeConfig
//

#ifndef slic3r_PrintConfig_hpp_
#define slic3r_PrintConfig_hpp_

#include "libslic3r.h"
#include "Config.hpp"
#include "Polygon.hpp"
#include "BoundingBox.hpp"
#include "PaintDepth.hpp"
#include "AdaptiveFlowTable.hpp"
#include <algorithm>
#include <functional>
#include <optional>
#include <set>
#include <string_view>
#include <boost/preprocessor/facilities/empty.hpp>
#include <boost/preprocessor/punctuation/comma_if.hpp>
#include <boost/preprocessor/seq/for_each.hpp>
#include <boost/preprocessor/seq/for_each_i.hpp>
#include <boost/preprocessor/stringize.hpp>
#include <boost/preprocessor/tuple/elem.hpp>
#include <boost/preprocessor/tuple/to_seq.hpp>

namespace Slic3r {

enum GCodeFlavor : unsigned char {
    gcfMarlinLegacy, gcfKlipper, gcfRepRapFirmware, gcfMarlinFirmware, gcfRepRapSprinter, gcfRepetier, gcfTeacup, gcfMakerWare, gcfSailfish, gcfMach3, gcfMachinekit,
    gcfSmoothie, gcfNoExtrusion
};


enum class FuzzySkinType {
    None,
    External,
    Hole,
    All,
    AllWalls,
    Disabled_fuzzy,
};

enum class FuzzySkinMode {
    Displacement,
    Extrusion,
    Combined,
};

// ORCA: direction in which top_surface_expansion and bottom_surface_expansion grow their surfaces.
enum class TopSurfaceExpansionDirection {
    InwardAndOutward,
    Inward,
    Outward,
};

enum class CenterOfSurfacePattern {
    Each_Surface,
    Each_Model,
    Each_Assembly,
};

enum class NoiseType {
    Classic,
    Perlin,
    Billow,
    RidgedMulti,
    Voronoi,
    Ripple,
};

// Orca #12781: which wipe tower generator a printer uses. Type1 is the Bambu Lab planner
// (WipeTower), Type2 is WipeTower2. Bambu Lab printers always get Type1 whatever the config says;
// Print::wipe_tower_type() and resolve_wipe_tower_type() apply that rule.
enum class WipeTowerType {
    Type1 = 0,
    Type2 = 1,
};

enum PrintHostType {
    htPrusaLink, htPrusaConnect, htOctoPrint, htDuet, htFlashAir, htAstroBox, htRepetier, htMKS, htESP3D, htCrealityPrint, htObico, htFlashforge, htSimplyPrint, htElegooLink, htMoonRaker_mqtt, htMoonRaker, 
};

enum AuthorizationType {
    atKeyPassword, atUserPassword
};

enum InfillPattern : int {
    ipMonotonic, ipMonotonicLine,
    ipRectilinear, ipAlignedRectilinear, ipZigZag, ipCrossZag, ipLockedZag,
    ipLine, ipGrid,
    ipTriangles, ipStars,
    ipCubic, ipAdaptiveCubic, ipQuarterCubic, ipSupportCubic, ipLightning,
    ipHoneycomb, ip3DHoneycomb, ipLateralHoneycomb, ipLateralLattice,
    ipCrossHatch, ipTpmsD, ipTpmsFK, ipGyroid,
    ipConcentric, ipContourConcentric, ipSpiralInset, ipHilbertCurve, ipArchimedeanChords, ipOctagramSpiral,
    ipWave, ipWaveZigZag, ipOneWayRectilinear,
    ipSupportBase, ipConcentricInternal,
    ipCount,
    // Orca: no patterns of their own, but the one that suits each bridge, and that of the other external bridges.
    ipAuto, ipSame,
};

// Orca: Bridge patterns that spread from the supported edges, printed before the walls they hold.
inline bool is_wave_pattern(InfillPattern pattern) { return pattern == ipWave || pattern == ipWaveZigZag; }

// Orca: Surface patterns that the "global fill" options can fill in a single sweep across the holes.
inline bool is_global_fill_pattern(InfillPattern pattern)
{
    return pattern == ipMonotonicLine || pattern == ipRectilinear || pattern == ipAlignedRectilinear ||
           pattern == ipContourConcentric || pattern == ipArchimedeanChords || pattern == ipOctagramSpiral;
}

// Orca: Infill patterns that the "separated_infills" option can center on each connected body.
inline bool is_separable_infill_pattern(InfillPattern pattern)
{
    switch (pattern) {
    case ipMonotonic:
    case ipMonotonicLine:
    case ipRectilinear:
    case ipAlignedRectilinear:
    case ipZigZag:
    case ipCrossZag:
    case ipLockedZag:
    case ipLine:
    case ipGrid:
    case ipTriangles:
    case ipStars:          // tri-hexagon
    case ipCubic:
    case ipQuarterCubic:
    case ipHoneycomb:
    case ip3DHoneycomb:
    case ipLateralHoneycomb:
    case ipLateralLattice:
    case ipCrossHatch:
    case ipTpmsD:
    case ipTpmsFK:
    case ipGyroid:
    case ipHilbertCurve:
    case ipArchimedeanChords:
    case ipOctagramSpiral:
        return true;
    default:
        return false;
    }
}

// Orca: Infill patterns laid out by an octree, which each connected body always gets of its own.
inline bool is_octree_infill_pattern(InfillPattern pattern) { return pattern == ipAdaptiveCubic || pattern == ipSupportCubic; }

// Orca: Infill patterns graded by the "adaptive_infill_mode" option.
inline bool is_adaptive_infill_pattern(InfillPattern pattern) { return pattern == ipGyroid || pattern == ipTpmsD || pattern == ipTpmsFK; }

enum class UnderTopInfillScope { AllExposed, TopmostOnly };

// EdgeSlicer, resin wells (ResinWells.hpp): which flat areas of a part are made to hold poured resin.
enum class ResinWellMode { Off, Seal, LowerHighest, LowerBackdrop, LowerAll, Border };

// Orca: whether the sparse infill lines run across each other or turn back where they cross.
enum class InfillStrategy {
    Default,
    Crossing,
    NonCrossing,
};

// Orca: Infill patterns whose lines can either cross or turn back at the crossings.
inline bool has_infill_strategy(InfillPattern pattern)
{
    switch (pattern) {
    case ipGrid:
    case ipTriangles:
    case ipStars:
    case ipCubic:
    case ipQuarterCubic:
    case ipAdaptiveCubic:
    case ipSupportCubic:
        return true;
    default:
        return false;
    }
}

// Orca: whether the sparse infill lines turn back where they cross.
// EdgeSlicer: Default keeps EdgeSlicer's crossing lines at every line count (upstream turns back with
// more than one line per infill wall), so only an explicit NonCrossing builds the non-crossing paths.
inline bool is_non_crossing_strategy(InfillStrategy strategy, int /* multiline */)
{
    return strategy == InfillStrategy::NonCrossing;
}

// Orca: Infill patterns that round their corners by the "sparse_infill_smooth_factor" option.
// Grid, Triangles, Tri-hexagon, Cubic and Quarter Cubic only do so with the non-crossing strategy
// (FillRectilinear::fill_surface_trapezoidal); crossing makes them straight lines with nothing to round.
// EdgeSlicer: only the explicit Non-crossing strategy is non-crossing, so on Default they are not smoothable.
inline bool is_smoothable_infill_pattern(InfillPattern pattern, int multiline = 1, InfillStrategy strategy = InfillStrategy::Default)
{
    switch (pattern) {
    case ipHilbertCurve:
    case ipOctagramSpiral:
    case ipLightning:
    case ipHoneycomb:
    case ip3DHoneycomb:
    case ipConcentric:
    case ipCrossHatch:
        return true;
    case ipGrid:
    case ipTriangles:
    case ipStars:
    case ipCubic:
    case ipQuarterCubic:
        return is_non_crossing_strategy(strategy, multiline);
    default:
        return false;
    }
}

enum class IroningType {
    NoIroning,
    TopSurfaces,
    TopmostOnly,
    AllSolid,
    Count,
};

// Smallest usable ironing line spacing. Anything tighter yields an unprintable number of lines,
// and zero stops the fillers from making progress.
constexpr double IRONING_SPACING_MIN = 0.05;

// Orca #11194: the filament_ironing_* override for a 1-based filament id, or process_value when
// the override is nil. Edge: an id outside the vector (a mixed / virtual filament id, or a
// config carrying fewer filament slots than the print) also falls back to the process value,
// instead of borrowing filament 1's override the way ConfigOptionVector::get_at() would.
template<class TVectorOption>
double ironing_filament_override(const TVectorOption &opt, int filament_id, double process_value)
{
    if (filament_id < 1 || size_t(filament_id) > opt.values.size() || opt.is_nil(size_t(filament_id - 1)))
        return process_value;
    return double(opt.get_at(size_t(filament_id - 1)));
}

//BBS
enum class WallInfillOrder {
    InnerOuterInfill,
    OuterInnerInfill,
    InfillInnerOuter,
    InfillOuterInner,
    InnerOuterInnerInfill,
    Count,
};

// BBS
enum class WallSequence {
    InnerOuter,
    OuterInner,
    InnerOuterInner,
    Count,
};

// Orca
enum class WallDirection
{
    Auto,
    CounterClockwise,
    Clockwise,
    Count,
};

// Orca: print order of surface fill loops/fragments for center-based fill patterns
// (Concentric, Spiral Inset, Archimedean Chords, Octagram Spiral).
enum class SurfaceFillOrder {
    Default,
    Outward,
    Inward,
    Count,
};

// Orca #11582 / #11616: what the slicer does about the printer's power loss recovery.
// PrinterConfiguration writes nothing and leaves the printer's own setting; Enable / Disable write
// M1003 S1 / S0 (Bambu Lab) or M413 S1 / S0 (Marlin 2) at the start of the second layer.
enum class PowerLossRecoveryMode {
    PrinterConfiguration,
    Enable,
    Disable,
};

// Orca: what the adaptive TPMS density follows: the 3D shape of the object, or its 2D sections normal to an axis.
enum class AdaptiveInfillMode {
    Disabled,
    DistanceWarp,
    SmoothBlend,
    SteppedShells,
    Lobes,
    NormalZ,
    NormalY,
    NormalX,
    Count,
};

// These generators set spacing from an object-wide field or their own skin/skeleton densities.
inline bool supports_under_top_infill(InfillPattern pattern, AdaptiveInfillMode mode)
{
    return !is_octree_infill_pattern(pattern) && pattern != ipLightning && pattern != ipLockedZag &&
           !(is_adaptive_infill_pattern(pattern) && mode != AdaptiveInfillMode::Disabled);
}

// Orca: how the adaptive TPMS density changes from the object surface to its deepest point.
enum class AdaptiveInfillGradient {
    Linear,
    Quadratic,
    Exponential,
};

//BBS
enum class PrintSequence {
    ByLayer,
    ByObject,
    ByDefault,
    Count,
};

enum class PrintOrder
{
    Default,
    AsObjectList,
    Count,
};

enum class SlicingMode
{
    // Regular, applying pftNonZero rule when creating ExPolygons.
    Regular,
    // Compatible with 3DLabPrint models, applying pftEvenOdd rule when creating ExPolygons.
    EvenOdd,
    // Orienting all contours CCW, thus closing all holes.
    CloseHoles,
};

enum SupportMaterialPattern {
    smpDefault,
    smpRectilinear, smpRectilinearGrid, smpHoneycomb,
    smpLightning,
    smpNone,
};

enum SupportMaterialStyle {
    smsDefault, smsGrid, smsSnug, smsTreeOrganic, smsTreeSlim, smsTreeStrong, smsTreeHybrid,
};

enum LongRectrationLevel
{
    Disabled=0,
    EnableMachine,
    EnableFilament
};

enum SupportMaterialInterfacePattern {
    smipAuto, smipRectilinear, smipConcentric, smipSpiralInset, smipRectilinearInterlaced, smipGrid
};

// BBS
enum SupportType {
    stNormalAuto, stTreeAuto, stNormal, stTree
};
inline bool is_tree(SupportType stype)
{
    return std::set<SupportType>{stTreeAuto, stTree}.count(stype) != 0;
};
inline bool is_tree_slim(SupportType type, SupportMaterialStyle style)
{
    return is_tree(type) && style==smsTreeSlim;
};
inline bool is_auto(SupportType stype)
{
    return std::set<SupportType>{stNormalAuto, stTreeAuto}.count(stype) != 0;
};

enum SeamPosition {
    // New values must be appended at the end: project files and presets store the key string,
    // but the numeric order is what old code and serialised binaries rely on.
    spNearest, spAligned, spAlignedBack, spRear, spRandom, spLeft, spRight, spAlignedFront
};

// Orca
enum class SeamScarfType {
    None,
    External,
    All,
};

// Orca
enum EnsureVerticalShellThickness {
    evstNone,
    evstCriticalOnly,
    evstModerate,
    evstAll,
};

//Orca
enum InternalBridgeFilter {
    ibfDisabled, ibfLimited, ibfNofilter
};

//Orca
enum EnableExtraBridgeLayer {
    eblDisabled, eblExternalBridgeOnly, eblInternalBridgeOnly, eblApplyToAll
};

//Orca
enum GapFillTarget {
     gftEverywhere, gftTopBottom, gftNowhere
 };

// Edge: layer-time speed smoothing (process / Speed tab).
// Mode A/B speed up long layers; optional Mode C slows short layers down.
// Plan: 09-concept-layer-time-speed-smoothing.md. BambuStudio#12224 is slowdown-only inspiration.
enum LayerTimeSpeedSmoothMode {
    ltssmOff                   = 0,
    ltssmSpeedUpExcludeOuter   = 1,
    ltssmSpeedUpAll            = 2,
    ltssmSlowDown              = 3
};

inline bool is_layer_time_speed_up(LayerTimeSpeedSmoothMode mode)
{
    return mode == ltssmSpeedUpExcludeOuter || mode == ltssmSpeedUpAll;
}

inline bool is_layer_time_slowdown(LayerTimeSpeedSmoothMode mode)
{
    return mode == ltssmSlowDown;
}

// Apply-side for Mode C (solver is time-only). Default excludes outer walls.
enum LayerTimeSlowdownScope {
    ltssAll                 = 0,
    ltssExcludeOuterWalls   = 1
};

// Edge (consistent layer time, PR 3): where a controlled layer waits for the time it still lacks.
enum ConsistentLayerTimeWait {
    cltwOff         = 0,
    cltwPrimeTower  = 1,
    cltwAway        = 2
};

enum LiftType {
    NormalLift,
    SpiralLift,
    LazyLift
};

enum SLAMaterial {
    slamTough,
    slamFlex,
    slamCasting,
    slamDental,
    slamHeatResistant,
};

enum SLADisplayOrientation {
    sladoLandscape,
    sladoPortrait
};

enum SLAPillarConnectionMode {
    slapcmZigZag,
    slapcmCross,
    slapcmDynamic
};

enum BrimType {
    btAutoBrim,  // BBS
    btEar, // Orca
    btPainted,  // BBS
    btOuterOnly,
    btInnerOnly,
    btOuterAndInner,
    btNoBrim,
};

// Chameleon brim: which filament a brim extrusion is printed with.
enum BrimFilamentSource { bfsObject = 0, bfsNearestWall };

// v2.6: the old SupportInterfaceFilamentSource enum (manual/nearest_wall) was
// replaced by a plain on/off checkbox, support_filament_matching (coBool, see
// PrintObjectConfig below) - now that nearest_wall was the only non-manual value
// left (v2.4 dropped nearest_surface, see PrintConfigDef::handle_legacy in
// PrintConfig.cpp for the full old-string migration history, folded together
// there into one branch), there was no longer a real choice to present as an
// enum. A saved config still holding the old "support_interface_filament_source"
// key (any of "manual" / "nearest_wall" / "nearest_surface") is migrated to the
// new "support_filament_matching" bool key by PrintConfigDef::handle_legacy.

enum TimelapseType : int {
    tlTraditional = 0,
    tlSmooth
};

enum SkirtType {
    stCombined, stPerObject
};

enum DraftShield {
    dsDisabled, dsEnabled
};

// EdgeSlicer, curved tops P4: the solid fill of the curved layers (CurvedTops.cpp). P5 adds Spiral.
enum CurvedTopsPattern {
    ctpMonotonic, ctpConcentric, ctpSpiral
};

// Bambu Studio 02.09.01.70 (PrintConfig.hpp:403-417): reduce_infill_retraction_mode replaced the
// reduce_infill_retraction bool. Auto skips the infill-travel retraction only for filaments of low
// metal stickiness. PrintConfigDef::handle_legacy maps the old bool: 1 -> Enabled, 0 -> Disabled
// (owner decision D3, 2026-11-25; Bambu itself maps 1 -> Auto).
enum ReduceInfillRetractionMode {
    rirDisabled = 0, // always retract normally
    rirAuto     = 1, // skip only for filaments of None/Low metal stickiness
    rirEnabled  = 2  // always skip in the infill area, whatever the filament
};

// Bambu Studio 02.09.01.70: how strongly a filament sticks to the metal nozzle (read by Auto above).
// None (untested or custom filament) behaves like Low.
enum FilamentMetalStickiness {
    fmsNone = 0, fmsLow, fmsMedium, fmsHigh
};

// Whether the infill-travel retraction may be skipped for this mode and the current filament's
// filament_metal_stickiness (Bambu Studio 02.09.01.70 GCode.cpp:8466-8478).
inline bool reduce_infill_retraction_applies(ReduceInfillRetractionMode mode, int metal_stickiness)
{
    if (mode == rirEnabled)
        return true;
    if (mode == rirAuto)
        return metal_stickiness == int(fmsNone) || metal_stickiness == int(fmsLow);
    return false;
}

// Bambu Studio 02.09.01.70: physical side of an auxiliary part cooling fan (aux_fan_standard_side, GUI only).
enum FanDirection {
    fdUndefine = 0, fdLeft, fdRight, fdBoth
};

// Bambu Studio 02.09.01.70 (PrintConfig.hpp:795-813): the "M106 P<index>" of the standard and the optional
// auxiliary part cooling fan.
static constexpr int AUX_FAN_STANDARD_GCODE_INDEX = 2;
static constexpr int AUX_FAN_OPTIONAL_GCODE_INDEX = 10;

// One auxiliary part cooling fan of the current machine.
struct AuxFanSlot
{
    bool optional;    // false: the standard fan (P2), true: the optional fan (P10, the H3C's left fan)
    int  gcode_index; // the P index used in "M106 P<index>"
    // When false, this slot mirrors the speed computed for the standard fan instead of reading its own
    // filament settings (sync_auxiliary_fan_to_second_fan).
    bool independent;
};

// The auxiliary fans of this machine, the standard one first; empty when auxiliary_fan is off.
std::vector<AuxFanSlot> collect_aux_fan_slots(const ConfigBase &config);

// Bambu Studio 02.09.01.70 (GCodeEditor.cpp:363-376): one auxiliary fan's speed in percent on a layer.
// Below initial_layers the fan runs at initial_layer_speed; between that and full_speed_layer it ramps
// linearly; from there on it runs at target_speed.
inline int calc_aux_fan_speed(size_t layer_id, int target_speed, int initial_layer_speed, int initial_layers, int full_speed_layer)
{
    if (int(layer_id) < initial_layers)
        return initial_layer_speed;
    if (int(layer_id) + 1 < full_speed_layer && full_speed_layer > initial_layers) {
        const float factor = float(int(layer_id + 1) - initial_layers) / float(full_speed_layer - initial_layers);
        return std::clamp(int(float(initial_layer_speed) * (1.0f - factor) + float(target_speed) * factor + 0.5f), 0, 100);
    }
    return target_speed;
}

// EdgeSlicer: close_additional_fan_first_x_layers = -1 (its default, for presets that do not set it) keeps the
// standard auxiliary fan off for as many layers as the part cooling fan (close_fan_the_first_x_layers), which
// is how the auxiliary fan behaved before the Bambu keys were ported. Bambu's own presets all set a count.
inline int aux_fan_initial_layers(int close_additional_fan_first_x_layers, int close_fan_the_first_x_layers)
{
    return close_additional_fan_first_x_layers < 0 ? std::max(0, close_fan_the_first_x_layers) : close_additional_fan_first_x_layers;
}

// Side stabilizers (Support/Stabilizers.hpp): off, the automatic rings plus any painted points, or the
// painted points only. Replaced a bool; PrintConfigDef::handle_legacy maps 1 to auto and 0 to off.
enum StabilizerMode {
    smOff, smAuto, smManual
};

// Support fins (Support/Fins.hpp): off, automatic placement (the side the part leans to, or both
// sides of a balanced one) plus any painted fin spots, or the painted spots only.
enum SupportFinsMode {
    sfmOff, sfmAuto, sfmPainted
};

// Overhang fin walls (Support/FinWalls.hpp): off, Auto (walls standing on the bed under the overhangs they
// reach) or Full (also walls standing on the part, short walls and fill rows under what Auto leaves bare).
enum SupportFinWallsMode {
    sfwOff, sfwAuto, sfwFull
};

// Support anchors (Support/SupportAnchors.hpp, tests/design_support_anchor_tines.md): off; automatic sites (the lowest
// supported point of an object the bed does not hold) plus painted patches; or painted patches only (SA-2).
enum SupportAnchorsMode {
    samOff, samAuto, samPainted
};

// Object filament overrides (tests/design_object_filament_overrides.md, PR 1): an on/off filament value set for an
// object or on the Process tab. Follow = the filament's own value (design D1 fallback: a sentinel, not a nil).
enum class FilamentOverrideSwitch {
    Follow, On, Off
};

// Object filament overrides: the z-hop type, or the filament's own (Follow).
enum class FilamentOverrideZHopType {
    Follow, Auto, Normal, Slope, Spiral
};

// Object filament overrides PR 4: the overhang fan threshold, or the filament's own (Follow). The others are
// OverhangFanThreshold + 1.
enum class FilamentOverrideOverhangThreshold {
    Follow, P0, P10, P25, P50, P75, P95
};

// Brim fins (Support/BrimFins.hpp, tests/design_brim_upgrades.md section 2): off, or low cone-shaped wedges joined to the
// part by full-height webs. Auto: one at every sharp corner of the first layer plus one at every Brim Ears point (BF-1,
// BF-2). Painted: at the Brim Ears points only (BF-2).
enum BrimFinsMode {
    bfmOff, bfmAuto, bfmPainted
};

// Brim fins (BF-4): where a corner fin's webs join the part. Corner tip: one web into the corner's apex, along its
// bisector. Side pair: two webs, each square to one side, brim_fin_web_offset back from the apex. Both: all three.
enum BrimFinWebLayout {
    bfwlCorner, bfwlSide, bfwlBoth
};

// Support anchors (SA-3): which tines are made. Vertical dots in the top Z gap, horizontal beads across the XY gap from
// the support beside the part, or both. Painted points on a steep side ask for a horizontal tine whatever this says.
enum SupportAnchorDirection {
    sadVertical, sadHorizontal, sadBoth
};

// Cutouts through the overhang fin walls (Support/FinWalls.hpp, PR 4): none, or diamond windows.
enum SupportFinWallCutouts {
    sfwcNone, sfwcDiamond
};

// Cross-section of the side stabilizer pillars: round, a filleted rectangle like a prime tower (stiffer),
// or round with rounded-rectangle columns where a pillar is tall and left unbraced. Rib: no struts or
// pillars at all but an edge-on rib against the part's side with a comb of one-layer tines (sway braces).
enum StabilizerColumnShape {
    scsRound, scsRoundedRect, scsAuto, scsRib
};

enum class PerimeterGeneratorType
{
    // Classic perimeter generator using Clipper offsets with constant extrusion width.
    Classic,
    // Perimeter generator with variable extrusion width based on the paper
    // "A framework for adaptive width control of dense contour-parallel toolpaths in fused deposition modeling" ported from Cura.
    Arachne
};

// EdgeSlicer, Fine detail (tests/design_arachne_thin_features.md, P2): how thin a line the walls may use for
// features narrower than a wall. Off is the walls as they always were; the floors of the named levels are in
// FineDetail.hpp. Custom takes thin_feature_line_width / thin_feature_min_size as set.
enum class FineDetailLevel
{
    Off,
    Balanced,
    FineText,
    Custom
};

// Orca #13582: per-layer toolchange sequence. Default keeps last-used-first (then flush-volume
// reorder). Cyclic uses a fixed ascending filament sequence each layer so extra toolchanges give
// the previous colour more time to cool. There is no third "Minimum flush" enum value in Orca;
// that behaviour is the Default path's existing flush-volume reorder.
enum class ToolChangeOrderingType
{
    Default,
    Cyclic,
};

// BBS
enum OverhangFanThreshold {
    Overhang_threshold_none = 0,
    Overhang_threshold_1_4,
    Overhang_threshold_2_4,
    Overhang_threshold_3_4,
    Overhang_threshold_4_4,
    Overhang_threshold_bridge
};

// BBS
enum BedType {
    btDefault = 0,
    btPC,
    btEP,
    btPEI,
    btPTE,
    btPCT,
    btGESP,
    btSuperTack,
    btCount
};

// BBS
enum LayerSeq {
    flsAuto, 
    flsCustomize
};

// BBS
enum NozzleType {
    ntUndefine = 0,
    ntHardenedSteel,
    ntStainlessSteel,
    ntBrass,
    ntCount
};

static std::unordered_map<NozzleType, std::string>NozzleTypeEumnToStr = {
    {NozzleType::ntUndefine,        "undefine"},
    {NozzleType::ntHardenedSteel,   "hardened_steel"},
    {NozzleType::ntStainlessSteel,  "stainless_steel"},
    {NozzleType::ntBrass,           "brass"}
};

static std::unordered_map<std::string, NozzleType>NozzleTypeStrToEumn = {
    {"undefine", NozzleType::ntUndefine},
    {"hardened_steel", NozzleType::ntHardenedSteel},
    {"stainless_steel", NozzleType::ntStainlessSteel},
    {"brass", NozzleType::ntBrass}
};

// BBS
enum PrinterStructure {
    psUndefine=0,
    psCoreXY,
    psI3,
    psHbot,
    psDelta
};

enum class InputShaperType : unsigned char {
    Default = 0,
    MZV,
    ZV,
    ZVD,
    ZVDD,
    ZVDDD,
    EI,
    EI2,
    TwoHumpEI,
    EI3,
    ThreeHumpEI,
    DAA,
    Disable
};

// BBS
enum ZHopType {
    zhtAuto = 0,
    zhtNormal,
    zhtSlope,
    zhtSpiral,
    zhtCount
};

enum FilamentMapMode {
    fmmAutoForFlush,
    fmmAutoForMatch,
    fmmManual,
    fmmNozzleManual,
    fmmAutoForQuality,
    fmmDefault
};

enum ExtruderType {
    etDirectDrive = 0,
    etBowden,
    etMaxExtruderType = etBowden
};

// Ultra: widened from the fork's 2-value {nvtNormal,nvtBigTraffic} to BBS's set for dual-nozzle
// support. The first two indices AND string labels are unchanged (nvtStandard == old nvtNormal ==
// 0 == "Standard"; nvtHighFlow == old nvtBigTraffic == 1 == "High Flow"), so existing
// string-serialized presets/projects round-trip without a value migration. Index 4 is intentionally
// skipped upstream (E3DHighFlow = 5).
enum NozzleVolumeType {
    nvtStandard = 0,
    nvtHighFlow,
    nvtHybrid,
    nvtTPUHighFlow,
    nvtTPU285 = 4,     // BBS 2.9.1: 2.85 mm TPU path (H3C rack slot); value matches Bambu's
    nvtE3DHighFlow = 5,
    nvtMaxNozzleVolumeType = nvtE3DHighFlow
};

enum PrimeVolumeMode {
    pvmDefault = 0,
    pvmSaving,
    pvmFast
};

// EdgeSlicer, print modes (Sovol M1D, two nozzles on one X axis): how the plate is printed. Used only on a printer
// with print_mode_support; see PrintMode.hpp for the effective mode.
enum PrintModeType {
    pmMulti = 0, // every filament, with tool changes (the normal print)
    pmSingle,    // one tool prints everything, colours ignored
    pmCopy,      // the left nozzle prints with filament 1; the firmware makes the right nozzle print a copy
    pmMirror     // as Copy, the copy mirrored
};

// Ultra (dual-nozzle): how a filament is used across the model (drives grouping cost).
enum FilamentUsageType {
    SupportOnly,
    ModelOnly,
    Hybrid
};

// Ultra (dual-nozzle) helpers used across the ported grouping engine (MultiNozzleUtils,
// FilamentGroup, ToolOrderUtils). Single source so every phase formats diameters and
// nozzle-volume labels identically.
std::string get_nozzle_volume_type_string(NozzleVolumeType nozzle_volume_type);
std::string format_diameter_to_str(double diameter);

enum RetractLiftEnforceType {
    rletAllSurfaces = 0,
    rletTopOnly,
    rletBottomOnly,
    rletTopAndBottom
};


// Snapmaker: flow-variant (standard / high flow) presets ------------------------------------------
enum class ConfigFlowDomain {
    Filament,   // *_flow_support key: filament_flow_support
    Process,    // *_flow_support key: process_flow_support
    Printer     // *_flow_support key: printer_flow_support
};

constexpr const char* FLOW_MODE_STANDARD  = "standard";
constexpr const char* FLOW_MODE_HIGH_FLOW = "high_flow";

enum FilamentVolumeType {
    fvtStandard = 0,
    fvtHighFlow = 1,
};

constexpr const char* FILAMENT_GROUPING_STANDARD = "standard";
constexpr const char* FILAMENT_GROUPING_CUSTOM   = "custom";

// Edge's grouping-dialog gate (Slice button and Snap #930 Preview re-slice).
// CUSTOM grouping AND at least two distinct nozzle flow types. Snapmaker's
// any_nozzle_high_flow() / FilamentGroupDialog(parent, all_high_flow) gate is
// intentionally not used here.
inline bool filament_group_dialog_required(const std::string& grouping_mode, size_t distinct_nozzle_flow_type_count)
{
    return grouping_mode == FILAMENT_GROUPING_CUSTOM && distinct_nozzle_flow_type_count >= 2;
}

// Snap #930: a valid→invalid slice-result transition dirties grouping so Preview
// re-slice can re-confirm. Other transitions do not set the flag.
inline bool filament_group_dirty_on_invalidation(bool was_slice_result_valid, bool now_valid)
{
    return was_slice_result_valid && !now_valid;
}

// What confirm_grouping_before_slice should do. Interactive is a person at the PC;
// Request / Background (phone, hidden instance) must not open FilamentGroupDialog.
enum class FilamentGroupSliceDecision {
    Sync,          // dialog not required: normalize volume types
    Prompt,        // show FilamentGroupDialog; Cancel aborts
    SkipAndProceed // keep the current mapping and slice
};

inline FilamentGroupSliceDecision filament_group_slice_decision(bool dialog_required, bool interactive)
{
    if (!dialog_required)
        return FilamentGroupSliceDecision::Sync;
    return interactive ? FilamentGroupSliceDecision::Prompt : FilamentGroupSliceDecision::SkipAndProceed;
}

// Preview plate-pick after the grouping step. Dirty + Prompt + Cancel => abort
// (N1: no switch, no slice -- Snapmaker always returns 0). Non-interactive always
// continues (N2). A clean pick continues.
inline bool filament_group_plate_pick_continues(bool dirty, bool dialog_required, bool interactive, bool dialog_confirmed)
{
    if (!dirty)
        return true;
    if (filament_group_slice_decision(dialog_required, interactive) != FilamentGroupSliceDecision::Prompt)
        return true;
    return dialog_confirmed;
}

// S1: a clean plate-pick still syncs volume types when the grouping dialog is not
// required. CUSTOM + mixed nozzles keep the custom mapping.
inline bool filament_group_sync_on_clean_plate_pick(bool dirty, bool dialog_required) { return !dirty && !dialog_required; }

// Target filament_volume_type that sync_filament_volume_types_for_slice writes
// (or keeps, when the grouping dialog owns the mapping). Calib reads this
// before the first slice so a U1 nozzle switched to High-Flow is not still
// Standard. CUSTOM + mixed nozzles keep current_filament_type. Uniform nozzles
// follow that single type. Mixed nozzles in standard grouping fall back to Standard.
inline FilamentVolumeType slice_sync_target_filament_volume_type(
    const std::string     &grouping_mode,
    size_t                 distinct_nozzle_flow_type_count,
    FilamentVolumeType     uniform_nozzle_type,
    FilamentVolumeType     current_filament_type)
{
    if (filament_group_dialog_required(grouping_mode, distinct_nozzle_flow_type_count))
        return current_filament_type;
    if (distinct_nozzle_flow_type_count < 2 && uniform_nozzle_type == fvtHighFlow)
        return fvtHighFlow;
    return fvtStandard;
}

// Bounds-checked: values outside the mapping render as FLOW_MODE_STANDARD.
const char* to_string(FilamentVolumeType type);

// Unknown names resolve to fvtStandard.
FilamentVolumeType filament_volume_type_from_string(const std::string &str);

size_t flow_variant_index(const std::vector<std::string> &flow_support, const std::string &mode);

const char* flow_support_key(ConfigFlowDomain domain);

// Filament options whose vector values are stored per declared flow variant.
const std::vector<std::string>& filament_flow_variant_options();
bool is_filament_flow_variant_option(const std::string &key);

// Process / printer options whose vector values are stored per declared flow variant.
const std::vector<std::string>& process_flow_variant_options();
bool is_process_flow_variant_option(const std::string &key);

// Machine / print options whose vector values are stored per declared flow variant.
const std::vector<std::string>& machine_flow_variant_options();
bool is_machine_flow_variant_option(const std::string &key);

size_t get_config_idx(const ConfigBase &config, ConfigFlowDomain domain, unsigned int filament_id = 0);

// ---- Filament overhang overrides (Bambu Studio 02.09.01.70, owner decision D6 of tests/review_missing_bambu_settings_2026-11-25.md)
// One filament's Setting Overrides > Speed values (override_process_overhang_speed, filament_enable_overhang_speed,
// filament_overhang_{1_4,2_4,3_4,4_4,totally}_speed, filament_bridge_speed), read from the flow-variant slot
// get_config_idx(Filament) picks, as Bambu's GCode.cpp:6603-6611 / 7176-7196 read the filament's variant slot. A
// missing key, an id past the vector or a nil slot reads as the option's default (override off).
struct FilamentOverhangOverride
{
    bool   on       = false;              // override_process_overhang_speed
    bool   enable   = true;               // filament_enable_overhang_speed
    double speed[4] = { 0., 0., 0., 0. }; // 1/4 .. 4/4 buckets, mm/s; 0 = the wall speed
    double totally  = 10.;                // the fully unsupported (0% overlap) part of a wall, mm/s; 0 = see below
    double bridge   = 25.;                // mm/s; 0 = the process bridge speed
};
FilamentOverhangOverride filament_overhang_override(const ConfigBase &config, unsigned int filament_id);
// True when some filament slot turns the override on together with its overhang slowdown. The overhang estimator
// then measures every layer with extrusions, as it does for the overhang fan, so a filament can slow its overhangs
// down even where the process has the slowdown off. False whenever no filament has the override on.
bool any_filament_overhang_override_enabled(const ConfigBase &config);
// What GCode::_extrude uses. With the override off every one returns the process value unchanged.
// The overhang slowdown switch (Bambu GCode::is_enable_overhang_speed).
bool overhang_slowdown_enabled(const FilamentOverhangOverride &ovr, bool process_enable);
// The bridge speed of bridges, overhang perimeters, support transitions and the base of a percentage
// internal_bridge_speed (Bambu GCode.cpp:6639-6640, 7731-7732).
double overhang_bridge_speed(const FilamentOverhangOverride &ovr, double process_bridge_speed);
// The speed of overhang bucket `bucket` (0 = 1/4 .. 3 = 4/4) in mm/s; process_abs is the process bucket resolved
// against the reference speed. 0 keeps the wall speed, as for the process buckets.
double overhang_bucket_speed(const FilamentOverhangOverride &ovr, int bucket, double process_abs);
// Orca #18556: the speed in mm/s of a fully overhanging wall that is not a straight line, 0 = overhang_totally_speed has
// none for it and it prints as without the setting. process_abs is overhang_totally_speed resolved against the reference
// speed. Like the other overhang speeds it is at most the reference speed, and with "Slow down for curled perimeters" at
// most the 4/4 speed, so these walls don't print faster than the overhang before them. A filament override that sets its
// own 100% speed (filament_overhang_totally_speed) wins: these walls then print as before the process had the setting.
double overhang_curve_speed(const FilamentOverhangOverride &ovr, double process_abs, double ref_speed, bool slowdown_curled, double oh4_abs);
// D6: the speed of the estimator's fully unsupported slot in mm/s (below 0.5 = the wall speed). Without the
// override it is what the process uses there: the bridge speed, or with "Slow down for curled perimeters" the
// 4/4 speed for every role but bridge infill. With it, walls take filament_overhang_totally_speed when that is set;
// bridge infill always keeps the (filament) bridge speed. oh4_abs and bridge_speed are the values already resolved
// through overhang_bucket_speed / overhang_bridge_speed.
double overhang_fully_unsupported_speed(const FilamentOverhangOverride &ovr, bool bridge_infill, bool slowdown_curled,
                                        double oh4_abs, double bridge_speed);

// ---- Per-nozzle process values (per-nozzle process P1, tests/design_per_nozzle_process.md D1) -------
// The process keys of per_nozzle_process_options() may hold one value per (extruder, variant) slot in
// Bambu's layout: print_extruder_id / print_extruder_variant name the slots, extruder-major (an H2D
// process: E1 Standard, E1 High Flow, E1 E3D High Flow, E2 Standard, ...). A vector of any other length
// is a flow-mode vector read through get_config_idx(Process), as before.
//
// The slicer reads a filament's extruder slot only when process_extruder_values is set: by the user on
// a process split per nozzle (left / right edits), or by fill_nozzle_process_slots() for a per-nozzle
// process with values of its own. Without it every reader takes get_config_idx(Process) exactly as
// before - whatever the other slots hold (the X2D's system Bowden slots differ) - so stock jobs, older
// presets and per-object overrides slice unchanged.

// The keys a per-nozzle process supplies: process_flow_variant_options() without the four the slicer
// reads once for the whole print (slow_down_layers and the extrusion-rate smoothing keys, read at
// values.front()); those always come from the plate's process.
const std::vector<std::string>& per_nozzle_process_options();
bool is_per_nozzle_process_option(const std::string &key);

// fvtStandard / fvtHighFlow for "<Direct Drive|Bowden> Standard|High Flow", -1 for any other variant
// (E3D High Flow, TPU High Flow, TPU285...).
int process_variant_flow_mode(const std::string &variant);
// The flow mode a slot is filled from (D6): the variant's own mode, TPU High Flow -> Standard, any other
// "... High Flow" -> High Flow, anything else -> Standard.
FilamentVolumeType process_variant_fill_mode(const std::string &variant);

// The slots of each extruder (extruder e's at [e]) of the print_extruder_id / print_extruder_variant
// layout, or empty unless both have the same length, the ids run 1, 1, .., 2, .., n and n >= 2.
std::vector<std::vector<size_t>> process_extruder_variant_slots(const ConfigBase &config);

// The physical extruder (0-based) printing filament `filament_idx` (0-based) on a machine with
// `extruder_count` extruders: filament_map on a Bambu grouping machine (two extruders that offer
// several nozzle variants, DynamicPrintConfig::support_different_extruders) or when filaments outnumber
// extruders, else the filament's own tool (a toolchanger such as the U1).
size_t process_extruder_for_filament(const ConfigBase &config, unsigned int filament_idx, size_t extruder_count);
// Whether a machine of `extruder_count` extruders is one of Bambu's grouping machines (H2D / H2C / X2D): at most
// two extruders whose extruder_variant_list entries name more than one variant between them.
bool is_bambu_grouping_machine(const ConfigBase &config, size_t extruder_count);

// The index of a process option holding `opt_size` values that filament `filament_idx` (0-based) reads:
// its extruder's slot for the flow mode get_config_idx(Process) picks when process_extruder_values is
// set and opt_size is the layout's length, else get_config_idx(Process).
size_t process_config_idx(const ConfigBase &config, size_t opt_size, unsigned int filament_idx);

// Whether some extruder's Standard / High Flow slot of a per_nozzle_process_options() key differs from
// extruder 1's.
bool process_extruder_slots_differ(const ConfigBase &config);

// Bambu's per-extruder-variant layout for printer settings: printer_extruder_id / printer_extruder_variant
// name one slot per (extruder, variant) pair, extruder-major, and the retraction settings below carry one
// value per slot (upstream Orca's Custom MyToolChanger: 5 extruders x 3 variants = 15 values).
bool is_printer_extruder_variant_option(const std::string &key);

// The slots of each extruder in that layout (extruder e's at [e]), or empty when the config has none:
// printer_extruder_id / printer_extruder_variant missing or of different sizes, ids not grouped as
// 1, 1, .., 2, 2, .., n, or a single variant per extruder (where per-variant and per-extruder vectors are
// the same thing).
std::vector<std::vector<size_t>> printer_extruder_variant_slots(const ConfigBase &config);

// The slot of extruder `extruder_idx`'s current variant (its resolved_extruder_types drive + nozzle_volume_type),
// its first slot when that variant is not listed, or -1 when printer_extruder_id / printer_extruder_variant differ
// in size or do not list the extruder.
int printer_extruder_variant_slot(const ConfigBase &config, size_t extruder_idx);

// Flow variants PR 1 (owner decision D3): each extruder's drive (ExtruderType values), `extruder_count` long.
// PrintConfigDef::handle_legacy drops a profile's extruder_type on load, so the option usually holds its
// one-element Direct Drive default. The drive is therefore read off the extruder's extruder_variant_list entry
// ("Bowden Standard,..." -> Bowden, the X2D's right extruder); an extruder_type entry counts only when it names
// Bowden. Everything else is Direct Drive. Without a count: one entry per nozzle_diameter value.
std::vector<int> resolved_extruder_types(const ConfigBase &config, size_t extruder_count);
std::vector<int> resolved_extruder_types(const ConfigBase &config);
// Whether resolved_extruder_types names more than one drive (the X2D).
bool has_mixed_extruder_types(const ConfigBase &config);
// The speed (mm/s) of the unretract that restores a tower toolchange's retraction. GCode writes it before the writer
// switches to the new filament, so it used to run at the old filament's deretraction speed. Bambu unretracts after
// the switch; on a mixed-drive machine (X2D) that is the new filament's deretraction_speed (its retraction_speed when
// 0). 0 (keep the writer's) on every other machine and for no new filament.
double toolchange_deretract_speed(const ConfigBase &config, int new_filament_id);

// extruder_type per extruder as the 3MF slice_info reports it: resolved_extruder_types, or the option's own
// values for a count of 0.
std::vector<int> slice_info_extruder_types(const ConfigBase &config, size_t extruder_count);

// The G-code reads per-extruder settings by tool index. In a multi-extruder printer config
// (single_extruder_multi_material off) in the per-variant layout, cut every per-variant vector down to
// one value per extruder: each extruder's current variant, or, on a Bambu nozzle-grouping machine
// (support_different_extruders), the first value per extruder index as the slicer has always read them
// there. A grouping machine with mixed drives (the X2D) reads them by filament id, so there each vector gets
// one value per filament: the current variant of the extruder filament_map puts it on (flow variants PR 1).
// Leaves any other config alone. Not idempotent on that mixed-drive path: apply it to an unresolved config.
class DynamicPrintConfig;
void resolve_printer_extruder_variants(DynamicPrintConfig &config);

// Edge (Orca #11582 / #11616): a 3MF project (or its embedded printer preset) written before
// enable_power_loss_recovery existed has no value for it, and the default ("printer configuration",
// nothing written) would drop the M1003 S1 a Bambu Lab printer was always sliced with. Such a config
// gets "enable" when its printer_model is a Bambu Lab one, which is what it was sliced with before.
// Returns true when it set the value.
bool upgrade_missing_power_loss_recovery(DynamicPrintConfig &config);

// Resin wells: before resin_well_mode existed, a rim height above 0 lowered the top of the whole object. A project that
// stores the height and no mode keeps that as "Lower the highest tops". `overwrite`: set the mode even when present (a
// project config read on top of a filled-in config). Works on DynamicPrintConfig and ModelConfig. Returns true when it set it.
template<class ConfigT> bool keep_legacy_resin_rim(ConfigT &config, bool overwrite = false)
{
    const ConfigOption *height = config.option("resin_rim_layers");
    if (height == nullptr || (!overwrite && config.option("resin_well_mode") != nullptr))
        return false;
    config.set_key_value("resin_well_mode",
                         new ConfigOptionEnum<ResinWellMode>(height->getInt() > 0 ? ResinWellMode::LowerHighest : ResinWellMode::Off));
    return true;
}

// EdgeSlicer surface filaments: before top_surface_filament / bottom_surface_filament existed, the top and bottom
// skins printed with the solid infill filament - in EdgeSlicer projects saved before them and in every slicer whose
// projects we import (Bambu Studio, OrcaSlicer, Snapmaker Orca, PrusaSlicer). A project config that does not name
// top_surface_filament is such a project (a project saved now always writes it, 0 included). For it, this sets both
// keys to the config's solid infill filament wherever solid_infill_filament is set, so the project keeps its look;
// ironing then follows those skins as it did. `overwrite`: set them even when present (a project config read on top
// of a filled-in config). Works on DynamicPrintConfig and ModelConfig. Returns true when it set anything.
template<class ConfigT> bool keep_legacy_surface_filaments(ConfigT &config, bool overwrite = false)
{
    const ConfigOption *solid = config.option("solid_infill_filament");
    if (solid == nullptr || solid->getInt() <= 0)
        return false;
    bool changed = false;
    for (const char *key : { "top_surface_filament", "bottom_surface_filament" })
        if (overwrite || config.option(key) == nullptr) {
            config.set_key_value(key, new ConfigOptionInt(solid->getInt()));
            changed = true;
        }
    return changed;
}

// The slot resolve_printer_extruder_variants reads for each extruder, or empty when it leaves the config alone.
std::vector<size_t> printer_extruder_variant_sources(const DynamicPrintConfig &config);
// On a mixed-drive grouping machine (X2D) the slot each filament reads (its extruder's, by
// process_extruder_for_filament), one per filament; empty on every other machine.
std::vector<size_t> printer_extruder_variant_filament_sources(const DynamicPrintConfig &config);

// The index of extruder `extruder_idx`'s value of `key` that the slicer uses: its slot from `sources`
// (printer_extruder_variant_sources) when `key` is a per-variant vector of the layout's length, else
// `extruder_idx`. The printer tab binds its extruder pages to it.
size_t printer_extruder_variant_value_index(const ConfigBase &config, const std::vector<size_t> &sources, const std::string &key,
                                            size_t extruder_idx);

template<typename VectorOption>
inline auto get_value_at(const ConfigBase &config, const VectorOption &opt, ConfigFlowDomain domain, unsigned int filament_id = 0)
    -> decltype(opt.get_at(0))
{
    if (domain == ConfigFlowDomain::Process)
        return opt.get_at(process_config_idx(config, opt.values.size(), filament_id));
    return opt.get_at(get_config_idx(config, domain, filament_id));
}

// Packed filament_flow_ratio for calib / G-code-adjacent readers. get_at(filament_id)
// is the wrong slot when an earlier filament declares Standard+High-Flow.
inline double filament_flow_ratio_at(const ConfigBase &config, unsigned int filament_id = 0)
{
    const auto *opt = config.option<ConfigOptionFloats>("filament_flow_ratio");
    if (opt == nullptr || opt->values.empty())
        return 1.0;
    return get_value_at(config, *opt, ConfigFlowDomain::Filament, filament_id);
}

// BBS: how far a filament's nozzle cools below its print temperature before the BBL wipe tower
// (filament_cooling_before_tower at the filament's flow-variant slot; nil reads as 0, no cooling).
// with_switcher_extra adds Bambu Studio's 10 degrees for a filament switcher that feeds extruders of
// different types (GCode.cpp g_filament_switcher_extra_cooling_before_tower), which Bambu applies to
// the toolchange through the tower. GCode's M620.15 C and the tower's "Wipe tower reheat before wipe"
// both read this, so a toolchange that cools always heats back.
double filament_cooling_before_tower_at(const ConfigBase &config, unsigned int filament_id, bool with_switcher_extra);

// BBS 2.9.2: idle-nozzle floor in C (min_temperature_when_ec). One value per filament, not a
// packed flow-variant slot (the key is not in filament_flow_variant_options). Negative, missing,
// or past the end of the vector reads as 0 (no floor), matching BambuStudio's filament-id index.
// Do not use get_at: an out-of-range id would fall back to filament 0.
double min_temperature_when_ec_at(const ConfigBase &config, unsigned int filament_id);

// Packed flow-variant vectors are segmented by filament_flow_step_size. Filament / tool id
// count is filament_diameter, not the packed length.
inline size_t flow_variant_filament_count(const ConfigBase &config)
{
    if (const auto *opt = config.option<ConfigOptionFloats>("filament_diameter")) {
        if (!opt->values.empty())
            return opt->values.size();
    }
    return 1;
}

// True when any filament declares packed Standard/High-Flow columns (step_size > 1) or
// get_config_idx remaps an id. T0 Standard-only + T1 [std,hf] set to Standard remaps
// nothing (idx 0/1), but T1's ratio still lives at packed slot 1, not get_at(0).
// Stay false when every filament is a single column so S5 non-variant F / M73 stay
// byte-identical.
inline bool filament_flow_variants_active(const ConfigBase &config)
{
    if (const auto *steps = config.option<ConfigOptionInts>("filament_flow_step_size")) {
        for (int step : steps->values)
            if (step > 1)
                return true;
    }
    const size_t n = flow_variant_filament_count(config);
    for (size_t i = 0; i < n; ++i)
        if (get_config_idx(config, ConfigFlowDomain::Filament, static_cast<unsigned int>(i)) != i)
            return true;
    return false;
}

// Orca #12688 / Bambu Studio: the volumetric speed a filament can take at a given layer height h and line
// width w, a quadratic fitted by Bambu's calibration: a*h^2 + b*w^2 + c*h*w + d*h + e*w + f (mm3/s).
// volumetric_speed_coefficients holds "a b c d e f"; empty, malformed (not six numbers) or all zero is not a fit.
struct VolumetricSpeedFit
{
    bool   valid{false};
    double c[6]{};

    // The fitted limit, or no limit (the largest double) when there is no fit.
    double max_volumetric_speed(double layer_height, double line_width) const;
};
VolumetricSpeedFit parse_volumetric_speed_coefficients(const std::string &coefficients);

// The per-filament values GCode::_extrude reads on every extrusion path, resolved
// once per export (GCode::apply_print_config) instead of through string-keyed
// option lookups and get_config_idx on every path. The *_for accessors return the
// same value the uncached expression gives, falling back to it for an id outside
// the resolved range, so the G-code is identical either way.
// process_config_idx is the slot get_config_idx(config, Process, id) picks, which
// GCode::process_flow_value used to recompute (two string-keyed option lookups and a
// variant-name search) for every option it read, a few dozen times per extrusion path
// (the config-lookup caching of Orca #16028, adapted to the flow-variant lookup).
struct ResolvedFilamentFlow
{
    bool                       variants_active{false};
    std::vector<size_t>        process_config_idx;
    // Per-nozzle process P1: the extruder slot process_config_idx(config, process_layout_size, id) picks,
    // read for an option of process_layout_size values (0 when process_extruder_values is off).
    std::vector<size_t>        process_extruder_idx;
    size_t                     process_layout_size{0};
    std::vector<double>        flow_ratio;
    std::vector<double>        max_volumetric_speed;
    std::vector<unsigned char> enable_pressure_advance;
    // Edge: filament_max_print_speed (mm/s) per filament, 0 = no limit.
    std::vector<double>        max_print_speed;
    // Orca #12688: per filament, the fit of the filaments that turned adaptive volumetric speed on; empty when
    // none did (the usual case, every stock preset has it off), so _extrude pays nothing.
    std::vector<VolumetricSpeedFit> adaptive_fit;
    // Edge: and the user's table of the filaments that have one; it replaces the fit.
    std::vector<AdaptiveFlowTable>  adaptive_table;

    static ResolvedFilamentFlow resolve(const ConfigBase &config);

    // The uncached expressions, one lookup each: what _extrude computed per path.
    // _extrude's flow ratio stays get_at(0) unless flow variants are active (S5).
    static double uncached_flow_ratio(const ConfigBase &config, unsigned int filament_id);
    static double uncached_max_volumetric_speed(const ConfigBase &config, unsigned int filament_id);
    static bool   uncached_enable_pressure_advance(const ConfigBase &config, unsigned int filament_id);
    static double uncached_max_print_speed(const ConfigBase &config, unsigned int filament_id);
    // The filament's adaptive flow table; empty without one, or with adaptive volumetric speed off.
    static AdaptiveFlowTable uncached_adaptive_table(const ConfigBase &config, unsigned int filament_id);

    size_t process_config_idx_for(const ConfigBase &config, unsigned int filament_id) const
    {
        return filament_id < process_config_idx.size() ? process_config_idx[filament_id] :
                                                         get_config_idx(config, ConfigFlowDomain::Process, filament_id);
    }
    // The slot of an option holding opt_size values: what process_config_idx(config, opt_size, id) gives.
    size_t process_config_idx_for(const ConfigBase &config, size_t opt_size, unsigned int filament_id) const
    {
        if (process_layout_size == 0 || opt_size != process_layout_size)
            return process_config_idx_for(config, filament_id);
        return filament_id < process_extruder_idx.size() ? process_extruder_idx[filament_id] :
                                                           Slic3r::process_config_idx(config, opt_size, filament_id);
    }
    double flow_ratio_for(const ConfigBase &config, unsigned int filament_id) const
    {
        return filament_id < flow_ratio.size() ? flow_ratio[filament_id] : uncached_flow_ratio(config, filament_id);
    }
    double max_volumetric_speed_for(const ConfigBase &config, unsigned int filament_id) const
    {
        return filament_id < max_volumetric_speed.size() ? max_volumetric_speed[filament_id] :
                                                           uncached_max_volumetric_speed(config, filament_id);
    }
    // Edge: the fastest (mm/s) the filament is printed, 0 = no limit.
    double max_print_speed_for(const ConfigBase &config, unsigned int filament_id) const
    {
        return filament_id < max_print_speed.size() ? max_print_speed[filament_id] : uncached_max_print_speed(config, filament_id);
    }
    // Edge: the flow (mm3/s) the filament's table allows at a layer height, 0 = it has no table.
    double table_max_flow(unsigned int filament_id, double layer_height) const
    {
        return filament_id < adaptive_table.size() ? adaptive_table[filament_id].max_flow_at(layer_height) : 0.;
    }
    // `limit` (the filament's max volumetric speed) capped by the fit of layer height and line width when the
    // filament has adaptive volumetric speed on and a usable fit; `limit` unchanged otherwise. A fit that
    // comes out at or below zero for this height and width is a bad calibration: it is ignored, not applied.
    double adaptive_max_volumetric_speed(unsigned int filament_id, double limit, double layer_height, double line_width) const
    {
        // Edge: the user's table instead of the fit, by the layer height alone.
        if (const double table_flow = this->table_max_flow(filament_id, layer_height); table_flow > 0.)
            return limit > 0. ? std::min(limit, table_flow) : table_flow;
        if (filament_id >= adaptive_fit.size() || !adaptive_fit[filament_id].valid)
            return limit;
        const double fitted = adaptive_fit[filament_id].max_volumetric_speed(layer_height, line_width);
        if (!(fitted > 0.))
            return limit;
        return limit > 0. ? std::min(limit, fitted) : fitted; // limit <= 0: no cap of its own
    }
    bool enable_pressure_advance_for(const ConfigBase &config, unsigned int filament_id) const
    {
        return filament_id < enable_pressure_advance.size() ? enable_pressure_advance[filament_id] != 0 :
                                                              uncached_enable_pressure_advance(config, filament_id);
    }
};

template<typename VectorOption>
inline auto unpack_filament_values(const ConfigBase &config, const VectorOption &opt)
    -> std::vector<typename std::decay<decltype(opt.get_at(0))>::type>
{
    using T = typename std::decay<decltype(opt.get_at(0))>::type;
    const size_t n = flow_variant_filament_count(config);
    std::vector<T> out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i)
        out.push_back(get_value_at(config, opt, ConfigFlowDomain::Filament, static_cast<unsigned int>(i)));
    return out;
}

// end Snapmaker: flow variant------------------------------------------------------------------------

enum class GCodeThumbnailsFormat {
    PNG, JPG, QOI, BTT_TFT, ColPic
};

enum CounterboreHoleBridgingOption {
    chbNone, chbBridges, chbFilled
};

 enum WipeTowerWallType {
     wtwRectangle = 0,
     wtwCone,
     wtwRib
 };

// Bambu Studio 2.9.1 prime_tower_side_scrape_face: the pair of tower walls the side scrape runs on.
enum SideScrapeFace : int {
    sssfLeftRight = 0,
    sssfFrontBack
};

// Which prime tower tool changes count as a "tower interface" (a material printed onto a
// different one) for the wipe_tower_interface_* options. Bambu Studio decides this per layer from
// its per-adhesion-category block planner, which neither tower generator here has; these modes
// decide it per tool change instead. See GCode/WipeTowerInterface.hpp.
enum TowerInterfaceTrigger {
    titEveryToolChange = 0,   // every tool change on the tower
    titMaterialChange,        // filament_type differs, or one of the two is a support filament
    titMaterialFamilyChange,  // the material families differ (PLA and PLA-CF are one family)
};

// Edge (design_h2d_ooze_cooldown.md Rev 2): the tool changes wipe_tower_interface_run_in ("Run in from outside the
// tower") acts on. trtInterface is the behaviour from before the option had a trigger of its own.
enum TowerRunInTrigger {
    trtInterface = 0,  // the tower interfaces (wipe_tower_interface_trigger); off while enable_tower_interface_features is on
    trtNozzleChange,   // every change to another physical nozzle (Type 1 tower); also with enable_tower_interface_features
};

static std::string bed_type_to_gcode_string(const BedType type)
{
    std::string type_str;

    switch (type) {
    case btSuperTack:
        type_str = "supertack_plate";
        break;
    case btPC:
        type_str = "cool_plate";
        break;
    case btPCT:
        type_str = "textured_cool_plate";
        break;
    case btEP:
        type_str = "eng_plate";
        break;
    case btPEI:
        type_str = "hot_plate";
        break;
    case btPTE:
        type_str = "textured_plate";
        break;
    default:
        type_str = "unknown";
        break;
    }

    return type_str;
}

static std::string get_bed_temp_key(const BedType type)
{
    if (type == btSuperTack)
        return "supertack_plate_temp";

    if (type == btPC)
        return "cool_plate_temp";

    if (type == btPCT)
        return "textured_cool_plate_temp";

    if (type == btEP)
        return "eng_plate_temp";

    if (type == btPEI)
        return "hot_plate_temp";

    if (type == btPTE)
        return "textured_plate_temp";

    if (type == btGESP)
        return "graphic_effect_plate_temp";

    return "";
}

static std::string get_bed_temp_1st_layer_key(const BedType type)
{
    if (type == btSuperTack)
        return "supertack_plate_temp_initial_layer";

    if (type == btPC)
        return "cool_plate_temp_initial_layer";

    if (type == btPCT)
        return "textured_cool_plate_temp_initial_layer";

    if (type == btEP)
        return "eng_plate_temp_initial_layer";

    if (type == btPEI)
        return "hot_plate_temp_initial_layer";

    if (type == btPTE)
        return "textured_plate_temp_initial_layer";

    if (type == btGESP)
        return "graphic_effect_plate_temp_initial_layer";

    return "";
}

#define CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(NAME) \
    template<> const t_config_enum_names& ConfigOptionEnum<NAME>::get_enum_names(); \
    template<> const t_config_enum_values& ConfigOptionEnum<NAME>::get_enum_values();

CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(PrinterTechnology)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(GCodeFlavor)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FuzzySkinType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FuzzySkinMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(TopSurfaceExpansionDirection)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(CenterOfSurfacePattern)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(NoiseType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(WipeTowerType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(InfillPattern)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(IroningType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SlicingMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportMaterialPattern)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportMaterialStyle)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportMaterialInterfacePattern)
// BBS
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SeamPosition)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SeamScarfType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(LayerTimeSpeedSmoothMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(LayerTimeSlowdownScope)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(ConsistentLayerTimeWait)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SLADisplayOrientation)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SLAPillarConnectionMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(BrimType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(BrimFilamentSource)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(PaintDepthMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(TimelapseType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(BedType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SkirtType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(InputShaperType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(DraftShield)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(CurvedTopsPattern)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(StabilizerMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportFinsMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportFinWallsMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportFinWallCutouts)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportAnchorsMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(BrimFinsMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(BrimFinWebLayout)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SupportAnchorDirection)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(ReduceInfillRetractionMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FilamentMetalStickiness)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FanDirection)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(StabilizerColumnShape)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(ForwardCompatibilitySubstitutionRule)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(GCodeThumbnailsFormat)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(CounterboreHoleBridgingOption)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(PrintHostType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(AuthorizationType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(WipeTowerWallType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SideScrapeFace)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(TowerInterfaceTrigger)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(TowerRunInTrigger)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(PerimeterGeneratorType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FineDetailLevel)
// Snapmaker: flow-variant
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FilamentVolumeType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(ToolChangeOrderingType)
// Ultra: nozzle flow variant declared to Bambu printers (metadata only in this fork).
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(NozzleVolumeType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(PowerLossRecoveryMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(InfillStrategy)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(UnderTopInfillScope)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(ResinWellMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(AdaptiveInfillMode)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(AdaptiveInfillGradient)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(SurfaceFillOrder)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(PrintModeType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FilamentOverrideSwitch)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FilamentOverrideZHopType)
CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS(FilamentOverrideOverhangThreshold)

#undef CONFIG_OPTION_ENUM_DECLARE_STATIC_MAPS

class DynamicPrintConfig;

// While one of these is alive on a thread, configs loaded on that thread keep the shipped meaning
// of a Bambu Studio key that the vendor presets under resources/profiles carry:
// prime_tower_skip_points is not read into wipe_tower_wall_gap (Format/BambuKeyAliases.cpp).
// PresetBundle::load_vendor_configs_from_json holds one, so the bundled system presets print
// exactly as before that mapping existed, while a Bambu project, a Bambu preset the user imports
// and a loose preset file are still mapped. (enable_tower_interface_features used to be fanned out
// into the wipe_tower_interface_* options here too; it is Bambu Studio's own switch again.)
// Set kMapSystemPresetTowerKeys to true to map the bundled presets as well.
class SystemPresetTowerKeysScope
{
public:
    static constexpr bool kMapSystemPresetTowerKeys = false;

    SystemPresetTowerKeysScope() : m_previous(s_active) { s_active = !kMapSystemPresetTowerKeys; }
    ~SystemPresetTowerKeysScope() { s_active = m_previous; }
    SystemPresetTowerKeysScope(const SystemPresetTowerKeysScope &) = delete;
    SystemPresetTowerKeysScope &operator=(const SystemPresetTowerKeysScope &) = delete;

    // True while the key above is to be left as the vendor preset has it.
    static bool active() { return s_active; }

private:
    bool                      m_previous;
    static thread_local bool  s_active;
};

// Defines each and every confiuration option of Slic3r, including the properties of the GUI dialogs.
// Does not store the actual values, but defines default values.
class PrintConfigDef : public ConfigDef
{
public:
    PrintConfigDef();

    static void handle_legacy(t_config_option_key &opt_key, std::string &value);
    static void handle_legacy_composite(DynamicPrintConfig &config);

    // Keys a bundled or user preset file may carry although this build deliberately does not load
    // them into presets (yet). They are dropped on load exactly like any other key that is not part
    // of the preset type, but they are expected, so Preset::remove_invalid_keys() reports them once
    // per session at info level instead of one error per file. A genuinely unknown key is not listed
    // here and keeps logging as an error. This is a "known to be absent" list, not a support list:
    // adding a key here never changes a loaded value or the G-code.
    enum class ForeignKeyOrigin {
        BambuStudio,   // Bambu Studio option this fork has not implemented in presets (see docs/bambu-flush-keys.md)
        ProjectScoped, // option that lives in the project config; older saves also wrote it into preset files
    };
    // True (and the origin) when opt_key is such a key.
    static bool unsupported_foreign_key(const std::string &opt_key, ForeignKeyOrigin *origin = nullptr);
    static const char *foreign_key_origin_label(ForeignKeyOrigin origin);

    // Array options growing with the number of extruders
    const std::vector<std::string>& extruder_option_keys() const { return m_extruder_option_keys; }
    // Options defining the extruder retract properties. These keys are sorted lexicographically.
    // The extruder retract keys could be overidden by the same values defined at the Filament level
    // (then the key is further prefixed with the "filament_" prefix).
    const std::vector<std::string>& extruder_retract_keys() const { return m_extruder_retract_keys; }

    // BBS
    const std::vector<std::string>& filament_option_keys() const { return m_filament_option_keys; }
    const std::vector<std::string>& filament_retract_keys() const { return m_filament_retract_keys; }

private:
    void init_common_params();
    void init_fff_params();
    void init_extruder_option_keys();
    void init_sla_params();

    std::vector<std::string>    m_extruder_option_keys;
    std::vector<std::string>    m_extruder_retract_keys;

    // BBS
    void init_filament_option_keys();

    std::vector<std::string>    m_filament_option_keys;
    std::vector<std::string>    m_filament_retract_keys;
};

// The one and only global definition of SLic3r configuration options.
// This definition is constant.
extern const PrintConfigDef print_config_def;

// Ultra (support groups): the curated support keys a MODEL_PART volume may override -
// tiers A and B of the plan's 3.5. Tier A acts in Stage 3; tier B is stored, resolved and
// shown but object-wide in behaviour. Tier C (raft_*, enforce_support_layers, support_type,
// enable_support, support_filament) is deliberately absent: those cannot be per-part.
// It lives here rather than on PrintObject because Model.cpp needs it too and cannot
// include Print.hpp.
// docs/superpowers/plans/2026-09-02-support-sets-and-groups.md 3.5.
const std::vector<std::string>& part_support_keys();

// Keys the slicer must never see: visual only (Showcase, Preview look, swatches). Every one is a
// per-filament-slot project option (s_project_options) kept in step with filament_multi_colors.
// Print::apply() erases them before it compares or stores anything, and GCode::append_full_config()
// bans them from the config block as a second guard, so they can never change G-code or invalidate
// a slice. Not in the static PrintConfig. tests/design_multicolour_filament_view.md 4.2 / 6.1.
// A later visual-only key (glow G1, the gradient cycle length of P6) joins this list and is then
// stripped, banned, resized, erased and moved with the others without further code.
const std::set<std::string>& visual_only_option_keys();
inline bool is_visual_only_option(const std::string &key) { return visual_only_option_keys().count(key) != 0; }

// The printer settings that say which printer this is, where it is reached, or who may use it: its address, its web page,
// its serial number, the key, the user, the password, the certificate file and the port or queue. They stay in the
// printer preset. No file made to be passed on carries them (G-code, .gcode.3mf, project 3MF, --export-settings, an
// exported preset bundle), and a project never brings them in. A new connection setting belongs in this list, or in the
// list of plain switches in tests/libslic3r/test_printer_identity_keys.cpp, which fails until it is in one of the two.
const std::vector<std::string>& printer_identity_keys();
bool is_printer_identity_key(const std::string &key);
void erase_printer_identity(DynamicPrintConfig &config);

// A setting that must never leave EdgeSlicer: printer_identity_keys(), and every key whose name says password, API key,
// token, secret or access code. A plugin reads no such setting and gets no file with one in it.
bool is_secret_config_key(const std::string &key);

// What a project copy handed to a plugin (Format/SharedProjectCopy.hpp) leaves out besides the secret keys: settings that
// hold a path or a command of this computer, and what the user typed into the settings of plugins. A new setting of that
// kind belongs in this list; tests/libslic3r/test_printer_identity_keys.cpp fails for a name that looks like one.
const std::vector<std::string>& shared_copy_excluded_keys();
// True for a secret key, a key of the list above and every setting that names a plugin (ConfigOptionDef::is_plugin_backed()).
bool is_shared_copy_excluded_key(const std::string &key);

// Keys GCode::append_full_config omits from the G-code config block (printer_identity_keys(),
// compatible_* lists, filament_colour_type). PluginHostClient::config_snapshot
// uses the same list. Visual-only keys are banned too via is_gcode_full_config_banned().
const std::set<std::string_view>& gcode_full_config_banned_keys();
inline bool is_gcode_full_config_banned(const std::string &key)
{
    return gcode_full_config_banned_keys().count(key) != 0 || is_visual_only_option(key);
}

// The slot helpers for the visual-only keys (PresetBundle calls them next to filament_multi_colors).
// Each works on every vector key of visual_only_option_keys(), whatever its type.
// Size every visual-only key to n slots, creating a missing key and filling new slots with the default.
void visual_only_resize_slots(DynamicPrintConfig &config, size_t n);
// Remove slot index from every visual-only key that has it.
void visual_only_erase_slot(DynamicPrintConfig &config, size_t index);
// Move slot from to position to (the others shift), in every visual-only key that has both.
void visual_only_move_slot(DynamicPrintConfig &config, size_t from, size_t to);
// Erase every visual-only key (what Print::apply() does to the config it is handed).
void strip_visual_only_options(DynamicPrintConfig &config);
// Copy every visual-only key the config holds (a printer switch saves them before update_selections()
// re-sizes the slots, as it saves filament_multi_colors).
DynamicPrintConfig visual_only_snapshot(const DynamicPrintConfig &config);
// Put a snapshot back (keys it lacks are erased) and size the keys to n slots.
void visual_only_restore(DynamicPrintConfig &config, const DynamicPrintConfig &snapshot, size_t n);
// A slot whose colours were replaced (AMS sync, the colour picker, a recommended palette) starts again
// with an equal split; its angle and twist stay, as they belong to the feed path (design 4.5). Compares
// filament_multi_colors now with old_multi_colors, slot by slot.
void reset_colour_split_where_colours_changed(DynamicPrintConfig &config, const std::vector<std::string> &old_multi_colors);

class StaticPrintConfig;

// Minimum object distance for arrangement, based on printer technology.
double min_object_distance(const ConfigBase &cfg);

// Whether any value is set, a nil value included.
template<bool NULLABLE> bool any_enabled(const ConfigOptionBoolsTempl<NULLABLE> &option)
{
    return std::any_of(option.values.begin(), option.values.end(), [](unsigned char enabled) { return enabled != 0; });
}

// The clearance radius of print-by-object collision checks and arrange. Bambu Studio's
// extruder_clearance_max_radius on a Bambu Lab printer (printer_model "Bambu Lab ..."), as Bambu
// Studio uses it everywhere; extruder_clearance_radius on every other printer, whose profiles do not
// set the max radius (its default of 68 mm would otherwise change their spacing).
double sequential_clearance_radius(const ConfigBase &cfg);

// Slic3r dynamic configuration, used to override the configuration
// per object, per modification volume or per printing material.
// The dynamic configuration is also used to store user modifications of the print global parameters,
// so the modified configuration values may be diffed against the active configuration
// to invalidate the proper slicing resp. g-code generation processing steps.
// This object is mapped to Perl as Slic3r::Config.
class DynamicPrintConfig : public DynamicConfig
{
public:
    DynamicPrintConfig() {}
    DynamicPrintConfig(const DynamicPrintConfig &rhs) : DynamicConfig(rhs) {}
    DynamicPrintConfig(DynamicPrintConfig &&rhs) noexcept : DynamicConfig(std::move(rhs)) {}
    explicit DynamicPrintConfig(const StaticPrintConfig &rhs);
    explicit DynamicPrintConfig(const ConfigBase &rhs) : DynamicConfig(rhs) {}

    DynamicPrintConfig& operator=(const DynamicPrintConfig &rhs) { DynamicConfig::operator=(rhs); return *this; }
    DynamicPrintConfig& operator=(DynamicPrintConfig &&rhs) noexcept { DynamicConfig::operator=(std::move(rhs)); return *this; }

    static DynamicPrintConfig  full_print_config();
    static DynamicPrintConfig* new_from_defaults_keys(const std::vector<std::string> &keys);

    // Overrides ConfigBase::def(). Static configuration definition. Any value stored into this ConfigBase shall have its definition here.
    const ConfigDef*    def() const override { return &print_config_def; }

    void                normalize_fdm(int used_filaments = 0);
    void                normalize_fdm_1();
    //return the changed param set
    // Edge (consistent layer time PR 4/5): when consistent_layer_time_tower_possible() (the rule of
    // Print::consistent_layer_time_tower()), enable_prime_tower is kept on a single-filament plate, as smooth timelapse
    // keeps it, on either tower type.
    t_config_option_keys normalize_fdm_2(int num_objects, int used_filaments = 0);
    // Per-object prime towers: normalize_fdm_2 keeps enable_prime_tower on a plate printed by object with more than one
    // copy (num_copies) and more than one filament when prime_tower_per_object is on, the printer builds a Type 1
    // (Bambu-style) tower and the print is not a spiral vase. Print::object_towers_requested() reads the same rule.
    static bool         keeps_object_prime_towers(const ConfigBase &config, int num_copies, int used_filaments);

    void                set_num_extruders(unsigned int num_extruders);

    // BBS
    void                set_num_filaments(unsigned int num_filaments);

    //BBS
    // Validate the PrintConfig. Returns an empty string on success, otherwise an error message is returned.
    std::map<std::string, std::string>         validate(bool under_cli = false);

    // Verify whether the opt_key has not been obsoleted or renamed.
    // Both opt_key and value may be modified by handle_legacy().
    // If the opt_key is no more valid in this version of Slic3r, opt_key is cleared by handle_legacy().
    // handle_legacy() is called internally by set_deserialize().
    void                handle_legacy(t_config_option_key &opt_key, std::string &value) const override
        { PrintConfigDef::handle_legacy(opt_key, value); }

    // Called after a config is loaded as a whole.
    // Perform composite conversions, for example merging multiple keys into one key.
    // For conversion of single options, the handle_legacy() method above is called.
    void                handle_legacy_composite() override
        { PrintConfigDef::handle_legacy_composite(*this); }

    //BBS special case Support G/ Support W
    std::string get_filament_type(std::string &displayed_filament_type, int id = 0);
    // Entry `id` of the per-filament text list `opt_key`, or `fallback` when the config has no such
    // list or the list is empty: a project written by another tool may leave filament_ids out, and
    // get_at() on an empty list reads past it. An index past the end reads the first entry, as
    // get_at() does.
    std::string filament_string_at(const std::string &opt_key, int id, const std::string &fallback) const;

    bool is_custom_defined();

    // Ultra (dual-nozzle): returns true when the printer's extruders carry more than one distinct
    // extruder variant (H2D/H2C/X2D), i.e. it is a multi-nozzle grouping machine. extruder_count is
    // filled with the nozzle count. Single-nozzle machines and same-variant toolchangers (U1) → false.
    bool support_different_extruders(int& extruder_count) const;
};

void handle_legacy_sla(DynamicPrintConfig &config);

// Ultra (dual-nozzle): parse the per-extruder AMS-count / nozzle-stat encodings from their string
// configs (see get_recommended_filament_maps / build_nozzle_groups).
extern std::vector<std::map<int, int>>              get_extruder_ams_count(const std::vector<std::string> &strs);
extern std::vector<std::map<NozzleVolumeType, int>> get_extruder_nozzle_stats(const std::vector<std::string> &strs);

// How a flush_volumes_matrix of `size` values is laid out on a printer of `nozzle_nums` nozzles (extruders):
// Bambu Studio writes one filaments x filaments block per nozzle, nozzle after nozzle (blocks == nozzle_nums);
// this fork's GUI and command line write one block that every nozzle uses (blocks == 1). With `filaments` given,
// a list of nozzle_nums blocks of that size is per nozzle; with filaments == 0 the size decides: a perfect
// square is one block, nozzle_nums equal perfect squares one per nozzle. Any other length is read as one
// square of floor(sqrt(size)) filaments, as the readers always did.
struct FlushMatrixLayout
{
    size_t filaments = 0; // rows (and columns) of each block
    size_t blocks    = 1; // 1, or nozzle_nums
    bool   per_nozzle() const { return blocks > 1; }
};
FlushMatrixLayout flush_matrix_layout(size_t size, size_t nozzle_nums, size_t filaments = 0);

// The filaments x filaments table a filament change is read from: entry [from][to] of the block of the nozzle `to`
// prints from (filament_map, 1-based extruder per filament; a filament it does not place reads the first block),
// so a change onto a nozzle flushes by that nozzle's matrix. A single block (or any length that is not one block
// per nozzle) gives exactly the square the readers built before: floor(sqrt(size)) rows of the values as they are.
std::vector<std::vector<float>> flush_matrix_for_changes(const std::vector<double> &values, size_t nozzle_nums,
                                                         const std::vector<int> &filament_map, size_t filaments = 0);
// One entry of flush_matrix_for_changes() (0 for a pair outside it), without building the table, in double.
double flush_volume_for_change(const std::vector<double> &values, size_t nozzle_nums, const std::vector<int> &filament_map,
                              size_t from, size_t to, size_t filaments = 0);

// What the GUI does with a flush_volumes_matrix it loads (from a project or the per-printer app config), for a
// project of `filaments` filaments on a printer of `nozzle_nums` nozzles. The GUI edits one filaments x filaments
// matrix, so:
// - Bambu Studio's per-nozzle list (nozzle_nums blocks of filaments x filaments, a length that is not a perfect
//   square) becomes one matrix with the larger value of the blocks per pair, diagonal 0 (H2C design D3). It used to
//   be read as one floor(sqrt(size)) square, which scrambled it (values on the wrong pairs, non-zero diagonal).
// - A filaments x filaments matrix with a non-zero diagonal is damaged: no writer of this app, Orca or Bambu Studio
//   puts anything but 0 there (the dialog's diagonal is read-only, Re-calculate and every resize write 0), and the
//   scramble above always did. Its values are left as they are and the caller recalculates them (design D4).
// Any other length is left alone for the resize in update_multi_material_filament_presets(), as before.
enum class FlushMatrixLoad
{
    Clean,     // left as it was
    Collapsed, // a clean per-nozzle list made one matrix
    Damaged,   // to be recalculated from the colours: a non-zero diagonal (in the matrix or in a per-nozzle block)
};
FlushMatrixLoad normalize_loaded_flush_matrix(std::vector<double> &values, size_t nozzle_nums, size_t filaments);
// A diagonal entry above this (mm3) counts as non-zero; below it is float noise (Bambu files carry denormals).
constexpr double FLUSH_MATRIX_DIAGONAL_EPSILON = 0.5;

// Makes a flush_volumes_matrix that covers fewer than `filaments` filaments cover them all: every value stays on its
// pair of filaments (and on its nozzle, in a list with one block per nozzle), a missing pair gets missing(from, to),
// a new diagonal entry 0. Returns the filaments the list covered before. A list that covers `filaments` or more is
// left exactly as it is, whatever its length.
size_t fit_flush_matrix(std::vector<double> &values, size_t nozzle_nums, size_t filaments,
                        const std::function<double(size_t from, size_t to)> &missing);

// What complete_flush_volumes() did: nothing (completed() == false), or the pairs it added.
struct FlushVolumesCompletion
{
    size_t covered   = 0;       // filaments the table covered before
    size_t filaments = 0;       // filaments of the project
    size_t by_default = 0;      // pairs that took the default volume
    size_t by_colour  = 0;      // pairs by_colour() gave a volume for
    bool   completed() const { return by_default + by_colour > 0; }
};
// The flush volume of a filament pair by its colours; none where it cannot be told (flush_volumes_by_colour()).
using FlushVolumeByColour = std::function<std::optional<double>(size_t from, size_t to)>;
// Every reader of flush_volumes_matrix (tool ordering, prime tower, G-code) needs a row and a column per filament.
// The GUI keeps the table that size when it loads a project or a filament is added
// (PresetBundle::update_multi_material_filament_presets()); a config that did not pass through it, such as a project
// sliced on the command line, may carry a shorter one. This completes it (fit_flush_matrix) for the filaments of
// `config`: a missing pair takes by_colour(), else the GUI's default, the pair's flush_volumes_vector volumes added
// up. The table is not touched when it is long enough. Print::apply() calls it for every slice.
FlushVolumesCompletion complete_flush_volumes(DynamicPrintConfig &config, const FlushVolumeByColour &by_colour = {});

// Ultra (dual-nozzle): slice one nozzle's sub-matrix out of a packed multi-nozzle flush matrix.
// extruder_id == size_t(-1) (or nozzle_nums == 1) returns the whole (single-nozzle) matrix unchanged.
// With filament_nums given, a list of exactly filament_nums x filament_nums values is the one matrix every
// nozzle uses (as this fork writes two-extruder projects) and is returned whole for each nozzle, not cut in
// nozzle_nums parts; one block per nozzle, or any other length, is cut as before.
template<class T>
static std::vector<T> get_flush_volumes_matrix(const std::vector<T> &fv_matrix, size_t extruder_id = size_t(-1), size_t nozzle_nums = 1,
                                               size_t filament_nums = 0)
{
    if (filament_nums > 0 && fv_matrix.size() == filament_nums * filament_nums)
        return fv_matrix;
    if (extruder_id != size_t(-1) && nozzle_nums != 1) {
        return std::vector<T>(fv_matrix.begin() + size_t(fv_matrix.size() / nozzle_nums * extruder_id + EPSILON),
                              fv_matrix.begin() + size_t(fv_matrix.size() / nozzle_nums * (extruder_id + 1) + EPSILON));
    }
    return fv_matrix;
}

class StaticPrintConfig : public StaticConfig
{
public:
    StaticPrintConfig() {}

    // Overrides ConfigBase::def(). Static configuration definition. Any value stored into this ConfigBase shall have its definition here.
    const ConfigDef*    def() const override { return &print_config_def; }
    // Reference to the cached list of keys.
    virtual const t_config_option_keys& keys_ref() const = 0;

protected:
    // Verify whether the opt_key has not been obsoleted or renamed.
    // Both opt_key and value may be modified by handle_legacy().
    // If the opt_key is no more valid in this version of Slic3r, opt_key is cleared by handle_legacy().
    // handle_legacy() is called internally by set_deserialize().
    void                handle_legacy(t_config_option_key &opt_key, std::string &value) const override
        { PrintConfigDef::handle_legacy(opt_key, value); }

    // Internal class for keeping a dynamic map to static options.
    class StaticCacheBase
    {
    public:
        // To be called during the StaticCache setup.
        // Add one ConfigOption into m_map_name_to_offset.
        template<typename T>
        void                opt_add(const std::string &name, const char *base_ptr, const T &opt)
        {
            assert(m_map_name_to_offset.find(name) == m_map_name_to_offset.end());
            m_map_name_to_offset[name] = (const char*)&opt - base_ptr;
        }

    protected:
        std::map<std::string, ptrdiff_t>    m_map_name_to_offset;
    };

    // Parametrized by the type of the topmost class owning the options.
    template<typename T>
    class StaticCache : public StaticCacheBase
    {
    public:
        // Calling the constructor of m_defaults with 0 forces m_defaults to not run the initialization.
        StaticCache() : m_defaults(nullptr) {}
        ~StaticCache() { delete m_defaults; m_defaults = nullptr; }

        bool                initialized() const { return ! m_keys.empty(); }

        ConfigOption*       optptr(const std::string &name, T *owner) const
        {
            const auto it = m_map_name_to_offset.find(name);
            return (it == m_map_name_to_offset.end()) ? nullptr : reinterpret_cast<ConfigOption*>((char*)owner + it->second);
        }

        const ConfigOption* optptr(const std::string &name, const T *owner) const
        {
            const auto it = m_map_name_to_offset.find(name);
            return (it == m_map_name_to_offset.end()) ? nullptr : reinterpret_cast<const ConfigOption*>((const char*)owner + it->second);
        }

        const std::vector<std::string>& keys()      const { return m_keys; }
        const T&                        defaults()  const { return *m_defaults; }

        // To be called during the StaticCache setup.
        // Collect option keys from m_map_name_to_offset,
        // assign default values to m_defaults.
        void                finalize(T *defaults, const ConfigDef *defs)
        {
            assert(defs != nullptr);
            m_defaults = defaults;
            m_keys.clear();
            m_keys.reserve(m_map_name_to_offset.size());
            for (const auto &kvp : defs->options) {
                // Find the option given the option name kvp.first by an offset from (char*)m_defaults.
                ConfigOption *opt = this->optptr(kvp.first, m_defaults);
                if (opt == nullptr)
                    // This option is not defined by the ConfigBase of type T.
                    continue;
                m_keys.emplace_back(kvp.first);
                const ConfigOptionDef *def = defs->get(kvp.first);
                assert(def != nullptr);
                if (def->default_value)
                    opt->set(def->default_value.get());
                // A generic enum member (coEnums) is constructed without a keys map. It normally adopts the
                // default value's map in set() above; this covers a definition whose default value was set
                // before its enum_keys_map, so that the member can always be serialized by name.
                def->bind_enum_keys_map(opt);
            }
        }

    private:
        T                                  *m_defaults;
        std::vector<std::string>            m_keys;
    };
};

#define STATIC_PRINT_CONFIG_CACHE_BASE(CLASS_NAME) \
public: \
    /* Overrides ConfigBase::optptr(). Find ando/or create a ConfigOption instance for a given name. */ \
    const ConfigOption*      optptr(const t_config_option_key &opt_key) const override \
        { return s_cache_##CLASS_NAME.optptr(opt_key, this); } \
    /* Overrides ConfigBase::optptr(). Find ando/or create a ConfigOption instance for a given name. */ \
    ConfigOption*            optptr(const t_config_option_key &opt_key, bool create = false) override \
        { return s_cache_##CLASS_NAME.optptr(opt_key, this); } \
    /* Overrides ConfigBase::keys(). Collect names of all configuration values maintained by this configuration store. */ \
    t_config_option_keys     keys() const override { return s_cache_##CLASS_NAME.keys(); } \
    const t_config_option_keys& keys_ref() const override { return s_cache_##CLASS_NAME.keys(); } \
    static const CLASS_NAME& defaults() { assert(s_cache_##CLASS_NAME.initialized()); return s_cache_##CLASS_NAME.defaults(); } \
private: \
    friend int print_config_static_initializer(); \
    static void initialize_cache() \
    { \
        assert(! s_cache_##CLASS_NAME.initialized()); \
        if (! s_cache_##CLASS_NAME.initialized()) { \
            CLASS_NAME *inst = new CLASS_NAME(1); \
            inst->initialize(s_cache_##CLASS_NAME, (const char*)inst); \
            s_cache_##CLASS_NAME.finalize(inst, inst->def()); \
        } \
    } \
    /* Cache object holding a key/option map, a list of option keys and a copy of this static config initialized with the defaults. */ \
    static StaticPrintConfig::StaticCache<CLASS_NAME> s_cache_##CLASS_NAME;

#define STATIC_PRINT_CONFIG_CACHE(CLASS_NAME) \
    STATIC_PRINT_CONFIG_CACHE_BASE(CLASS_NAME) \
public: \
    /* Public default constructor will initialize the key/option cache and the default object copy if needed. */ \
    CLASS_NAME() { assert(s_cache_##CLASS_NAME.initialized()); *this = s_cache_##CLASS_NAME.defaults(); } \
protected: \
    /* Protected constructor to be called when compounded. */ \
    CLASS_NAME(int) {}

#define STATIC_PRINT_CONFIG_CACHE_DERIVED(CLASS_NAME) \
    STATIC_PRINT_CONFIG_CACHE_BASE(CLASS_NAME) \
public: \
    /* Overrides ConfigBase::def(). Static configuration definition. Any value stored into this ConfigBase shall have its definition here. */ \
    const ConfigDef*    def() const override { return &print_config_def; } \
    /* Handle legacy and obsoleted config keys */ \
    void                handle_legacy(t_config_option_key &opt_key, std::string &value) const override \
        { PrintConfigDef::handle_legacy(opt_key, value); }

#define PRINT_CONFIG_CLASS_ELEMENT_DEFINITION(r, data, elem) BOOST_PP_TUPLE_ELEM(0, elem) BOOST_PP_TUPLE_ELEM(1, elem);
#define PRINT_CONFIG_CLASS_ELEMENT_VISIT(r, data, elem) if (! f(BOOST_PP_STRINGIZE(BOOST_PP_TUPLE_ELEM(1, elem)), this->BOOST_PP_TUPLE_ELEM(1, elem), rhs.BOOST_PP_TUPLE_ELEM(1, elem))) return;
#define PRINT_CONFIG_CLASS_ELEMENT_VISIT_SELF(r, data, elem) if (! f(BOOST_PP_STRINGIZE(BOOST_PP_TUPLE_ELEM(1, elem)), self.BOOST_PP_TUPLE_ELEM(1, elem), rhs.BOOST_PP_TUPLE_ELEM(1, elem))) return;
// Each option list is expanded into the members and again into for_each_option_pair(), which calls
// f(key, this->option, rhs.option) in declaration order and stops when f returns false. hash(),
// operator==, operator<, initialize() and apply_to() iterate the options through that visitor.
#define PRINT_CONFIG_CLASS_COMMON_BODY(CLASS_NAME) \
    size_t hash() const throw() \
    { \
        size_t seed = 0; \
        this->for_each_option_pair(*this, [&seed](const char*, const auto &a, const auto&) { boost::hash_combine(seed, a.hash()); return true; }); \
        return seed; \
    } \
    bool operator==(const CLASS_NAME &rhs) const throw() \
    { \
        bool eq = true; \
        this->for_each_option_pair(rhs, [&eq](const char*, const auto &a, const auto &b) { eq = (a == b); return eq; }); \
        return eq; \
    } \
    bool operator!=(const CLASS_NAME &rhs) const throw() { return ! (*this == rhs); } \
    bool operator<(const CLASS_NAME &rhs) const throw() \
    { \
        int c = 0; \
        this->for_each_option_pair(rhs, [&c](const char*, const auto &a, const auto &b) { if (a < b) c = -1; else if (! (a == b)) c = 1; return c == 0; }); \
        return c < 0; \
    } \
protected: \
    void initialize(StaticCacheBase &cache, const char *base_ptr) \
    { \
        this->for_each_option_pair(*this, [&cache, base_ptr](const char *key, const auto &a, const auto&) { cache.opt_add(key, base_ptr, a); return true; }); \
    }

#define PRINT_CONFIG_CLASS_DEFINE(CLASS_NAME, PARAMETER_DEFINITION_SEQ) \
class CLASS_NAME : public StaticPrintConfig { \
    STATIC_PRINT_CONFIG_CACHE(CLASS_NAME) \
public: \
    BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_ELEMENT_DEFINITION, _, PARAMETER_DEFINITION_SEQ) \
    template<typename F> void for_each_option_pair(const CLASS_NAME &rhs, F &&f) const { visit_option_pairs(*this, rhs, f); } \
    /* Defined in PrintConfig.cpp. */ \
    bool apply_to(ConfigBase &target) const override; \
    /* Writes every option onto dst, member by member (apply_to() for a target of this type). */ \
    void apply_members_to(CLASS_NAME &dst) const; \
    PRINT_CONFIG_CLASS_COMMON_BODY(CLASS_NAME) \
private: \
    /* The one expansion of the option list, for a const self and for apply_to()'s mutable target. */ \
    template<typename Self, typename F> static void visit_option_pairs(Self &self, const CLASS_NAME &rhs, F &&f) \
    { \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_ELEMENT_VISIT_SELF, _, PARAMETER_DEFINITION_SEQ) \
    } \
};

#define PRINT_CONFIG_CLASS_DERIVED_CLASS_LIST_ITEM(r, data, i, elem) BOOST_PP_COMMA_IF(i) public elem
#define PRINT_CONFIG_CLASS_DERIVED_CLASS_LIST(CLASSES_PARENTS_TUPLE) BOOST_PP_SEQ_FOR_EACH_I(PRINT_CONFIG_CLASS_DERIVED_CLASS_LIST_ITEM, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE))
#define PRINT_CONFIG_CLASS_DERIVED_INITIALIZER_ITEM(r, VALUE, i, elem) BOOST_PP_COMMA_IF(i) elem(VALUE)
#define PRINT_CONFIG_CLASS_DERIVED_INITIALIZER(CLASSES_PARENTS_TUPLE, VALUE) BOOST_PP_SEQ_FOR_EACH_I(PRINT_CONFIG_CLASS_DERIVED_INITIALIZER_ITEM, VALUE, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE))
#define PRINT_CONFIG_CLASS_DERIVED_INITCACHE_ITEM(r, data, elem) this->elem::initialize(cache, base_ptr);
#define PRINT_CONFIG_CLASS_DERIVED_INITCACHE(CLASSES_PARENTS_TUPLE) BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_DERIVED_INITCACHE_ITEM, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE))
#define PRINT_CONFIG_CLASS_DERIVED_HASH(r, data, elem) boost::hash_combine(seed, static_cast<const elem*>(this)->hash());
#define PRINT_CONFIG_CLASS_DERIVED_EQUAL(r, data, elem) \
    if (! (*static_cast<const elem*>(this) == static_cast<const elem&>(rhs))) return false;
#define PRINT_CONFIG_CLASS_DERIVED_LESS(r, data, elem) \
    if (*static_cast<const elem*>(this) < static_cast<const elem&>(rhs)) return true; \
    if (static_cast<const elem&>(rhs) < *static_cast<const elem*>(this)) return false;
#define PRINT_CONFIG_CLASS_DERIVED_APPLY_MEMBERS(r, data, elem) \
    this->elem::apply_members_to(static_cast<elem&>(dst));

// Generic version, with or without new parameters. Don't use this directly.
#define PRINT_CONFIG_CLASS_DERIVED_DEFINE1(CLASS_NAME, CLASSES_PARENTS_TUPLE, PARAMETER_DEFINITION, PARAMETER_VISIT) \
class CLASS_NAME : PRINT_CONFIG_CLASS_DERIVED_CLASS_LIST(CLASSES_PARENTS_TUPLE) { \
    STATIC_PRINT_CONFIG_CACHE_DERIVED(CLASS_NAME) \
    CLASS_NAME() : PRINT_CONFIG_CLASS_DERIVED_INITIALIZER(CLASSES_PARENTS_TUPLE, 0) { assert(s_cache_##CLASS_NAME.initialized()); *this = s_cache_##CLASS_NAME.defaults(); } \
public: \
    PARAMETER_DEFINITION \
    template<typename F> void for_each_option_pair(const CLASS_NAME &rhs, F &&f) const { PARAMETER_VISIT } \
    /* Onto a config of its own type member by member: each parent writes its options, then the own ones. */ \
    /* Any other target returns false, and ConfigBase::apply() falls back to the lookup by name. */ \
    bool apply_to(ConfigBase &target) const override \
    { \
        auto *dst = dynamic_cast<CLASS_NAME*>(&target); \
        if (dst == nullptr) \
            return false; \
        this->apply_members_to(*dst); \
        return true; \
    } \
    void apply_members_to(CLASS_NAME &dst) const \
    { \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_DERIVED_APPLY_MEMBERS, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE)) \
        this->apply_own_members_to(dst); \
    } \
    /* The own options only. Defined in PrintConfig.cpp, so the option list is expanded there once. */ \
    void apply_own_members_to(CLASS_NAME &dst) const; \
    bool own_options_less(const CLASS_NAME &rhs) const; \
    size_t hash() const throw() \
    { \
        size_t seed = 0; \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_DERIVED_HASH, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE)) \
        this->for_each_option_pair(*this, [&seed](const char*, const auto &a, const auto&) { boost::hash_combine(seed, a.hash()); return true; }); \
        return seed; \
    } \
    bool operator==(const CLASS_NAME &rhs) const throw() \
    { \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_DERIVED_EQUAL, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE)) \
        bool eq = true; \
        this->for_each_option_pair(rhs, [&eq](const char*, const auto &a, const auto &b) { eq = (a == b); return eq; }); \
        return eq; \
    } \
    bool operator!=(const CLASS_NAME &rhs) const throw() { return ! (*this == rhs); } \
    /* Parents in their listed order, then the own options in declaration order (without this a parent's */ \
    /* operator< would be inherited and order by that parent's options only). */ \
    bool operator<(const CLASS_NAME &rhs) const throw() \
    { \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_DERIVED_LESS, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_PARENTS_TUPLE)) \
        return this->own_options_less(rhs); \
    } \
protected: \
    CLASS_NAME(int) : PRINT_CONFIG_CLASS_DERIVED_INITIALIZER(CLASSES_PARENTS_TUPLE, 1) {} \
    void initialize(StaticCacheBase &cache, const char* base_ptr) { \
        PRINT_CONFIG_CLASS_DERIVED_INITCACHE(CLASSES_PARENTS_TUPLE) \
        this->for_each_option_pair(*this, [&cache, base_ptr](const char *key, const auto &a, const auto&) { cache.opt_add(key, base_ptr, a); return true; }); \
    } \
};
// Variant without adding new parameters.
#define PRINT_CONFIG_CLASS_DERIVED_DEFINE0(CLASS_NAME, CLASSES_PARENTS_TUPLE) \
    PRINT_CONFIG_CLASS_DERIVED_DEFINE1(CLASS_NAME, CLASSES_PARENTS_TUPLE, BOOST_PP_EMPTY(), BOOST_PP_EMPTY())
// Variant with adding new parameters.
#define PRINT_CONFIG_CLASS_DERIVED_DEFINE(CLASS_NAME, CLASSES_PARENTS_TUPLE, PARAMETER_DEFINITION_SEQ) \
    PRINT_CONFIG_CLASS_DERIVED_DEFINE1(CLASS_NAME, CLASSES_PARENTS_TUPLE, \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_ELEMENT_DEFINITION, _, PARAMETER_DEFINITION_SEQ), \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CLASS_ELEMENT_VISIT, _, PARAMETER_DEFINITION_SEQ))

// Brim fins (Support/BrimFins.hpp), a class of its own: PrintObjectConfig is at MSVC's limit of macro nesting
// (fatal error C1009 with these options in it). PrintObjectConfig derives from it, so the keys are still
// PrintObjectConfig keys. Also the overflow for later PrintObjectConfig options.
PRINT_CONFIG_CLASS_DEFINE(
    PrintObjectOverflowConfig,

    ((ConfigOptionEnum<BrimFinsMode>, brim_fins))
    ((ConfigOptionFloat,              brim_fin_radius))
    ((ConfigOptionFloat,              brim_fin_height))
    ((ConfigOptionFloat,              brim_fin_gap))
    ((ConfigOptionFloat,              brim_fin_web_gap))
    ((ConfigOptionFloat,              brim_fin_web_width))
    ((ConfigOptionEnum<BrimFinWebLayout>, brim_fin_web_layout))
    ((ConfigOptionFloat,              brim_fin_web_offset))
    ((ConfigOptionFloat,              brim_fin_corner_angle))
    ((ConfigOptionFloat,              brim_fin_corner_radius))
    ((ConfigOptionInt,                brim_fin_count))
    ((ConfigOptionInt,                       under_top_infill_layers))
    ((ConfigOptionPercent,                   under_top_infill_density))
    ((ConfigOptionEnum<UnderTopInfillScope>, under_top_infill_scope))
    ((ConfigOptionFloat,                     under_top_infill_min_width))
    // Light wall protection (LightWallProtection.hpp): beside flush_into_infill, which it goes with.
    ((ConfigOptionBool,                      flush_light_wall_protection))
    ((ConfigOptionFloat,                     flush_light_wall_depth))
    ((ConfigOptionPercent,                   flush_light_wall_brightness))
    // Object filament overrides PR 1 (tests/design_object_filament_overrides.md): filament travel values set for an
    // object (object config) or for every object (Process tab). A negative number or Follow = the filament's own value.
    // Read by GCode only (ObjectFilamentOverrides).
    ((ConfigOptionInt,                obj_override_filament))
    ((ConfigOptionFloat,              obj_z_hop))
    ((ConfigOptionEnum<FilamentOverrideZHopType>, obj_z_hop_types))
    ((ConfigOptionFloat,              obj_retract_lift_above))
    ((ConfigOptionFloat,              obj_retract_lift_below))
    ((ConfigOptionFloat,              obj_retraction_length))
    ((ConfigOptionFloat,              obj_retraction_speed))
    ((ConfigOptionFloat,              obj_deretraction_speed))
    ((ConfigOptionFloat,              obj_retraction_minimum_travel))
    ((ConfigOptionEnum<FilamentOverrideSwitch>, obj_wipe))
    ((ConfigOptionFloat,              obj_wipe_distance))
    ((ConfigOptionPercent,            obj_retract_before_wipe))
    // Object filament overrides PR 2: the flow cap (mm3/s) and a fixed pressure advance. -1 = the filament's own.
    ((ConfigOptionFloat,              obj_filament_max_volumetric_speed))
    ((ConfigOptionFloat,              obj_pressure_advance))
    // Object filament overrides PR 3: the part cooling fan and the auxiliary fans. -1 = the filament's own.
    ((ConfigOptionFloat,              obj_fan_min_speed))
    ((ConfigOptionFloat,              obj_fan_max_speed))
    ((ConfigOptionFloat,              obj_fan_cooling_layer_time))
    ((ConfigOptionFloat,              obj_additional_cooling_fan_speed))
    ((ConfigOptionFloat,              obj_optional_cooling_fan_speed))
    // Object filament overrides PR 4: role fan speeds, the first layers' fan, the layer-time slowdown. -1 / Follow =
    // the filament's own.
    ((ConfigOptionFloat,              obj_overhang_fan_speed))
    ((ConfigOptionEnum<FilamentOverrideOverhangThreshold>, obj_overhang_fan_threshold))
    ((ConfigOptionFloat,              obj_internal_bridge_fan_speed))
    ((ConfigOptionFloat,              obj_support_material_interface_fan_speed))
    ((ConfigOptionFloat,              obj_ironing_fan_speed))
    ((ConfigOptionFloat,              obj_close_fan_the_first_x_layers))
    ((ConfigOptionFloat,              obj_full_fan_speed_layer))
    ((ConfigOptionFloat,              obj_slow_down_layer_time))
    ((ConfigOptionFloat,              obj_slow_down_min_speed))
    ((ConfigOptionEnum<FilamentOverrideSwitch>, obj_dont_slow_down_outer_wall))
    ((ConfigOptionEnum<FilamentOverrideSwitch>, obj_slow_down_for_layer_cooling))
    // Object filament overrides PR 5: a nozzle temperature delta (0 = the filament's own temperatures) and the Developer
    // opt-in that lets it change the temperature inside layers where the filament is shared (no waits there).
    ((ConfigOptionInt,                obj_nozzle_temperature_delta))
    ((ConfigOptionBool,               obj_temperature_change_in_layers))
)

// This object is mapped to Perl as Slic3r::Config::PrintObject.
PRINT_CONFIG_CLASS_DERIVED_DEFINE(
    PrintObjectConfig,
    (PrintObjectOverflowConfig),

    ((ConfigOptionFloat,               brim_object_gap))
    ((ConfigOptionFloat,               brim_flow_ratio))
    // Orca #17655: 1-based physical filament of the brim, 0 = Default.
    ((ConfigOptionInt,                 brim_filament_id))
    ((ConfigOptionBool,                brim_use_efc_outline))
    ((ConfigOptionEnum<BrimType>,      brim_type))
    ((ConfigOptionFloat,               brim_width))
    ((ConfigOptionFloat,               brim_ears_detection_length))
    ((ConfigOptionFloat,               brim_ears_max_angle))
    ((ConfigOptionBool,                brim_ears_outer_only))
    ((ConfigOptionFloat,               skirt_start_angle))
    ((ConfigOptionBool,                bridge_no_support))
    ((ConfigOptionFloat,               elefant_foot_compensation))
    ((ConfigOptionInt,                 elefant_foot_compensation_layers))
    ((ConfigOptionPercent,             elefant_foot_layers_density))
    ((ConfigOptionFloat,               max_bridge_length))
    ((ConfigOptionFloatOrPercent,      line_width))
    // Force the generation of solid shells between adjacent materials/volumes.
    ((ConfigOptionBool,                interface_shells))
    ((ConfigOptionFloat,               layer_height))
    ((ConfigOptionFloat,               mmu_segmented_region_max_width))
    ((ConfigOptionFloat,               mmu_segmented_region_interlocking_depth))
    // Paint Depth Stage 1 (docs/superpowers/specs/2026-08-31-paint-depth-design.md):
    // supersede mmu_segmented_region_max_width as the user-facing depth control -
    // mmu_segmented_region_max_width stays defined only so old project/preset files
    // still deserialize (see PrintConfigDef::handle_legacy_composite), but is no
    // longer read directly by the segmentation code (Task 2).
    // Image Fill (Phase 2, docs/superpowers/specs/2026-09-07-imagemap-phase2-imagefill.md).
    // TWO keys, and the reason each earns its place:
    //  * image_fill_params carries one application's settings - the image's content hash, the
    //    projection, the axis, the allowed filaments, the subdivision depth - as a compact
    //    `k=v;k=v` string. It rides ModelVolume::config, a ModelConfigObject that already
    //    exists, which is what lets Image Fill be re-editable after a reload WITHOUT adding an
    //    ObjectBase-derived member anywhere (the plan's section 5.4 rule, and the thing Bar A's
    //    "; model label id" check gates). It is descriptive only: the slicer reads the painting
    //    in mmu_segmentation_facets, never this.
    //  * image_fill_detail is the project's default target facet size in millimetres for a new
    //    application. It belongs to the project rather than to AppConfig because the right value
    //    depends on the part (a 200 mm plaque and a 20 mm token want different numbers) and
    //    because reopening a project should offer the same default it was made with. 0 means
    //    "use the dialog's subdivision level as given", which is the shipped default and the
    //    reason this key changes nothing for anyone who never opens the dialog.
    // Both live on PrintObjectConfig, so a value stored on a ModelVolume is inert for slicing:
    // region_config_from_model_volume (PrintObject.cpp) applies only PrintRegionConfig keys from
    // a volume's config, so these cannot split or merge a region.
    ((ConfigOptionString,              image_fill_params))
    ((ConfigOptionFloat,               image_fill_detail))
    // Per-object prime towers (PR 5 of tests/design_per_object_prime_towers.md), read by Print::plan_object_towers():
    //  * object_prime_tower: the object's copies get a tower (D13 opt-out, object settings only);
    //  * prime_tower_offset_x/y: where the user dragged the tower, from the copy's bounding-box centre to the tower's
    //    front left corner (0, 0 = placed automatically). Developer keys outside the settings lists, saved with the
    //    object in model_settings.config. All three change psWipeTower and the G-code only.
    ((ConfigOptionBool,                object_prime_tower))
    ((ConfigOptionFloat,               prime_tower_offset_x))
    ((ConfigOptionFloat,               prime_tower_offset_y))
    ((ConfigOptionEnum<PaintDepthMode>, paint_depth_mode))
    ((ConfigOptionInt,                 paint_depth_walls))
    ((ConfigOptionFloat,               paint_depth_mm))
    // Paint Depth Stage 2 (Task 3 item 2): default true keeps today's behavior (sparse
    // infill painted like walls/solid infill). false keeps a bounded claim's sparse infill
    // in the base filament (PrintApply.cpp's generate_print_object_regions /
    // verify_update_print_object_regions - the region-override site).
    ((ConfigOptionBool,                paint_infill_override))
    // Paint Depth follow-up (item 1, .superpowers/sdd/2026-08-31-paint-depth/interclaim-
    // absorb-report.md "still open" / shell-setting-and-gapfill-report.md, user decision
    // 2026-09-01): default true keeps today's behavior - has_bounded_paint_depth() forces
    // solid shells at every color Z-interface (PrintObject.cpp detect_surfaces_type() /
    // discover_vertical_shells(), and PerimeterGenerator.cpp's two mirrors of the same
    // flag - all four gated on this option, see those call sites). That solid-shell
    // forcing is what stops color bleeding through Z-boundaries, but it also creates many
    // narrow internal-solid patches that detect_narrow_internal_solid_infill reroutes to a
    // concentric pattern ("erratic square infill"), costing solid material and time. false
    // lets those four sites fall back to the user's plain interface_shells value instead.
    ((ConfigOptionBool,                paint_depth_solid_interfaces))
    ((ConfigOptionFloat,               raft_contact_distance))
    ((ConfigOptionFloat,               raft_expansion))
    ((ConfigOptionPercent,             raft_first_layer_density))
    ((ConfigOptionFloat,               raft_first_layer_expansion))
    ((ConfigOptionInt,                 raft_layers))
    ((ConfigOptionEnum<SeamPosition>,  seam_position))
    ((ConfigOptionBool,                staggered_inner_seams))
    ((ConfigOptionBool,                seam_prefer_part_joints))
    ((ConfigOptionFloat,               slice_closing_radius))
    ((ConfigOptionEnum<SlicingMode>,   slicing_mode))
    // EdgeSlicer: painted inset, see src/libslic3r/PaintedInset.hpp. Set in the Inset tool, no line on the process pages.
    ((ConfigOptionFloat,               inset_depth))
    ((ConfigOptionFloat,               inset_depth_2))
    ((ConfigOptionFloat,               inset_depth_3))
    ((ConfigOptionFloat,               inset_depth_4))
    ((ConfigOptionBool,                inset_edge_wall))
    // EdgeSlicer: curved (non-planar) top surfaces, see src/libslic3r/CurvedTops.cpp.
    ((ConfigOptionBool,                curved_tops_enabled))
    ((ConfigOptionInt,                 curved_tops_layers))
    ((ConfigOptionFloat,               curved_tops_max_angle))
    // EdgeSlicer, curved tops P4.
    ((ConfigOptionFloat,               curved_tops_nozzle_tolerance))
    ((ConfigOptionEnum<CurvedTopsPattern>, curved_tops_pattern))
    // EdgeSlicer, curved tops P3: developer overrides (Developer mode only, see CurvedTops.hpp).
    ((ConfigOptionFloat,               curved_tops_dev_angle_ceiling))
    ((ConfigOptionFloat,               curved_tops_dev_head_lowest_part))
    ((ConfigOptionFloat,               curved_tops_dev_clearance_margin))
    ((ConfigOptionFloat,               curved_tops_dev_flank_margin))
    ((ConfigOptionFloat,               curved_tops_dev_land_tolerance))
    ((ConfigOptionFloat,               curved_tops_dev_reach_margin))
    ((ConfigOptionFloat,               curved_tops_dev_speed_cap))
    ((ConfigOptionFloat,               curved_tops_dev_wipe_speed_cap))
    ((ConfigOptionFloat,               curved_tops_dev_safe_lift))
    ((ConfigOptionBool,                curved_tops_dev_contact_warning_only))
    ((ConfigOptionBool,                curved_tops_dev_allow_multiple_objects))
    ((ConfigOptionBool,                curved_tops_dev_allow_by_object))
    ((ConfigOptionBool,                curved_tops_dev_allow_multi_filament))
    ((ConfigOptionBool,                curved_tops_dev_allow_supports_in_reach))
    ((ConfigOptionBool,                curved_tops_dev_allow_material_beside))
    ((ConfigOptionBool,                curved_tops_dev_allow_z_contouring))
    ((ConfigOptionBool,                curved_tops_dev_allow_raft))
    ((ConfigOptionBool,                curved_tops_dev_allow_variable_layer_height))
    ((ConfigOptionBool,                curved_tops_dev_allow_tall_skirt))
    ((ConfigOptionBool,                curved_tops_dev_allow_unverified_head))
    ((ConfigOptionBool,                curved_tops_dev_nozzle_tolerance_unrecorded))
    ((ConfigOptionBool,                enable_support))
    // Automatic supports (generated based on support_threshold_angle).
    ((ConfigOptionEnum<SupportType>,   support_type))
    // Direction of the support pattern (in XY plane).`
    ((ConfigOptionFloat,               support_angle))
    ((ConfigOptionBool,                support_on_build_plate_only))
    ((ConfigOptionBool,                support_critical_regions_only))
    ((ConfigOptionBool,                support_remove_small_overhang))
    ((ConfigOptionFloat,               support_top_z_distance))
    ((ConfigOptionFloat,               support_bottom_z_distance))
    ((ConfigOptionInt,                 enforce_support_layers))
    ((ConfigOptionInt,                 support_filament))
    ((ConfigOptionFloatOrPercent,      support_line_width))
    // Per-nozzle process P2: per filament, the support line width of the filament's nozzle process.
    ((ConfigOptionFloatsOrPercents,    nozzle_support_line_width))
    ((ConfigOptionBool,                support_interface_not_for_body))
    // EdgeSlicer: support interface interlock (woven band under the top contact layer).
    ((ConfigOptionBool,                support_interface_interlock))
    ((ConfigOptionInt,                 support_interface_interlock_layers))
    ((ConfigOptionInt,                 support_interface_interlock_beam_lines))
    ((ConfigOptionBool,                support_interface_loop_pattern))
    ((ConfigOptionInt,                 support_interface_filament))
    // EdgeSlicer: the support interface filament's nozzle temperature, 0 = its own temperatures
    // (Print::support_interface_temperatures()).
    ((ConfigOptionInt,                 support_interface_nozzle_temperature))
    // Chameleon: when enabled, support material matches the filament of the model
    // geometry it touches or stands beside (interfaces/ironing/walls), instead of
    // always using the configured support filament.
    ((ConfigOptionBool,                support_filament_matching))
    ((ConfigOptionInt,                 support_interface_top_layers))
    ((ConfigOptionInt,                 support_interface_bottom_layers))
    // Spacing between interface lines (the hatching distance). Set zero to get a solid interface.
    ((ConfigOptionFloat,               support_interface_spacing))
    ((ConfigOptionFloats,               support_interface_speed))
    ((ConfigOptionEnum<SupportMaterialPattern>, support_base_pattern))
    ((ConfigOptionEnum<SupportMaterialInterfacePattern>, support_interface_pattern))
    // Spacing between support material lines (the hatching distance).
    ((ConfigOptionFloat,               support_base_pattern_spacing))
    ((ConfigOptionFloat,               support_expansion))
    ((ConfigOptionFloats,               support_speed))
    // OrcaSlicer #13459
    ((ConfigOptionFloatsOrPercents,     small_support_perimeter_speed))
    ((ConfigOptionFloats,               small_support_perimeter_threshold))
    ((ConfigOptionEnum<SupportMaterialStyle>, support_style))
    // BBS
    //((ConfigOptionBool,                independent_support_layer_height))
    // Orca internal thick bridge
    ((ConfigOptionBool,                thick_bridges))
    ((ConfigOptionBool,                thick_internal_bridges))
    ((ConfigOptionEnum<InternalBridgeFilter>,  dont_filter_internal_bridges))
    // Orca
    ((ConfigOptionEnum<EnableExtraBridgeLayer>,  enable_extra_bridge_layer))
    ((ConfigOptionPercent,              internal_bridge_density))
    // Overhang angle threshold.
    ((ConfigOptionInt,                 support_threshold_angle))
    ((ConfigOptionFloatOrPercent,      support_threshold_overlap))
    ((ConfigOptionFloat,               support_object_xy_distance))
    ((ConfigOptionFloat,               support_object_first_layer_gap))
    ((ConfigOptionBool,                support_ironing))
    ((ConfigOptionEnum<InfillPattern>, support_ironing_pattern))
    ((ConfigOptionPercent,             support_ironing_flow))
    ((ConfigOptionFloat,               support_ironing_spacing))
    // Bambu Studio 2.9.1.
    ((ConfigOptionFloat,               support_ironing_inset))
    ((ConfigOptionFloat,               support_ironing_speed))
    ((ConfigOptionFloat,               support_ironing_direction))
    // Ultra (over-support surfaces): over_support_surfaces / _flow / _speed used to live here.
    // Stage 5 of the support-sets plan moved them to PrintRegionConfig so a PART can carry them:
    // they describe the OBJECT's own bottom shell, not the support, and a part's own region is
    // where the fork already puts such a value. See the block in PrintRegionConfig below.
    ((ConfigOptionFloat,               xy_hole_compensation))
    ((ConfigOptionFloat,               xy_contour_compensation))
    // Bambu Studio 2.9.1: auto circle contour-hole compensation (coefficients are per filament, PrintConfig).
    ((ConfigOptionBool,                enable_circle_compensation))
    ((ConfigOptionFloat,               circle_compensation_manual_offset))
    ((ConfigOptionBool,                apply_scarf_seam_on_circles))
    ((ConfigOptionBool,                flush_into_objects))
    // BBS
    ((ConfigOptionBool,                flush_into_infill))
    ((ConfigOptionBool,                flush_into_support))
    // BBS
    ((ConfigOptionFloat,              tree_support_branch_distance))
    ((ConfigOptionFloat,              tree_support_tip_diameter))
    ((ConfigOptionFloat,              tree_support_branch_diameter))
    ((ConfigOptionFloat,              tree_support_branch_angle))
    ((ConfigOptionFloat,              tree_support_branch_diameter_angle))
    ((ConfigOptionFloat,              tree_support_angle_slow))
    ((ConfigOptionInt,                tree_support_wall_count))
    ((ConfigOptionBool,               tree_support_auto_brim))
    ((ConfigOptionFloat,              tree_support_brim_width))
    // Side stabilizers (Support/Stabilizers.hpp)
    ((ConfigOptionEnum<StabilizerMode>, stabilizer_supports))
    ((ConfigOptionFloat,              stabilizer_ring_spacing))
    ((ConfigOptionInt,                stabilizer_points_per_ring))
    ((ConfigOptionFloat,              stabilizer_tip_diameter))
    ((ConfigOptionFloat,              stabilizer_tip_gap))
    ((ConfigOptionFloat,              stabilizer_pillar_diameter))
    ((ConfigOptionFloat,              stabilizer_max_island_width))
    ((ConfigOptionFloat,              stabilizer_pillar_base_diameter))
    ((ConfigOptionBool,               stabilizer_bracing))
    ((ConfigOptionFloat,              stabilizer_brace_max_unbraced))
    ((ConfigOptionFloat,              stabilizer_brace_max_span))
    ((ConfigOptionEnum<StabilizerColumnShape>, stabilizer_column_shape))
    ((ConfigOptionFloat,              stabilizer_column_width))
    ((ConfigOptionFloat,              stabilizer_column_length))
    ((ConfigOptionFloat,              stabilizer_column_min_height))
    ((ConfigOptionInt,                stabilizer_wall_loops))
    ((ConfigOptionPercent,            stabilizer_infill_density))
    ((ConfigOptionEnum<InfillPattern>, stabilizer_infill_pattern))
    ((ConfigOptionFloat,              stabilizer_rib_tine_spacing))
    ((ConfigOptionFloat,              stabilizer_rib_grip_from))
    // Support fins (Support/Fins.hpp)
    ((ConfigOptionEnum<SupportFinsMode>, support_fins))
    ((ConfigOptionFloat,              support_fin_thickness))
    ((ConfigOptionFloat,              support_fin_depth))
    ((ConfigOptionFloat,              support_fin_height))
    ((ConfigOptionFloat,              support_fin_spacing))
    ((ConfigOptionFloat,              support_fin_gap))
    ((ConfigOptionFloat,              support_fin_tine_spacing))
    ((ConfigOptionFloat,              support_fin_tine_depth))
    ((ConfigOptionBool,               support_fin_tine_base_rows))
    ((ConfigOptionBool,               support_fin_lean_side_only))
    // Overhang fin walls (Support/FinWalls.hpp)
    ((ConfigOptionEnum<SupportFinWallsMode>, support_fin_walls))
    ((ConfigOptionFloat,              support_fin_wall_spacing))
    ((ConfigOptionEnum<SupportFinWallCutouts>, support_fin_wall_cutouts))
    // Support anchors (Support/SupportAnchors.hpp)
    ((ConfigOptionEnum<SupportAnchorsMode>, support_anchors))
    ((ConfigOptionEnum<SupportAnchorDirection>, support_anchor_direction))
    ((ConfigOptionFloat,              support_anchor_tip_diameter))
    ((ConfigOptionFloat,              support_anchor_gap))
    ((ConfigOptionInt,                support_anchor_count))
    ((ConfigOptionFloat,              support_anchor_spacing))
    ((ConfigOptionBool,               detect_narrow_internal_solid_infill))
    // ((ConfigOptionBool,               adaptive_layer_height))
    ((ConfigOptionFloat,              support_bottom_interface_spacing))
    ((ConfigOptionEnum<PerimeterGeneratorType>, wall_generator))
    ((ConfigOptionPercent,            wall_transition_length))
    ((ConfigOptionPercent,            wall_transition_filter_deviation))
    ((ConfigOptionFloat,              wall_transition_angle))
    ((ConfigOptionInt,                wall_distribution_count))
    ((ConfigOptionPercent,            min_feature_size))
    ((ConfigOptionPercent,            initial_layer_min_bead_width))
    ((ConfigOptionPercent,            min_bead_width))
    // EdgeSlicer (Fine detail P2, Cura's separate minimums): the line widths that decide when one wall line
    // splits into two (odd) and when a centre line is added between two (even). 0 = min_bead_width, as before.
    ((ConfigOptionPercent,            min_odd_wall_line_width))
    ((ConfigOptionPercent,            min_even_wall_line_width))

    // Orca
    ((ConfigOptionFloat,              wall_maximum_resolution))
    ((ConfigOptionFloat,              wall_maximum_deviation))
    ((ConfigOptionFloat,              make_overhang_printable_angle))
    ((ConfigOptionFloat,              make_overhang_printable_hole_size))
    ((ConfigOptionFloat,              tree_support_branch_distance_organic))
    ((ConfigOptionPercent,            tree_support_top_rate))
    ((ConfigOptionFloat,              tree_support_branch_diameter_organic))
    ((ConfigOptionFloat,              tree_support_branch_angle_organic))
    ((ConfigOptionEnum<GapFillTarget>,gap_fill_target))
    ((ConfigOptionFloat,              min_length_factor))

    // Move all acceleration and jerk settings to object
    ((ConfigOptionFloats,              default_acceleration))
    ((ConfigOptionFloats,              outer_wall_acceleration))
    ((ConfigOptionFloats,              inner_wall_acceleration))
    ((ConfigOptionFloats,              top_surface_acceleration))
    ((ConfigOptionFloats,              initial_layer_acceleration))
    ((ConfigOptionFloatsOrPercents,     bridge_acceleration))
    ((ConfigOptionFloatsOrPercents,     overhang_ramp_acceleration))
    ((ConfigOptionFloats,              travel_acceleration))
    // Snapmaker #937 / #980: first-layer travel override; 0 keeps the initial layer acceleration.
    ((ConfigOptionFloatOrPercent,      first_layer_travel_acceleration))
    ((ConfigOptionFloats,              initial_layer_travel_acceleration)) // BBS 2.9.1, per process variant; 0 = unset
    ((ConfigOptionFloatsOrPercents,     sparse_infill_acceleration))
    ((ConfigOptionFloatsOrPercents,     internal_solid_infill_acceleration))

    ((ConfigOptionFloats,              default_jerk))
    ((ConfigOptionFloats,              outer_wall_jerk))
    ((ConfigOptionFloats,              inner_wall_jerk))
    ((ConfigOptionFloats,              infill_jerk))
    ((ConfigOptionFloats,              top_surface_jerk))
    ((ConfigOptionFloats,              initial_layer_jerk))
    ((ConfigOptionFloats,              travel_jerk))
    ((ConfigOptionFloatOrPercent,      first_layer_travel_jerk))
    ((ConfigOptionBool,               precise_z_height))
    ((ConfigOptionFloats,              default_junction_deviation))
        
    ((ConfigOptionBool, interlocking_beam))
    ((ConfigOptionFloat,interlocking_beam_width))
    ((ConfigOptionFloat,interlocking_orientation))
    ((ConfigOptionInt,  interlocking_beam_layer_count))
    ((ConfigOptionInt,  interlocking_depth))
    ((ConfigOptionInt,  interlocking_boundary_avoidance))

    // Orca: internal use only
    ((ConfigOptionBool,  calib_flowrate_topinfill_special_order)) // ORCA: special flag for flow rate calibration


)

// OrcaSlicer #18567 first_layer_infill_first and Orca #18462 external bridge fill, a class of
// their own: PrintRegionConfig is at MSVC's limit of macro nesting (fatal error C1009 with one
// option more). PrintRegionConfig derives from it, so the keys are still PrintRegionConfig keys and
// a part can carry them. Also the overflow for later PrintRegionConfig options, including the
// Orca #18468 wave-bridge keys that extend this list.
PRINT_CONFIG_CLASS_DEFINE(
    PrintRegionOverflowConfig,

    ((ConfigOptionBool,                 first_layer_infill_first))
    ((ConfigOptionEnum<InfillPattern>,  bridge_pattern))
    ((ConfigOptionEnum<InfillPattern>,  cantilever_bridge_pattern))
    ((ConfigOptionEnum<SurfaceFillOrder>, bridge_fill_order))
    ((ConfigOptionBool,                 bridge_global_fill))
    ((ConfigOptionBool,                 thick_wave_bridges))
    ((ConfigOptionFloatsOrPercents,     wave_bridge_speed))
    // Resin wells (ResinWells.hpp): region keys, so a part or modifier can carry them.
    ((ConfigOptionEnum<ResinWellMode>,  resin_well_mode))
    ((ConfigOptionInt,                  resin_rim_layers))
    ((ConfigOptionInt,                  resin_rim_wall_loops))
)

// This object is mapped to Perl as Slic3r::Config::PrintRegion.
PRINT_CONFIG_CLASS_DERIVED_DEFINE(
    PrintRegionConfig,
    (PrintRegionOverflowConfig),


    ((ConfigOptionInt,                  bottom_shell_layers))
    ((ConfigOptionFloat,                bottom_shell_thickness))
    // Bambu Studio keys; 0 = follow the bottom/top shell (see PrintConfig.cpp).
    ((ConfigOptionInt,                  bottom_color_penetration_layers))
    ((ConfigOptionFloat,                bridge_angle))
    ((ConfigOptionFloat,                internal_bridge_angle)) // ORCA: Internal bridge angle override
    ((ConfigOptionBool,                 relative_bridge_angle)) // ORCA: Relative bridge angle flag
    ((ConfigOptionFloat,                bridge_expansion_extra))
    ((ConfigOptionFloat,                bridge_flow))
    ((ConfigOptionFloatOrPercent,       bridge_line_width))
    ((ConfigOptionFloat,                internal_bridge_flow))
    ((ConfigOptionFloats,                bridge_speed))
    ((ConfigOptionFloatsOrPercents,       internal_bridge_speed))
    // Ultra (over-support surfaces): bottom surfaces that land on support with a non-zero top Z
    // distance are classified stBottomOverSupport instead of stBottomBridge and printed with
    // these, not with the bridge settings right above them.
    // They are PrintRegionConfig members, not PrintObjectConfig ones, and that is what makes them
    // act PER PART: a ModelVolume carrying one of them gets its own PrintRegion
    // (apply_to_print_region_config, PrintObject.cpp) and GCode::extrude_infill applies the
    // region's config before extruding its infill. A part that carries none of them keeps the
    // object's value. docs/superpowers/specs/2026-09-05-over-support-surfaces.md and 2e of
    // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md.
    ((ConfigOptionBool,                 over_support_surfaces))
    ((ConfigOptionFloat,                over_support_flow))
    ((ConfigOptionFloat,                over_support_speed))
    ((ConfigOptionEnum<EnsureVerticalShellThickness>,   ensure_vertical_shell_thickness))
    ((ConfigOptionPercent,              top_surface_density))
    ((ConfigOptionPercent,               bottom_surface_density))
    ((ConfigOptionEnum<InfillPattern>,  top_surface_pattern))
    ((ConfigOptionEnum<InfillPattern>,  undertop_surface_pattern))
    ((ConfigOptionEnum<InfillPattern>,  bottom_surface_pattern))
    ((ConfigOptionEnum<SurfaceFillOrder>, top_surface_fill_order))
    ((ConfigOptionEnum<SurfaceFillOrder>, bottom_surface_fill_order))
    ((ConfigOptionBool,                 top_surface_global_fill))
    ((ConfigOptionBool,                 bottom_surface_global_fill))
    ((ConfigOptionEnum<InfillPattern>, internal_solid_infill_pattern))
    ((ConfigOptionFloatOrPercent,       outer_wall_line_width))
    // Per-nozzle process P2: per FILAMENT (index filament - 1), the line width the per-nozzle process of the
    // filament's nozzle gives each role; a missing or 0 entry leaves the region's own width
    // (stamp_nozzle_line_widths in region_config_from_model_volume).
    ((ConfigOptionFloatsOrPercents,     nozzle_outer_wall_line_width))
    ((ConfigOptionFloatsOrPercents,     nozzle_inner_wall_line_width))
    ((ConfigOptionFloatsOrPercents,     nozzle_sparse_infill_line_width))
    ((ConfigOptionFloatsOrPercents,     nozzle_internal_solid_infill_line_width))
    ((ConfigOptionFloatsOrPercents,     nozzle_top_surface_line_width))
    // Per-nozzle process P5: the locked-zag skin / skeleton widths, the same way.
    ((ConfigOptionFloatsOrPercents,     nozzle_skin_infill_line_width))
    ((ConfigOptionFloatsOrPercents,     nozzle_skeleton_infill_line_width))
    // Per-nozzle process P6: the bridge width, the same way.
    ((ConfigOptionFloatsOrPercents,     nozzle_bridge_line_width))
    // Per-nozzle process P8: per FILAMENT (index filament - 1), the region keys the process of the filament's tool
    // gives ("key = value" lines, nozzle_region_option_keys()); empty without per-tool processes
    // (stamp_nozzle_region_values in region_config_from_model_volume).
    ((ConfigOptionStrings,              nozzle_region_values))
    ((ConfigOptionFloats,                outer_wall_speed))
    ((ConfigOptionFloat,                infill_direction))
    ((ConfigOptionFloat,                solid_infill_direction))
    ((ConfigOptionFloat,                top_layer_direction))
    ((ConfigOptionFloat,                bottom_layer_direction))
    ((ConfigOptionString,               solid_infill_rotate_template))
    ((ConfigOptionBool,                 symmetric_infill_y_axis))
    ((ConfigOptionBool,                 infill_complete_top))
    ((ConfigOptionFloat,                infill_shift_step))
    ((ConfigOptionString,               sparse_infill_rotate_template))
    ((ConfigOptionPercent,              sparse_infill_density))
    ((ConfigOptionEnum<InfillPattern>,  sparse_infill_pattern))
    ((ConfigOptionPercent,              sparse_infill_smooth_factor))
    ((ConfigOptionFloat,                lateral_lattice_angle_1))
    ((ConfigOptionFloat,                lateral_lattice_angle_2))
    ((ConfigOptionFloat,                infill_overhang_angle))
    ((ConfigOptionFloat,                lightning_overhang_angle))
    ((ConfigOptionFloat,                lightning_prune_angle))
    ((ConfigOptionFloat,                lightning_straightening_angle))
    ((ConfigOptionBool,                 align_infill_direction_to_model))
    ((ConfigOptionEnum<CenterOfSurfacePattern>, center_of_surface_pattern))
    ((ConfigOptionBool,                 separated_infills))
    // FDM hollowing (FDMHollowing.hpp). Region settings, so a part can override the object.
    ((ConfigOptionBool,                 hollow_interior))
    ((ConfigOptionFloat,                hollow_shell_thickness))
    ((ConfigOptionString,               extra_solid_infills))
    ((ConfigOptionEnum<FuzzySkinType>,  fuzzy_skin))
    ((ConfigOptionFloat,                fuzzy_skin_thickness))
    ((ConfigOptionFloat,                fuzzy_skin_point_distance))
    ((ConfigOptionBool,                 fuzzy_skin_first_layer))
    ((ConfigOptionEnum<NoiseType>,      fuzzy_skin_noise_type))
    ((ConfigOptionEnum<FuzzySkinMode>,  fuzzy_skin_mode))
    ((ConfigOptionFloat,                fuzzy_skin_scale))
    ((ConfigOptionInt,                  fuzzy_skin_octaves))
    ((ConfigOptionFloat,                fuzzy_skin_persistence))
    ((ConfigOptionBool,                 fuzzy_skin_skip_overhangs))
    ((ConfigOptionInt,                  fuzzy_skin_ripples_per_layer))
    ((ConfigOptionPercent,              fuzzy_skin_ripple_offset))
    ((ConfigOptionInt,                  fuzzy_skin_layers_between_ripple_offset))
    ((ConfigOptionFloats,                gap_infill_speed))
    ((ConfigOptionInt,                  sparse_infill_filament))
    ((ConfigOptionFloatOrPercent,       sparse_infill_line_width))
    ((ConfigOptionPercent,              infill_wall_overlap))
    ((ConfigOptionPercent,              top_bottom_infill_wall_overlap))
    ((ConfigOptionFloats,                sparse_infill_speed))
    ((ConfigOptionPercent, skeleton_infill_density))
    ((ConfigOptionPercent, skin_infill_density))
    // Locked Zag: the fill pattern each band is drawn with. ipCount ("same as the sparse infill
    // pattern") is the default and reproduces the pre-feature behaviour exactly, so an existing
    // Locked Zag profile slices byte-identically until the user picks something else.
    ((ConfigOptionEnum<InfillPattern>, locked_skin_infill_pattern))
    ((ConfigOptionEnum<InfillPattern>, locked_skeleton_infill_pattern))
    // Locked Zag skin follows the model's own top/bottom surfaces instead of a uniform
    // depth-offset band. Ported from BambuStudio (Fill.cpp Layer::set_outlook_range).
    ((ConfigOptionBool, infill_instead_top_bottom_surfaces))
    ((ConfigOptionFloat, infill_lock_depth))
    ((ConfigOptionFloat, skin_infill_depth))
    ((ConfigOptionFloatOrPercent, skin_infill_line_width))
    ((ConfigOptionFloatOrPercent, skeleton_infill_line_width))
    ((ConfigOptionBool, infill_combination))
    // Orca:
    ((ConfigOptionFloatOrPercent,                infill_combination_max_layer_height))
    ((ConfigOptionInt,                  fill_multiline))
    ((ConfigOptionEnum<InfillStrategy>, sparse_infill_strategy))
    ((ConfigOptionEnum<AdaptiveInfillMode>, adaptive_infill_mode))
    ((ConfigOptionPercent,              adaptive_infill_interior_density))
    ((ConfigOptionEnum<AdaptiveInfillGradient>, adaptive_infill_gradient))
    ((ConfigOptionBool,                 gyroid_optimized))
    // Ironing options
    ((ConfigOptionEnum<IroningType>, ironing_type))
    ((ConfigOptionEnum<InfillPattern>, ironing_pattern))
    ((ConfigOptionPercent, ironing_flow))
    ((ConfigOptionFloat, ironing_spacing))
    ((ConfigOptionFloat, ironing_inset))
    ((ConfigOptionFloat, ironing_direction))
    ((ConfigOptionFloats, ironing_speed))
    ((ConfigOptionFloat, ironing_angle))
    ((ConfigOptionBool, ironing_angle_fixed))
    // Orca #11194: filament ironing overrides (per filament, nil = use the process value)
    ((ConfigOptionPercentsNullable, filament_ironing_flow))
    ((ConfigOptionFloatsNullable, filament_ironing_spacing))
    ((ConfigOptionFloatsNullable, filament_ironing_inset))
    ((ConfigOptionFloatsNullable, filament_ironing_speed))
    // Detect bridging perimeters
    ((ConfigOptionBool, detect_overhang_wall))
    ((ConfigOptionBool, unsupported_wall_last))
    ((ConfigOptionInt, wall_filament))
    // Ultra: 0 = same as wall_filament
    ((ConfigOptionInt, outer_wall_filament))
    // Per modifier only (never in a preset): inside the modifier its filament wins over colour painting.
    // region_config_from_model_volume() keeps it only on a modifier that sets a filament; PrintApply keeps it
    // only on a painted part; painted regions are then never built over such a region.
    ((ConfigOptionBool, override_paint))
    ((ConfigOptionFloatOrPercent, inner_wall_line_width))
    ((ConfigOptionFloats, inner_wall_speed))
    // Total number of perimeters.
    ((ConfigOptionInt, wall_loops))
    ((ConfigOptionBool, alternate_extra_wall))
    ((ConfigOptionFloat, minimum_sparse_infill_area))
    ((ConfigOptionInt, solid_infill_filament))
    // EdgeSlicer: 0 = same as the outer wall (see top_surface_filament_1based() in Print.hpp)
    ((ConfigOptionInt, top_surface_filament))
    ((ConfigOptionInt, bottom_surface_filament))
    // EdgeSlicer: 0 = the filament of the ironed surface (see ironing_filament_1based() in Print.hpp)
    ((ConfigOptionInt, ironing_filament))
    ((ConfigOptionFloatOrPercent, internal_solid_infill_line_width))
    ((ConfigOptionFloats, internal_solid_infill_speed))
    // Detect thin walls.
    ((ConfigOptionBool, detect_thin_wall))
    // EdgeSlicer, Fine detail (P2): region keys, so a modifier can carry them. See FineDetail.hpp.
    ((ConfigOptionEnum<FineDetailLevel>, fine_detail))
    ((ConfigOptionPercent, thin_feature_line_width))
    ((ConfigOptionPercent, thin_feature_min_size))
    ((ConfigOptionFloat, fine_detail_speed))
    // Ultra: offset layers (interlocked half-layer-shifted odd walls)
    ((ConfigOptionBool, offset_layers))
    ((ConfigOptionFloatOrPercent, top_surface_line_width))
    ((ConfigOptionInt, top_shell_layers))
    ((ConfigOptionFloat, top_shell_thickness))
    ((ConfigOptionFloat, top_surface_expansion))
    ((ConfigOptionFloat, top_surface_expansion_margin))
    ((ConfigOptionEnum<TopSurfaceExpansionDirection>, top_surface_expansion_direction))
    ((ConfigOptionFloat, bottom_surface_expansion))
    ((ConfigOptionFloat, bottom_surface_expansion_margin))
    ((ConfigOptionEnum<TopSurfaceExpansionDirection>, bottom_surface_expansion_direction))
    ((ConfigOptionInt, top_color_penetration_layers))
    ((ConfigOptionFloats, top_surface_speed))
    //BBS
    ((ConfigOptionBools,                 enable_overhang_speed))
    // Bambu Studio 02.09.01.70 height slowdown (PrintConfig.hpp:1261-1267, PrintRegionConfig there too).
    ((ConfigOptionBools, enable_height_slowdown))
    ((ConfigOptionFloats, slowdown_start_height))
    ((ConfigOptionFloats, slowdown_start_speed))
    ((ConfigOptionFloats, slowdown_start_acc))
    ((ConfigOptionFloats, slowdown_end_height))
    ((ConfigOptionFloats, slowdown_end_speed))
    ((ConfigOptionFloats, slowdown_end_acc))
    ((ConfigOptionBool,                  overhang_shadow_inner_wall))
    ((ConfigOptionPercent,               overhang_shadow_speed_ratio))
    ((ConfigOptionPercent,               overhang_shadow_distance))
    ((ConfigOptionFloatsOrPercents,       overhang_1_4_speed))
    ((ConfigOptionFloatsOrPercents,       overhang_2_4_speed))
    ((ConfigOptionFloatsOrPercents,       overhang_3_4_speed))
    ((ConfigOptionFloatsOrPercents,       overhang_4_4_speed))
    ((ConfigOptionFloatsOrPercents,       overhang_totally_speed))
    ((ConfigOptionBool,                 only_one_wall_top))

    //SoftFever
    ((ConfigOptionFloatOrPercent,       min_width_top_surface))
    ((ConfigOptionBool,                 only_one_wall_first_layer))
    ((ConfigOptionBool,                 only_one_wall_bottom))
    ((ConfigOptionFloat,                print_flow_ratio))
    ((ConfigOptionFloatOrPercent,       seam_gap))
    ((ConfigOptionBool,                 role_based_wipe_speed))
    ((ConfigOptionFloatOrPercent,       wipe_speed))
    ((ConfigOptionBool,                 wipe_on_loops))
    ((ConfigOptionBool,                 wipe_inward))
    ((ConfigOptionFloatOrPercent,        wipe_inward_distance))
    ((ConfigOptionBool,                 wipe_before_external_loop))
    ((ConfigOptionBool,                 retract_after_outer_wall))
    ((ConfigOptionEnum<WallInfillOrder>, wall_infill_order))
    ((ConfigOptionBool,                 precise_outer_wall))
    ((ConfigOptionPercent,              bridge_density))
    ((ConfigOptionFloat,                 filter_out_gap_fill))
    ((ConfigOptionFloatsOrPercents,       small_perimeter_speed))
    ((ConfigOptionFloats,                small_perimeter_threshold))
    ((ConfigOptionFloat,                top_solid_infill_flow_ratio))
    ((ConfigOptionFloat,                bottom_solid_infill_flow_ratio))
    ((ConfigOptionFloatOrPercent,       infill_anchor))
    ((ConfigOptionFloatOrPercent,       infill_anchor_max))

    // Orca
    ((ConfigOptionBool,                 make_overhang_printable))
    ((ConfigOptionBool,                 extra_perimeters_on_overhangs))
    ((ConfigOptionBools,                 slowdown_for_curled_perimeters))
    ((ConfigOptionBool,                 hole_to_polyhole))
    ((ConfigOptionFloatOrPercent,       hole_to_polyhole_threshold))
    ((ConfigOptionBool,                 hole_to_polyhole_twisted))
    ((ConfigOptionInt,                  hole_to_polyhole_max_edges))
    ((ConfigOptionBool,                 overhang_reverse))
    ((ConfigOptionBool,                 overhang_reverse_internal_only))
    ((ConfigOptionFloatOrPercent,       overhang_reverse_threshold))
    ((ConfigOptionEnum<CounterboreHoleBridgingOption>, counterbore_hole_bridging))
    ((ConfigOptionEnum<WallSequence>,  wall_sequence))
    ((ConfigOptionBool,                is_infill_first))
    ((ConfigOptionBool,                small_area_infill_flow_compensation))
    ((ConfigOptionEnum<WallDirection>,  wall_direction))

    // Orca: seam slopes
    ((ConfigOptionEnum<SeamScarfType>,  seam_slope_type))
    ((ConfigOptionBool,                 seam_slope_conditional))
    ((ConfigOptionInt,                  scarf_angle_threshold))
    ((ConfigOptionFloatOrPercent,       seam_slope_start_height))
    ((ConfigOptionBool,                 seam_slope_entire_loop))
    ((ConfigOptionFloat,                seam_slope_min_length))
    ((ConfigOptionInt,                  seam_slope_steps))
    ((ConfigOptionBool,                 seam_slope_inner_walls))
    ((ConfigOptionFloatOrPercent,       scarf_joint_speed))
    ((ConfigOptionFloat,                scarf_joint_flow_ratio))
    ((ConfigOptionPercent,              scarf_overhang_threshold))

    // ZAA: Z contouring (Z anti-aliasing). Ported from OrcaSlicer PR #12736.
    ((ConfigOptionBool,                 zaa_enabled))
    ((ConfigOptionBool,                 zaa_dont_alternate_fill_direction))
    ((ConfigOptionFloat,                zaa_min_z))
    ((ConfigOptionFloat,                zaa_minimize_perimeter_height))
    ((ConfigOptionBool,                 zaa_speed_scaling))
    ((ConfigOptionFloat,                zaa_max_segment_rate))
)

PRINT_CONFIG_CLASS_DEFINE(
    MachineEnvelopeConfig,

    // Orca: whether emit machine limits into the beginning of the G-code.
    ((ConfigOptionBool,                 emit_machine_limits_to_gcode))
    // M201 X... Y... Z... E... [mm/sec^2]
    ((ConfigOptionFloats,               machine_max_acceleration_x))
    ((ConfigOptionFloats,               machine_max_acceleration_y))
    ((ConfigOptionFloats,               machine_max_acceleration_z))
    ((ConfigOptionFloats,               machine_max_acceleration_e))
    // M203 X... Y... Z... E... [mm/sec]
    ((ConfigOptionFloats,               machine_max_speed_x))
    ((ConfigOptionFloats,               machine_max_speed_y))
    ((ConfigOptionFloats,               machine_max_speed_z))
    ((ConfigOptionFloats,               machine_max_speed_e))

    // M204 P... R... T...[mm/sec^2]
    ((ConfigOptionFloats,               machine_max_acceleration_extruding))
    ((ConfigOptionFloats,               machine_max_acceleration_retracting))
    ((ConfigOptionFloats,               machine_max_acceleration_travel))

    // M205 X... Y... Z... E... [mm/sec]
    ((ConfigOptionFloats,               machine_max_jerk_x))
    ((ConfigOptionFloats,               machine_max_jerk_y))
    ((ConfigOptionFloats,               machine_max_jerk_z))
    ((ConfigOptionFloats,               machine_max_jerk_e))
    // M205 J... [mm]
    ((ConfigOptionFloats,               machine_max_junction_deviation))
    // M205 T... [mm/sec]
    ((ConfigOptionFloats,               machine_min_travel_rate))
    // M205 S... [mm/sec]
    ((ConfigOptionFloats,               machine_min_extruding_rate))
    // Bed-slinger mass model (A2L): Y-axis drive force [N] and bed mass [g], 0 = not modelled.
    ((ConfigOptionFloat,                machine_max_force_Y))
    ((ConfigOptionFloat,                machine_bed_mass_Y))

    //resonance avoidance ported from qidi slicer
    ((ConfigOptionBool,                 resonance_avoidance))
    ((ConfigOptionFloat,                min_resonance_avoidance_speed))
    ((ConfigOptionFloat,                max_resonance_avoidance_speed))

    //Orca: Input shaping
    ((ConfigOptionBool,                 input_shaping_emit))
    ((ConfigOptionEnum<InputShaperType>, input_shaping_type))
    ((ConfigOptionFloat,                input_shaping_freq_x))
    ((ConfigOptionFloat,                input_shaping_freq_y))
    ((ConfigOptionFloat,                input_shaping_damp_x))
    ((ConfigOptionFloat,                input_shaping_damp_y))
)

// This object is mapped to Perl as Slic3r::Config::GCode.
PRINT_CONFIG_CLASS_DEFINE(
    GCodeConfig,

    ((ConfigOptionString,              before_layer_change_gcode)) 
    ((ConfigOptionString,              printing_by_object_gcode)) 
    ((ConfigOptionFloats,              deretraction_speed))
    //BBS
    ((ConfigOptionBool,                enable_arc_fitting))
    ((ConfigOptionString,              machine_end_gcode))
    ((ConfigOptionBool,                unload_filaments_at_end))
    ((ConfigOptionStrings,             filament_end_gcode))
    ((ConfigOptionFloats,              filament_flow_ratio))
    ((ConfigOptionBools,               enable_pressure_advance))
    ((ConfigOptionFloats,              pressure_advance))
    // Orca: adaptive pressure advance and calibration model
    ((ConfigOptionBools,                adaptive_pressure_advance))
    ((ConfigOptionBools,                adaptive_pressure_advance_overhangs))
    ((ConfigOptionStrings,             adaptive_pressure_advance_model))
    ((ConfigOptionFloats,              adaptive_pressure_advance_bridges))
    //
    ((ConfigOptionFloat,               fan_kickstart))
    ((ConfigOptionBool,                fan_speedup_overhangs))
    ((ConfigOptionFloat,               fan_speedup_time))
    // ORCA: minimum PWM (as a percent 0-100) emitted when the part-cooling fan is asked for a non-zero speed.
    // Used to overcome the PWM start-up threshold on fans that cannot spool below a certain duty cycle.
    // A value of 0 (the default) leaves behaviour unchanged. A fan command of 0 (off) is always honoured.
    ((ConfigOptionInt,                 part_cooling_fan_min_pwm))
    ((ConfigOptionFloats,              filament_diameter))
    ((ConfigOptionFloats,              filament_density))
    ((ConfigOptionStrings,             filament_type))
    ((ConfigOptionStrings,             filament_ids))
    ((ConfigOptionBools,               filament_soluble))
    ((ConfigOptionBools,               filament_is_support))
    ((ConfigOptionFloats,              filament_cost))
    // Ultra: per-filament additive Z offset (applied for the first printing filament)
    ((ConfigOptionFloats,              filament_z_offset))
    ((ConfigOptionStrings,             default_filament_colour))
    ((ConfigOptionInts,                temperature_vitrification))  //BBS
    ((ConfigOptionInts,                fins_extrude_safe_temp))  //BBS 2.9.1: per-filament, read by custom G-code (H3C)
    ((ConfigOptionFloats,              filament_prime_volume))   //BBS 2.9.1: per-filament tower prime (Bambu Lab Type 1 towers)
    ((ConfigOptionFloats,              filament_prime_volume_nc))   // Orca #14800: the prime after a hotend change on one extruder
    // Orca #10780: the Type 1 tower purges each adhesiveness category into its own block.
    ((ConfigOptionInts,                filament_adhesiveness_category))
    ((ConfigOptionBools,               filament_is_high_temperature))
    ((ConfigOptionFloats,              filament_max_volumetric_speed))
    // BBS: flush settings and the pre-tower cooling of the BBL change_filament templates; nullable,
    // stored per flow variant (read them with get_value_at, ConfigFlowDomain::Filament).
    ((ConfigOptionIntsNullable,        filament_flush_temp))  // 0 = use nozzle_temperature_range_high
    ((ConfigOptionIntsNullable,        filament_flush_temp_fast))  // prime_volume_mode Fast; 0 = range high
    ((ConfigOptionFloatsNullable,      filament_flush_volumetric_speed))  // 0 = use filament_max_volumetric_speed
    ((ConfigOptionFloatsNullable,      filament_cooling_before_tower))  // °C below the print temperature
    ((ConfigOptionInts,                filament_pre_cooling_temperature_nc))  // Ultra (H2C rack): nozzle-change pre-cool target, 0 = off
    ((ConfigOptionInts,                filament_pre_cooling_temperature))  // BBS: extruder-change pre-cool target, 0 = off
    // BBS 2.9.1: the tower's nozzle-change ramming (WipeTower::ramming): length rammed by the outgoing filament
    // on an extruder change / a hotend change, the reverse travel after it, its volumetric speed (-1 = the
    // filament's maximum), and the idle-travel cooling that replaces a zero-length ramming on hotend_as_extruder.
    ((ConfigOptionFloats,              filament_change_length))
    ((ConfigOptionFloats,              filament_change_length_nc))
    ((ConfigOptionFloatsNullable,      filament_ramming_travel_time))
    ((ConfigOptionFloatsNullable,      filament_ramming_travel_time_nc))
    ((ConfigOptionFloatsNullable,      filament_ramming_volumetric_speed))
    ((ConfigOptionFloatsNullable,      filament_ramming_volumetric_speed_nc))
    ((ConfigOptionBools,               filament_idle_travel_cooling_enabled))
    ((ConfigOptionBools,               filament_pre_heating_enabled))  // BBS 2.9.1 H3C: pre-heat this filament's hotend
    ((ConfigOptionFloats,              filament_preheat_temperature_delta))  // BBS: idle-nozzle pre-heat stops this far below the print temperature
    // BBS (H2C rack): filament pulled back inside the outgoing hotend before it is parked. Nullable like upstream.
    ((ConfigOptionFloatsNullable,      filament_retract_length_nc))
    ((ConfigOptionInts,                required_nozzle_HRC))
    // BBS
    ((ConfigOptionBool,                scan_first_layer))
    ((ConfigOptionEnum<PowerLossRecoveryMode>, enable_power_loss_recovery)) // Orca #11582 / #11616
    ((ConfigOptionPoints,              thumbnail_size))
    // ((ConfigOptionBool,                spaghetti_detector))
    ((ConfigOptionBool,                gcode_add_line_number))
    ((ConfigOptionBool,                bbl_bed_temperature_gcode))
    ((ConfigOptionEnum<GCodeFlavor>,   gcode_flavor))
    ((ConfigOptionBool,                gcode_skip_config_block))

    ((ConfigOptionFloat,               time_cost)) 
    ((ConfigOptionString,              layer_change_gcode))
    ((ConfigOptionString,              time_lapse_gcode))

    ((ConfigOptionFloats,               max_volumetric_extrusion_rate_slope))
    ((ConfigOptionFloats,               max_volumetric_extrusion_rate_slope_segment_length))
    ((ConfigOptionBools,               extrusion_rate_smoothing_external_perimeter_only))

    // Edge: layer-time speed smoothing. Process options; G-code export only (Print::steps_gcode).
    ((ConfigOptionEnum<LayerTimeSpeedSmoothMode>, layer_time_speed_smoothing))
    ((ConfigOptionPercent,             layer_time_speed_max_variation))
    ((ConfigOptionPercent,             layer_time_speed_max_speedup))
    ((ConfigOptionPercent,             layer_time_speed_max_slowdown))
    ((ConfigOptionPercent,             layer_time_speed_max_time_increase))
    ((ConfigOptionEnum<LayerTimeSlowdownScope>, layer_time_speed_slowdown_scope))

    
    ((ConfigOptionPercents,            retract_before_wipe))
    // Orca
    ((ConfigOptionPercents,            retract_after_wipe))
    ((ConfigOptionFloats,              retraction_length))
    ((ConfigOptionFloats,              retract_length_toolchange))
    ((ConfigOptionInt,                 enable_long_retraction_when_cut))
    ((ConfigOptionFloats,              retraction_distances_when_cut))
    ((ConfigOptionBools,               long_retractions_when_cut))
    // BBS: per-filament long retraction on extruder change (dual-nozzle machines, e.g. H2D).
    // Nullable, mirroring BambuStudio PrintConfig.hpp so an absent value stays nil rather than 0.
    ((ConfigOptionFloatsNullable,      retraction_distances_when_ec))
    ((ConfigOptionBoolsNullable,       long_retractions_when_ec))
    ((ConfigOptionFloats,              z_hop))
    // BBS
    ((ConfigOptionBools,               z_hop_when_prime))
    ((ConfigOptionEnumsGeneric,        z_hop_types))
    ((ConfigOptionFloats,              travel_slope))
    ((ConfigOptionFloats,              retract_lift_above))
    ((ConfigOptionFloats,              retract_lift_below))
    ((ConfigOptionEnumsGeneric,        retract_lift_enforce))
    ((ConfigOptionFloats,              retract_restart_extra))
    ((ConfigOptionFloats,              retract_restart_extra_toolchange))
    ((ConfigOptionFloats,              retraction_speed))
    ((ConfigOptionString,              file_start_gcode))
    ((ConfigOptionString,              machine_start_gcode))
    ((ConfigOptionStrings,             filament_start_gcode))
    ((ConfigOptionBool,                single_extruder_multi_material))
    ((ConfigOptionBool,                manual_filament_change))
    ((ConfigOptionBool,                single_extruder_multi_material_priming))
    ((ConfigOptionEnum<ToolChangeOrderingType>, toolchange_ordering))
    ((ConfigOptionString,              toolchange_cyclic_order))
    ((ConfigOptionBool,                toolchange_cyclic_first_layer))
    ((ConfigOptionBool,                wipe_tower_no_sparse_layers))
    ((ConfigOptionBool,                wipe_tower_sparse_layers_combination))
    ((ConfigOptionString,              change_filament_gcode))
    ((ConfigOptionString,              change_extrusion_role_gcode))
    ((ConfigOptionString,              process_change_extrusion_role_gcode))
    ((ConfigOptionStrings,             filament_change_extrusion_role_gcode))
    ((ConfigOptionFloats,               travel_speed))
    ((ConfigOptionFloat,               travel_speed_z))
    ((ConfigOptionBool,                silent_mode))
    ((ConfigOptionString,              machine_pause_gcode))
    ((ConfigOptionString,              template_custom_gcode))
    //BBS
    ((ConfigOptionEnum<NozzleType>,    nozzle_type))
    ((ConfigOptionInt,                 nozzle_hrc))
    ((ConfigOptionBool,                auxiliary_fan))
    ((ConfigOptionBool,                support_air_filtration))
    ((ConfigOptionEnum<PrinterStructure>,printer_structure))
    ((ConfigOptionBool,                farthest_point_timelapse))
    ((ConfigOptionBool,                support_chamber_temp_control))


    // SoftFever
    ((ConfigOptionBool,                use_firmware_retraction))
    ((ConfigOptionBool,                use_relative_e_distances))
    ((ConfigOptionBools,                accel_to_decel_enable))
    ((ConfigOptionPercents,             accel_to_decel_factor))
    ((ConfigOptionFloatsOrPercents,      initial_layer_travel_speed))
    ((ConfigOptionBool,                bbl_calib_mark_logo))
    ((ConfigOptionBool,                disable_m73))

    // Orca: mmu
    ((ConfigOptionFloat,               cooling_tube_retraction))
    ((ConfigOptionFloat,               cooling_tube_length))
    ((ConfigOptionBool,                high_current_on_filament_swap))
    ((ConfigOptionFloat,               parking_pos_retraction))
    ((ConfigOptionFloat,               extra_loading_move))
    ((ConfigOptionFloat,               machine_load_filament_time))
    ((ConfigOptionFloat,               machine_switch_extruder_time))
    ((ConfigOptionBool,                group_algo_with_time))
    ((ConfigOptionFloat,               machine_tool_change_time))
    // Ultra: fixed startup/prepare seconds added to the print time estimate
    ((ConfigOptionFloat,               machine_prepare_time))
    ((ConfigOptionBool,                tool_change_temprature_wait))
    ((ConfigOptionFloat,               machine_unload_filament_time))
    ((ConfigOptionFloats,              filament_loading_speed))
    ((ConfigOptionFloats,              filament_loading_speed_start))
    ((ConfigOptionFloats,              filament_unloading_speed))
    ((ConfigOptionFloats,              filament_unloading_speed_start))
    ((ConfigOptionFloats,              filament_toolchange_delay))
    ((ConfigOptionInts,                filament_cooling_moves))
    ((ConfigOptionFloats,              filament_cooling_initial_speed))
    ((ConfigOptionFloats,              filament_minimal_purge_on_wipe_tower))
    ((ConfigOptionFloats,              filament_cooling_final_speed))
    ((ConfigOptionStrings,             filament_ramming_parameters))
    ((ConfigOptionBools,               filament_multitool_ramming))
    ((ConfigOptionFloats,              filament_multitool_ramming_volume))
    ((ConfigOptionFloats,              filament_multitool_ramming_flow))
    ((ConfigOptionFloats,              filament_stamping_loading_speed))
    ((ConfigOptionFloats,              filament_stamping_distance))
    ((ConfigOptionEnum<WipeTowerType>, wipe_tower_type))
    ((ConfigOptionBool,                purge_in_prime_tower))
    ((ConfigOptionBool,                enable_filament_ramming))
    ((ConfigOptionBool,                tool_change_on_wipe_tower))
    ((ConfigOptionBool,                wait_for_temp_on_wipe_tower))
    ((ConfigOptionBool,                toolchange_prime_in_model))
    ((ConfigOptionFloat,                ramming_line_width_ratio))
    ((ConfigOptionBool,                enable_change_pressure_when_wiping))
    ((ConfigOptionFloat,                ramming_pressure_advance_value))
    ((ConfigOptionBool,                support_multi_bed_types))

    // Small Area Infill Flow Compensation
    ((ConfigOptionStrings,              small_area_infill_flow_compensation_model))

    ((ConfigOptionBool,                has_scarf_joint_seam))

    // Snapmaker: flow-variant
    ((ConfigOptionEnumsGeneric,        filament_volume_type))
    ((ConfigOptionString,              filament_grouping_mode))
    ((ConfigOptionInt,                 project_schema_version))
    ((ConfigOptionStrings,             filament_flow_support))
    ((ConfigOptionStrings,             process_flow_support))
    ((ConfigOptionStrings,             printer_flow_support))
    ((ConfigOptionInts,                filament_flow_step_size))

    // Ultra (dual-nozzle): struct members for the new multi-extruder options so they enter
    // FullPrintConfig::defaults() and are not stripped by Preset::remove_invalid_keys. Preset-TYPE
    // (printer/filament/project) is decided by the s_Preset_*_options / s_project_options lists, not
    // by which struct they sit in, so they are grouped here. Nullable defs use their base type
    // (machine_max_acceleration_x convention).
    ((ConfigOptionEnumsGeneric,        nozzle_volume_type))
    ((ConfigOptionEnumsGeneric,        extruder_type))
    ((ConfigOptionEnumsGeneric,        default_nozzle_volume_type))
    ((ConfigOptionEnumsGeneric,        extruder_nozzle_volume_type))
    ((ConfigOptionStrings,             extruder_variant_list))
    ((ConfigOptionStrings,             extruder_ams_count))
    ((ConfigOptionStrings,             extruder_nozzle_stats))
    ((ConfigOptionInts,                extruder_nozzle_count))
    ((ConfigOptionInts,                extruder_max_nozzle_count))
    ((ConfigOptionInts,                printer_extruder_id))
    ((ConfigOptionStrings,             printer_extruder_variant))
    // Ultra (dual-nozzle): the process-scope extruder-variant layout (Bambu's print_extruder_id /
    // print_extruder_variant). Per-nozzle process P1: a print-level key (it was in PrintObjectConfig, where
    // nothing read it), so the G-code writer, Fill and the wipe towers resolve per-extruder process slots.
    ((ConfigOptionInts,                print_extruder_id))
    ((ConfigOptionStrings,             print_extruder_variant))
    // Per-nozzle process P1: the process preset chosen for each physical extruder ("" = the plate's
    // process) and whether the slicer reads the process keys' extruder slots (process_config_idx).
    ((ConfigOptionStrings,             nozzle_process_presets))
    // Per-nozzle process P8: each tool's unsaved changes to its process ("T2" then "key = value" lines, one entry per
    // tool) and the 1-based tools that need a process of their own and have none (Print::validate refuses them).
    ((ConfigOptionStrings,             nozzle_process_edits))
    ((ConfigOptionInts,                nozzle_process_missing))
    ((ConfigOptionBool,                process_extruder_values))
    // Per-nozzle process P6: explicit line widths per nozzle size / tool, and the nozzle the process's mm widths are for.
    ((ConfigOptionString,              process_nozzle_line_widths))
    ((ConfigOptionFloat,               line_width_nozzle_diameter))
    // Per-nozzle process P2: the 1-based physical extruder (tool) each filament prints on, 0 = its own
    // tool (the filament's index on a toolchanger). Only toolchangers use it (physical_extruder_for_filament).
    ((ConfigOptionInts,                filament_nozzle_assignment))
    // Per-nozzle process P4 (ToolSlots.hpp): the diameter dimension of the process slot layout, the printer's
    // opt-in to the per-tool slot model, the physical nozzle declaration, rack nozzle diameters (H2C), the
    // rack nozzle size per filament, and per-nozzle filament values.
    ((ConfigOptionFloats,              print_extruder_nozzle_diameter))
    ((ConfigOptionBool,                tool_slot_model))
    ((ConfigOptionBool,                support_filament_nozzle_mapping))
    ((ConfigOptionStrings,             extruder_rack_nozzle_diameter))
    ((ConfigOptionFloats,              filament_rack_nozzle_diameter))
    // Per-nozzle process P9 (H2C rack slots as tools, NozzleProcess.hpp "P9"): the rack slot each filament is pinned to
    // (1-based, 0 = none), the process each rack slot uses ("T2.3" then the name), the rack nozzle sizes of this project
    // (one text per extruder, "" = the printer preset's), and two internal keys filled while slicing: the slot ids that
    // need a process and have none, and per filament the process slot it reads (-1 = the extruder's).
    ((ConfigOptionInts,                filament_rack_nozzle_slot))
    ((ConfigOptionInts,                filament_side_pin))
    ((ConfigOptionStrings,             nozzle_slot_process_presets))
    ((ConfigOptionStrings,             extruder_rack_nozzle_override))
    ((ConfigOptionStrings,             nozzle_slot_process_missing))
    ((ConfigOptionInts,                nozzle_filament_process_slot))
    // Chip-scope fix: per filament, the tool its per-nozzle values were filled for (internal, realign_nozzle_filament_values).
    ((ConfigOptionStrings,             nozzle_filament_tool))
    // H3C fix: per filament, the layer height of the process chosen for its nozzle, 0 = none (internal, NozzleProcess.hpp).
    ((ConfigOptionFloatsOrPercents,    nozzle_layer_height))
    // Per-nozzle process P7: the nozzle size each extruder carries in this project (0 = the preset's). NozzleOverride.hpp.
    ((ConfigOptionFloats,              nozzle_diameter_override))
    ((ConfigOptionStrings,             filament_nozzle_variants))
    ((ConfigOptionInt,                 master_extruder_id))
    ((ConfigOptionInts,                physical_extruder_map))
    ((ConfigOptionPointsGroups,        extruder_printable_area))
    ((ConfigOptionFloats,              extruder_printable_height))
    ((ConfigOptionFloats,              grab_length))
    ((ConfigOptionFloats,              hotend_cooling_rate))
    ((ConfigOptionFloats,              hotend_heating_rate))
    ((ConfigOptionFloats,              hotend_cooling_rate_on_rack)) // BBS 2.9.1 H3C: idle hotend in the rack
    ((ConfigOptionBool,                enable_pre_heating))  // BBS: idle-nozzle pre-cooling / pre-heating (GCode/PreCoolingInjector)
    ((ConfigOptionInts,                nozzle_flush_dataset))
    ((ConfigOptionStrings,             filament_extruder_variant))
    ((ConfigOptionInts,                filament_self_index))
    ((ConfigOptionBool,                enable_filament_dynamic_map))
    ((ConfigOptionBool,                has_filament_switcher))
    ((ConfigOptionBool,                handle_hotend_as_extruder)) // BBS 2.9.1 H3C: rack hotends keep their filament
    ((ConfigOptionEnum<PrimeVolumeMode>, prime_volume_mode))
    ((ConfigOptionEnum<FilamentMapMode>, filament_map_mode))
    ((ConfigOptionInts,                filament_map))
    ((ConfigOptionInts,                filament_map_2))
    ((ConfigOptionInts,                filament_volume_map))
    ((ConfigOptionInts,                filament_nozzle_map))
)

// Bambu Studio 2.9.1 Type 1 tower options of the H3C, a class of their own: GCodeConfig and PrintConfig are at
// MSVC's limit of macro nesting (fatal error C1009 with one option more). Also the overflow for later
// GCodeConfig-style options (filament_metal_stickiness).
PRINT_CONFIG_CLASS_DEFINE(
    PrintTowerConfig,

    // Bambu Studio 2.9.1 (H3C): tower speed on hotend_as_extruder printers, slowdown at the end of a tower
    // visit, the purge-start line ironing and its speed, the side scrape after a tool change.
    ((ConfigOptionFloat,              prime_tower_feedrate_factor))
    ((ConfigOptionPercent,            prime_tower_tail_speed_factor))
    ((ConfigOptionFloat,              prime_tower_tail_slowdown_volume))
    ((ConfigOptionBool,               prime_tower_line_ironing))
    ((ConfigOptionFloat,              prime_tower_ironing_speed))
    ((ConfigOptionBool,               prime_tower_side_scrape))
    ((ConfigOptionEnum<SideScrapeFace>, prime_tower_side_scrape_face))
    ((ConfigOptionFloat,              prime_tower_side_scrape_length))
    ((ConfigOptionFloat,              prime_tower_side_scrape_height))
    ((ConfigOptionFloat,              prime_tower_side_scrape_speed))
    ((ConfigOptionFloat,              prime_tower_side_scrape_wall_gap))
    ((ConfigOptionFloat,              prime_tower_side_scrape_point_spacing))
    ((ConfigOptionFloat,              prime_tower_side_scrape_along_length))
    // Per-row speed multipliers of the tower purge ("" = the built-in ramp), per filament.
    ((ConfigOptionStrings,            filament_prime_tower_speed_factor_curve))
    // Bambu Studio 2.9.1 tower interface features (enable_tower_interface_features): the firmware purge of a contact
    // layer tool change (M620.13 L in the H2 / H3C change_filament_gcode), per filament.
    ((ConfigOptionFloats,             filament_tower_interface_purge_volume))
    // Orca #12266: set the print temperature back as an interface purge starts, so the nozzle cools during it.
    ((ConfigOptionBool,               enable_tower_interface_cooldown_during_tower))
    // Not a tower option: Bambu Studio 02.09.01.70 filament_metal_stickiness, read by reduce_infill_retraction_mode
    // = Auto (GCode.cpp). It lives here because GCodeConfig is at the macro nesting limit (C1009).
    ((ConfigOptionEnumsGeneric,       filament_metal_stickiness))
    // Not tower options either: Bambu Studio 02.09.01.70 filament overhang overrides (Filament > Setting Overrides >
    // Speed), per flow variant; read through filament_overhang_override(). Here for the same C1009 reason.
    ((ConfigOptionBoolsNullable,      override_process_overhang_speed))
    ((ConfigOptionBoolsNullable,      filament_enable_overhang_speed))
    ((ConfigOptionFloatsNullable,     filament_overhang_1_4_speed))
    ((ConfigOptionFloatsNullable,     filament_overhang_2_4_speed))
    ((ConfigOptionFloatsNullable,     filament_overhang_3_4_speed))
    ((ConfigOptionFloatsNullable,     filament_overhang_4_4_speed))
    ((ConfigOptionFloatsNullable,     filament_overhang_totally_speed))
    ((ConfigOptionFloatsNullable,     filament_bridge_speed))
    // Orca #14685: the printer has a cooling filter (not air filtration); the cooling filter is fitted (read by machine G-code).
    ((ConfigOptionBool,               support_cooling_filter))
    ((ConfigOptionBool,               cooling_filter_enabled))
    // Orca #10780 / #12688: cap the flow at the fit of layer height and line width too; the fit "a b c d e f"
    // (see VolumetricSpeedFit). Here for the same macro nesting limit.
    ((ConfigOptionBoolsNullable,      filament_adaptive_volumetric_speed))
    ((ConfigOptionStrings,            volumetric_speed_coefficients))
    // Edge: the user's own table instead of the fit (AdaptiveFlowTable), and the filament's speed limit in mm/s, 0 = none
    // (ResolvedFilamentFlow::max_print_speed). Same reason.
    ((ConfigOptionStrings,            filament_adaptive_flow_table))
    ((ConfigOptionFloats,             filament_max_print_speed))
    // Edge (tower cool phase 3): printer, cap of the outgoing tool's computed cool-down dwell on the Type 2 tower (s).
    // Here for the same macro nesting limit.
    ((ConfigOptionFloat,              tower_precool_max_time))
)

// BBS 2.9.2 P3C idle-nozzle floor, a class of its own: GCodeConfig and PrintConfig are at
// MSVC's limit of macro nesting (fatal error C1009 with one option more). Same split as
// PrintTowerConfig above.
PRINT_CONFIG_CLASS_DEFINE(
    PrintIdleFloorConfig,

    // BBS 2.9.2 P3C: idle-nozzle floor in C during pre-cooling (negative = no extra floor).
    ((ConfigOptionFloats,              min_temperature_when_ec))
    // EdgeSlicer Bed leveling tool (printer key; here for the same C1009 reason): 0 = Auto, N = tool N, read by the
    // start G-code through the bed_leveling_extruder placeholder.
    ((ConfigOptionInt,                 bed_leveling_tool))
    // U1 multiACE: ACE_SET_PURGE flush lengths around tool changes (printer key; here for the same C1009 reason).
    ((ConfigOptionBool,                multiace_purge_from_flush_volumes))
    // Edge: the flush multiplier a project starts with on this printer (PresetBundle::resolve_flush_multiplier;
    // printer key, here for the same C1009 reason).
    ((ConfigOptionFloat,               printer_flush_multiplier))
    // BBS: the printer flushes in Fast purge mode (A2L 0.4; printer key, here for the same C1009 reason).
    ((ConfigOptionBool,                support_fast_purge_mode))
    // EdgeSlicer print modes (Sovol M1D), here for the same C1009 reason. Printer keys: the printer offers the modes,
    // and the bed areas Copy and Mirror cannot print on (bed_exclude_area format). Project keys (s_project_options):
    // the mode and its tool. Read through resolve_print_mode() (PrintMode.hpp), never directly.
    ((ConfigOptionBool,                print_mode_support))
    ((ConfigOptionPoints,              print_mode_copy_exclude_area))
    ((ConfigOptionPoints,              print_mode_mirror_exclude_area))
    ((ConfigOptionEnum<PrintModeType>, print_mode))
    ((ConfigOptionInt,                 print_mode_tool))
    // Per extruder, what a filament on it takes from the per-nozzle processes (internal, realign_nozzle_filament_values).
    // Here for the same C1009 reason.
    ((ConfigOptionStrings,             nozzle_tool_values))
)

// Bambu Studio 02.09.01.70 auxiliary fans and pre-start fan time, a class of its own for the same MSVC macro
// nesting limit (C1009) as PrintIdleFloorConfig.
PRINT_CONFIG_CLASS_DEFINE(
    PrintAuxFanConfig,

    // The optional auxiliary fan (P10; the H3C's left fan) and its control (printer keys).
    ((ConfigOptionBool,                sync_auxiliary_fan_to_second_fan))
    ((ConfigOptionBool,                aux_fan_independent_control))
    ((ConfigOptionEnum<FanDirection>,  aux_fan_standard_side))
    // The auxiliary fans' own early layers and ramp, the optional fan's speed, and the early start of the part
    // fan before overhangs (filament keys).
    ((ConfigOptionInts,                close_additional_fan_first_x_layers))
    ((ConfigOptionFloats,              first_x_layer_fan_speed))
    ((ConfigOptionInts,                additional_fan_full_speed_layer))
    ((ConfigOptionInts,                optional_cooling_fan_speed))
    ((ConfigOptionInts,                close_optional_fan_first_x_layers))
    ((ConfigOptionFloats,              first_x_layer_optional_fan_speed))
    ((ConfigOptionInts,                optional_fan_full_speed_layer))
    ((ConfigOptionFloats,              pre_start_fan_time))
    // EdgeSlicer, part fan per tool: the Klipper fan name of each tool's own part cooling fan
    // (SET_FAN_SPEED FAN=<name>); "" = none (printer key, here for the same C1009 reason).
    ((ConfigOptionStrings,             tool_part_fan_name))
    // Edge: consistent layer time (tests/design_consistent_layer_time.md, PR 2; process keys, G-code export only),
    // here for the same C1009 reason.
    ((ConfigOptionBool,                consistent_layer_time))
    ((ConfigOptionFloat,               consistent_layer_time_target))
    ((ConfigOptionFloat,               consistent_layer_time_tolerance))
    ((ConfigOptionPercent,             consistent_layer_time_auto_percentile))
    ((ConfigOptionPercent,             consistent_layer_time_max_time_increase))
    ((ConfigOptionInt,                 consistent_layer_time_start_layer))
    ((ConfigOptionPercent,             consistent_layer_time_max_speedup))
    ((ConfigOptionPercent,             consistent_layer_time_max_slowdown))
    // Edge: consistent layer time PR 3, the wait for the rest of the target.
    ((ConfigOptionEnum<ConsistentLayerTimeWait>, consistent_layer_time_wait))
    ((ConfigOptionFloat,               consistent_layer_time_wait_retract))
    // Edge: consistent layer time PR 8, the nozzle temperature dip during long waits (opt-in).
    ((ConfigOptionInt,                 consistent_layer_time_dip))
    ((ConfigOptionFloat,               consistent_layer_time_dip_min_wait))
    // Edge: consistent layer time PR 4, the single-filament time tower (Type 1 prime tower).
    ((ConfigOptionBool,                consistent_layer_time_tower))
    ((ConfigOptionInt,                 consistent_layer_time_tower_loops))
    ((ConfigOptionFloat,               consistent_layer_time_tower_min_speed))
    // Edge: consistent layer time PR 10 (path 1), more sparse infill on short layers, chosen at slice time.
    ((ConfigOptionInt,                 consistent_layer_time_infill_lines_max))
    ((ConfigOptionPercent,             consistent_layer_time_infill_density_max))
)

// This object is mapped to Perl as Slic3r::Config::Print.
PRINT_CONFIG_CLASS_DERIVED_DEFINE(
    PrintConfig,
    (MachineEnvelopeConfig, GCodeConfig, PrintTowerConfig, PrintIdleFloorConfig, PrintAuxFanConfig),

    //BBS
    ((ConfigOptionInts,               additional_cooling_fan_speed))
    ((ConfigOptionBool,               reduce_crossing_wall))
    ((ConfigOptionFloatOrPercent,     max_travel_detour_distance))
    ((ConfigOptionPoints,             printable_area))
    //BBS: add bed_exclude_area
    ((ConfigOptionPoints,             bed_exclude_area))
    ((ConfigOptionPoints,             head_wrap_detect_zone))
    // BBS
    ((ConfigOptionString,             bed_custom_texture))
    ((ConfigOptionString,             bed_custom_model))
    ((ConfigOptionEnum<BedType>,      curr_bed_type))
    ((ConfigOptionInts,               cool_plate_temp))
    ((ConfigOptionInts,               textured_cool_plate_temp))
    ((ConfigOptionInts,               supertack_plate_temp))
    ((ConfigOptionInts,               eng_plate_temp))
    ((ConfigOptionInts,               hot_plate_temp)) // hot is short for high temperature
    ((ConfigOptionInts,               textured_plate_temp))
    ((ConfigOptionInts,               graphic_effect_plate_temp))
    ((ConfigOptionInts,               supertack_plate_temp_initial_layer))
    ((ConfigOptionInts,               cool_plate_temp_initial_layer))
    ((ConfigOptionInts,               textured_cool_plate_temp_initial_layer))
    ((ConfigOptionInts,               eng_plate_temp_initial_layer))
    ((ConfigOptionInts,               hot_plate_temp_initial_layer)) // hot is short for high temperature
    ((ConfigOptionInts,               textured_plate_temp_initial_layer))
    ((ConfigOptionInts,               graphic_effect_plate_temp_initial_layer))
    ((ConfigOptionBools,              enable_overhang_bridge_fan))
    ((ConfigOptionInts,               overhang_fan_speed))
    ((ConfigOptionEnumsGeneric,       overhang_fan_threshold))
    ((ConfigOptionEnum<PrintSequence>,print_sequence))
    ((ConfigOptionEnum<PrintOrder>,   print_order))
    ((ConfigOptionInts,               first_layer_print_sequence))
    ((ConfigOptionInts,               other_layers_print_sequence))
    ((ConfigOptionInt,                other_layers_print_sequence_nums))
    ((ConfigOptionBools,              slow_down_for_layer_cooling))
    ((ConfigOptionInts,               close_fan_the_first_x_layers))
    ((ConfigOptionEnum<DraftShield>,  draft_shield))
    ((ConfigOptionFloat,              extruder_clearance_dist_to_rod))//BBS
    ((ConfigOptionFloat,              extruder_clearance_height_to_rod))//BBs
    ((ConfigOptionFloat,              extruder_clearance_height_to_lid))//BBS
    ((ConfigOptionFloat,              extruder_clearance_radius))
    // Bambu Studio's clearance radius (its only one). Here read by the timelapse position picker;
    // by-object collision and arrange keep extruder_clearance_radius.
    ((ConfigOptionFloat,              extruder_clearance_max_radius))
    ((ConfigOptionFloat,              nozzle_height))
    // EdgeSlicer, curved tops on any printer: the user's own print head values (HeadClearance.hpp, HeadUserValues).
    ((ConfigOptionFloat,              head_nozzle_protrusion))
    ((ConfigOptionFloat,              head_max_surface_angle))
    ((ConfigOptionFloat,              head_nozzle_contact_record))
    ((ConfigOptionStrings,            extruder_colour))
    ((ConfigOptionPoints,             extruder_offset))
    ((ConfigOptionBools,              reduce_fan_stop_start_freq))
    ((ConfigOptionBools,              dont_slow_down_outer_wall))
    ((ConfigOptionFloats,             fan_cooling_layer_time))
    ((ConfigOptionStrings,            filament_colour))
    ((ConfigOptionStrings,            filament_multi_colors))
    ((ConfigOptionInts,               filament_colour_mode))
    ((ConfigOptionBools,              activate_air_filtration))
    ((ConfigOptionBools,              activate_air_filtration_during_print))
    ((ConfigOptionBools,              activate_air_filtration_on_completion))
    ((ConfigOptionInts,               during_print_exhaust_fan_speed))
    ((ConfigOptionInts,               complete_print_exhaust_fan_speed))
    ((ConfigOptionFloatOrPercent,     initial_layer_line_width))
    ((ConfigOptionFloat,              initial_layer_infill_line_width)) // Bambu Studio 02.09.01.70
    // Per-nozzle process P5: per FILAMENT (index filament - 1), the first-layer width of the per-nozzle process of
    // the filament's nozzle (0 = that process uses the role widths); empty without per-nozzle processes.
    ((ConfigOptionFloatsOrPercents,   nozzle_initial_layer_line_width))
    // Per-nozzle process P6: per FILAMENT, line_width for the filament's nozzle (the skirt's fallback width).
    ((ConfigOptionFloatsOrPercents,   nozzle_line_width))
    ((ConfigOptionFloat,              initial_layer_print_height))
    ((ConfigOptionFloats,              initial_layer_speed))

    //BBS
    ((ConfigOptionFloats,              initial_layer_infill_speed))
    ((ConfigOptionInts,               nozzle_temperature_initial_layer))
    ((ConfigOptionInts,               full_fan_speed_layer))
    // ORCA: explicit override for the part cooling fan speed on the first printed layer.
    ((ConfigOptionInts,               initial_layer_fan_speed))
    ((ConfigOptionFloats,               fan_max_speed))
    ((ConfigOptionFloats,             max_layer_height))
    ((ConfigOptionFloats,               fan_min_speed))
    ((ConfigOptionFloats,             min_layer_height))
    ((ConfigOptionFloat,              printable_height))
    ((ConfigOptionPoint,              best_object_pos))
    ((ConfigOptionFloats,             slow_down_min_speed))
    ((ConfigOptionFloats,             nozzle_diameter))
    ((ConfigOptionEnum<ReduceInfillRetractionMode>, reduce_infill_retraction_mode))
    ((ConfigOptionBool,               ooze_prevention))
    ((ConfigOptionString,             filename_format))
    ((ConfigOptionStrings,            post_process))
    ((ConfigOptionStrings,            slicing_pipeline_plugin))
    ((ConfigOptionString,             print_plugin_config_overrides))
    ((ConfigOptionFloat,              mixed_color_layer_height_a))
    ((ConfigOptionFloat,              mixed_color_layer_height_b))
    ((ConfigOptionBool,               mixed_filament_gradient_mode))
    ((ConfigOptionFloat,              mixed_filament_height_lower_bound))
    ((ConfigOptionFloat,              mixed_filament_height_upper_bound))
    ((ConfigOptionBool,               mixed_filament_advanced_dithering))
    ((ConfigOptionFloat,              mixed_filament_pointillism_pixel_size))
    ((ConfigOptionFloat,              mixed_filament_pointillism_line_gap))
    ((ConfigOptionBool,               mixed_filament_component_bias_enabled))
    ((ConfigOptionFloat,              mixed_filament_surface_indentation))
    ((ConfigOptionBool,               mixed_filament_region_collapse))
    ((ConfigOptionString,             mixed_filament_definitions))
    ((ConfigOptionInt,                mixed_filament_auto_gradient_choice))
    ((ConfigOptionInt,                mixed_filament_auto_gradient_physical_count))
    ((ConfigOptionFloat,              dithering_z_step_size))
    ((ConfigOptionBool,               dithering_local_z_mode))
    ((ConfigOptionBool,               enable_mixed_color_sublayer))
    ((ConfigOptionBool,               dithering_local_z_whole_objects))
    ((ConfigOptionBool,               dithering_local_z_infill))
    ((ConfigOptionBool,               dithering_local_z_direct_multicolor))
    ((ConfigOptionBool,               dithering_step_painted_zones_only))
    ((ConfigOptionString,             printer_model))
    ((ConfigOptionFloat,              resolution))
    ((ConfigOptionFloats,             retraction_minimum_travel))
    ((ConfigOptionBools,              retract_when_changing_layer))
    // Chameleon brim: which filament a brim extrusion is printed with.
    ((ConfigOptionEnum<BrimFilamentSource>, brim_filament_source))
    ((ConfigOptionFloat,              skirt_distance))
    ((ConfigOptionInt,                skirt_height))
    ((ConfigOptionInt,                skirt_loops))
    ((ConfigOptionEnum<SkirtType>,    skirt_type))
    ((ConfigOptionFloat,              skirt_speed))
    ((ConfigOptionBool,               single_loop_draft_shield))
    ((ConfigOptionFloat,              min_skirt_length))
    ((ConfigOptionFloats,             slow_down_layer_time))
    ((ConfigOptionBool,               spiral_mode))
    // Resolve an overlap between two normal parts by bounding-box volume rather than by
    // their order in ModelObject::volumes (see PrintObjectSlice.cpp).
    ((ConfigOptionBool,               enable_order_independent_overlap_carving))
    ((ConfigOptionBool,               spiral_mode_smooth))
    ((ConfigOptionFloatOrPercent,     spiral_mode_max_xy_smoothing))
    ((ConfigOptionFloat,              spiral_finishing_flow_ratio))
    ((ConfigOptionFloat,              spiral_starting_flow_ratio))
    ((ConfigOptionInt,                standby_temperature_delta))
    ((ConfigOptionFloat,                preheat_time))
    ((ConfigOptionInt,                delta_temperature))
    ((ConfigOptionInt,                preheat_steps))
    ((ConfigOptionInts,               nozzle_temperature))
    ((ConfigOptionBools,              wipe))
    // BBS
    ((ConfigOptionInts,               nozzle_temperature_range_low))
    ((ConfigOptionInts,               nozzle_temperature_range_high))
    ((ConfigOptionFloats,             wipe_distance))
    ((ConfigOptionBool,               enable_prime_tower))
    // H2 preload: pre-change every plate filament on layer 1 through the prime tower.
    ((ConfigOptionBool,               preload_all_filaments))
    // Per-object prime towers: keep a tower per multi-colour copy when printing by object.
    ((ConfigOptionBool,               prime_tower_per_object))
    // BBS: change wipe_tower_x and wipe_tower_y data type to floats to add partplate logic
    ((ConfigOptionFloats,             wipe_tower_x))
    ((ConfigOptionFloats,             wipe_tower_y))
    ((ConfigOptionFloat,              prime_tower_width))
    ((ConfigOptionFloat,              wipe_tower_per_color_wipe))
    ((ConfigOptionFloat,              wipe_tower_rotation_angle))
    ((ConfigOptionFloat,              prime_tower_brim_width))
    ((ConfigOptionBool,               prime_tower_brim_chamfer))
    ((ConfigOptionFloat,              prime_tower_brim_chamfer_max_width))
    ((ConfigOptionFloat,              wipe_tower_bridging))
    ((ConfigOptionPercent,            wipe_tower_extra_flow))
    ((ConfigOptionFloat,              local_z_wipe_tower_purge_lines))
    ((ConfigOptionFloats,             flush_volumes_matrix))
    ((ConfigOptionFloats,             flush_volumes_vector))

    // Orca: mmu support
    ((ConfigOptionFloat,              wipe_tower_cone_angle))
    ((ConfigOptionPercent,            wipe_tower_extra_spacing))
    ((ConfigOptionFloat,              wipe_tower_max_purge_speed))
    // Bambu Studio 2.9.1 prime tower options honoured by the Type 1 tower (0 = off).
    ((ConfigOptionFloat,              prime_tower_acceleration))
    ((ConfigOptionFloat,              prime_tower_line_width))
    ((ConfigOptionFloat,              prime_tower_wipe_speed))
    ((ConfigOptionFloat,              prime_tower_wipe_distance))
    // Orca #10780 / #15035: Type 1 tower block planner (purge line gap, internal ribs, flat ironing).
    ((ConfigOptionPercent,            prime_tower_infill_gap))
    ((ConfigOptionBool,               prime_tower_enable_framework))
    ((ConfigOptionBool,               prime_tower_flat_ironing))
    ((ConfigOptionEnum<WipeTowerWallType>,    wipe_tower_wall_type))
    ((ConfigOptionFloat,              wipe_tower_extra_rib_length))
    ((ConfigOptionFloat,              wipe_tower_rib_width))
    ((ConfigOptionBool,               wipe_tower_fillet_wall))
    ((ConfigOptionBool,               wipe_tower_wall_gap))
    ((ConfigOptionBool,               wipe_tower_stagger_toolchange_start))
    // Edge: Type 2 prime tower material-category bands (tests/design_type2_tower_material_blocks.md).
    ((ConfigOptionBool,               wipe_tower_material_blocks))
    // Edge: flush into the Type 1 prime tower instead of the purge chute (tests/design_tower_only_flush.md).
    ((ConfigOptionBool,               flush_into_prime_tower))
    // Edge: the shared tool pass for objects of different layer heights (tests/spike_shared_tool_pass.md).
    ((ConfigOptionBool,               mixed_layering_shared_pass))
    // Tower interface options (GCode/WipeTowerInterface.hpp), each off by default.
    ((ConfigOptionBool,               wipe_tower_interface_temp))
    ((ConfigOptionBool,               wipe_tower_interface_run_in))
    ((ConfigOptionBool,               wipe_tower_interface_extra_prime))
    ((ConfigOptionEnum<TowerInterfaceTrigger>, wipe_tower_interface_trigger))
    ((ConfigOptionEnum<TowerRunInTrigger>, wipe_tower_run_in_trigger))
    // Bambu Studio 2.9.1's switch for its tower interface features on contact layers: the Type 1 tower
    // (WipeTower) and change_filament_gcode (is_prime_tower_interface) read it. The options above stay
    // off on that tower while it is on; WipeTower2 ignores it.
    ((ConfigOptionBool,               enable_tower_interface_features))
    ((ConfigOptionInts,               filament_tower_interface_print_temp))
    ((ConfigOptionFloats,             filament_tower_interface_pre_extrusion_dist))
    ((ConfigOptionFloats,             filament_tower_interface_pre_extrusion_length))
    // Bambu Studio 2.9.1: auto circle compensation coefficients, one value per filament.
    ((ConfigOptionFloats,             circle_compensation_speed))
    ((ConfigOptionFloats,             diameter_limit))
    ((ConfigOptionFloats,             counter_coef_1))
    ((ConfigOptionFloats,             counter_coef_2))
    ((ConfigOptionFloats,             counter_coef_3))
    ((ConfigOptionFloats,             hole_coef_1))
    ((ConfigOptionFloats,             hole_coef_2))
    ((ConfigOptionFloats,             hole_coef_3))
    ((ConfigOptionFloats,             counter_limit_min))
    ((ConfigOptionFloats,             counter_limit_max))
    ((ConfigOptionFloats,             hole_limit_min))
    ((ConfigOptionFloats,             hole_limit_max))
    ((ConfigOptionInt,                wipe_tower_filament))
    ((ConfigOptionFloats,             wiping_volumes_extruders))
    ((ConfigOptionInts,       idle_temperature))
    ((ConfigOptionFloats, filament_tower_ironing_area))

    // BBS: wipe tower is only used for priming
    ((ConfigOptionFloat,              prime_volume))
    ((ConfigOptionFloat,              flush_multiplier))
    ((ConfigOptionFloats,             flush_multiplier_fast))
    ((ConfigOptionFloat,              z_offset))
    // BBS: project filaments
    ((ConfigOptionFloats,             filament_colour_new))
    // BBS: not in any preset, calculated before slicing
    ((ConfigOptionFloat,              nozzle_volume))
    ((ConfigOptionPoints,             start_end_points))
    ((ConfigOptionEnum<TimelapseType>,    timelapse_type))
    ((ConfigOptionString,             thumbnails))
    // BBS: move from PrintObjectConfig
    ((ConfigOptionBool, independent_support_layer_height))
    ((ConfigOptionBool,               combine_brims))
    // BBS port: Z overrides X/Y support distance
    ((ConfigOptionBool, top_z_overrides_xy_distance))
    // SoftFever
    ((ConfigOptionPercents,            filament_shrink))
    ((ConfigOptionPercents,            filament_shrinkage_compensation_z))
    ((ConfigOptionBool,                gcode_label_objects))
    ((ConfigOptionBool,                exclude_object))
    ((ConfigOptionFloat,               exclude_object_tolerance))
    ((ConfigOptionBool,                gcode_comments))
    ((ConfigOptionInts,                 slow_down_layers))
    ((ConfigOptionInts,                support_material_interface_fan_speed))
    ((ConfigOptionInts,                internal_bridge_fan_speed)) // ORCA: Add support for separate internal bridge fan speed control
    ((ConfigOptionInts,                ironing_fan_speed))
    // Orca: notes for profiles from PrusaSlicer
    ((ConfigOptionStrings,             filament_notes))
    ((ConfigOptionString,              notes))
    ((ConfigOptionString,              printer_notes))

    ((ConfigOptionBools,               activate_chamber_temp_control))
    ((ConfigOptionInts ,               chamber_temperature))
    ((ConfigOptionInts ,               chamber_minimal_temperature))
    
    // Orca: support adaptive bed mesh
    ((ConfigOptionFloat,               preferred_orientation))
    ((ConfigOptionPoint,               bed_mesh_min))
    ((ConfigOptionPoint,               bed_mesh_max))
    ((ConfigOptionPoint,               bed_mesh_probe_distance))
    ((ConfigOptionFloat,               adaptive_bed_mesh_margin))


)

// This object is mapped to Perl as Slic3r::Config::Full.
PRINT_CONFIG_CLASS_DERIVED_DEFINE0(
    FullPrintConfig,
    (PrintObjectConfig, PrintRegionConfig, PrintConfig)
)

// Validate the FullPrintConfig. Returns an empty string on success, otherwise an error message is returned.
std::map<std::string, std::string> validate(const FullPrintConfig &config, bool under_cli = false);

PRINT_CONFIG_CLASS_DEFINE(
    SLAPrintConfig,
    ((ConfigOptionString,     filename_format))
)

PRINT_CONFIG_CLASS_DEFINE(
    SLAPrintObjectConfig,

    ((ConfigOptionFloat, layer_height))

    //Number of the layers needed for the exposure time fade [3;20]
    ((ConfigOptionInt,  faded_layers))/*= 10*/

    ((ConfigOptionFloat, slice_closing_radius))

    // Enabling or disabling support creation
    ((ConfigOptionBool,  supports_enable))

    // Diameter in mm of the pointing side of the head.
    ((ConfigOptionFloat, support_head_front_diameter))/*= 0.2*/

    // How much the pinhead has to penetrate the model surface
    ((ConfigOptionFloat, support_head_penetration))/*= 0.2*/

    // Width in mm from the back sphere center to the front sphere center.
    ((ConfigOptionFloat, support_head_width))/*= 1.0*/

    // Radius in mm of the support pillars.
    ((ConfigOptionFloat, support_pillar_diameter))/*= 0.8*/

    // The percentage of smaller pillars compared to the normal pillar diameter
    // which are used in problematic areas where a normal pilla cannot fit.
    ((ConfigOptionPercent, support_small_pillar_diameter_percent))

    // How much bridge (supporting another pinhead) can be placed on a pillar.
    ((ConfigOptionInt,   support_max_bridges_on_pillar))

    // How the pillars are bridged together
    ((ConfigOptionEnum<SLAPillarConnectionMode>, support_pillar_connection_mode))

    // Generate only ground facing supports
    ((ConfigOptionBool, support_buildplate_only))

    // TODO: unimplemented at the moment. This coefficient will have an impact
    // when bridges and pillars are merged. The resulting pillar should be a bit
    // thicker than the ones merging into it. How much thicker? I don't know
    // but it will be derived from this value.
    ((ConfigOptionFloat, support_pillar_widening_factor))

    // Radius in mm of the pillar base.
    ((ConfigOptionFloat, support_base_diameter))/*= 2.0*/

    // The height of the pillar base cone in mm.
    ((ConfigOptionFloat, support_base_height))/*= 1.0*/

    // The minimum distance of the pillar base from the model in mm.
    ((ConfigOptionFloat, support_base_safety_distance)) /*= 1.0*/

    // The default angle for connecting support sticks and junctions.
    ((ConfigOptionFloat, support_critical_angle))/*= 45*/

    // The max length of a bridge in mm
    ((ConfigOptionFloat, support_max_bridge_length))/*= 15.0*/

    // The max distance of two pillars to get cross linked.
    ((ConfigOptionFloat, support_max_pillar_link_distance))

    // The elevation in Z direction upwards. This is the space between the pad
    // and the model object's bounding box bottom. Units in mm.
    ((ConfigOptionFloat, support_object_elevation))/*= 5.0*/

    /////// Following options influence automatic support points placement:
    ((ConfigOptionInt, support_points_density_relative))
    ((ConfigOptionFloat, support_points_minimal_distance))

    // Now for the base pool (pad) /////////////////////////////////////////////

    // Enabling or disabling support creation
    ((ConfigOptionBool,  pad_enable))

    // The thickness of the pad walls
    ((ConfigOptionFloat, pad_wall_thickness))/*= 2*/

    // The height of the pad from the bottom to the top not considering the pit
    ((ConfigOptionFloat, pad_wall_height))/*= 5*/

    // How far should the pad extend around the contained geometry
    ((ConfigOptionFloat, pad_brim_size))

    // The greatest distance where two individual pads are merged into one. The
    // distance is measured roughly from the centroids of the pads.
    ((ConfigOptionFloat, pad_max_merge_distance))/*= 50*/

    // The smoothing radius of the pad edges
    // ((ConfigOptionFloat, pad_edge_radius))/*= 1*/;

    // The slope of the pad wall...
    ((ConfigOptionFloat, pad_wall_slope))

    // /////////////////////////////////////////////////////////////////////////
    // Zero elevation mode parameters:
    //    - The object pad will be derived from the model geometry.
    //    - There will be a gap between the object pad and the generated pad
    //      according to the support_base_safety_distance parameter.
    //    - The two pads will be connected with tiny connector sticks
    // /////////////////////////////////////////////////////////////////////////

    // Disable the elevation (ignore its value) and use the zero elevation mode
    ((ConfigOptionBool, pad_around_object))

    ((ConfigOptionBool, pad_around_object_everywhere))

    // This is the gap between the object bottom and the generated pad
    ((ConfigOptionFloat, pad_object_gap))

    // How far to place the connector sticks on the object pad perimeter
    ((ConfigOptionFloat, pad_object_connector_stride))

    // The width of the connectors sticks
    ((ConfigOptionFloat, pad_object_connector_width))

    // How much should the tiny connectors penetrate into the model body
    ((ConfigOptionFloat, pad_object_connector_penetration))

    // /////////////////////////////////////////////////////////////////////////
    // Model hollowing parameters:
    //   - Models can be hollowed out as part of the SLA print process
    //   - Thickness of the hollowed model walls can be adjusted
    //   -
    //   - Additional holes will be drilled into the hollow model to allow for
    //   - resin removal.
    // /////////////////////////////////////////////////////////////////////////

    ((ConfigOptionBool, hollowing_enable))

    // The minimum thickness of the model walls to maintain. Note that the
    // resulting walls may be thicker due to smoothing out fine cavities where
    // resin could stuck.
    ((ConfigOptionFloat, hollowing_min_thickness))

    // Indirectly controls the voxel size (resolution) used by openvdb
    ((ConfigOptionFloat, hollowing_quality))

    // Indirectly controls the minimum size of created cavities.
    ((ConfigOptionFloat, hollowing_closing_distance))
)

enum SLAMaterialSpeed { slamsSlow, slamsFast };

PRINT_CONFIG_CLASS_DEFINE(
    SLAMaterialConfig,

    ((ConfigOptionFloat,                       initial_layer_height))
    ((ConfigOptionFloat,                       bottle_cost))
    ((ConfigOptionFloat,                       bottle_volume))
    ((ConfigOptionFloat,                       bottle_weight))
    ((ConfigOptionFloat,                       material_density))
    ((ConfigOptionFloat,                       exposure_time))
    ((ConfigOptionFloat,                       initial_exposure_time))
    ((ConfigOptionFloats,                      material_correction))
    ((ConfigOptionFloat,                       material_correction_x))
    ((ConfigOptionFloat,                       material_correction_y))
    ((ConfigOptionFloat,                       material_correction_z))
    ((ConfigOptionEnum<SLAMaterialSpeed>,      material_print_speed))
)

PRINT_CONFIG_CLASS_DEFINE(
    SLAPrinterConfig,

    ((ConfigOptionEnum<PrinterTechnology>,    printer_technology))
    ((ConfigOptionPoints,                     printable_area))
    ((ConfigOptionFloat,                      printable_height))
    ((ConfigOptionFloat,                      display_width))
    ((ConfigOptionFloat,                      display_height))
    ((ConfigOptionInt,                        display_pixels_x))
    ((ConfigOptionInt,                        display_pixels_y))
    ((ConfigOptionEnum<SLADisplayOrientation>,display_orientation))
    ((ConfigOptionBool,                       display_mirror_x))
    ((ConfigOptionBool,                       display_mirror_y))
    ((ConfigOptionFloats,                     relative_correction))
    ((ConfigOptionFloat,                      relative_correction_x))
    ((ConfigOptionFloat,                      relative_correction_y))
    ((ConfigOptionFloat,                      relative_correction_z))
    ((ConfigOptionFloat,                      absolute_correction))
    ((ConfigOptionFloat,                      elefant_foot_compensation))
    ((ConfigOptionFloat,                      elefant_foot_min_width))
    ((ConfigOptionFloat,                      gamma_correction))
    ((ConfigOptionFloat,                      fast_tilt_time))
    ((ConfigOptionFloat,                      slow_tilt_time))
    ((ConfigOptionFloat,                      area_fill))
    ((ConfigOptionFloat,                      min_exposure_time))
    ((ConfigOptionFloat,                      max_exposure_time))
    ((ConfigOptionFloat,                      min_initial_exposure_time))
    ((ConfigOptionFloat,                      max_initial_exposure_time))
)

PRINT_CONFIG_CLASS_DERIVED_DEFINE0(
    SLAFullPrintConfig,
    (SLAPrinterConfig, SLAPrintConfig, SLAPrintObjectConfig, SLAMaterialConfig)
)

#undef STATIC_PRINT_CONFIG_CACHE
#undef STATIC_PRINT_CONFIG_CACHE_BASE
#undef STATIC_PRINT_CONFIG_CACHE_DERIVED
#undef PRINT_CONFIG_CLASS_ELEMENT_DEFINITION
#undef PRINT_CONFIG_CLASS_ELEMENT_VISIT
#undef PRINT_CONFIG_CLASS_ELEMENT_VISIT_SELF
#undef PRINT_CONFIG_CLASS_COMMON_BODY
#undef PRINT_CONFIG_CLASS_DEFINE
#undef PRINT_CONFIG_CLASS_DERIVED_CLASS_LIST
#undef PRINT_CONFIG_CLASS_DERIVED_CLASS_LIST_ITEM
#undef PRINT_CONFIG_CLASS_DERIVED_DEFINE
#undef PRINT_CONFIG_CLASS_DERIVED_DEFINE0
#undef PRINT_CONFIG_CLASS_DERIVED_DEFINE1
#undef PRINT_CONFIG_CLASS_DERIVED_HASH
#undef PRINT_CONFIG_CLASS_DERIVED_EQUAL
#undef PRINT_CONFIG_CLASS_DERIVED_LESS
#undef PRINT_CONFIG_CLASS_DERIVED_APPLY_MEMBERS
#undef PRINT_CONFIG_CLASS_DERIVED_INITCACHE_ITEM
#undef PRINT_CONFIG_CLASS_DERIVED_INITCACHE
#undef PRINT_CONFIG_CLASS_DERIVED_INITIALIZER
#undef PRINT_CONFIG_CLASS_DERIVED_INITIALIZER_ITEM

// Ultra (H2C rack): true when at least one extruder carries more than one nozzle, i.e. the
// machine has a swappable nozzle rack (H2C: extruder_max_nozzle_count = 1,6). H2D is 1,1 and
// P1S has no such option, so both answer false. Same predicate ToolOrdering.cpp already uses.
bool has_nozzle_rack(const PrintConfig &config);

// Bambu Studio 2.9.1 handle_hotend_as_extruder (H3C): every rack hotend keeps its own filament, so
// a change to a hotend that already holds the next filament is a hotend swap, not an unload + load,
// and needs no flush. True when the printer sets the key, or for a single extruder with a rack
// (extruder_max_nozzle_count > 1), which also covers projects saved before the key was read.
bool hotend_as_extruder(const PrintConfig &config);
// Bambu Studio purge mode (prime_volume_mode, a process setting in Edge) as a slice uses it: Fast only on a printer that
// supports fast purging (support_fast_purge_mode, the A2L 0.4), Standard elsewhere. Saving is honoured where the Bambu
// Lab prime rule is (WipeTower::bambu_prime_volume()).
PrimeVolumeMode effective_prime_volume_mode(const PrintConfig &config);
// The flush multiplier of a change on this extruder (0-based): flush_multiplier_fast in Fast purge mode, else the
// printer's flush_multiplier.
double effective_flush_multiplier(const PrintConfig &config, size_t extruder = 0);
// Edge (tests/design_tower_only_flush.md): the printers whose filament-change flush can move to the prime tower (exact
// printer_model): X1, X1 Carbon, X1E, P1P, P1S (PR 1; plain G-code behind {if flush_length_N > 1}), A1 and A1 mini (PR 2,
// experimental; the same G-code flush, plus M620.10 A1 ... L[flush_length] to the firmware) and the H2S (PR 3, experimental;
// the firmware flushes M620.10 ... L[flush_length], which the tower mode sends as L0).
bool flush_into_prime_tower_supported(const std::string &printer_model);
// The supported printers where the mode is experimental: their firmware is handed the flush (M620.10 ... L) and may purge
// from the file's flush volumes after a load (H2S, owner test 2026-12-02; A1 / A1 mini untested). Their sliced files
// carry the flush volumes as zeros (Print::exports_zeroed_flush_volumes()).
bool flush_into_prime_tower_experimental(const std::string &printer_model);
// flush_into_prime_tower is on and the printer is one of those.
bool flush_into_prime_tower_active(const ConfigBase &config);
// D8: the share of the bed (0.2) above which a plate tower holding the flush raises a warning (SlicingTowerFlushLarge).
double tower_flush_large_share();
// tower_area (mm2, brim included) is more than tower_flush_large_share() of bed_area (mm2).
bool tower_flush_tower_too_large(double tower_area, double bed_area);
// The keys a sliced file's settings (the G-code config block and a .gcode.3mf's project_settings.config) write as zeros
// when an experimental printer (H2S, A1, A1 mini) flushed into the tower: the H2S firmware also purges from them after a
// load, even with M620.10 ... L0 (owner test 2026-12-02). Slicing reads the real values; only the export is zeroed.
const std::vector<std::string> &tower_flush_zeroed_keys();
// Sets every value of tower_flush_zeroed_keys() in config to 0, keeping the counts. Returns whether a value changed.
bool zero_tower_flush_keys(DynamicPrintConfig &config);

// Mixed nozzle sizes (Phase 1): map a 1-based FILAMENT index to the 0-based PHYSICAL extruder
// (nozzle) that filament prints through. nozzle_diameter, min_layer_height / max_layer_height and
// the rest of the per-extruder printer options are indexed by physical extruder, not by filament:
// on an H2D/H2C (2 nozzles, up to 16 filaments) `nozzle_diameter.get_at(filament - 1)` silently
// falls back to the FIRST nozzle for every filament past the second. filament_map (1-based) is the
// assignment the tool orderer already computed. On a Bambu grouping machine with a manual map it decides also when
// the plate has no more filaments than nozzles (filament_map_decides_extruder). filament_id == 0 means "use whatever tool is
// current" and resolves to extruder 0, matching what the old get_at(size_t(-1)) fallback did.
// Ported from OrcaSlicer PR #13782 (LixNix, "Printing with different nozzle sizes"),
// Flow.cpp::physical_extruder_for_filament.
size_t physical_extruder_for_filament(const PrintConfig &config, unsigned int filament_id);
// U1 multiACE (docs/wiki/U1-multiACE.md): a tool changer with more tools than heads. Its printer preset's
// physical_extruder_map has one entry per tool, T0..T<n-1>, and n is more than the nozzle count: tools from T4 up on the U1
// are "virtual tools" that a filament changer on the printer (multiACE+) feeds into one of the four heads at the tool change.
// The slicer writes their T numbers as they are; the printer decides which head and slot serves each one, so the slicer
// leaves the head temperatures to the printer (no standby, last-use or preheat lines). Returns n, or 0 for every other
// printer (a single-extruder multi-material printer, or a map no longer than the nozzle list, as on Bambu Lab printers).
size_t virtual_tool_count(const ConfigBase &config);
inline bool has_virtual_tools(const ConfigBase &config) { return virtual_tool_count(config) > 0; }
// Edge (U1 pre-cool design, tests/design_u1_precool_preheat.md section 6): a printer whose Type 2 prime tower can pre-cool
// the outgoing tool. Not a Bambu Lab printer, more than one extruder, not single-extruder multi-material, no virtual
// tools (U1 multiACE, D12), wipe_tower_type Type 2. The other conditions (enable_pre_heating, ooze prevention, the tower,
// a target) are checked where it is used.
bool tower_precool_printer(const ConfigBase &config, bool is_bbl_printer);
// Edge (D7): which filament precooling fields the slicer reads on this printer, for the filament Multimaterial page.
struct PreCoolFieldUse
{
    // "Extruder change" precooling target: enable_pre_heating on a Bambu Lab multi-nozzle printer (two nozzles, or rack
    // hotends driven as extruders) or on a tower_precool_printer().
    bool extruder_change_target = false;
    // "Extruder change" travel time after ramming: a Bambu Lab multi-nozzle printer always (its tower reads it without the
    // switch), a tower_precool_printer() with enable_pre_heating.
    bool extruder_change_travel = false;
    // "Hotend change" target and travel time: a Bambu Lab rack not driven as separate extruders (H2C).
    bool hotend_change = false;
    // Edge (tower cool phase 3, tests/design_u1_tower_cool_phase3.md 5.3): the printer's hotend_cooling_rate and
    // tower_precool_max_time, which size the outgoing tool's dwell on the tower: enable_pre_heating on a
    // tower_precool_printer(). (Bambu Lab printers keep their per-variant rate hidden.)
    bool tower_dwell = false;
};
PreCoolFieldUse precool_field_use(const ConfigBase &printer, bool is_bbl_printer);
// The same mapping from the raw values, for callers that only hold a DynamicPrintConfig or the
// preset bundle (the support overhang highlight in the 3D view).
// `assignment` is filament_nozzle_assignment (per-nozzle process P2): a filament with an entry 1..nozzle_count
// prints on that tool before any other rule. `map_decides` is filament_map_decides_extruder(config, nozzle_count):
// filament_map decides then whatever the filament count, where a printer with no more filaments than nozzles (a
// toolchanger) otherwise prints each filament on its own tool. The PrintConfig overload passes it.
size_t physical_extruder_for_filament(size_t nozzle_count, size_t filament_count, const std::vector<int> &filament_map, unsigned int filament_id,
                                      const std::vector<int> &assignment = {}, bool map_decides = false);
// Whether filament_map gives every filament's extruder however few filaments there are: a Bambu grouping machine
// (is_bambu_grouping_machine: H2D / H2C / X2D) with a manual map (filament_map_mode Manual or Nozzle Manual), or with an
// automatic one that is known before the cut (automatic_map_before_cut()). Any other automatic map is the grouping's
// result, written while slicing after the geometry was cut, so it does not decide here.
bool filament_map_decides_extruder(const ConfigBase &config, size_t nozzle_count);
// Whether an automatic map has to be known before the plate is cut: a Bambu grouping machine whose two nozzles would cut
// a filament's parts differently (nozzles_cut_differently()). Print::apply() decides it then (FilamentMapDecision.hpp).
// Reads settings only, never the map.
bool automatic_map_before_cut(const ConfigBase &config, size_t nozzle_count);
// The two nozzles differ in size, or in the widths, layer height or region settings their processes give a part
// (nozzle_tool_values). In project settings, where the processes are not filled in yet: in the process chosen for them
// (nozzle_process_presets, nozzle_process_edits). A High Flow next to a standard nozzle does not count.
bool nozzles_cut_differently(const std::vector<double> &nozzle_diameters, const ConfigBase &settings);
// The 0-based tool filament_nozzle_assignment puts 1-based `filament_id` on, or -1 when it names none.
int assigned_nozzle_for_filament(const std::vector<int> &assignment, size_t nozzle_count, unsigned int filament_id);
// Per-nozzle process P4: the nozzle diameter 1-based `filament_id` prints with: nozzle_diameter of its physical
// extruder (physical_extruder_for_filament), or the rack nozzle size it is pinned to (filament_rack_nozzle_diameter)
// when that extruder declares rack nozzle diameters (extruder_rack_nozzle_diameter, H2C). Without rack diameters
// it is exactly nozzle_diameter.get_at(physical_extruder_for_filament(config, filament_id)). ToolSlots.cpp.
double nozzle_diameter_for_filament(const PrintConfig &config, unsigned int filament_id);
// Per-nozzle process P4: the smallest physical nozzle, rack nozzles (extruder_rack_nozzle_diameter) included; the
// smallest nozzle_diameter when no rack diameters are declared. ToolSlots.cpp.
double min_physical_nozzle_diameter(const PrintConfig &config);

// Mixed nozzle sizes (Phase 3, UI): true when this machine may carry nozzles of different
// diameters at the same time - more than one physical extruder and NOT a single-extruder
// multi-material machine (an SEMM printer routes every filament through one physical nozzle, so
// there is nothing to mix). Toolchangers (Snapmaker U1) and dual-extruder machines
// (Bambu H2D / H2C / X2D) answer true; a P1S or an AMS-fed X1C answers false.
//
// Both overloads read only `nozzle_diameter` and `single_extruder_multi_material`, so the
// ConfigBase one works on a printer preset's own config as well as on a full PrintConfig.
bool supports_mixed_nozzle_diameters(const ConfigBase &config);
bool supports_mixed_nozzle_diameters(const PrintConfig &config);

// True when `nozzle_diameter` actually holds more than one distinct value (within EPSILON).
bool has_mixed_nozzle_diameters(const std::vector<double> &nozzle_diameters);
bool has_mixed_nozzle_diameters(const ConfigBase &config);

// The one-line summary the sidebar shows in place of a single variant string: "0.6" when every
// nozzle matches, "0.6 / 0.2" when they differ (in extruder order, duplicates kept so the reader
// can count heads). Empty when `nozzle_diameter` is missing or empty.
std::string nozzle_diameter_summary(const std::vector<double> &nozzle_diameters);
std::string nozzle_diameter_summary(const ConfigBase &config);

// nozzle_diameter_for_filament(const PrintConfig &, unsigned int), the nozzle diameter filament slot `filament_id`
// (1-based) prints through, is declared above (per-nozzle process P4: rack-aware). It is what the per-slot filament
// preset compatibility rule measures against.

// CLI --uptodate_settings / --downward_check: load_config_file() uses
// ConfigBase::load_from_json()'s 4-arg form, which does not flatten inherits.
// Un-guarded opt_float("printable_height") dereferences a null option when the
// key lives only on the parent (typical BBL nozzle variants).
inline int cli_printable_height_or_zero(const ConfigBase &config)
{
    if (const auto *opt = config.option<ConfigOptionFloat>("printable_height"))
        return static_cast<int>(opt->value);
    return 0;
}

class CLIActionsConfigDef : public ConfigDef
{
public:
    CLIActionsConfigDef();
};

class CLITransformConfigDef : public ConfigDef
{
public:
    CLITransformConfigDef();
};

class CLIMiscConfigDef : public ConfigDef
{
public:
    CLIMiscConfigDef();
};

typedef std::string t_custom_gcode_key;
// This map containes list of specific placeholders for each custom G-code, if any exist
const std::map<t_custom_gcode_key, t_config_option_keys>& custom_gcode_specific_placeholders();

// Next classes define placeholders used by GUI::EditGCodeDialog.

class ReadOnlySlicingStatesConfigDef : public ConfigDef
{
public:
    ReadOnlySlicingStatesConfigDef();
};

class ReadWriteSlicingStatesConfigDef : public ConfigDef
{
public:
    ReadWriteSlicingStatesConfigDef();
};

class OtherSlicingStatesConfigDef : public ConfigDef
{
public:
    OtherSlicingStatesConfigDef();
};

class PrintStatisticsConfigDef : public ConfigDef
{
public:
    PrintStatisticsConfigDef();
};

class ObjectsInfoConfigDef : public ConfigDef
{
public:
    ObjectsInfoConfigDef();
};

class DimensionsConfigDef : public ConfigDef
{
public:
    DimensionsConfigDef();
};

class TemperaturesConfigDef : public ConfigDef
{
public:
    TemperaturesConfigDef();
};

class TimestampsConfigDef : public ConfigDef
{
public:
    TimestampsConfigDef();
};

class OtherPresetsConfigDef : public ConfigDef
{
public:
    OtherPresetsConfigDef();
};

// This classes defines all custom G-code specific placeholders.
class CustomGcodeSpecificConfigDef : public ConfigDef
{
public:
    CustomGcodeSpecificConfigDef();
};
extern const CustomGcodeSpecificConfigDef    custom_gcode_specific_config_def;

// This class defines the command line options representing actions.
extern const CLIActionsConfigDef    cli_actions_config_def;

// This class defines the command line options representing transforms.
extern const CLITransformConfigDef  cli_transform_config_def;

// This class defines all command line options that are not actions or transforms.
extern const CLIMiscConfigDef       cli_misc_config_def;

class DynamicPrintAndCLIConfig : public DynamicPrintConfig
{
public:
    DynamicPrintAndCLIConfig() {}
    DynamicPrintAndCLIConfig(const DynamicPrintAndCLIConfig &other) : DynamicPrintConfig(other) {}

    // Overrides ConfigBase::def(). Static configuration definition. Any value stored into this ConfigBase shall have its definition here.
    const ConfigDef*        def() const override { return &s_def; }

    // Verify whether the opt_key has not been obsoleted or renamed.
    // Both opt_key and value may be modified by handle_legacy().
    // If the opt_key is no more valid in this version of Slic3r, opt_key is cleared by handle_legacy().
    // handle_legacy() is called internally by set_deserialize().
    void                    handle_legacy(t_config_option_key &opt_key, std::string &value) const override;

private:
    class PrintAndCLIConfigDef : public ConfigDef
    {
    public:
        PrintAndCLIConfigDef() {
            this->options.insert(print_config_def.options.begin(), print_config_def.options.end());
            this->options.insert(cli_actions_config_def.options.begin(), cli_actions_config_def.options.end());
            this->options.insert(cli_transform_config_def.options.begin(), cli_transform_config_def.options.end());
            this->options.insert(cli_misc_config_def.options.begin(), cli_misc_config_def.options.end());
            for (const auto &kvp : this->options)
                this->by_serialization_key_ordinal[kvp.second.serialization_key_ordinal] = &kvp.second;
        }
        // Do not release the default values, they are handled by print_config_def & cli_actions_config_def / cli_transform_config_def / cli_misc_config_def.
        ~PrintAndCLIConfigDef() { this->options.clear(); }
    };
    static PrintAndCLIConfigDef s_def;
};

bool is_XL_printer(const DynamicPrintConfig &cfg);
bool is_XL_printer(const PrintConfig &cfg);

// A Snapmaker tool changer (the U1 family): a Snapmaker with more than one toolhead, each with its
// own nozzle - not an AMS-style single-extruder multi-material machine. Only this firmware knows
// what to do with the end-of-print unload flag, so it is the only place the option is offered.
bool is_snapmaker_toolchanger(const ConfigBase &cfg);

// A machine with several INDEPENDENT, IDENTICAL toolheads - one filament per head, tool index ==
// filament index (the Snapmaker U1 family, the Flashforge Creator 5). Distinct from the
// dual-nozzle grouping machines (H2D/H2C/X2D), which carry more than one extruder variant and go
// through ToolOrdering's grouping engine instead - see
// DynamicPrintConfig::support_different_extruders().
bool is_identical_multi_extruder_printer(const ConfigBase &cfg);

// The filament -> extruder map such a machine actually prints with: filament i lives in toolhead
// i, wrapping when there are more filaments than toolheads (what Flash Studio writes for five
// filaments on a four-head Creator 5: "1 2 3 4 1"). 1-based, one entry per filament.
//
// REPORTED METADATA ONLY. This is deliberately NOT written into the live PrintConfig: in this
// fork filament_map doubles as the dual-nozzle routing signal, and a differing map zeroes the
// purge volume on every filament change (GCode.cpp "Phase 7" cross-nozzle shims, ~line 709 and
// ~9773). Those shims are right for an H2D, where a second nozzle already holds the next
// filament, and wrong for a toolchanger, which still needs its prime tower - upstream OrcaSlicer
// reports filament_map = 1,2,3,4 for the Creator 5 AND keeps a full flush matrix. So the map is
// only ever reported (G-code CONFIG_BLOCK, slice_info.config), never used to route or to decide
// a flush, which leaves the executable G-code byte-identical.
std::vector<int> identity_filament_map(const ConfigBase &cfg, size_t filament_count);

// The 0-based toolhead a sliced plate's metadata (slice_info.config's <filament group_id>) reports
// filament `filament_id` (0-based) on: identity_filament_map over ALL of the project's filaments
// (filament_colour), the same map slice_info.config's filament_maps is written from. 0 where that
// map says nothing (not an identical multi-toolhead machine, a negative id, an id past the
// project's filaments). The map is indexed by filament number, so it must not be sized by the
// number of filaments a plate uses: with filaments 2-7 of 7 used, a six-long map put filament 7
// on toolhead 0.
int identity_filament_group(const ConfigBase &cfg, int filament_id);

Points get_bed_shape(const DynamicPrintConfig &cfg);
Points get_bed_shape(const PrintConfig &cfg);
Points get_bed_shape(const SLAPrinterConfig &cfg);
// bed_exclude_area is one flat point list that vendors author two ways: a list of 4-point
// rectangles (Bambu, Qidi, Anycubic Kobra 3 Max, Snapmaker, Elegoo) or one polygon (upstream
// Orca's Kobra 3 ring, the option's tooltip). Every reader goes through these helpers so that
// validation, arrange, the plate's "object inside" check and the timelapse picker agree; see
// bed_exclude_area_is_rectangles() in PrintConfig.cpp for the rule.
bool bed_exclude_area_is_rectangles(const Pointfs &points);
// OrcaSlicer #17209: whether a bed_exclude_area can be used at all. A rectangle list is valid; one
// polygon must have finite points, a non-zero area and no crossing edges (edges may touch, so the
// Kobra 3 ring with its zero-width connector stays valid). The readers below exclude nothing for
// an invalid list, and the GUI refuses to take or load one.
bool is_valid_bed_exclude_area(const Pointfs &points);
// The excluded region as hole-free, counter-clockwise, scaled polygons (zero-area pieces dropped).
Slic3r::Polygons bed_exclude_area_polygons(const Pointfs &points);
// Unscaled boxes for the GUI, which works in boxes (PartPlate exclusion boxes, arrange's fixed
// items). For a rectangle list this is exactly the old "one box per 4 points" list, zero-area
// boxes included; for a polygon it is one box per hole-free piece.
std::vector<BoundingBoxf> bed_exclude_area_boxes(const Pointfs &points);
Slic3r::Polygons get_bed_excluded_area(const PrintConfig& cfg);
Slic3r::Polygon get_bed_shape_with_excluded_area(const PrintConfig& cfg);
bool has_skirt(const DynamicPrintConfig& cfg);
float get_real_skirt_dist(const DynamicPrintConfig& cfg);

// ModelConfig is a wrapper around DynamicPrintConfig with an addition of a timestamp.
// Each change of ModelConfig is tracked by assigning a new timestamp from a global counter.
// The counter is used for faster synchronization of the background slicing thread
// with the front end by skipping synchronization of equal config dictionaries.
// The global counter is also used for avoiding unnecessary serialization of config
// dictionaries when taking an Undo snapshot.
//
// The global counter is NOT thread safe, therefore it is recommended to use ModelConfig from
// the main thread only.
//
// As there is a global counter and it is being increased with each change to any ModelConfig,
// if two ModelConfig dictionaries differ, they should differ with their timestamp as well.
// Therefore copying the ModelConfig including its timestamp is safe as there is no harm
// in having multiple ModelConfig with equal timestamps as long as their dictionaries are equal.
//
// The timestamp is used by the Undo/Redo stack. As zero timestamp means invalid timestamp
// to the Undo/Redo stack (zero timestamp means the Undo/Redo stack needs to serialize and
// compare serialized data for differences), zero timestamp shall never be used.
// Timestamp==1 shall only be used for empty dictionaries.
class ModelConfig
{
public:
    // Following method clears the config and increases its timestamp, so the deleted
    // state is considered changed from perspective of the undo/redo stack.
    void         reset() { m_data.clear(); touch(); }

    void         assign_config(const ModelConfig &rhs) {
        if (m_timestamp != rhs.m_timestamp) {
            m_data      = rhs.m_data;
            m_timestamp = rhs.m_timestamp;
        }
    }
    void         assign_config(ModelConfig &&rhs) {
        if (m_timestamp != rhs.m_timestamp) {
            m_data      = std::move(rhs.m_data);
            m_timestamp = rhs.m_timestamp;
            rhs.reset();
        }
    }

    // Modification of the ModelConfig is not thread safe due to the global timestamp counter!
    // Don't call modification methods from the back-end!
    // Assign methods don't assign if src==dst to not having to bump the timestamp in case they are equal.
    void         assign_config(const DynamicPrintConfig &rhs)  { if (m_data != rhs) { m_data = rhs; this->touch(); } }
    void         assign_config(DynamicPrintConfig &&rhs)       { if (m_data != rhs) { m_data = std::move(rhs); this->touch(); } }
    void         apply(const ModelConfig &other, bool ignore_nonexistent = false) { this->apply(other.get(), ignore_nonexistent); }
    void         apply(const ConfigBase &other, bool ignore_nonexistent = false) { m_data.apply_only(other, other.keys(), ignore_nonexistent); this->touch(); }
    void         apply_only(const ModelConfig &other, const t_config_option_keys &keys, bool ignore_nonexistent = false) { this->apply_only(other.get(), keys, ignore_nonexistent); }
    void         apply_only(const ConfigBase &other, const t_config_option_keys &keys, bool ignore_nonexistent = false) { m_data.apply_only(other, keys, ignore_nonexistent); this->touch(); }
    bool         set_key_value(const std::string &opt_key, ConfigOption *opt) { bool out = m_data.set_key_value(opt_key, opt); this->touch(); return out; }
    template<typename T>
    void         set(const std::string &opt_key, T value) { m_data.set(opt_key, value, true); this->touch(); }
    // A Bambu Studio alias (prime_tower_rib_wall, ...) of a key this config already holds is
    // skipped, so a per-object / per-part setting written under both names keeps ours whatever
    // order the file lists them in (Format/BambuKeyAliases.hpp).
    void         set_deserialize(const t_config_option_key &opt_key, const std::string &str, ConfigSubstitutionContext &substitution_context, bool append = false)
        { if (this->bambu_alias_shadowed(opt_key)) return; m_data.set_deserialize(opt_key, str, substitution_context, append); this->touch(); }
    bool         bambu_alias_shadowed(const t_config_option_key &opt_key) const;
    bool         erase(const t_config_option_key &opt_key) { bool out = m_data.erase(opt_key); if (out) this->touch(); return out; }

    // Getters are thread safe.
    // The following implicit conversion breaks the Cereal serialization.
//    operator const DynamicPrintConfig&() const throw() { return this->get(); }
    const DynamicPrintConfig&   get() const throw() { return m_data; }
    bool                        empty() const throw() { return m_data.empty(); }
    size_t                      size() const throw() { return m_data.size(); }
    auto                        cbegin() const { return m_data.cbegin(); }
    auto                        cend() const { return m_data.cend(); }
    t_config_option_keys        keys() const { return m_data.keys(); }
    bool                        has(const t_config_option_key &opt_key) const { return m_data.has(opt_key); }
    const ConfigOption*         option(const t_config_option_key &opt_key) const { return m_data.option(opt_key); }
    int                         opt_int(const t_config_option_key &opt_key) const { return m_data.opt_int(opt_key); }
    int                         extruder() const { return opt_int("extruder"); }
    double opt_float(const t_config_option_key &opt_key) const {
      return m_data.opt_float(opt_key);
    }
    double get_abs_value(const t_config_option_key &opt_key) const {
      return m_data.get_abs_value(opt_key);
    }
    std::string                 opt_serialize(const t_config_option_key &opt_key) const { return m_data.opt_serialize(opt_key); }

    // Return an optional timestamp of this object.
    // If the timestamp returned is non-zero, then the serialization framework will
    // only save this object on the Undo/Redo stack if the timestamp is different
    // from the timestmap of the object at the top of the Undo / Redo stack.
    virtual uint64_t    timestamp() const throw() { return m_timestamp; }
    bool                timestamp_matches(const ModelConfig &rhs) const throw() { return m_timestamp == rhs.m_timestamp; }
    // Not thread safe! Should not be called from other than the main thread!
    void                touch() { m_timestamp = ++ s_last_timestamp; }

private:
    friend class cereal::access;
    template<class Archive> void serialize(Archive& ar) { ar(m_timestamp); ar(m_data); }

    uint64_t                    m_timestamp { 1 };
    DynamicPrintConfig          m_data;

    static uint64_t             s_last_timestamp;
};

} // namespace Slic3r

// Serialization through the Cereal library
namespace cereal {
    // Let cereal know that there are load / save non-member functions declared for DynamicPrintConfig, ignore serialize / load / save from parent class DynamicConfig.
    template <class Archive> struct specialize<Archive, Slic3r::DynamicPrintConfig, cereal::specialization::non_member_load_save> {};

    template<class Archive> void load(Archive& archive, Slic3r::DynamicPrintConfig &config)
    {
        size_t cnt;
        archive(cnt);
        config.clear();
        for (size_t i = 0; i < cnt; ++ i) {
            size_t serialization_key_ordinal;
            archive(serialization_key_ordinal);
            assert(serialization_key_ordinal > 0);
            auto it = Slic3r::print_config_def.by_serialization_key_ordinal.find(serialization_key_ordinal);
            assert(it != Slic3r::print_config_def.by_serialization_key_ordinal.end());
            config.set_key_value(it->second->opt_key, it->second->load_option_from_archive(archive));
        }
    }

    template<class Archive> void save(Archive& archive, const Slic3r::DynamicPrintConfig &config)
    {
        size_t cnt = config.size();
        archive(cnt);
        for (auto it = config.cbegin(); it != config.cend(); ++it) {
            const Slic3r::ConfigOptionDef* optdef = Slic3r::print_config_def.get(it->first);
            assert(optdef != nullptr);
            assert(optdef->serialization_key_ordinal > 0);
            archive(optdef->serialization_key_ordinal);
            optdef->save_option_to_archive(archive, it->second.get());
        }
    }
}

#endif
