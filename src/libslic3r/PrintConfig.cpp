#include "PrintConfig.hpp"
#include "ProjectSchemaVersion.hpp"
#include "ClipperUtils.hpp"
#include "Config.hpp"
#include "I18N.hpp"
#include "LocalesUtils.hpp"
#include "format.hpp"

#include "GCode/Thumbnails.hpp"
#include "GCode/WipeTowerEstimate.hpp"
#include "Format/BambuKeyAliases.hpp"
#include "ToolSlots.hpp"
#include "ResinWells.hpp"
#include "ConsistentLayerTime.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/format.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/log/trivial.hpp>
#include <boost/thread.hpp>
#include <float.h>

namespace {
std::set<std::string> SplitStringAndRemoveDuplicateElement(const std::string &str, const std::string &separator)
{
    std::set<std::string> result;
    if (str.empty()) return result;

    std::string strs = str + separator;
    size_t      pos;
    size_t      size = strs.size();

    for (int i = 0; i < size; ++i) {
        pos = strs.find(separator, i);
        if (pos < size) {
            std::string sub_str = strs.substr(i, pos - i);
            result.insert(sub_str);
            i = pos + separator.size() - 1;
        }
    }

    return result;
}

void ReplaceString(std::string &resource_str, const std::string &old_str, const std::string &new_str)
{
    std::string::size_type pos = 0;
    while ((pos = resource_str.find(old_str, pos)) != std::string::npos) {
        resource_str.replace(pos, old_str.length(), new_str);
        pos += new_str.length(); //advance position to continue after replacement
    }
}
}

namespace Slic3r {

//! macro used to mark string used at localization,
//! return same string
#define L(s) (s)
#define _(s) Slic3r::I18N::translate(s)

static t_config_enum_names enum_names_from_keys_map(const t_config_enum_values &enum_keys_map)
{
    t_config_enum_names names;
    int cnt = 0;
    for (const auto& kvp : enum_keys_map)
        cnt = std::max(cnt, kvp.second);
    cnt += 1;
    names.assign(cnt, "");
    for (const auto& kvp : enum_keys_map)
        names[kvp.second] = kvp.first;
    return names;
}

#define CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(NAME) \
    static t_config_enum_names s_keys_names_##NAME = enum_names_from_keys_map(s_keys_map_##NAME); \
    template<> const t_config_enum_values& ConfigOptionEnum<NAME>::get_enum_values() { return s_keys_map_##NAME; } \
    template<> const t_config_enum_names& ConfigOptionEnum<NAME>::get_enum_names() { return s_keys_names_##NAME; }

static t_config_enum_values s_keys_map_PrinterTechnology {
    { "FFF",            ptFFF },
    { "SLA",            ptSLA }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrinterTechnology)

static t_config_enum_values s_keys_map_PrintHostType {
    { "prusalink",      htPrusaLink },
    { "prusaconnect",   htPrusaConnect },
    { "octoprint",      htOctoPrint },
    { "crealityprint",  htCrealityPrint },
    { "duet",           htDuet },
    { "flashair",       htFlashAir },
    { "astrobox",       htAstroBox },
    { "repetier",       htRepetier },
    { "mks",            htMKS },
    { "esp3d",          htESP3D },
    { "obico",          htObico },
    { "flashforge",     htFlashforge },
    { "simplyprint",    htSimplyPrint },
    { "elegoolink",     htElegooLink }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrintHostType)

static t_config_enum_values s_keys_map_AuthorizationType {
    { "key",            atKeyPassword },
    { "user",           atUserPassword }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(AuthorizationType)

static t_config_enum_values s_keys_map_GCodeFlavor {
    { "marlin",         gcfMarlinLegacy },
    { "reprap",         gcfRepRapSprinter },
    { "reprapfirmware", gcfRepRapFirmware },
    { "repetier",       gcfRepetier },
    { "teacup",         gcfTeacup },
    { "makerware",      gcfMakerWare },
    { "marlin2",        gcfMarlinFirmware },
    { "sailfish",       gcfSailfish },
    { "klipper",        gcfKlipper },
    { "smoothie",       gcfSmoothie },
    { "mach3",          gcfMach3 },
    { "machinekit",     gcfMachinekit },
    { "no-extrusion",   gcfNoExtrusion }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(GCodeFlavor)

static t_config_enum_values s_keys_map_FuzzySkinType {
    { "none",           int(FuzzySkinType::None) },
    { "external",       int(FuzzySkinType::External) },
    { "hole",           int(FuzzySkinType::Hole) },
    { "all",            int(FuzzySkinType::All) },
    { "allwalls",       int(FuzzySkinType::AllWalls)},
    { "disabled_fuzzy", int(FuzzySkinType::Disabled_fuzzy)}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FuzzySkinType)

static t_config_enum_values s_keys_map_NoiseType {
    { "classic",        int(NoiseType::Classic) },
    { "perlin",         int(NoiseType::Perlin) },
    { "billow",         int(NoiseType::Billow) },
    { "ridgedmulti",    int(NoiseType::RidgedMulti) },
    { "voronoi",        int(NoiseType::Voronoi) }, 
    { "ripple",         int(NoiseType::Ripple) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(NoiseType)

static t_config_enum_values s_keys_map_WipeTowerType {
    { "type1",          int(WipeTowerType::Type1) },
    { "type2",          int(WipeTowerType::Type2) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(WipeTowerType)

static t_config_enum_values s_keys_map_FuzzySkinMode {
    { "displacement",   int(FuzzySkinMode::Displacement) },
    { "extrusion",      int(FuzzySkinMode::Extrusion) },
    { "combined",       int(FuzzySkinMode::Combined)}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FuzzySkinMode)

static t_config_enum_values s_keys_map_TopSurfaceExpansionDirection {
    { "inward_and_outward", int(TopSurfaceExpansionDirection::InwardAndOutward) },
    { "inward",             int(TopSurfaceExpansionDirection::Inward) },
    { "outward",            int(TopSurfaceExpansionDirection::Outward) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(TopSurfaceExpansionDirection)

static t_config_enum_values s_keys_map_CenterOfSurfacePattern{
    {"each_surface", int(CenterOfSurfacePattern::Each_Surface)},
    {"each_model", int(CenterOfSurfacePattern::Each_Model)},
    {"each_assembly", int(CenterOfSurfacePattern::Each_Assembly)}};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(CenterOfSurfacePattern)

static t_config_enum_values s_keys_map_InfillPattern {
    { "monotonic", ipMonotonic },
    { "monotonicline", ipMonotonicLine },
    { "rectilinear", ipRectilinear },
    { "alignedrectilinear", ipAlignedRectilinear },
    { "zigzag", ipZigZag },
    { "crosszag", ipCrossZag },
    { "lockedzag", ipLockedZag },
    { "line", ipLine },
    { "grid", ipGrid },
    { "triangles", ipTriangles },
    { "tri-hexagon", ipStars },
    { "cubic", ipCubic },
    { "adaptivecubic", ipAdaptiveCubic },
    { "quartercubic", ipQuarterCubic },
    { "supportcubic", ipSupportCubic },
    { "lightning", ipLightning },
    { "honeycomb", ipHoneycomb },
    { "3dhoneycomb", ip3DHoneycomb },
    { "lateral-honeycomb", ipLateralHoneycomb },
    { "lateral-lattice", ipLateralLattice },
    { "crosshatch", ipCrossHatch },
    { "tpmsd", ipTpmsD },
    { "tpmsfk", ipTpmsFK },
    { "gyroid", ipGyroid },
    { "concentric", ipConcentric },
    { "contourconcentric", ipContourConcentric },
    { "spiralinset", ipSpiralInset },
    { "hilbertcurve", ipHilbertCurve },
    { "archimedeanchords", ipArchimedeanChords },
    { "octagramspiral", ipOctagramSpiral },
    { "wave", ipWave },
    { "wavezigzag", ipWaveZigZag },
    { "onewayrectilinear", ipOneWayRectilinear },
    { "auto", ipAuto },
    { "same", ipSame },
    { "default", ipCount } // used for undertop infill
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(InfillPattern)

//Orca
static t_config_enum_values s_keys_map_InfillStrategy{
    { "default",      int(InfillStrategy::Default) },
    { "crossing",     int(InfillStrategy::Crossing) },
    { "non_crossing", int(InfillStrategy::NonCrossing) },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(InfillStrategy)

static t_config_enum_values s_keys_map_UnderTopInfillScope{
    {"all_exposed", int(UnderTopInfillScope::AllExposed)},
    {"topmost", int(UnderTopInfillScope::TopmostOnly)},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(UnderTopInfillScope)

static t_config_enum_values s_keys_map_ResinWellMode{
    {"off", int(ResinWellMode::Off)},
    {"seal", int(ResinWellMode::Seal)},
    {"lower_highest", int(ResinWellMode::LowerHighest)},
    {"lower_backdrop", int(ResinWellMode::LowerBackdrop)},
    {"lower_all", int(ResinWellMode::LowerAll)},
    {"border", int(ResinWellMode::Border)},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ResinWellMode)

static t_config_enum_values s_keys_map_AdaptiveInfillMode{
    { "disabled",       int(AdaptiveInfillMode::Disabled) },
    { "distance_warp",  int(AdaptiveInfillMode::DistanceWarp) },
    { "smooth_blend",   int(AdaptiveInfillMode::SmoothBlend) },
    { "stepped_shells", int(AdaptiveInfillMode::SteppedShells) },
    { "lobes",          int(AdaptiveInfillMode::Lobes) },
    { "normal_z",       int(AdaptiveInfillMode::NormalZ) },
    { "normal_y",       int(AdaptiveInfillMode::NormalY) },
    { "normal_x",       int(AdaptiveInfillMode::NormalX) },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(AdaptiveInfillMode)

static t_config_enum_values s_keys_map_AdaptiveInfillGradient{
    { "linear",      int(AdaptiveInfillGradient::Linear) },
    { "quadratic",   int(AdaptiveInfillGradient::Quadratic) },
    { "exponential", int(AdaptiveInfillGradient::Exponential) },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(AdaptiveInfillGradient)

static t_config_enum_values s_keys_map_IroningType {
    { "no ironing",     int(IroningType::NoIroning) },
    { "top",            int(IroningType::TopSurfaces) },
    { "topmost",        int(IroningType::TopmostOnly) },
    { "solid",          int(IroningType::AllSolid) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(IroningType)

//BBS
static t_config_enum_values s_keys_map_WallInfillOrder {
    { "inner wall/outer wall/infill",     int(WallInfillOrder::InnerOuterInfill) },
    { "outer wall/inner wall/infill",     int(WallInfillOrder::OuterInnerInfill) },
    { "inner-outer-inner wall/infill",     int(WallInfillOrder::InnerOuterInnerInfill) },
    { "infill/inner wall/outer wall",     int(WallInfillOrder::InfillInnerOuter) },
    { "infill/outer wall/inner wall",     int(WallInfillOrder::InfillOuterInner) },
    { "inner-outer-inner wall/infill",     int(WallInfillOrder::InnerOuterInnerInfill)}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(WallInfillOrder)

//BBS
static t_config_enum_values s_keys_map_WallSequence {
    { "inner wall/outer wall",     int(WallSequence::InnerOuter) },
    { "outer wall/inner wall",     int(WallSequence::OuterInner) },
    { "inner-outer-inner wall",    int(WallSequence::InnerOuterInner)}

};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(WallSequence)

//Orca
static t_config_enum_values s_keys_map_WallDirection{
    { "auto", int(WallDirection::Auto) },
    { "ccw",  int(WallDirection::CounterClockwise) },
    { "cw",   int(WallDirection::Clockwise)},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(WallDirection)

//Orca
static t_config_enum_values s_keys_map_SurfaceFillOrder{
    { "default",  int(SurfaceFillOrder::Default) },
    { "outward",  int(SurfaceFillOrder::Outward) },
    { "inward",   int(SurfaceFillOrder::Inward) },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SurfaceFillOrder)

//BBS
static t_config_enum_values s_keys_map_PrintSequence {
    { "by layer",     int(PrintSequence::ByLayer) },
    { "by object",    int(PrintSequence::ByObject) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrintSequence)

static t_config_enum_values s_keys_map_PrintOrder{
    { "default",     int(PrintOrder::Default) },
    { "as_obj_list", int(PrintOrder::AsObjectList)},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrintOrder)

static t_config_enum_values s_keys_map_SlicingMode {
    { "regular",        int(SlicingMode::Regular) },
    { "even_odd",       int(SlicingMode::EvenOdd) },
    { "close_holes",    int(SlicingMode::CloseHoles) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SlicingMode)

static t_config_enum_values s_keys_map_SupportMaterialPattern {
    { "rectilinear",        smpRectilinear },
    { "rectilinear-grid",   smpRectilinearGrid },
    { "honeycomb",          smpHoneycomb },
    { "lightning",          smpLightning },
    { "default",            smpDefault},
    { "hollow",               smpNone},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportMaterialPattern)

static t_config_enum_values s_keys_map_SupportMaterialStyle {
    { "default",        smsDefault },
    { "grid",           smsGrid },
    { "snug",           smsSnug },
    { "organic",        smsTreeOrganic },
    { "tree_slim",      smsTreeSlim },
    { "tree_strong",    smsTreeStrong },
    { "tree_hybrid",    smsTreeHybrid }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportMaterialStyle)

static t_config_enum_values s_keys_map_SupportMaterialInterfacePattern {
    { "auto",           smipAuto },
    { "rectilinear",    smipRectilinear },
    { "concentric",     smipConcentric },
    { "spiralinset",    smipSpiralInset },
    { "rectilinear_interlaced", smipRectilinearInterlaced},
    { "grid",           smipGrid }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportMaterialInterfacePattern)

static t_config_enum_values s_keys_map_SupportType{
    { "normal(auto)",   stNormalAuto },
    { "tree(auto)", stTreeAuto },
    { "normal(manual)", stNormal },
    { "tree(manual)", stTree }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportType)

static t_config_enum_values s_keys_map_SeamPosition {
    { "nearest",        spNearest },
    { "aligned",        spAligned },
    { "aligned_back",   spAlignedBack },
    { "back",           spRear },
    { "random",         spRandom },
    { "left",           spLeft },
    { "right",          spRight },
    { "aligned_front",  spAlignedFront }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SeamPosition)

// Orca
static t_config_enum_values s_keys_map_SeamScarfType{
    { "none",           int(SeamScarfType::None) },
    { "external",       int(SeamScarfType::External) },
    { "all",            int(SeamScarfType::All) },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SeamScarfType)

// Orca
static t_config_enum_values s_keys_map_EnsureVerticalShellThickness{
    { "none",           int(EnsureVerticalShellThickness::evstNone) },
    { "ensure_critical_only",         int(EnsureVerticalShellThickness::evstCriticalOnly) },
    { "ensure_moderate",            int(EnsureVerticalShellThickness::evstModerate) },
    { "ensure_all",         int(EnsureVerticalShellThickness::evstAll) },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(EnsureVerticalShellThickness)

// Orca
static t_config_enum_values s_keys_map_InternalBridgeFilter {
    { "disabled",        ibfDisabled },
    { "limited",        ibfLimited },
    { "nofilter",           ibfNofilter },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(InternalBridgeFilter)

static t_config_enum_values s_keys_map_EnableExtraBridgeLayer {
    { "disabled",        eblDisabled },
    { "external_bridge_only",        eblExternalBridgeOnly },
    { "internal_bridge_only",        eblInternalBridgeOnly },
    { "apply_to_all",           eblApplyToAll },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(EnableExtraBridgeLayer)

// Orca
static t_config_enum_values s_keys_map_LayerTimeSpeedSmoothMode {
    { "off",                      ltssmOff },
    { "speed_up_exclude_outer",   ltssmSpeedUpExcludeOuter },
    { "speed_up_all",             ltssmSpeedUpAll },
    { "slow_down",                ltssmSlowDown }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(LayerTimeSpeedSmoothMode)

static t_config_enum_values s_keys_map_LayerTimeSlowdownScope {
    { "all",                   ltssAll },
    { "exclude_outer_walls",   ltssExcludeOuterWalls }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(LayerTimeSlowdownScope)

static t_config_enum_values s_keys_map_ConsistentLayerTimeWait {
    { "off",           cltwOff },
    { "prime_tower",   cltwPrimeTower },
    { "away",          cltwAway }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ConsistentLayerTimeWait)

static t_config_enum_values s_keys_map_GapFillTarget {
    { "everywhere",        gftEverywhere },
    { "topbottom",        gftTopBottom },
    { "nowhere",           gftNowhere },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(GapFillTarget)

static const t_config_enum_values s_keys_map_SLADisplayOrientation = {
    { "landscape",      sladoLandscape},
    { "portrait",       sladoPortrait}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SLADisplayOrientation)

static const t_config_enum_values s_keys_map_SLAPillarConnectionMode = {
    {"zigzag",          slapcmZigZag},
    {"cross",           slapcmCross},
    {"dynamic",         slapcmDynamic}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SLAPillarConnectionMode)

static const t_config_enum_values s_keys_map_SLAMaterialSpeed = {
    {"slow", slamsSlow},
    {"fast", slamsFast}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SLAMaterialSpeed);

static const t_config_enum_values s_keys_map_BrimType = {
    {"no_brim",         btNoBrim},
    {"outer_only",      btOuterOnly},
    {"inner_only",      btInnerOnly},
    {"outer_and_inner", btOuterAndInner},
    {"auto_brim", btAutoBrim},  // BBS
    {"brim_ears", btEar},     // Orca
    {"painted", btPainted},  // BBS
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(BrimType)

static t_config_enum_values s_keys_map_PaintDepthMode {
    { "unlimited",   int(PaintDepthMode::pdmUnlimited) },
    { "walls",       int(PaintDepthMode::pdmWalls) },
    { "millimeters", int(PaintDepthMode::pdmMillimeters) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PaintDepthMode)

static t_config_enum_values s_keys_map_BrimFilamentSource {
    { "object",       int(BrimFilamentSource::bfsObject) },
    { "nearest_wall", int(BrimFilamentSource::bfsNearestWall) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(BrimFilamentSource)

// using 0,1 to compatible with old files
static const t_config_enum_values s_keys_map_TimelapseType = {
    {"0",       tlTraditional},
    {"1",       tlSmooth}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(TimelapseType)

static const t_config_enum_values s_keys_map_SkirtType = {
    { "combined", stCombined },
    { "perobject", stPerObject }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SkirtType)

static const t_config_enum_values s_keys_map_DraftShield = {
    { "disabled", dsDisabled },
    { "enabled",  dsEnabled  }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(DraftShield)

static const t_config_enum_values s_keys_map_CurvedTopsPattern = {
    { "monotonic",  ctpMonotonic },
    { "concentric", ctpConcentric },
    { "spiral",     ctpSpiral }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(CurvedTopsPattern)

static const t_config_enum_values s_keys_map_StabilizerMode = {
    { "off",    smOff    },
    { "auto",   smAuto   },
    { "manual", smManual }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(StabilizerMode)

static const t_config_enum_values s_keys_map_SupportFinsMode = {
    { "off",     sfmOff     },
    { "auto",    sfmAuto    },
    { "painted", sfmPainted }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportFinsMode)

// Support anchors: Auto (automatic sites plus painted patches) or Painted (painted patches only, SA-2).
static const t_config_enum_values s_keys_map_SupportAnchorsMode = {
    { "off",     samOff     },
    { "auto",    samAuto    },
    { "painted", samPainted }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportAnchorsMode)

// Brim fins (Support/BrimFins.hpp): Auto (every sharp corner of the first layer, plus the Brim Ears points), Painted (the
// Brim Ears points only).
static const t_config_enum_values s_keys_map_BrimFinsMode = {
    { "off",     bfmOff     },
    { "auto",    bfmAuto    },
    { "painted", bfmPainted }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(BrimFinsMode)

// Brim fins (BF-4): where a corner fin's webs join the part.
static const t_config_enum_values s_keys_map_BrimFinWebLayout = {
    { "corner", bfwlCorner },
    { "side",   bfwlSide   },
    { "both",   bfwlBoth   }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(BrimFinWebLayout)

static const t_config_enum_values s_keys_map_SupportAnchorDirection = {
    { "vertical",   sadVertical   },
    { "horizontal", sadHorizontal },
    { "both",       sadBoth       }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportAnchorDirection)

static const t_config_enum_values s_keys_map_SupportFinWallsMode = {
    { "off",  sfwOff  },
    { "auto", sfwAuto },
    { "full", sfwFull }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportFinWallsMode)

static const t_config_enum_values s_keys_map_SupportFinWallCutouts = {
    { "none",    sfwcNone    },
    { "diamond", sfwcDiamond }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SupportFinWallCutouts)

// Bambu Studio 02.09.01.70 PrintConfig.cpp:929-942.
static const t_config_enum_values s_keys_map_ReduceInfillRetractionMode = {
    { "Disabled", rirDisabled },
    { "Auto",     rirAuto },
    { "Enabled",  rirEnabled }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ReduceInfillRetractionMode)

static const t_config_enum_values s_keys_map_FilamentMetalStickiness = {
    { "None",   fmsNone },
    { "Low",    fmsLow },
    { "Medium", fmsMedium },
    { "High",   fmsHigh }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FilamentMetalStickiness)

// Bambu Studio 02.09.01.70 (PrintConfig.cpp:860-866).
static const t_config_enum_values s_keys_map_FanDirection = {
    { "undefine", fdUndefine },
    { "left",     fdLeft },
    { "right",    fdRight },
    { "both",     fdBoth }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FanDirection)

static const t_config_enum_values s_keys_map_StabilizerColumnShape = {
    { "round",        scsRound       },
    { "rounded_rect", scsRoundedRect },
    { "auto",         scsAuto        },
    { "rib",          scsRib         }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(StabilizerColumnShape)

static const t_config_enum_values s_keys_map_ForwardCompatibilitySubstitutionRule = {
    { "disable",        ForwardCompatibilitySubstitutionRule::Disable },
    { "enable",         ForwardCompatibilitySubstitutionRule::Enable },
    { "enable_silent",  ForwardCompatibilitySubstitutionRule::EnableSilent }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ForwardCompatibilitySubstitutionRule)

static const t_config_enum_values s_keys_map_OverhangFanThreshold = {
    { "0%",         Overhang_threshold_none },
    { "10%",        Overhang_threshold_1_4  },
    { "25%",        Overhang_threshold_2_4  },
    { "50%",        Overhang_threshold_3_4  },
    { "75%",        Overhang_threshold_4_4  },
    { "95%",        Overhang_threshold_bridge  }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(OverhangFanThreshold)

// BBS
static const t_config_enum_values s_keys_map_BedType = {
    { "Default Plate",      btDefault },
    { "Supertack Plate",    btSuperTack },
    { "Cool Plate",         btPC },
    { "Engineering Plate",  btEP  },
    { "High Temp Plate",    btPEI  },
    { "Textured PEI Plate", btPTE },
    { "Textured Cool Plate", btPCT },
    // Canonical name for btGESP (UI: "Graphic Effect Plate"). Keep legacy string so old projects/3MF still deserialize.
    { "Graphic Effect Plate", btGESP },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(BedType)

namespace {
// Two keys map to btGESP; enum_names_from_keys_map assigns the lexicographically last key to names[btGESP].
// Force the canonical string used by serialize() / 3MF export.
struct BedTypeGespCanonicalSerializeName
{
    BedTypeGespCanonicalSerializeName()
    {
        if (s_keys_names_BedType.size() > size_t(btGESP))
            s_keys_names_BedType[size_t(btGESP)] = "Graphic Effect Plate";
    }
} s_bed_type_gesp_canonical_serialize_name;
} // namespace

// BBS
static const t_config_enum_values s_keys_map_LayerSeq = {
    { "Auto",              flsAuto },
    { "Customize",         flsCustomize },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(LayerSeq)

static t_config_enum_values s_keys_map_NozzleType {
    { "undefine",       int(NozzleType::ntUndefine) },
    { "hardened_steel", int(NozzleType::ntHardenedSteel) },
    { "stainless_steel",int(NozzleType::ntStainlessSteel) },
    { "brass",          int(NozzleType::ntBrass) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(NozzleType)

// Ultra: nozzle flow variant. Names match Bambu's ("Standard"/"High Flow") and the ints
// match their NozzleVolumeType (Standard=0, High Flow=1) so the value we emit into the
// gcode CONFIG_BLOCK and slice_info.config is what modern Bambu firmware validates.
// nvtNormal maps to "Standard", nvtBigTraffic to "High Flow".
static t_config_enum_values s_keys_map_NozzleVolumeType {
    { "Standard",      int(NozzleVolumeType::nvtStandard) },
    { "High Flow",     int(NozzleVolumeType::nvtHighFlow) },
    { "TPU High Flow", int(NozzleVolumeType::nvtTPUHighFlow) },
    { "TPU285",        int(NozzleVolumeType::nvtTPU285) },
    { "Hybrid",       int(NozzleVolumeType::nvtHybrid) },
    { "E3D High Flow", int(NozzleVolumeType::nvtE3DHighFlow) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(NozzleVolumeType)

// Orca #11616
static t_config_enum_values s_keys_map_PowerLossRecoveryMode {
    { "printer_configuration", int(PowerLossRecoveryMode::PrinterConfiguration) },
    { "enable",                int(PowerLossRecoveryMode::Enable) },
    { "disable",               int(PowerLossRecoveryMode::Disable) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PowerLossRecoveryMode)

// Ultra: dual-nozzle enums (BBS-faithful label maps; fmmDefault/etMax* are sentinels, not serialized).
static t_config_enum_values s_keys_map_ExtruderType {
    { "Direct Drive", int(ExtruderType::etDirectDrive) },
    { "Bowden",       int(ExtruderType::etBowden) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ExtruderType)

static t_config_enum_values s_keys_map_FilamentMapMode {
    { "Auto For Flush",   int(FilamentMapMode::fmmAutoForFlush) },
    { "Auto For Match",   int(FilamentMapMode::fmmAutoForMatch) },
    { "Manual",           int(FilamentMapMode::fmmManual) },
    { "Nozzle Manual",    int(FilamentMapMode::fmmNozzleManual) },
    { "Auto For Quality", int(FilamentMapMode::fmmAutoForQuality) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FilamentMapMode)

static t_config_enum_values s_keys_map_PrimeVolumeMode {
    { "Default", int(PrimeVolumeMode::pvmDefault) },
    { "Saving",  int(PrimeVolumeMode::pvmSaving) },
    { "Fast",    int(PrimeVolumeMode::pvmFast) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrimeVolumeMode)

// EdgeSlicer print modes (Sovol M1D). The keys are what the CLI takes (--print-mode copy).
static t_config_enum_values s_keys_map_PrintModeType {
    { "multi",  int(PrintModeType::pmMulti) },
    { "single", int(PrintModeType::pmSingle) },
    { "copy",   int(PrintModeType::pmCopy) },
    { "mirror", int(PrintModeType::pmMirror) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrintModeType)

// Object filament overrides PR 1 (tests/design_object_filament_overrides.md).
static t_config_enum_values s_keys_map_FilamentOverrideSwitch {
    { "follow", int(FilamentOverrideSwitch::Follow) },
    { "on",     int(FilamentOverrideSwitch::On) },
    { "off",    int(FilamentOverrideSwitch::Off) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FilamentOverrideSwitch)

// The z-hop type names are the filament's own (z_hop_types), plus "follow".
static t_config_enum_values s_keys_map_FilamentOverrideZHopType {
    { "follow",      int(FilamentOverrideZHopType::Follow) },
    { "Auto Lift",   int(FilamentOverrideZHopType::Auto) },
    { "Normal Lift", int(FilamentOverrideZHopType::Normal) },
    { "Slope Lift",  int(FilamentOverrideZHopType::Slope) },
    { "Spiral Lift", int(FilamentOverrideZHopType::Spiral) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FilamentOverrideZHopType)

// Object filament overrides PR 4: the overhang fan threshold names are the filament's own (overhang_fan_threshold),
// plus "follow".
static t_config_enum_values s_keys_map_FilamentOverrideOverhangThreshold {
    { "follow", int(FilamentOverrideOverhangThreshold::Follow) },
    { "0%",     int(FilamentOverrideOverhangThreshold::P0) },
    { "10%",    int(FilamentOverrideOverhangThreshold::P10) },
    { "25%",    int(FilamentOverrideOverhangThreshold::P25) },
    { "50%",    int(FilamentOverrideOverhangThreshold::P50) },
    { "75%",    int(FilamentOverrideOverhangThreshold::P75) },
    { "95%",    int(FilamentOverrideOverhangThreshold::P95) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FilamentOverrideOverhangThreshold)

// Ultra (dual-nozzle) shared helpers (see PrintConfig.hpp).
bool has_nozzle_rack(const PrintConfig &config)
{
    const std::vector<int> &counts = config.extruder_max_nozzle_count.values;
    return std::any_of(counts.begin(), counts.end(), [](int c) { return c > 1; });
}

size_t virtual_tool_count(const ConfigBase &config)
{
    const auto *map    = config.option<ConfigOptionInts>("physical_extruder_map");
    const auto *nozzle = config.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *semm   = config.option<ConfigOptionBool>("single_extruder_multi_material");
    if (map == nullptr || nozzle == nullptr || nozzle->values.size() < 2 || (semm != nullptr && semm->value))
        return 0;
    return map->values.size() > nozzle->values.size() ? map->values.size() : 0;
}

bool tower_precool_printer(const ConfigBase &config, bool is_bbl_printer)
{
    if (is_bbl_printer)
        return false;
    const auto *nozzle = config.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *semm   = config.option<ConfigOptionBool>("single_extruder_multi_material");
    const auto *tower  = config.option<ConfigOptionEnum<WipeTowerType>>("wipe_tower_type");
    return nozzle != nullptr && nozzle->values.size() > 1 && (semm == nullptr || !semm->value) && !has_virtual_tools(config) &&
           (tower == nullptr || tower->value == WipeTowerType::Type2);
}

PreCoolFieldUse precool_field_use(const ConfigBase &printer, bool is_bbl_printer)
{
    const auto *pre_heating = printer.option<ConfigOptionBool>("enable_pre_heating");
    const auto *nozzles     = printer.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *rack_counts = printer.option<ConfigOptionInts>("extruder_max_nozzle_count");
    const auto *as_extruder = printer.option<ConfigOptionBool>("handle_hotend_as_extruder");
    const bool  switch_on   = pre_heating != nullptr && pre_heating->value;
    const bool  two_nozzles = nozzles != nullptr && nozzles->values.size() > 1;
    const bool  rack        = rack_counts != nullptr && std::any_of(rack_counts->values.begin(), rack_counts->values.end(), [](int c) { return c > 1; });
    // hotend_as_extruder(const PrintConfig &) from the raw values: the rack hotends of one extruder each keep a filament.
    const bool hotend_as_extruder = (as_extruder != nullptr && as_extruder->value) ||
                                    (rack && nozzles != nullptr && nozzles->values.size() == 1 && rack_counts->values.size() == 1);
    const bool bbl_multi_nozzle   = is_bbl_printer && (two_nozzles || hotend_as_extruder);
    const bool tool_changer       = tower_precool_printer(printer, is_bbl_printer);

    PreCoolFieldUse use;
    use.extruder_change_target = switch_on && (bbl_multi_nozzle || tool_changer);
    use.extruder_change_travel = bbl_multi_nozzle || (switch_on && tool_changer);
    use.hotend_change          = is_bbl_printer && rack && !hotend_as_extruder;
    use.tower_dwell            = switch_on && tool_changer;
    return use;
}

bool flush_into_prime_tower_supported(const std::string &printer_model)
{
    // PR 2: the A1 and A1 mini, experimental (their flush is slicer G-code like the X1's, but the template also hands the
    // firmware M620.10 A1 ... L[flush_length], and what it does with it is unknown).
    // PR 3: the H2S, experimental (its flush is the firmware's M620.10 ... L[flush_length]; the tower mode sends L0).
    static const char *models[] = { "Bambu Lab X1", "Bambu Lab X1 Carbon", "Bambu Lab X1E", "Bambu Lab P1P", "Bambu Lab P1S",
                                    "Bambu Lab A1", "Bambu Lab A1 mini", "Bambu Lab H2S" };
    for (const char *model : models)
        if (printer_model == model)
            return true;
    return false;
}

bool flush_into_prime_tower_experimental(const std::string &printer_model)
{
    return printer_model == "Bambu Lab H2S" || printer_model == "Bambu Lab A1" || printer_model == "Bambu Lab A1 mini";
}

double tower_flush_large_share() { return 0.2; }

bool tower_flush_tower_too_large(double tower_area, double bed_area)
{
    return bed_area > 0. && tower_area > tower_flush_large_share() * bed_area;
}

const std::vector<std::string> &tower_flush_zeroed_keys()
{
    static const std::vector<std::string> keys{ "flush_volumes_matrix", "flush_volumes_vector" };
    return keys;
}

bool zero_tower_flush_keys(DynamicPrintConfig &config)
{
    bool changed = false;
    for (const std::string &key : tower_flush_zeroed_keys())
        if (auto *opt = dynamic_cast<ConfigOptionFloats *>(config.option(key)); opt != nullptr)
            for (double &value : opt->values)
                if (value != 0.) {
                    value   = 0.;
                    changed = true;
                }
    return changed;
}

bool flush_into_prime_tower_active(const ConfigBase &config)
{
    const ConfigOption *on = config.option("flush_into_prime_tower");
    if (on == nullptr || !on->getBool())
        return false;
    const auto *model = dynamic_cast<const ConfigOptionString *>(config.option("printer_model"));
    return model != nullptr && flush_into_prime_tower_supported(model->value);
}

bool hotend_as_extruder(const PrintConfig &config)
{
    if (config.handle_hotend_as_extruder.value)
        return true;
    const std::vector<int> &counts = config.extruder_max_nozzle_count.values;
    return config.nozzle_diameter.values.size() == 1 && counts.size() == 1 && counts.front() > 1;
}

PrimeVolumeMode effective_prime_volume_mode(const PrintConfig &config)
{
    const PrimeVolumeMode mode = config.prime_volume_mode.value;
    return mode == PrimeVolumeMode::pvmFast && !config.support_fast_purge_mode.value ? PrimeVolumeMode::pvmDefault : mode;
}

double effective_flush_multiplier(const PrintConfig &config, size_t extruder)
{
    if (effective_prime_volume_mode(config) == PrimeVolumeMode::pvmFast && !config.flush_multiplier_fast.values.empty())
        return config.flush_multiplier_fast.get_at(extruder);
    return config.flush_multiplier.value;
}

// Mixed nozzle sizes (Phase 1), ported from OrcaSlicer PR #13782 (LixNix) - see PrintConfig.hpp.
size_t physical_extruder_for_filament(const PrintConfig &config, unsigned int filament_id)
{
    // A mixed filament prints through its components' nozzle (nozzle_filament_of, ToolSlots.hpp).
    filament_id = nozzle_filament_of(config, filament_id);
    const size_t nozzle_count   = config.nozzle_diameter.values.size();
    const size_t filament_count = config.filament_diameter.values.size();
    // filament_map_decides_extruder, looked up only where it changes the answer.
    const bool map_decides = filament_count <= nozzle_count && nozzle_count >= 2 && filament_map_decides_extruder(config, nozzle_count);
    return physical_extruder_for_filament(nozzle_count, filament_count, config.filament_map.values, filament_id,
                                          config.filament_nozzle_assignment.values, map_decides);
}

bool filament_map_decides_extruder(const ConfigBase &config, size_t nozzle_count)
{
    if (nozzle_count < 2)
        return false;
    // A manual map is the user's and the slice's grouping keeps it (ToolOrdering reads Print::filament_map_input()), so the
    // extruder the geometry is cut for and the one the grouping prints on agree. So does an automatic map decided before the
    // cut. Any other automatic map is only known once the grouping ran, after the geometry was cut: such a plate keeps the
    // rule it always had.
    const ConfigOption *mode = config.option("filament_map_mode");
    if (mode == nullptr)
        return false;
    if (mode->getInt() != int(fmmManual) && mode->getInt() != int(fmmNozzleManual))
        return automatic_map_before_cut(config, nozzle_count);
    return is_bambu_grouping_machine(config, nozzle_count);
}

bool automatic_map_before_cut(const ConfigBase &config, size_t nozzle_count)
{
    if (nozzle_count != 2)
        return false;
    const ConfigOption *mode = config.option("filament_map_mode");
    if (mode == nullptr || mode->getInt() == int(fmmManual) || mode->getInt() == int(fmmNozzleManual))
        return false;
    const auto *diameters = dynamic_cast<const ConfigOptionFloats *>(config.option("nozzle_diameter"));
    return diameters != nullptr && nozzles_cut_differently(diameters->values, config) && is_bambu_grouping_machine(config, nozzle_count);
}

bool nozzles_cut_differently(const std::vector<double> &nozzle_diameters, const ConfigBase &settings)
{
    if (nozzle_diameters.size() != 2)
        return false;
    if (std::abs(nozzle_diameters[0] - nozzle_diameters[1]) > EPSILON)
        return true;
    static const std::string none;
    const auto entry = [&settings](const char *key, size_t nozzle) -> const std::string & {
        const auto *opt = dynamic_cast<const ConfigOptionStrings *>(settings.option(key));
        return opt != nullptr && nozzle < opt->values.size() ? opt->values[nozzle] : none;
    };
    // The processes are filled in: what a part takes from each nozzle's, after the "@source" line. Speeds are not in it, they
    // follow the grouping.
    if (const std::string &left = entry("nozzle_tool_values", 0), &right = entry("nozzle_tool_values", 1); !left.empty() && !right.empty())
        return left.compare(std::min(left.find('\n'), left.size()), std::string::npos, right, std::min(right.find('\n'), right.size()),
                            std::string::npos) != 0;
    // Filled in, and no nozzle has a process of its own (one chosen by name can be the plate's): both cut alike.
    if (const auto *tools = dynamic_cast<const ConfigOptionStrings *>(settings.option("nozzle_filament_tool")); tools != nullptr && tools->values.empty())
        return false;
    // Project settings: the preset chosen for each nozzle, "" or none for the plate's.
    if (entry("nozzle_process_presets", 0) != entry("nozzle_process_presets", 1))
        return true;
    // "T1" or "T2" on the first line, then that nozzle's changes.
    if (const auto *edits = dynamic_cast<const ConfigOptionStrings *>(settings.option("nozzle_process_edits")))
        for (const std::string &text : edits->values)
            if (const std::string tool = text.substr(0, text.find('\n')); (tool == "T1" || tool == "T2") && text.size() > tool.size() + 1)
                return true;
    return false;
}

int assigned_nozzle_for_filament(const std::vector<int> &assignment, size_t nozzle_count, unsigned int filament_id)
{
    if (filament_id == 0 || size_t(filament_id - 1) >= assignment.size())
        return -1;
    const int tool = assignment[filament_id - 1];
    return tool >= 1 && size_t(tool) <= nozzle_count ? tool - 1 : -1;
}

size_t physical_extruder_for_filament(size_t nozzle_count, size_t filament_count, const std::vector<int> &fmap, unsigned int filament_id,
                                      const std::vector<int> &assignment, bool map_decides)
{
    if (filament_id == 0)
        return 0;
    const size_t direct = size_t(filament_id - 1);
    if (nozzle_count == 0)
        return 0;
    // Per-nozzle process P2: a filament the user put on a tool of its own choosing (a toolchanger's
    // filament_nozzle_assignment) prints there, whatever its index.
    if (const int assigned = assigned_nozzle_for_filament(assignment, nozzle_count, filament_id); assigned >= 0)
        return size_t(assigned);
    // When the printer has at least as many nozzles as filaments, every filament owns a physical
    // extruder (a toolchanger such as the U1, or any printer without an AMS sharing one nozzle),
    // so the filament index already IS the physical extruder. Only when more filaments share
    // fewer nozzles do we need filament_map - and on a Bambu grouping machine (H2D / H2C / X2D) with a
    // manual map (filament_map_decides_extruder): there every filament comes from the AMS and the map puts
    // it on the left or right extruder, also on a plate of one or two filaments (2,1 prints filament 1 on
    // the right).
    if (filament_count <= nozzle_count && !map_decides)
        return direct < nozzle_count ? direct : 0;
    if (direct < fmap.size() && fmap[direct] >= 1 && size_t(fmap[direct]) <= nozzle_count)
        return size_t(fmap[direct] - 1);
    // filament_map not populated for this filament yet: best effort.
    return direct < nozzle_count ? direct : 0;
}

// Mixed nozzle sizes (Phase 3, UI) - see PrintConfig.hpp.
bool supports_mixed_nozzle_diameters(const ConfigBase &config)
{
    const auto *nozzle = config.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzle == nullptr || nozzle->values.size() < 2)
        return false;
    const auto *semm = config.option<ConfigOptionBool>("single_extruder_multi_material");
    return semm == nullptr || !semm->value;
}

bool supports_mixed_nozzle_diameters(const PrintConfig &config)
{
    return config.nozzle_diameter.values.size() >= 2 && !config.single_extruder_multi_material.value;
}

bool has_mixed_nozzle_diameters(const std::vector<double> &nozzle_diameters)
{
    if (nozzle_diameters.size() < 2)
        return false;
    const double first = nozzle_diameters.front();
    return std::any_of(nozzle_diameters.begin() + 1, nozzle_diameters.end(),
                       [first](double d) { return std::abs(d - first) > EPSILON; });
}

bool has_mixed_nozzle_diameters(const ConfigBase &config)
{
    const auto *nozzle = config.option<ConfigOptionFloats>("nozzle_diameter");
    return nozzle != nullptr && has_mixed_nozzle_diameters(nozzle->values);
}

std::string nozzle_diameter_summary(const std::vector<double> &nozzle_diameters)
{
    if (nozzle_diameters.empty())
        return std::string();
    if (!has_mixed_nozzle_diameters(nozzle_diameters))
        return format_diameter_to_str(nozzle_diameters.front());
    std::string out;
    for (double d : nozzle_diameters) {
        if (!out.empty())
            out += " / ";
        out += format_diameter_to_str(d);
    }
    return out;
}

std::string nozzle_diameter_summary(const ConfigBase &config)
{
    const auto *nozzle = config.option<ConfigOptionFloats>("nozzle_diameter");
    return nozzle == nullptr ? std::string() : nozzle_diameter_summary(nozzle->values);
}

// nozzle_diameter_for_filament(const PrintConfig &, unsigned int): per-nozzle process P4 made it rack-aware; it
// lives in ToolSlots.cpp.

std::string get_nozzle_volume_type_string(NozzleVolumeType nozzle_volume_type)
{
    for (const auto& kv : s_keys_map_NozzleVolumeType)
        if (kv.second == int(nozzle_volume_type))
            return kv.first;
    return "Standard";
}

std::string format_diameter_to_str(double diameter)
{
    // Always a decimal point: snprintf follows the UI locale ("0,40" under German), and the result is a key
    // the nozzle grouping, the rack mapping and the 3MF read back as "0.4" (upstream Orca #17079).
    std::string s = float_to_string_decimal_point(diameter, 2);
    // Trim trailing zeros (and a dangling dot) so 0.40 -> "0.4", matching nozzle_diameter strings.
    if (s.find('.') != std::string::npos) {
        size_t last = s.find_last_not_of('0');
        if (s[last] == '.') --last;
        s.erase(last + 1);
    }
    return s;
}

// Parse the per-extruder AMS-count encoding "amsIdx#count|amsIdx#count|..." into a map per extruder.
std::vector<std::map<int, int>> get_extruder_ams_count(const std::vector<std::string>& strs)
{
    std::vector<std::map<int, int>> extruder_ams_counts;
    for (const std::string& str : strs) {
        std::map<int, int> ams_count_info;
        if (str.empty()) { extruder_ams_counts.emplace_back(ams_count_info); continue; }
        std::vector<std::string> ams_infos;
        boost::algorithm::split(ams_infos, str, boost::algorithm::is_any_of("|"));
        for (const std::string& ams_info : ams_infos) {
            std::vector<std::string> numbers;
            boost::algorithm::split(numbers, ams_info, boost::algorithm::is_any_of("#"));
            if (numbers.size() != 2) continue;
            ams_count_info.insert(std::make_pair(std::atoi(numbers[0].c_str()), std::atoi(numbers[1].c_str())));
        }
        extruder_ams_counts.emplace_back(ams_count_info);
    }
    return extruder_ams_counts;
}

namespace {
size_t flush_matrix_isqrt(size_t value)
{
    size_t root = size_t(std::sqrt(double(value)) + EPSILON);
    while (root > 0 && root * root > value)
        --root;
    while ((root + 1) * (root + 1) <= value)
        ++root;
    return root;
}
} // namespace

FlushMatrixLayout flush_matrix_layout(size_t size, size_t nozzle_nums, size_t filaments)
{
    FlushMatrixLayout layout;
    layout.filaments = flush_matrix_isqrt(size);
    if (nozzle_nums < 2)
        return layout;
    if (filaments > 0) {
        if (size == nozzle_nums * filaments * filaments) {
            layout.filaments = filaments;
            layout.blocks    = nozzle_nums;
        }
        return layout;
    }
    if (layout.filaments * layout.filaments == size || size % nozzle_nums != 0)
        return layout;
    const size_t block = size / nozzle_nums;
    const size_t root  = flush_matrix_isqrt(block);
    if (root > 0 && root * root == block) {
        layout.filaments = root;
        layout.blocks    = nozzle_nums;
    }
    return layout;
}

double flush_volume_for_change(const std::vector<double> &values, size_t nozzle_nums, const std::vector<int> &filament_map,
                               size_t from, size_t to, size_t filaments)
{
    const FlushMatrixLayout layout = flush_matrix_layout(values.size(), nozzle_nums, filaments);
    const size_t            n      = layout.filaments;
    if (from >= n || to >= n)
        return 0.;
    size_t block = 0;
    if (layout.per_nozzle() && to < filament_map.size() && filament_map[to] >= 1 && size_t(filament_map[to]) <= layout.blocks)
        block = size_t(filament_map[to]) - 1;
    const size_t idx = block * n * n + from * n + to;
    return idx < values.size() ? values[idx] : 0.;
}

std::vector<std::vector<float>> flush_matrix_for_changes(const std::vector<double> &values, size_t nozzle_nums,
                                                         const std::vector<int> &filament_map, size_t filaments)
{
    const size_t                    n = flush_matrix_layout(values.size(), nozzle_nums, filaments).filaments;
    std::vector<std::vector<float>> table(n, std::vector<float>(n, 0.f));
    for (size_t from = 0; from < n; ++from)
        for (size_t to = 0; to < n; ++to)
            table[from][to] = float(flush_volume_for_change(values, nozzle_nums, filament_map, from, to, filaments));
    return table;
}

FlushMatrixLoad normalize_loaded_flush_matrix(std::vector<double> &values, size_t nozzle_nums, size_t filaments)
{
    if (filaments == 0 || values.empty())
        return FlushMatrixLoad::Clean;
    // Any entry [i][i] of `blocks` blocks of m x m above the epsilon. One filament never flushes, so its single
    // entry is meaningless and never counts.
    auto dirty_diagonal = [&values](size_t m, size_t blocks) {
        if (m < 2)
            return false;
        for (size_t b = 0; b < blocks; ++b)
            for (size_t i = 0; i < m; ++i)
                if (std::abs(values[b * m * m + i * m + i]) > FLUSH_MATRIX_DIAGONAL_EPSILON)
                    return true;
        return false;
    };
    // Per nozzle only when the length decides it (the filaments == 0 form): nozzle_nums equal squares and not one
    // square. 2 x m x m never is a perfect square; 4 x m x m always is and stays one matrix (a U1's 4 x 4 for two
    // filaments). A list of another filament count than the project's is made one m x m all the same, so the resize
    // after it keeps each value on its pair instead of scrambling the list.
    const FlushMatrixLayout layout = flush_matrix_layout(values.size(), nozzle_nums);
    if (layout.per_nozzle()) {
        const size_t        m     = layout.filaments;
        const bool          dirty = dirty_diagonal(m, layout.blocks);
        std::vector<double> one(m * m, 0.);
        for (size_t i = 0; i < m; ++i)
            for (size_t j = 0; j < m; ++j) {
                if (i == j)
                    continue;
                double v = 0.;
                for (size_t b = 0; b < layout.blocks; ++b)
                    v = std::max(v, values[b * m * m + i * m + j]);
                one[i * m + j] = v;
            }
        values = std::move(one);
        return dirty ? FlushMatrixLoad::Damaged : FlushMatrixLoad::Collapsed;
    }
    if (values.size() == filaments * filaments && dirty_diagonal(filaments, 1))
        return FlushMatrixLoad::Damaged;
    return FlushMatrixLoad::Clean;
}

size_t fit_flush_matrix(std::vector<double> &values, size_t nozzle_nums, size_t filaments,
                        const std::function<double(size_t from, size_t to)> &missing)
{
    const FlushMatrixLayout layout = flush_matrix_layout(values.size(), nozzle_nums);
    const size_t            m      = layout.filaments;
    if (m >= filaments)
        return m;
    std::vector<double> fitted;
    fitted.reserve(layout.blocks * filaments * filaments);
    for (size_t b = 0; b < layout.blocks; ++b)
        for (size_t from = 0; from < filaments; ++from)
            for (size_t to = 0; to < filaments; ++to)
                fitted.push_back(from < m && to < m ? values[b * m * m + from * m + to] : from == to ? 0. : missing(from, to));
    values = std::move(fitted);
    return m;
}

FlushVolumesCompletion complete_flush_volumes(DynamicPrintConfig &config, const FlushVolumeByColour &by_colour)
{
    FlushVolumesCompletion result;
    const auto *diameters = config.option<ConfigOptionFloats>("filament_diameter");
    const auto *colours   = config.option<ConfigOptionStrings>("filament_colour");
    const auto *nozzles   = config.option<ConfigOptionFloats>("nozzle_diameter");
    // The filament count the prime tower takes (Print::_make_wipe_tower).
    result.filaments = std::max(diameters == nullptr ? size_t(0) : diameters->values.size(), colours == nullptr ? size_t(0) : colours->values.size());

    // A config without the table slices with the option's default.
    const auto         *matrix = config.option<ConfigOptionFloats>("flush_volumes_matrix");
    std::vector<double> values = matrix != nullptr ? matrix->values :
        static_cast<const ConfigOptionFloats *>(print_config_def.get("flush_volumes_matrix")->default_value.get())->values;

    // As PresetBundle::update_multi_material_filament_presets(): two volumes per filament, a missing filament's are the
    // first one's.
    std::vector<double> by_filament;
    if (const auto *vector = config.option<ConfigOptionFloats>("flush_volumes_vector"); vector != nullptr)
        by_filament = vector->values;
    auto filament_volume = [&by_filament](size_t filament, size_t which) {
        const size_t idx = 2 * filament + which;
        return idx < by_filament.size() ? by_filament[idx] : by_filament.size() > 1 ? by_filament[which] : 140.;
    };

    // The first block counts each pair; a list with one block per nozzle asks for it once per block.
    std::set<std::pair<size_t, size_t>> counted;
    result.covered = fit_flush_matrix(values, nozzles == nullptr ? 1 : nozzles->values.size(), result.filaments, [&](size_t from, size_t to) {
        const std::optional<double> volume = by_colour ? by_colour(from, to) : std::nullopt;
        if (counted.emplace(from, to).second)
            ++(volume ? result.by_colour : result.by_default);
        return volume ? *volume : filament_volume(from, 0) + filament_volume(to, 1);
    });
    if (result.completed()) {
        config.option<ConfigOptionFloats>("flush_volumes_matrix", true)->values = std::move(values);
        BOOST_LOG_TRIVIAL(warning) << "flush_volumes_matrix covers " << result.covered << " of " << result.filaments << " filaments; completed "
                                   << result.by_colour << " pairs by colour and " << result.by_default << " with the default volume";
    }
    return result;
}

// Parse the per-extruder nozzle-stat encoding "VolumeType#count|VolumeType#count|..." into a map per extruder.
std::vector<std::map<NozzleVolumeType, int>> get_extruder_nozzle_stats(const std::vector<std::string>& strs)
{
    std::vector<std::map<NozzleVolumeType, int>> extruder_nozzle_counts;
    for (const std::string& str : strs) {
        std::map<NozzleVolumeType, int> nozzle_count_map;
        if (str.empty()) { extruder_nozzle_counts.emplace_back(nozzle_count_map); continue; }
        std::vector<std::string> nozzle_infos;
        boost::algorithm::split(nozzle_infos, str, boost::is_any_of("|"));
        for (auto& nozzle_info : nozzle_infos) {
            std::vector<std::string> attr;
            boost::algorithm::split(attr, nozzle_info, boost::is_any_of("#"));
            if (attr.size() < 2) continue;
            NozzleVolumeType volume_type = nvtStandard;
            auto type_iter = s_keys_map_NozzleVolumeType.find(attr[0]);
            if (type_iter != s_keys_map_NozzleVolumeType.end())
                volume_type = NozzleVolumeType(type_iter->second);
            int nozzle_count = std::atoi(attr[1].c_str());
            nozzle_count_map[volume_type] += nozzle_count;
        }
        extruder_nozzle_counts.emplace_back(nozzle_count_map);
    }
    return extruder_nozzle_counts;
}

// True when the printer's extruders carry more than one distinct extruder variant (dual-nozzle grouping
// machine: H2D/H2C/X2D). Same-variant toolchangers (U1) and machines with more than two extruders return
// false.
bool DynamicPrintConfig::support_different_extruders(int& extruder_count) const
{
    extruder_count = 0;
    std::set<std::string> variant_set;
    // nozzle_diameter may be a plain or nullable float vector across configs; read the count via the
    // vector base so the gate works regardless (BBS assumed nullable; this fork stores coFloats).
    if (auto* nd_vec = dynamic_cast<const ConfigOptionVectorBase*>(this->option("nozzle_diameter")))
        extruder_count = (int)nd_vec->size();
    auto extruder_variant_opt = dynamic_cast<const ConfigOptionStrings*>(this->option("extruder_variant_list"));
    if (extruder_variant_opt != nullptr) {
        int variant_n = (int)extruder_variant_opt->values.size();
        int n = std::min(extruder_count, variant_n);
        for (int index = 0; index < n; index++) {
            std::string variant = extruder_variant_opt->get_at(index);
            std::vector<std::string> variants_list;
            boost::split(variants_list, variant, boost::is_any_of(","), boost::token_compress_on);
            if (!variants_list.empty())
                variant_set.insert(variants_list.begin(), variants_list.end());
        }
    }
    // Bambu's grouping machines have one or two extruders, and the filament->nozzle grouping engine
    // (FilamentGroup, collect_unprintable_limits) is built for two. A larger toolchanger whose extruders
    // merely list several possible variants (upstream Orca's Custom MyToolChanger: five extruders, each
    // "Direct Drive Standard,Direct Drive High Flow,Direct Drive Extra High Flow") is not one: its
    // filaments keep their own tools, like the Snapmaker U1's or the Flashforge Creator 5's.
    return variant_set.size() > 1 && extruder_count <= 2;
}

static t_config_enum_values s_keys_map_PrinterStructure {
    {"undefine",        int(PrinterStructure::psUndefine)},
    {"corexy",          int(PrinterStructure::psCoreXY)},
    {"i3",              int(PrinterStructure::psI3)},
    {"hbot",            int(PrinterStructure::psHbot)},
    {"delta",           int(PrinterStructure::psDelta)}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PrinterStructure)

static t_config_enum_values s_keys_map_InputShaperType {
    {"Default", int(InputShaperType::Default)},
    {"MZV",     int(InputShaperType::MZV)},
    {"ZV",      int(InputShaperType::ZV)},
    {"ZVD",     int(InputShaperType::ZVD)},
    {"ZVDD",    int(InputShaperType::ZVDD)},
    {"ZVDDD",   int(InputShaperType::ZVDDD)},
    {"EI",     int(InputShaperType::EI)},
    {"EI2",     int(InputShaperType::EI2)},
    {"2HUMP_EI",int(InputShaperType::TwoHumpEI)},
    {"EI3",     int(InputShaperType::EI3)},
    {"3HUMP_EI",int(InputShaperType::ThreeHumpEI)},
    {"DAA",     int(InputShaperType::DAA)},
    {"Disable", int(InputShaperType::Disable)}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(InputShaperType)

static t_config_enum_values s_keys_map_PerimeterGeneratorType{
    { "classic", int(PerimeterGeneratorType::Classic) },
    { "arachne", int(PerimeterGeneratorType::Arachne) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(PerimeterGeneratorType)

static t_config_enum_values s_keys_map_FineDetailLevel{
    { "off",       int(FineDetailLevel::Off) },
    { "balanced",  int(FineDetailLevel::Balanced) },
    { "fine_text", int(FineDetailLevel::FineText) },
    { "custom",    int(FineDetailLevel::Custom) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FineDetailLevel)

static t_config_enum_values s_keys_map_ToolChangeOrderingType {
    { "default", int(ToolChangeOrderingType::Default) },
    { "cyclic",  int(ToolChangeOrderingType::Cyclic) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ToolChangeOrderingType)

static const t_config_enum_values s_keys_map_ZHopType = {
    { "Auto Lift",          zhtAuto },
    { "Normal Lift",        zhtNormal },
    { "Slope Lift",         zhtSlope },
    { "Spiral Lift",        zhtSpiral }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(ZHopType)

static const t_config_enum_values s_keys_map_RetractLiftEnforceType = {
    {"All Surfaces",        rletAllSurfaces},
    {"Top Only",         rletTopOnly},
    {"Bottom Only",      rletBottomOnly},
    {"Top and Bottom",      rletTopAndBottom}
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(RetractLiftEnforceType)

static const t_config_enum_values  s_keys_map_GCodeThumbnailsFormat = {
    { "PNG", int(GCodeThumbnailsFormat::PNG) },
    { "JPG", int(GCodeThumbnailsFormat::JPG) },
    { "QOI", int(GCodeThumbnailsFormat::QOI) },
    { "BTT_TFT", int(GCodeThumbnailsFormat::BTT_TFT) },
    { "COLPIC", int(GCodeThumbnailsFormat::ColPic) }
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(GCodeThumbnailsFormat)

static const t_config_enum_values s_keys_map_CounterboreHoleBridgingOption{
    { "none", chbNone },
    { "partiallybridge", chbBridges },
    { "sacrificiallayer", chbFilled },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(CounterboreHoleBridgingOption)

static const t_config_enum_values s_keys_map_WipeTowerWallType{
    {"rectangle", wtwRectangle},
    {"cone", wtwCone},
    {"rib", wtwRib},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(WipeTowerWallType)

static const t_config_enum_values s_keys_map_SideScrapeFace{
    {"left_right", sssfLeftRight},
    {"front_back", sssfFrontBack},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(SideScrapeFace)

static const t_config_enum_values s_keys_map_TowerInterfaceTrigger{
    {"every_toolchange", titEveryToolChange},
    {"material_change", titMaterialChange},
    {"material_family_change", titMaterialFamilyChange},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(TowerInterfaceTrigger)

static const t_config_enum_values s_keys_map_TowerRunInTrigger{
    {"interface", trtInterface},
    {"nozzle_change", trtNozzleChange},
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(TowerRunInTrigger)

thread_local bool SystemPresetTowerKeysScope::s_active = false;

// Snapmaker: flow-variant
static const t_config_enum_values s_keys_map_FilamentVolumeType = {
    { FLOW_MODE_STANDARD,   fvtStandard },
    { FLOW_MODE_HIGH_FLOW,  fvtHighFlow },
};
CONFIG_OPTION_ENUM_DEFINE_STATIC_MAPS(FilamentVolumeType)


static void assign_printer_technology_to_unknown(t_optiondef_map &options, PrinterTechnology printer_technology)
{
    for (std::pair<const t_config_option_key, ConfigOptionDef> &kvp : options)
        if (kvp.second.printer_technology == ptUnknown)
            kvp.second.printer_technology = printer_technology;
}

PrintConfigDef::PrintConfigDef()
{
    this->init_common_params();
    assign_printer_technology_to_unknown(this->options, ptAny);
    this->init_fff_params();
    this->init_extruder_option_keys();
    // init_filament_option_keys() populates m_filament_option_keys (and
    // m_filament_retract_keys) but was never called, so both stayed EMPTY and
    // DynamicPrintConfig::set_num_filaments() - which iterates filament_option_keys() -
    // silently resized nothing. Any programmatically built multi-filament config kept a
    // 1-element filament_diameter, and Print::object_extruders()/support_material_extruders()
    // then clamped every extruder index >= filament_diameter.size() back to 0, so only
    // extruder 0 was ever reported as used.
    this->init_filament_option_keys();
    // Every pattern option offers a part of InfillPattern. The others crash or print something else there, so a project or
    // preset that names one gets the default pattern and the notice of replaced values.
    for (auto &kvp : this->options)
        if (kvp.second.enum_keys_map == &ConfigOptionEnum<InfillPattern>::get_enum_values())
            kvp.second.enum_values_only = true;
    assign_printer_technology_to_unknown(this->options, ptFFF);
    this->init_sla_params();
    assign_printer_technology_to_unknown(this->options, ptSLA);
}

void PrintConfigDef::init_common_params()
{
    ConfigOptionDef* def;

    def = this->add("printer_technology", coEnum);
    def->label = L("Printer technology");
    //def->tooltip = L("Printer technology.");
    def->enum_keys_map = &ConfigOptionEnum<PrinterTechnology>::get_enum_values();
    def->enum_values.push_back("FFF");
    def->enum_values.push_back("SLA");
    def->set_default_value(new ConfigOptionEnum<PrinterTechnology>(ptFFF));

    def = this->add("printable_area", coPoints);
    def->label = L("Printable area");
    //BBS
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPoints{ Vec2d(0, 0), Vec2d(200, 0), Vec2d(200, 200), Vec2d(0, 200) });

    //BBS: add "bed_exclude_area"
    def = this->add("bed_exclude_area", coPoints);
    def->label = L("Bed exclude area");
    def->tooltip = L("Unprintable area in XY plane. For example, X1 Series printers use the front left corner to cut filament during filament change. "
        "The area is expressed as polygon by points in following format: \"XxY, XxY, ...\"");
    def->mode = comAdvanced;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionPoints{ Vec2d(0, 0) });

    def = this->add("bed_custom_texture", coString);
    def->label = L("Bed custom texture");
    def->mode = comAdvanced;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionString());

    def = this->add("bed_custom_model", coString);
    def->label = L("Bed custom model");
    def->mode = comAdvanced;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionString());

    def = this->add("elefant_foot_compensation", coFloat);
    def->label = L("Elephant foot compensation");
    def->category = L("Quality");
    def->tooltip = L("Shrinks the initial layer on build plate to compensate for elephant foot effect.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def           = this->add("elefant_foot_compensation_layers", coInt);
    def->label    = L("Elephant foot compensation layers");
    def->category = L("Quality");
    def->tooltip  = L("The number of layers on which the elephant foot compensation will be active. "
                       "The first layer will be shrunk by the elephant foot compensation value, then "
                       "the next layers will be linearly shrunk less, up to the layer indicated by this value.");
    def->sidetext = L("layers");
    def->min      = 1;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(1));	

    // Orca #11526 (with the #13523 fix): thin the internal solid infill of the layers right above the first one
    // to compensate the elephant foot. 100% (the default) leaves the solid infill untouched.
    def           = this->add("elefant_foot_layers_density", coPercent);
    def->label    = L("Elephant foot layers density");
    def->category = L("Quality");
    def->tooltip  = L("Density of the internal solid infill on the elephant foot compensation layers. "
                      "This value is used on the second layer; the following layers get linearly denser "
                      "up to the number of layers set in \"Elephant foot compensation layers\". "
                      "100% disables this compensation. Not applied when printing on a raft.");
    def->sidetext = "%";
    def->min      = 50;
    def->max      = 100;
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionPercent(100));

    def = this->add("layer_height", coFloat);
    def->label = L("Layer height");
    def->category = L("Quality");
    def->tooltip = L("Slicing height for each layer. Smaller layer height means more accurate and more printing time.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("printable_height", coFloat);
    def->label = L("Printable height");
    def->tooltip = L("Maximum printable height which is limited by mechanism of printer.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 214700;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(100.0));

    def = this->add("preferred_orientation", coFloat);
    def->label = L("Preferred orientation");
    def->tooltip = L("Automatically orient stls on the Z axis upon initial import.");
    def->sidetext = "°";	// degrees, don't need translation
    def->max = 360;
    def->min = -360;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    // Options used by physical printers ("preset_names" is registered with them below)

    def = this->add("bbl_use_printhost", coBool);
    def->label = L("Use 3rd-party print host");
    def->tooltip = L("Allow controlling BambuLab's printer through 3rd party print hosts.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("print_host", coString);
    def->label = L("Hostname, IP or URL");
    def->tooltip = L("EdgeSlicer can upload G-code files to a printer host. This field should contain "
        "the hostname, IP address or URL of the printer host instance. "
        "Print host behind HAProxy with basic auth enabled can be accessed by putting the user name and password into the URL "
        "in the following format: https://username:password@your-octopi-address/");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    def = this->add("print_host_webui", coString);
    def->label = L("Device UI");
    def->tooltip = L("Specify the URL of your device user interface if it's not same as print_host.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    def = this->add("printhost_apikey", coString);
    def->label = L("API Key / Password");
    def->tooltip = L("EdgeSlicer can upload G-code files to a printer host. This field should contain "
        "the API Key or the password required for authentication.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    def = this->add("flashforge_serial_number", coString);
    def->label = L("Serial Number");
    def->tooltip = L("Flashforge local API requires the printer serial number.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    def = this->add("printhost_port", coString);
    def->label = L("Printer");
    def->tooltip = L("Name of the printer.");
    def->gui_type = ConfigOptionDef::GUIType::select_open;
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    def = this->add("printhost_cafile", coString);
    def->label = L("HTTPS CA File");
    def->tooltip = L("Custom CA certificate file can be specified for HTTPS OctoPrint connections, in crt/pem format. "
        "If left blank, the default OS CA certificate repository is used.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    // Options used by physical printers

    def = this->add("printhost_user", coString);
    def->label = L("User");
    //def->tooltip = L("");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    def = this->add("printhost_password", coString);
    def->label = L("Password");
    //def->tooltip = L("");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString());

    // Only available on Windows.
    def = this->add("printhost_ssl_ignore_revoke", coBool);
    def->label = L("Ignore HTTPS certificate revocation checks");
    def->tooltip = L("Ignore HTTPS certificate revocation checks in case of missing or offline distribution points. "
        "One may want to enable this option for self signed certificates if connection fails.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("preset_names", coStrings);
    def->label = L("Printer preset names");
    def->tooltip = L("Names of presets related to the physical printer.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("printhost_authorization_type", coEnum);
    def->label = L("Authorization Type");
    //def->tooltip = L("");
    def->enum_keys_map = &ConfigOptionEnum<AuthorizationType>::get_enum_values();
    def->enum_values.push_back("key");
    def->enum_values.push_back("user");
    def->enum_labels.push_back(L("API key"));
    def->enum_labels.push_back(L("HTTP digest"));
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionEnum<AuthorizationType>(atKeyPassword));
    
    // temporary workaround for compatibility with older Slicer
    {
        def = this->add("preset_name", coString);
        def->set_default_value(new ConfigOptionString());
    }
}

void PrintConfigDef::init_fff_params()
{
    ConfigOptionDef* def;

    // Maximum extruder temperature, bumped to 1500 to support printing of glass.
    const int max_temp = 1500;

    def = this->add("reduce_crossing_wall", coBool);
    def->label = L("Avoid crossing walls");
    def->category = L("Quality");
    def->tooltip = L("Detour and avoid to travel across wall which may cause blob on surface");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("max_travel_detour_distance", coFloatOrPercent);
    def->label = L("Avoid crossing walls - Max detour length");
    def->category = L("Quality");
    def->tooltip = L("Maximum detour distance for avoiding crossing wall. "
                     "Don't detour if the detour distance is larger than this value. "
                     "Detour length could be specified either as an absolute value or as percentage (for example 50%) of a direct travel path. Zero to disable.");
    def->sidetext = L("mm or %");
    def->min = 0;
    def->max_literal = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    // BBS
    def = this->add("supertack_plate_temp", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Bed temperature for layers except the initial one. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min = 0;
    def->max = 120;
    def->set_default_value(new ConfigOptionInts{35});

    def = this->add("cool_plate_temp", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Bed temperature for layers except the initial one. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{ 35 });

    def = this->add("textured_cool_plate_temp", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Bed temperature for layers except the initial one. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{ 40 });

    def = this->add("eng_plate_temp", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Bed temperature for layers except the initial one. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{ 45 });

    def = this->add("hot_plate_temp", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Bed temperature for layers except the initial one. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{ 45 });

    def = this->add("textured_plate_temp", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Bed temperature for layers except the initial one. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{45});

    def             = this->add("graphic_effect_plate_temp", coInts);
    def->label      = L("Other layers");
    def->tooltip    = L("Bed temperature for layers except the initial one. "
                           "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext   = u8"\u2103" /* °C */; // degrees Celsius, don't need translation
    def->full_label = L("Bed temperature");
    def->min        = 0;
    def->max        = 300;
    def->set_default_value(new ConfigOptionInts{0});

    def = this->add("supertack_plate_temp_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip = L("Bed temperature of the initial layer. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = 120;
    def->set_default_value(new ConfigOptionInts{ 35 });

    def = this->add("cool_plate_temp_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip = L("Bed temperature of the initial layer. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = 120;
    def->set_default_value(new ConfigOptionInts{ 35 });

    def = this->add("textured_cool_plate_temp_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip = L("Bed temperature of the initial layer. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = 120;
    def->set_default_value(new ConfigOptionInts{ 40 });

    def = this->add("eng_plate_temp_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip = L("Bed temperature of the initial layer. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{ 45 });

    def = this->add("hot_plate_temp_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip = L("Bed temperature of the initial layer. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{ 45 });

    def = this->add("textured_plate_temp_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip = L("Bed temperature of the initial layer. "
                     "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionInts{45});

    def             = this->add("graphic_effect_plate_temp_initial_layer", coInts);
    def->label      = L("Initial layer");
    def->full_label = L("Initial layer bed temperature");
    def->tooltip    = L("Bed temperature of the initial layer. "
                           "A value of 0 means the filament does not support printing on this plate.");
    def->sidetext   = u8"\u2103" /* °C */; // degrees Celsius, don't need translation
    def->min        = 0;
    def->max        = 300;
    def->set_default_value(new ConfigOptionInts{0});

    def = this->add("curr_bed_type", coEnum);
    def->label = L("Bed type");
    def->tooltip = L("Bed types supported by the printer.");
    def->mode = comSimple;
    def->enum_keys_map = &s_keys_map_BedType;
    // Orca: make sure the order of the values is the same as the BedType enum 
    def->enum_values.emplace_back("Cool Plate");
    def->enum_values.emplace_back("Engineering Plate");
    def->enum_values.emplace_back("High Temp Plate");
    def->enum_values.emplace_back("Textured PEI Plate");
    def->enum_values.emplace_back("Textured Cool Plate");
    def->enum_values.emplace_back("Supertack Plate");
    def->enum_labels.emplace_back(L("Smooth Cool Plate"));
    def->enum_labels.emplace_back(L("Engineering Plate"));
    def->enum_labels.emplace_back(L("Smooth High Temp Plate"));
    def->enum_labels.emplace_back(L("Textured PEI Plate"));
    def->enum_labels.emplace_back(L("Textured Cool Plate"));
    def->enum_labels.emplace_back(L("Cool Plate (SuperTack)"));
    // U1: Snapmaker's 3 plates (Snapmaker #759: Cool Steel Plate is not a real U1 plate; it only shows with
    // support_multi_bed_types) plus Cool Plate (Edge, owner 2026-10-15: a cold plate option must stay
    // available). Appended last so the existing rows keep their positions.
    def->enum_values_u1.emplace_back("Textured PEI Plate");
    def->enum_values_u1.emplace_back("High Temp Plate");
    def->enum_values_u1.emplace_back("Graphic Effect Plate");
    def->enum_values_u1.emplace_back("Cool Plate");
    def->enum_labels_u1.emplace_back(L("Textured PEI Plate"));
    def->enum_labels_u1.emplace_back(L("Smooth PEI Plate"));
    def->enum_labels_u1.emplace_back(L("Graphic Effect Plate"));
    def->enum_labels_u1.emplace_back(L("Cool Plate"));
    // U1 use 7 when open support_multi_bed_types
    def->enum_values_ex.emplace_back("Cool Plate");
    def->enum_values_ex.emplace_back("Engineering Plate");
    def->enum_values_ex.emplace_back("High Temp Plate");
    def->enum_values_ex.emplace_back("Textured PEI Plate");
    def->enum_values_ex.emplace_back("Textured Cool Plate");
    def->enum_values_ex.emplace_back("Supertack Plate");
    def->enum_values_ex.emplace_back("Graphic Effect Plate");
    def->enum_labels_ex.emplace_back(L("Smooth Cool Plate"));
    def->enum_labels_ex.emplace_back(L("Engineering Plate"));
    def->enum_labels_ex.emplace_back(L("Smooth PEI Plate"));
    def->enum_labels_ex.emplace_back(L("Textured PEI Plate"));
    def->enum_labels_ex.emplace_back(L("Textured Cool Plate"));
    def->enum_labels_ex.emplace_back(L("Cool Steel Plate"));
    def->enum_labels_ex.emplace_back(L("Graphic Effect Plate"));
    def->set_default_value(new ConfigOptionEnum<BedType>(btPC));

    // Orca: allow profile maker to set default bed type in machine profile
    // This option won't be shown in the UI
    def = this->add("default_bed_type", coString);
    def->label = L("Default bed type");
    def->tooltip = L("Default bed type for the printer (supports both numeric and string format).");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    // BBS
    def             = this->add("first_layer_print_sequence", coInts);
    def->label      = L("First layer print sequence");
    def->min        = 0;
    def->max        = 16;
    def->set_default_value(new ConfigOptionInts{0});

    def        = this->add("other_layers_print_sequence", coInts);
    def->label = L("Other layers print sequence");
    def->min   = 0;
    def->max   = 16;
    def->set_default_value(new ConfigOptionInts{0});

    def        = this->add("other_layers_print_sequence_nums", coInt);
    def->label = L("The number of other layers print sequence");
    def->set_default_value(new ConfigOptionInt{0});

    def = this->add("first_layer_sequence_choice", coEnum);
    def->category = L("Quality");
    def->label = L("First layer filament sequence");
    def->enum_keys_map = &ConfigOptionEnum<LayerSeq>::get_enum_values();
    def->enum_values.push_back("Auto");
    def->enum_values.push_back("Customize");
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Customize"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<LayerSeq>(flsAuto));

    def = this->add("other_layers_sequence_choice", coEnum);
    def->category = L("Quality");
    def->label = L("Other layers filament sequence");
    def->enum_keys_map = &ConfigOptionEnum<LayerSeq>::get_enum_values();
    def->enum_values.push_back("Auto");
    def->enum_values.push_back("Customize");
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Customize"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<LayerSeq>(flsAuto));

    def = this->add("before_layer_change_gcode", coString);
    def->label = L("Before layer change G-code");
    def->tooltip = L("This G-code is inserted at every layer change before the Z lift.");
    def->multiline = true;
    def->full_width = true;
    def->height = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("bottom_shell_layers", coInt);
    def->label = L("Bottom shell layers");
    def->category = L("Strength");
    def->sidetext = L("layers"); // ORCA add side text
    def->tooltip =  L("This is the number of solid layers of bottom shell, including the bottom "
                      "surface layer. When the thickness calculated by this value is thinner "
                      "than bottom shell thickness, the bottom shell layers will be increased.");
    def->full_label = L("Bottom shell layers");
    def->min = 0;
    def->set_default_value(new ConfigOptionInt(3));

    def = this->add("bottom_shell_thickness", coFloat);
    def->label = L("Bottom shell thickness");
    def->category = L("Strength");
    def->tooltip = L("The number of bottom solid layers is increased when slicing if the thickness calculated by bottom shell layers is "
                     "thinner than this value. This can avoid having too thin shell when layer height is small. 0 means that "
                     "this setting is disabled and thickness of bottom shell is absolutely determined by bottom shell layers. "
                     "This also applies to the solid bottom of a spiral vase, which begins its spiral only once the bottom is this thick.");
    def->full_label = L("Bottom shell thickness");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.));

    // Bambu Studio's key, same name and type so Bambu projects/presets import 1:1. Bambu's own
    // definition is min 1 / default 3; ours adds 0 = "follow the bottom shell" (today's
    // behaviour, the default) - see top_color_penetration_layers and docs/bambu-3mf-export.md.
    def = this->add("bottom_color_penetration_layers", coInt);
    def->label = L("Bottom paint penetration layers");
    def->category = L("Strength");
    def->sidetext = L("layers");
    def->tooltip = L("How many layers deep the colour painted on a bottom surface is carried into the object, "
                     "counting the bottom surface layer itself.\n"
                     "0 means the same depth as the bottom shell (bottom shell layers or bottom shell thickness, "
                     "whichever is deeper).\n"
                     "More layers give a more solid colour, but cost more filament changes and purge.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("gap_fill_target", coEnum);
    def->label = L("Apply gap fill");
    def->category = L("Strength");
    // EdgeSlicer (Fine detail P1): first say what it does not reach.
    def->tooltip = L("Fills narrow leftovers inside solid infill. It does not act on Arachne walls (they change width "
                     "instead) or on curved tops.\n\n"
                     "Enables gap fill for the selected solid surfaces. The minimum gap length that will be filled can be controlled "
                     "from the filter out tiny gaps option below.\n\n"
                     "Options:\n"
                     "1. Everywhere: Applies gap fill to top, bottom and internal solid surfaces for maximum strength\n"
                     "2. Top and Bottom surfaces: Applies gap fill to top and bottom surfaces only, balancing print speed, "
                     "reducing potential over extrusion in the solid infill and making sure the top and bottom surfaces have "
                     "no pinhole gaps\n"
                     "3. Nowhere: Disables gap fill for all solid infill areas\n\n"
                     "Note that if using the classic perimeter generator, gap fill may also be generated between perimeters, "
                     "if a full width line cannot fit between them. That perimeter gap fill is not controlled by this setting.\n\n"
                     "If you would like all gap fill, including the classic perimeter generated one, removed, "
                     "set the filter out tiny gaps value to a large number, like 999999.\n\n"
                     "However this is not advised, as gap fill between perimeters is contributing to the model's strength. "
                     "For models where excessive gap fill is generated between perimeters, a better option would be to "
                     "switch to the arachne wall generator and use this option to control whether the cosmetic top and "
                     "bottom surface gap fill is generated.");
    def->enum_keys_map = &ConfigOptionEnum<GapFillTarget>::get_enum_values();
    def->enum_values.push_back("everywhere");
    def->enum_values.push_back("topbottom");
    def->enum_values.push_back("nowhere");
    def->enum_labels.push_back(L("Everywhere"));
    def->enum_labels.push_back(L("Top and bottom surfaces"));
    def->enum_labels.push_back(L("Nowhere"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<GapFillTarget>(gftNowhere));

    def = this->add("enable_overhang_bridge_fan", coBools);
    def->label = L("Force cooling for overhangs and bridges");
    def->tooltip = L("Enable this option to allow adjustment of the part cooling fan speed for specifically for overhangs, internal and external "
                     "bridges. Setting the fan speed specifically for these features can improve overall print quality and reduce warping.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBools{ true });

    def = this->add("overhang_fan_speed", coInts);
    def->label = L("Overhangs and external bridges fan speed");
    def->tooltip = L("Use this part cooling fan speed when printing bridges or overhang walls with an overhang threshold that exceeds "
                     "the value set in the 'Overhangs cooling threshold' parameter above. Increasing the cooling specifically for overhangs "
                     "and bridges can improve the overall print quality of these features.\n\n"
                     "Please note, this fan speed is clamped on the lower end by the minimum fan speed threshold set above. It is also adjusted "
                     "upwards up to the maximum fan speed threshold when the minimum layer time threshold is not met.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { 100 });

    def = this->add("overhang_fan_threshold", coEnums);
    def->label = L("Overhang cooling activation threshold");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("When the overhang exceeds this specified threshold, force the cooling fan to run at the 'Overhang Fan Speed' set below. "
                     "This threshold is expressed as a percentage, indicating the portion of each line's width that is unsupported by the layer "
                     "beneath it. Setting this value to 0% forces the cooling fan to run for all outer walls, regardless of the overhang degree.");
    //def->sidetext = "";
    def->enum_keys_map = &ConfigOptionEnum<OverhangFanThreshold>::get_enum_values();
    def->mode = comAdvanced;
    def->enum_values.emplace_back("0%");
    def->enum_values.emplace_back("10%");
    def->enum_values.emplace_back("25%");
    def->enum_values.emplace_back("50%");
    def->enum_values.emplace_back("75%");
    def->enum_values.emplace_back("95%");
    def->enum_labels.emplace_back("0%");
    def->enum_labels.emplace_back("10%");
    def->enum_labels.emplace_back("25%");
    def->enum_labels.emplace_back("50%");
    def->enum_labels.emplace_back("75%");
    def->enum_labels.emplace_back("95%");
    def->set_default_value(new ConfigOptionEnumsGeneric{ (int)Overhang_threshold_bridge });

    def = this->add("bridge_angle", coFloat);
    def->label = L("External bridge infill direction");
    def->category = L("Strength");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("External Bridging angle override.\n"
        "If left to zero, the bridging angle will be calculated automatically for each specific bridge.\n"
        "Otherwise the provided angle will be used according to:\n"
        " - The absolute coordinates\n"
        " - The absolute coordinates + Model rotation: If Align infill direction to model is enabled\n"
        " - The optimal automatic angle + this value: If 'Relative Bridge Angle' is enabled\n\n"
        "Use 180° for zero absolute angle.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 180;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    // ORCA: Internal bridge angle override
    def = this->add("internal_bridge_angle", coFloat);
    def->label = L("Internal bridge infill direction");
    def->category = L("Strength");
    def->tooltip = L("Internal Bridging angle override.\n"
        "If left to zero, the bridging angle will be calculated automatically for each specific bridge.\n"
        "Otherwise the provided angle will be used according to:\n"
        " - The absolute coordinates\n"
        " - The absolute coordinates + Model rotation: If Align infill direction to model is enabled\n"
        " - The optimal automatic angle + this value: If 'Relative Bridge Angle' is enabled\n\n"
        "Use 180° for zero absolute angle.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 180;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    // ORCA: Relative bridge angle
    def = this->add("relative_bridge_angle", coBool);
    def->label = L("Relative bridge angle");
    def->category = L("Strength");
    def->tooltip = L("When enabled, the bridge angle values are added to the automatically calculated bridge direction instead of overriding it.\n"
        "Recommended to add a small angle (<10°) to improve bridge covering in closed shapes.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Ported from Neotko OrcaFS-NeotkoCM e2cfcff6d98727cd4cf569a180a000960d6d6aef.
    // Extra millimetres of bridge anchoring, independent of wall count. Default 0 is a no-op.
    def = this->add("bridge_expansion_extra", coFloat);
    def->label = L("Bridging infill extra expansion");
    def->category = L("Quality");
    def->tooltip = L("Extra distance the bridging infill grows into the surrounding area of the "
                     "same part, on top of the automatic expansion.\n\n"
                     "The bridge then starts extruding over solid material before it reaches the "
                     "gap, so the strand is already anchored when it begins to span. Raise this if "
                     "bridges detach or curl at their ends.\n\n"
                     "With a large value the bridge takes over the whole surrounding region and the "
                     "entire layer prints as one continuous bridge — useful to remove the seam "
                     "artefact where the bridged area meets the supported area. There is no cap: "
                     "set it as high as you need.\n\n"
                     "0 = automatic expansion only (unchanged behaviour). The automatic amount is "
                     "derived from the wall count, so this setting also lets you decouple bridge "
                     "anchoring from the number of walls.");
    def->sidetext = L("mm");
    def->min = 0;
    def->max = 999;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("bridge_density", coPercent);
    def->label = L("External bridge density");
    def->category = L("Strength");
    def->tooltip = L("Controls the density (spacing) of external bridge lines. Default is 100%.\n"
                     "Theoretically, 100% means a solid bridge, but due to the tendency of bridge extrusions to sag, 100% may not be sufficient.\n\n"
                     "- Higher than 100% density (Recommended Max 125%):\n"
                     "  - Pros: Produces smoother bridge surfaces, as overlapping lines provide additional support during printing.\n"
                     "  - Cons: Can cause overextrusion, which may reduce lower and upper surface quality and increase the risk of warping.\n\n"
                     "- Lower than 100% density (Min 10%):\n"
                     "  - Pros: Can create a string-like first layer. Faster and with better cooling because there is more space for air to circulate around the extruded bridge.\n"
                     "  - Cons: May lead to sagging and poorer surface finish.\n\n"
                     "Recommended range: Minimum 10% - Maximum 125%.");
    def->sidetext = "%";
    def->min = 10;
    def->max = 125;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(100));

    def = this->add("internal_bridge_density", coPercent);
    def->label = L("Internal bridge density");
    def->category = L("Strength");
    def->tooltip = L("Controls the density (spacing) of internal bridge lines. Default is 100%. 100% means a solid internal bridge.\n\n"
                     "Internal bridges act as intermediate support between sparse infill and top solid infill and can strongly affect top surface quality.\n\n"
                     "- Higher than 100% density (Recommended Max 125%):\n"
                     "  - Pros: Improves internal bridge strength and support under top layers, reducing sagging and improving top-surface finish.\n"
                     "  - Cons: Increases material use and print time; excessive density may cause overextrusion and internal stresses.\n\n"
                     "- Lower than 100% density (Min 10%):\n"
                     "  - Pros: Can reduce pillowing and improve cooling (more airflow through the bridge), and may speed up printing.\n"
                     "  - Cons: May reduce internal support, increasing the risk of sagging and top surface defects.\n\n"
                     "This option works particularly well when combined with the second internal bridge over infill option to improve bridging further before solid infill is extruded.");
    def->sidetext = "%";
    def->min = 10;
    def->max = 125;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(100));

    def = this->add("bridge_flow", coFloat);
    def->label = L("Bridge flow ratio");
    def->category = L("Quality");
    def->tooltip = L("This value governs the thickness of the external (visible) bridge layer.\n"
                     "Values above 1.0: Increase the amount of material while maintaining line spacing. This can improve line contact and strength.\n"
                     "Values below 1.0: Reduce the amount of material while adjusting line spacing to maintain contact. This can improve sagging.\n\n"
                     "The actual bridge flow used is calculated by multiplying this value with the filament flow ratio, and if set, the object's flow ratio.");
    def->min = 0;
    def->max = 2.0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    // Edge: the default is 0 (upstream: 100%) so existing profiles slice exactly as before:
    // thick bridges keep the nozzle diameter, other bridges and overhang walls keep their own width.
    def = this->add("bridge_line_width", coFloatOrPercent);
    def->label = L("Bridge");
    def->category = L("Quality");
    def->tooltip = L("Bridge line width is expressed either as an absolute value or as a percentage of the active nozzle diameter (percentages are computed from the nozzle diameter).\n"
                     "Recommended to use with a higher Bridge density or Bridge flow ratio.\n\n"
                     "The maximum value is 100% or the nozzle diameter.\n"
                     "If set to 0, bridges keep their usual width: thick bridges use the nozzle diameter, other bridges and overhang walls the line width of their feature.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 100;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("internal_bridge_flow", coFloat);
    def->label = L("Internal bridge flow ratio");
    def->category = L("Quality");
    def->tooltip = L("This value governs the thickness of the internal bridge layer. This is the first layer over sparse infill so increasing it may increase strength and upper layer quality.\n"
                     "Values above 1.0: Increase the amount of material while maintaining line spacing. This can improve line contact and strength.\n"
                     "Values below 1.0: Reduce the amount of material while adjusting line spacing to maintain contact. This can improve sagging.\n\n"
                     "The actual internal bridge flow used is calculated by multiplying this value with the bridge flow ratio, the filament flow ratio, and if set, the object's flow ratio.");
    def->min = 0;
    def->max = 2.0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("top_solid_infill_flow_ratio", coFloat);
    def->label = L("Top surface flow ratio");
    def->category = L("Advanced");
    def->tooltip = L("This factor affects the amount of material for top solid infill. "
                     "You can decrease it slightly to have smooth surface finish.\n\n"
                     "The actual top surface flow used is calculated by multiplying this value with the filament flow ratio, and if set, the object's flow ratio.");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("bottom_solid_infill_flow_ratio", coFloat);
    def->label = L("Bottom surface flow ratio");
    def->category = L("Advanced");
    def->tooltip = L("This factor affects the amount of material for bottom solid infill.\n\n"
                     "The actual bottom solid infill flow used is calculated by multiplying this value with the filament flow ratio, and if set, the object's flow ratio.");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));


    def = this->add("precise_outer_wall",coBool);
    def->label = L("Precise wall");
    def->category = L("Quality");
    def->tooltip  = L("Improve shell precision by adjusting outer wall spacing. This also improves layer consistency. NOTE: This option "
                       "will be ignored for outer-inner or inner-outer-inner wall sequences.");
    def->set_default_value(new ConfigOptionBool{true});

    def = this->add("only_one_wall_top", coBool);
    def->label = L("Only one wall on top surfaces");
    def->category = L("Quality");
    def->tooltip = L("Use only one wall on flat top surfaces, to give more space to the top infill pattern.");
    def->set_default_value(new ConfigOptionBool(false));

    // the tooltip is copied from SuperStudio
    def = this->add("min_width_top_surface", coFloatOrPercent);
    def->label = L("One wall threshold");
    def->category = L("Quality");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("If a top surface has to be printed and it's partially covered by another layer, it won't be considered at a top layer where its width is below this value."
        " This can be useful to not let the 'one perimeter on top' trigger on surface that should be covered only by perimeters."
        " This value can be a mm or a % of the perimeter extrusion width."
        "\nWarning: If enabled, artifacts can be created if you have some thin features on the next layer, like letters. Set this setting to 0 to remove these artifacts.");
    def->sidetext = L("mm or %");
    def->ratio_over = "inner_wall_line_width";
    def->min = 0;
    def->max_literal = 15;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(300, true));

    def = this->add("only_one_wall_first_layer", coBool);
    def->label = L("Only one wall on first layer");
    def->category = L("Quality");
    def->tooltip = L("Use only one wall on first layer, to give more space to the bottom infill pattern.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("only_one_wall_bottom", coBool);
    def->label = L("Only one wall on bottom surfaces");
    def->category = L("Quality");
    def->tooltip = L("Use only one wall on bottom surfaces above the first layer, such as the underside of a part or a ledge printed on "
                     "supports, to give more space to the bottom infill pattern. Overhangs printed without supports lose their inner walls "
                     "too.\n\nBottom surfaces narrower than the one wall threshold keep their walls.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("extra_perimeters_on_overhangs", coBool);
    def->label = L("Extra perimeters on overhangs");
    def->category = L("Quality");
    def->tooltip = L("Create additional perimeter paths over steep overhangs and areas where bridges cannot be anchored.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("overhang_reverse", coBool);
    def->label = L("Reverse on even");
    def->full_label = L("Overhang reversal");
    def->category = L("Quality");
    def->tooltip = L("Extrude perimeters that have a part over an overhang in the reverse direction on even layers. This alternating pattern can drastically improve steep overhangs.\n\nThis setting can also help reduce part warping due to the reduction of stresses in the part walls.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("overhang_reverse_internal_only", coBool);
    def->label = L("Reverse only internal perimeters");
    def->full_label = L("Reverse only internal perimeters");
    def->category = L("Quality");
    def->tooltip = L("Apply the reverse perimeters logic only on internal perimeters.\n\n"
                     "This setting greatly reduces part stresses as they are now distributed in alternating directions. "
                     "This should reduce part warping while also maintaining external wall quality. "
                     "This feature can be very useful for warp prone material, like ABS/ASA, and also for elastic filaments, like TPU and Silk PLA. "
                     "It can also help reduce warping on floating regions over supports.\n\nFor this setting to be the most effective, "
                     "it is recommended to set the Reverse Threshold to 0 so that all internal walls print in alternating directions on even layers irrespective of their overhang degree.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("counterbore_hole_bridging", coEnum);
    def->label = L("Bridge counterbore holes");
    def->category = L("Quality");
    def->tooltip  = L(
        "This option creates bridges for counterbore holes, allowing them to be printed without support. Available modes include:\n"
         "1. None: No bridge is created\n"
         "2. Partially Bridged: Only a part of the unsupported area will be bridged\n"
         "3. Sacrificial Layer: A full sacrificial bridge layer is created");
    def->mode = comAdvanced;
    def->enum_keys_map = &ConfigOptionEnum<CounterboreHoleBridgingOption>::get_enum_values();
    def->enum_values.emplace_back("none");
    def->enum_values.emplace_back("partiallybridge");
    def->enum_values.emplace_back("sacrificiallayer");
    def->enum_labels.emplace_back(L("None"));
    def->enum_labels.emplace_back(L("Partially bridged"));
    def->enum_labels.emplace_back(L("Sacrificial layer"));
    def->set_default_value(new ConfigOptionEnum<CounterboreHoleBridgingOption>(chbNone));

    def = this->add("overhang_reverse_threshold", coFloatOrPercent);
    def->label = L("Reverse threshold");
    def->full_label = L("Overhang reversal threshold");
    def->category = L("Quality");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Number of mm the overhang need to be for the reversal to be considered useful. Can be a % of the perimeter width."
                     "\nValue 0 enables reversal on every even layers regardless."
                     "\nWhen Detect overhang wall is not enabled, this option is ignored and reversal happens on every even layers regardless.");
    def->sidetext = L("mm or %");
    def->ratio_over = "line_width";
    def->min = 0;
    def->max_literal = 20;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(50, true));

    def = this->add("enable_overhang_speed", coBools);
    def->label = L("Slow down for overhang");
    def->category = L("Speed");
    def->tooltip = L("Enable this option to slow printing down for different overhang degree.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { true });

    // Bambu Studio 02.09.01.70 height slowdown (PrintConfig.cpp:2169-2232, used by GCode::slowDownByHeight,
    // GCode.cpp:7513-7563). Same keys, labels and defaults; per process variant like Bambu's NOZZLE_CONFIG
    // (process_flow_variant_options).
    def = this->add("enable_height_slowdown", coBools);
    def->label = L("Slow down by height");
    def->category = L("Speed");
    def->tooltip = L("Enable this option to slow printing down by height.\n\n"
                     "From Starting height to Ending height, the print speed, the travel speed and the "
                     "accelerations of walls, infill and gap fill are capped by a limit that goes linearly "
                     "from the starting to the ending values. Above Ending height the ending values apply. "
                     "Below Starting height nothing is capped. Tall, narrow prints wobble less this way.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("slowdown_start_height", coFloats);
    def->label = L("Starting height");
    def->category = L("Speed");
    def->tooltip = L("The height starts to slow down");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("slowdown_start_speed", coFloats);
    def->label = L("Speed at starting height");
    def->category = L("Speed");
    def->tooltip = L("The speed limit at Starting height. Print and travel speeds above it are lowered to it.");
    def->sidetext = L("mm/s");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 1000. });

    def = this->add("slowdown_start_acc", coFloats);
    def->label = L("Acceleration at starting height");
    def->category = L("Speed");
    def->tooltip = L("The acceleration limit at Starting height. Print and travel accelerations above it are lowered to it.");
    def->sidetext = u8"mm/s²";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 100000. });

    def = this->add("slowdown_end_height", coFloats);
    def->label = L("Ending height");
    def->category = L("Speed");
    def->tooltip = L("The height finishes slowing down, "
                     "Ending height should be larger than Starting height, or the slowing down will not work!");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 400. });

    def = this->add("slowdown_end_speed", coFloats);
    def->label = L("Speed at ending height");
    def->category = L("Speed");
    def->tooltip = L("The speed limit at Ending height and above.");
    def->sidetext = L("mm/s");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 1000. });

    def = this->add("slowdown_end_acc", coFloats);
    def->label = L("Acceleration at ending height");
    def->category = L("Speed");
    def->tooltip = L("The acceleration limit at Ending height and above.");
    def->sidetext = u8"mm/s²";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 100000. });

    // Port of Neotko Overhang Shadow (cf1255c). Off by default; no Libre Mode lock; not enabled in any profile.
    def = this->add("overhang_shadow_inner_wall", coBool);
    def->label = L("Slow down inner walls next to overhangs");
    def->category = L("Speed");
    def->tooltip = L("Give the inner wall a share of the slowdown and fan its overhanging neighbour gets.\n\n"
                     "The outer wall of an overhang is printed onto the inner wall next to it, and that "
                     "inner wall went down at full speed a few seconds earlier because it is itself "
                     "supported. This makes the anchor as careful as the wall it has to hold up.\n\n"
                     "Costs nothing away from an overhang: a wall with solid material under it is graded "
                     "the same either way. Requires 'Slow down for overhang', and has no effect when "
                     "walls are printed outer wall first.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool{ false });

    def = this->add("overhang_shadow_speed_ratio", coPercent);
    def->label = L("Inner wall slowdown");
    def->category = L("Speed");
    def->tooltip = L("How much of the neighbouring wall's treatment this wall borrows. 100% grades the "
                     "inner wall exactly as if it were the overhanging wall itself, which also brings the "
                     "overhang fan with it. 50% takes it halfway. 0% disables the effect.\n\n"
                     "The default of 30% is deliberately gentle: enough to make the anchor more likely to "
                     "be there, without a speed change large enough to show on the wall.");
    def->sidetext = L("%");
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(30));

    def = this->add("overhang_shadow_distance", coPercent);
    def->label = L("Inner wall reach");
    def->category = L("Speed");
    def->tooltip = L("How far outwards to look for the wall being mirrored, as a percentage of line "
                     "width. 100% is the wall immediately next to this one. Larger values mirror "
                     "something further out, so the slowdown reaches deeper into the walls.\n\n"
                     "The default of 200% looks two line widths out, which catches the overhang even "
                     "where it starts a little beyond the neighbouring wall.");
    def->sidetext = L("%");
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(200));
    
    def = this->add("slowdown_for_curled_perimeters", coBools);
    def->label = L("Slow down for curled perimeters");
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Enable this option to slow down printing in areas where perimeters may have curled upwards. "
                     "For example, additional slowdown will be applied when printing overhangs on sharp corners like the "
                     "front of the Benchy hull, reducing curling which compounds over multiple layers.\n\n"
                     "It is generally recommended to have this option switched on unless your printer cooling is powerful enough or the "
                     "print speed is slow enough that perimeter curling does not happen. \n"
                     "If printing with a high external perimeter speed, this parameter may introduce wall artifacts when slowing down, "
                     "due to the potentially large variance in print speeds causing the extruder to be unable to keep up with the requested flow change.\n"
                     "Root cause of these artefacts is most likely PA tuning being slightly off, especially when combined "
                     "with a high PA smooth time.\n\n"
                     "Recommendations when enabling this option:\n"
                     "1. Reduce Pressure Advance smooth time to 0.015 - 0.02 so the extruder reacts quickly to the speed changes.\n"
                     "2. Increase the minimum print speeds to limit the magnitude of the slowdown and reduce the variance between fast and slow segments.\n"
                     "3. If artifacts still appear, enable Extrusion Rate Smoothing (ERS) to further smooth the flow transitions.\n\n"
                     "Note: When this option is enabled, overhang perimeters are treated like overhangs, meaning the overhang speed is "
                     "applied even if the overhanging perimeter is part of a bridge. For example, when the perimeters are 100% overhanging"
                     ", with no wall supporting them from underneath, the 87% overhang speed will be applied. "
                     "If the Curved overhang speed is set, a 100% overhanging perimeter that is not a straight line prints at that speed "
                     "instead, limited to the 87% overhang speed.");
    def->mode = comAdvanced;
    // OrcaSlicer #13870: off by default (owner accepted the default change, 2026-10-15).
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("overhang_1_4_speed", coFloatsOrPercents);
    def->label = "25%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 25%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 25% of the line width overhangs the layer below. "
                     "Up to 10% overhang walls keep their normal speed, and between 10% and 25% the speed changes gradually to this one. "
                     "0 means using the wall speed.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "outer_wall_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{0, false} });

    def = this->add("overhang_2_4_speed", coFloatsOrPercents);
    def->label = "50%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 50%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 50% of the line width overhangs the layer below. "
                     "Between 25% and 50% the speed changes gradually from the 25% speed to this one. "
                     "0 means using the wall speed.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "outer_wall_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{0, false} });

    def = this->add("overhang_3_4_speed", coFloatsOrPercents);
    def->label = "75%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 75%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 75% of the line width overhangs the layer below. "
                     "Between 50% and 75% the speed changes gradually from the 50% speed to this one. "
                     "0 means using the wall speed.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "outer_wall_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{0, false} });

    def = this->add("overhang_4_4_speed", coFloatsOrPercents);
    def->label = "87%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 87%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 87% of the line width overhangs the layer below. "
                     "Between 75% and 87% the speed changes gradually from the 75% speed to this one. "
                     "0 means using the wall speed.\n\n"
                     "Above 87% the speed changes gradually to the speed of a wall with nothing below it: "
                     "the filament's 100% speed if the filament overrides the overhang speeds and has one set, "
                     "otherwise this 87% speed with Slow down for curled perimeters on, or the external bridge speed with it off. "
                     "Curved is a separate speed and not the end of this change.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "outer_wall_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{0, false} });

    def = this->add("overhang_totally_speed", coFloatsOrPercents);
    def->label = L("Curved");
    def->category = L("Speed");
    def->full_label = L("Fully overhanging curved wall speed");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Speed of walls that hang fully over the layer below and are not one straight line: they curve or turn a corner. "
                     "The whole overhanging wall prints at this speed. "
                     "A straight one is taken as the edge of a bridge and does not use it. "
                     "Needs Detect overhang walls and Slow down for overhangs.\n\n"
                     "It is limited to the reference wall speed, and with Slow down for curled perimeters enabled, to the 87% overhang speed. "
                     "A 100% speed set in a filament that overrides the overhang speeds is used instead of this one. "
                     "A value of 0 prints these walls at the external bridge speed, or with Slow down for curled perimeters enabled, "
                     "at the 87% overhang speed, limited by the bridge speed. "
                     "Values in % are relative to the reference wall speed.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "outer_wall_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{0, false} });

    def = this->add("bridge_speed", coFloats);
    def->label = L("External");
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Speed of the externally visible bridge extrusions.\n\n"
                     "In addition, if Slow down for curled perimeters is disabled or Classic overhang mode is enabled, "
                     "it will be the print speed of overhang walls that are supported by less than 13%, "
                     "whether they are part of a bridge or an overhang. A fully overhanging wall that is not "
                     "straight prints at the Curved overhang speed instead, if that is set.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 25 });

    def = this->add("internal_bridge_speed", coFloatsOrPercents);
    def->label = L("Internal");
    def->category = L("Speed");
    def->tooltip = L("Speed of internal bridges. If the value is expressed as a percentage, it will be calculated based on the bridge_speed. Default value is 150%.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "bridge_speed";
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{150, true} });

    def = this->add("wave_bridge_speed", coFloatsOrPercents);
    def->label = L("Wave bridge");
    def->category = L("Speed");
    def->tooltip = L("Speed of the external bridges printed as waves. If expressed as a percentage, it will be calculated on the external bridge speed.\n"
                     "Each line of a wave has to cool before the next one holds on to it, so waves may need a very low speed.\n\n"
                     "The resulting speed is limited by the filament's \"Max volumetric speed\".");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "bridge_speed";
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{7, false} });

    // Bambu Studio 02.09.01.70 filament overhang overrides (PrintConfig.cpp:101-108, 7548-7581; Tab.cpp:4663-4673):
    // Filament > Setting Overrides > Speed. With override_process_overhang_speed on, the filament's overhang slowdown
    // switch, its overhang speeds and its bridge speed replace the process ones for the walls and bridges it prints.
    // Same keys, types (mm/s, nullable, per flow variant: filament_flow_variant_options) and defaults as Bambu's,
    // which copies them from its process keys. Read by GCode::_extrude through FilamentOverhangOverride.
    def = this->add("override_process_overhang_speed", coBools);
    def->label = L("Override overhang speed");
    def->category = L("Speed");
    def->tooltip = L("Override the overhang speed in process page.\n\n"
                     "When on, this filament's overhang slowdown switch, overhang speeds and bridge speed are used "
                     "instead of the process ones.");
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionBoolsNullable{ false });

    def = this->add("filament_enable_overhang_speed", coBools);
    def->label = L("Slow down for overhang");
    def->category = L("Speed");
    def->tooltip = L("Enable this option to slow printing down for different overhang degree.");
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionBoolsNullable{ true });

    def = this->add("filament_overhang_1_4_speed", coFloats);
    def->label = "25%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 25%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 25% of the line width overhangs the layer below. "
                     "Up to 10% overhang walls keep their normal speed, and between 10% and 25% the speed changes gradually to this one. "
                     "0 means using the wall speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0 });

    def = this->add("filament_overhang_2_4_speed", coFloats);
    def->label = "50%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 50%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 50% of the line width overhangs the layer below. "
                     "Between 25% and 50% the speed changes gradually from the 25% speed to this one. "
                     "0 means using the wall speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0 });

    def = this->add("filament_overhang_3_4_speed", coFloats);
    def->label = "75%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 75%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 75% of the line width overhangs the layer below. "
                     "Between 50% and 75% the speed changes gradually from the 50% speed to this one. "
                     "0 means using the wall speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0 });

    def = this->add("filament_overhang_4_4_speed", coFloats);
    def->label = "87%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 87%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when 87% of the line width overhangs the layer below. "
                     "Between 75% and 87% the speed changes gradually from the 75% speed to this one. "
                     "0 means using the wall speed.\n\n"
                     "Above 87% the speed changes gradually to the speed of a wall with nothing below it: "
                     "the 100% speed below if it is set, "
                     "otherwise this 87% speed with Slow down for curled perimeters on, or the bridge speed with it off.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0 });

    // Owner decision D6 (2026-11-25): this is the speed of the fully unsupported (0% overlap) part of a wall, the slot our
    // process fills with the bridge speed (or the 4/4 speed with "Slow down for curled perimeters"). Bridge infill keeps
    // filament_bridge_speed there. Set, it also wins over the process's overhang_totally_speed (Orca #18556); 0 leaves
    // the walls that one applies to to it.
    def = this->add("filament_overhang_totally_speed", coFloats);
    def->label = "100%";
    def->category = L("Speed");
    // xgettext:no-c-format, no-boost-format
    def->full_label = L("Overhang speed at 100%");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Wall speed reached when the whole line width overhangs the layer below. "
                     "Between 87% and 100% the speed changes gradually from the 87% speed to this one.\n\n"
                     "0 means using the process's Curved overhang speed for walls that are not one straight line, if that is set, and "
                     "otherwise the bridge speed (the 87% overhang speed with Slow down for curled perimeters).");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 10 });

    def = this->add("filament_bridge_speed", coFloats);
    def->label = L("Bridge");
    def->category = L("Speed");
    def->tooltip = L("Speed of bridge and completely overhang wall. A percentage internal bridge speed is taken of this "
                     "speed. 0 means using the process bridge speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 25 });

    def = this->add("brim_width", coFloat);
    def->label = L("Brim width");
    def->category = L("Support");
    def->tooltip = L("Distance from model to the outermost brim line.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("brim_type", coEnum);
    def->label = L("Brim type");
    def->category = L("Support");
    def->tooltip = L("This controls the generation of the brim at outer and/or inner side of models. "
                     "Auto means the brim width is analyzed and calculated automatically.");
    def->enum_keys_map = &ConfigOptionEnum<BrimType>::get_enum_values();
    def->enum_values.emplace_back("auto_brim");
    def->enum_values.emplace_back("brim_ears");
    def->enum_values.emplace_back("painted");
    def->enum_values.emplace_back("outer_only");
    def->enum_values.emplace_back("inner_only");
    def->enum_values.emplace_back("outer_and_inner");
    def->enum_values.emplace_back("no_brim");
    def->enum_labels.emplace_back(L("Auto"));
    def->enum_labels.emplace_back(L("Mouse ear"));
    def->enum_labels.emplace_back(L("Painted"));
    def->enum_labels.emplace_back(L("Outer brim only"));
    def->enum_labels.emplace_back(L("Inner brim only"));
    def->enum_labels.emplace_back(L("Outer and inner brim"));
    def->enum_labels.emplace_back(L("No-brim"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<BrimType>(btAutoBrim));

    def = this->add("brim_filament_source", coEnum);
    def->label = L("Brim filament");
    def->category = L("Support");
    def->tooltip = L("object: brim uses each object's filament (default). nearest_wall: each brim "
                     "extrusion uses the filament of the nearest first-layer wall, so brims match "
                     "what they touch (multi-filament prints only). Applies to by-layer printing; "
                     "by-object (sequential) prints use the object's filament. "
                     "An object with its own Brim filament in Filament for Features ignores this setting.");
    def->enum_keys_map = &ConfigOptionEnum<BrimFilamentSource>::get_enum_values();
    def->enum_values.emplace_back("object");
    def->enum_values.emplace_back("nearest_wall");
    def->enum_labels.emplace_back(L("Object"));
    def->enum_labels.emplace_back(L("Nearest wall"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<BrimFilamentSource>(bfsObject));

    // Orca #17655: a filament of its own for the brim, per print or per object. 0 (Default) keeps the brim
    // with the first filament that prints the object on the first layer.
    def = this->add("brim_filament_id", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Brim");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print the brim.\n\"Default\" prints it with the first filament that prints the object on the first layer, "
                     "or as the Brim filament setting in the Brim group says (Nearest wall). A filament chosen here wins over Nearest wall.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("brim_object_gap", coFloat);
    def->label = L("Brim-object gap");
    def->category = L("Support");
    def->tooltip = L("A gap between innermost brim line and object can make brim be removed more easily.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("brim_flow_ratio", coFloat);
    def->label = L("Brim flow ratio");
    def->category = L("Support");
    def->tooltip = L("This factor affects the amount of material for brims.\n\n"
                     "The actual brim flow used is calculated by multiplying this value by the filament flow ratio, and if set, the object's flow ratio.");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("brim_use_efc_outline", coBool);
    def->label = L("Brim follows compensated outline");
    def->category = L("Support");
    def->tooltip = L("When enabled, the brim is aligned with the first-layer perimeter geometry after Elephant Foot Compensation is applied.\n"
                    "This option is intended for cases where Elephant Foot Compensation significantly alters the first-layer footprint.\n"
                    "\n"
                    "If your current setup already works well, enabling it may be unnecessary and can cause the brim to fuse with upper layers." );
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("combine_brims", coBool);
    def->label = L("Combine brims");
    def->category = L("Support");
    def->tooltip  = L("Combine multiple brims into one when they are close to each other. This can improve brim adhesion.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("brim_ears", coBool);
    def->label = L("Brim ears");
    def->category = L("Support");
    def->tooltip = L("Only draw brim over the sharp edges of the model.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("brim_ears_max_angle", coFloat);
    def->label = L("Brim ear max angle");
    def->category = L("Support");
    def->tooltip = L("Maximum angle to let a brim ear appear.\n"
                     "If set to 0, no brim will be created.\n"
                     "If set to ~180, brim will be created on everything but straight sections.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 180;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(125));

    def = this->add("brim_ears_detection_length", coFloat);
    def->label = L("Brim ear detection radius");
    def->category = L("Support");
    def->tooltip = L("The geometry will be decimated before detecting sharp angles. "
                     "This parameter indicates the minimum length of the deviation for the decimation.\n"
                     "0 to deactivate.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("brim_ears_outer_only", coBool);
    def->label = L("Brim ears outer only");
    def->category = L("Support");
    def->tooltip = L("Generate mouse ears only on the outer contour of the model, excluding holes and enclosed sections.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Brim fins (Support/BrimFins.hpp, tests/design_brim_upgrades.md section 2): a low cone-shaped wedge standing on the
    // bed at a corner, a gap from the part, joined to it by full-height webs. Its own switch: it works with any brim
    // type or none. Printed as support (support filament, speed and flow) in v1.
    def = this->add("brim_fins", coEnum);
    def->label = L("Brim fins");
    def->category = L("Support");
    def->tooltip = L("Low cone-shaped wedges standing on the build plate at the part's corners, where warping starts, "
                     "joined to the part by thin vertical webs that are easy to break off. They work with any brim type "
                     "or with no brim: a brim stops at a fin's foot, so nothing prints twice.\n"
                     "Auto: a fin at every sharp corner of the first layer, plus one at every point placed with the "
                     "Brim Ears tool.\n"
                     "Painted: a fin only at the points placed with the Brim Ears tool, each the size of its point.\n"
                     "Brim fins print as support, in the support filament. Arrange does not leave room for them.");
    def->enum_keys_map = &ConfigOptionEnum<BrimFinsMode>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("auto");
    def->enum_values.push_back("painted");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Painted"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<BrimFinsMode>(bfmOff));

    def = this->add("brim_fin_radius", coFloat);
    def->label = L("Brim fin radius");
    def->category = L("Support");
    def->tooltip = L("Radius of an automatic brim fin's foot on the build plate, measured from the corner. A fin at a "
                     "Brim Ears point takes the point's own radius (2 to 20 mm).");
    def->sidetext = L("mm");
    def->min = 2.;
    def->max = 20.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(6.));

    def = this->add("brim_fin_height", coFloat);
    def->label = L("Brim fin height");
    def->category = L("Support");
    def->tooltip = L("How high a brim fin stands against the part. The fin narrows from its radius on the build plate "
                     "to a small top, so radius and height set its slope.");
    def->sidetext = L("mm");
    def->min = 0.4;
    def->max = 10.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.));

    def = this->add("brim_fin_gap", coFloat);
    def->label = L("Brim fin gap");
    def->category = L("Support");
    def->tooltip = L("Distance between a brim fin's body and the part, on every layer. The webs cross it. "
                     "0 makes the whole fin touch the part, with no webs: it holds most and must be cut off.");
    def->sidetext = L("mm");
    def->min = 0.;
    def->max = 1.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("brim_fin_web_gap", coFloat);
    def->label = L("Brim fin web gap");
    def->category = L("Support");
    def->tooltip = L("Distance between the end of a web and the part. 0 makes the webs touch the part's wall and fuse "
                     "to it. On the first layer the webs end on the uncompensated outline, so with elephant foot "
                     "compensation they stop that much short there.");
    def->sidetext = L("mm");
    def->min = 0.;
    def->max = 0.3;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("brim_fin_web_width", coFloat);
    def->label = L("Brim fin web width");
    def->category = L("Support");
    def->tooltip = L("Thickness of a web. 0 means one support line. A thicker web holds more and is harder to break off.");
    def->sidetext = L("mm");
    def->min = 0.;
    def->max = 2.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("brim_fin_web_layout", coEnum);
    def->label = L("Brim fin web layout");
    def->category = L("Support");
    def->tooltip = L("Where a corner's brim fin joins the part.\n"
                     "Corner tip: one web into the very tip of the corner, where it is least visible.\n"
                     "Side pair: two webs, one square to each side of the corner, a little back from the tip.\n"
                     "Both: the tip web and the side pair. Holds most, and leaves the most marks.\n"
                     "A fin at a Brim Ears point on a side has one web square to the side.");
    def->enum_keys_map = &ConfigOptionEnum<BrimFinWebLayout>::get_enum_values();
    def->enum_values.push_back("corner");
    def->enum_values.push_back("side");
    def->enum_values.push_back("both");
    def->enum_labels.push_back(L("Corner tip"));
    def->enum_labels.push_back(L("Side pair"));
    def->enum_labels.push_back(L("Both"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<BrimFinWebLayout>(bfwlCorner));

    def = this->add("brim_fin_web_offset", coFloat);
    def->label = L("Brim fin side web offset");
    def->category = L("Support");
    def->tooltip = L("How far back from the corner's tip the side pair's webs stand, along each side.");
    def->sidetext = L("mm");
    def->min = 0.5;
    def->max = 10.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.5));

    def = this->add("brim_fin_corner_angle", coFloat);
    def->label = L("Brim fin corner angle");
    def->category = L("Support");
    def->tooltip = L("The largest corner angle of the first layer that gets a brim fin. A square corner is 90 degrees.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0.;
    def->max = 180.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(125.));

    def = this->add("brim_fin_corner_radius", coFloat);
    def->label = L("Brim fin corner radius");
    def->category = L("Support");
    def->tooltip = L("A corner rounded up to this radius still counts as a corner and gets a brim fin. Rounder corners, "
                     "and round parts, get none.");
    def->sidetext = L("mm");
    def->min = 0.;
    def->max = 10.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.));

    def = this->add("brim_fin_count", coInt);
    def->label = L("Brim fin count");
    def->category = L("Support");
    def->tooltip = L("The most brim fins on one outline. The corner farthest from the part's middle comes first and the "
                     "rest are spread evenly along the outline. 0 puts a fin at every corner.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("compatible_printers", coStrings);
    def->label = L("Select printers");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    //BBS.
    def        = this->add("upward_compatible_machine", coStrings);
    def->label = L("upward compatible machine");
    def->mode  = comAdvanced;
    def->set_default_value(new ConfigOptionStrings());
    def->cli   = ConfigOptionDef::nocli;

    def = this->add("compatible_printers_condition", coString);
    def->label = L("Condition");
    def->tooltip = L("A boolean expression using the configuration values of an active printer profile. "
                  "If this expression evaluates to true, this profile is considered compatible "
                  "with the active printer profile.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("compatible_prints", coStrings);
    def->label = L("Select profiles");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("compatible_prints_condition", coString);
    def->label = L("Condition");
    def->tooltip = L("A boolean expression using the configuration values of an active print profile. "
                  "If this expression evaluates to true, this profile is considered compatible "
                  "with the active print profile.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    // The following value is to be stored into the project file (AMF, 3MF, Config ...)
    // and it contains a sum of "compatible_printers_condition" values over the print and filament profiles.
    def = this->add("compatible_machine_expression_group", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;
    def = this->add("compatible_process_expression_group", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    //BBS: add logic for checking between different system presets
    def = this->add("different_settings_to_system", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("print_compatible_printers", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    // "<vendor id>=<profile version>" of the vendor profiles a project's presets were based on when it was saved
    // (PresetBundle::project_vendor_versions()). Bookkeeping only: never in the G-code config block.
    def = this->add("profile_vendor_versions", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("print_sequence", coEnum);
    def->label = L("Print sequence");
    def->tooltip = L("Print sequence, layer by layer or object by object.");
    def->enum_keys_map = &ConfigOptionEnum<PrintSequence>::get_enum_values();
    def->enum_values.push_back("by layer");
    def->enum_values.push_back("by object");
    def->enum_labels.push_back(L("By layer"));
    def->enum_labels.push_back(L("By object"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));

    def = this->add("print_order", coEnum);
    def->label = L("Intra-layer order");
    def->tooltip = L("Print order within a single layer.");
    def->enum_keys_map = &ConfigOptionEnum<PrintOrder>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("as_obj_list");
    def->enum_labels.push_back(L("Default"));
    def->enum_labels.push_back(L("As object list"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<PrintOrder>(PrintOrder::Default));

    def = this->add("slow_down_for_layer_cooling", coBools);
    def->label = L("Slow printing down for better layer cooling");
    def->tooltip = L("Enable this option to slow printing speed down to make the final layer time not shorter than "
                     "the layer time threshold in \"Max fan speed threshold\", so that layer can be cooled for longer time. "
                     "This can improve the cooling quality for needle and small details.");
    def->set_default_value(new ConfigOptionBools { true });

    def = this->add("default_acceleration", coFloats);
    def->label = L("Normal printing");
    def->tooltip = L("The default acceleration of both normal printing and travel except initial layer.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 500.0 });

    def = this->add("default_filament_profile", coStrings);
    def->label = L("Default filament profile");
    def->tooltip = L("Default filament profile when switching to this machine profile.");
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("default_print_profile", coString);
    def->label = L("Default process profile");
    def->tooltip = L("Default process profile when switching to this machine profile.");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("activate_air_filtration",coBools);
    def->label = L("Activate air filtration");
    def->tooltip = L("Activate for better air filtration. G-code command: M106 P3 S(0-255)");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBools{false});

    def = this->add("activate_air_filtration_during_print", coBools);
    def->full_label = L("During print");
    def->tooltip = L("Enable this to override the fan speed set in custom G-code during print.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBools{true});

    def = this->add("activate_air_filtration_on_completion", coBools);
    def->full_label = L("On completion");
    def->tooltip = L("Enable this to override the fan speed set in custom G-code after print completion.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBools{true});

    def = this->add("during_print_exhaust_fan_speed", coInts);
    def->label   = L("Fan speed");
    def->tooltip=L("Speed of exhaust fan during printing. This speed will override the speed in filament custom G-code.");
    def->sidetext = "%";
    def->min=0;
    def->max=100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts{60});

    def = this->add("complete_print_exhaust_fan_speed", coInts);
    def->label = L("Fan speed");
    def->tooltip=L("Speed of exhaust fan after printing completes.");
    def->sidetext = "%";
    def->min=0;
    def->max=100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts{80});

    // Bambu Studio 02.09.01.70 (PrintConfig.cpp:2483-2551): the auxiliary fans' own early layers and ramp.
    def = this->add("close_additional_fan_first_x_layers", coInts);
    def->label = L("For the first");
    def->tooltip = L("Set special auxiliary cooling fan for the first certain layers. "
                     "-1 uses the part cooling fan's \"No cooling for the first\" layers.");
    def->sidetext = L("layers");
    def->min = -1;
    def->max = 100000;
    def->mode = comSimple;
    // EDGE: Bambu's default is 1; -1 keeps presets that do not set it as they printed before the port.
    def->set_default_value(new ConfigOptionInts { -1 });

    def = this->add("additional_fan_full_speed_layer", coInts);
    def->label = L("Full fan speed at layer");
    def->tooltip = L("Auxiliary fan speed will be ramped up linearly from layer \"For the first\" to maximum at layer \"Full fan speed at layer\". \"Full fan speed at layer\" will be ignored if lower than \"For the first\", in which case the fan will be running at maximum allowed speed at layer \"For the first\" + 1.");
    def->min = 0;
    def->max = 100000;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts { 0 });

    def = this->add("first_x_layer_fan_speed", coFloats);
    def->label = L("Fan speed");
    def->tooltip = L("Special auxiliary cooling fan speed, effective only for the first x layers");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("close_optional_fan_first_x_layers", coInts);
    def->label = L("For the first");
    def->tooltip = L("Set special optional auxiliary cooling fan for the first certain layers.");
    def->sidetext = L("layers");
    def->min = 0;
    def->max = 100000;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts { 1 });

    def = this->add("optional_fan_full_speed_layer", coInts);
    def->label = L("Full fan speed at layer");
    def->tooltip = L("Optional auxiliary fan speed will be ramped up linearly from layer \"For the first\" to maximum at layer \"Full fan speed at layer\". \"Full fan speed at layer\" will be ignored if lower than \"For the first\", in which case the fan will be running at maximum allowed speed at layer \"For the first\" + 1.");
    def->min = 0;
    def->max = 100000;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts { 0 });

    def = this->add("first_x_layer_optional_fan_speed", coFloats);
    def->label = L("Fan speed");
    def->tooltip = L("Special optional auxiliary cooling fan speed, effective only for the first x layers");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("optional_cooling_fan_speed", coInts);
    def->label = L("Fan speed");
    def->tooltip = L("Speed of the optional auxiliary part cooling fan. It will run at this speed during printing except the first several layers "
                     "which are defined by no cooling layers");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts { 0 });

    // Bambu Studio 02.09.01.70 (PrintConfig.cpp:1959): EDGE applies it only when the printer's fan_speedup_time is 0.
    def = this->add("pre_start_fan_time", coFloats);
    def->label = L("Pre start fan time");
    def->tooltip = L("Force fan start early(0-5 second) when encountering overhangs. "
                     "This is because the fan needs time to physically increase its speed. "
                     "Not used when the printer's own fan speed-up time is set.");
    def->sidetext = L("s");
    def->min = 0.;
    def->max = 5.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("close_fan_the_first_x_layers", coInts);
    def->label = L("No cooling for the first");
    def->tooltip = L("Turn off all cooling fans for the first few layers. "
                     "This can be used to improve build plate adhesion.");
    def->sidetext = L("layers");
    def->min = 0;
    def->max = 1000;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts { 1 });

    def = this->add("bridge_no_support", coBool);
    def->label = L("Don't support bridges");
    def->category = L("Support");
    def->tooltip = L("Don't support the whole bridge area which make support very large. "
                     "Bridges can usually be printed directly without support if not very long.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("thick_bridges", coBool);
    def->label = L("Thick external bridges");
    def->category = L("Quality");
    def->tooltip = L("If enabled, bridge extrusion uses a line height equal to the nozzle diameter.\n"
                     "This increases bridge strength and reliability, allowing longer spans, but may worsen appearance.\n"
                     "If disabled, bridges may look better but are generally reliable only for shorter spans.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("thick_internal_bridges", coBool);
    def->label = L("Thick internal bridges");
    def->category = L("Quality");
    def->tooltip  = L("If enabled, internal bridge extrusion uses a line height equal to the nozzle diameter.\n"
                       "This increases internal bridge strength and reliability when printed over sparse infill, but may worsen appearance.\n"
                       "If disabled, internal bridges may look better but can be less reliable over sparse infill.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));
    
    def = this->add("enable_extra_bridge_layer", coEnum);
    def->label = L("Extra bridge layers (beta)");
    def->category = L("Quality");
    def->tooltip = L("This option enables the generation of an extra bridge layer over internal and/or external bridges.\n\n"
                     "Extra bridge layers help improve bridge appearance and reliability, as the solid infill is better supported. "
                     "This is especially useful in fast printers, where the bridge and solid infill speeds vary greatly. "
                     "The extra bridge layer results in reduced pillowing on top surfaces, as well as reduced separation of the external bridge layer from its surrounding perimeters.\n\n"
                     "It is generally recommended to set this to at least 'External bridge only', unless specific issues with the sliced model are found.\n\n"
                     "Options:\n"
                     "1. Disabled - does not generate second bridge layers. This is the default and is set for compatibility purposes\n"
                     "2. External bridge only - generates second bridge layers for external-facing bridges only. Please note that small bridges that are shorter "
                     "or narrower than the set number of perimeters will be skipped as they would not benefit from a second bridge layer. If generated, "
                     "the second bridge layer will be extruded parallel to the first bridge layer to reinforce the bridge strength\n"
                     "3. Internal bridge only - generates second bridge layers for internal bridges over sparse infill only. "
                     "Please note that the internal bridges count towards the top shell layer count of your model. "
                     "The second internal bridge layer will be extruded as close to perpendicular to the first as possible. "
                     "If multiple regions in the same island, with varying bridge angles are present, the last region of that island will be selected as the angle reference\n"
                     "4. Apply to all - generates second bridge layers for both internal and external-facing bridges\n");

    def->enum_keys_map = &ConfigOptionEnum<EnableExtraBridgeLayer>::get_enum_values();
    def->enum_values.push_back("disabled");
    def->enum_values.push_back("external_bridge_only");
    def->enum_values.push_back("internal_bridge_only");
    def->enum_values.push_back("apply_to_all");
    def->enum_labels.push_back(L("Disabled"));
    def->enum_labels.push_back(L("External bridge only"));
    def->enum_labels.push_back(L("Internal bridge only"));
    def->enum_labels.push_back(L("Apply to all"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<EnableExtraBridgeLayer>(eblDisabled));

    def = this->add("dont_filter_internal_bridges", coEnum);
    def->label = L("Filter out small internal bridges");
    def->category = L("Quality");
    def->tooltip = L("This option can help reduce pillowing on top surfaces in heavily slanted or curved models.\n"
                     "By default, small internal bridges are filtered out and the internal solid infill is printed "
                     "directly over the sparse infill. This works well in most cases, speeding up printing without "
                     "too much compromise on top surface quality.\n"
                     "However, in heavily slanted or curved models, especially where too low a sparse infill density "
                     "is used, this may result in curling of the unsupported solid infill, causing pillowing.\n"
                     "Enabling limited filtering or no filtering will print internal bridge layer over slightly "
                     "unsupported internal solid infill. The options below control the sensitivity of the filtering, "
                     "i.e. they control where internal bridges are created:\n"
                     "1. Filter - enables this option. This is the default behavior and works well in most cases\n"
                     "2. Limited filtering - creates internal bridges on heavily slanted surfaces while avoiding "
                     "unnecessary bridges. This works well for most difficult models\n"
                     "3. No filtering - creates internal bridges on every potential internal overhang. This option is "
                     "useful for heavily slanted top surface models; however, in most cases, it creates too many "
                     "unnecessary bridges");
    def->enum_keys_map = &ConfigOptionEnum<InternalBridgeFilter>::get_enum_values();
    def->enum_values.push_back("disabled");
    def->enum_values.push_back("limited");
    def->enum_values.push_back("nofilter");
    def->enum_labels.push_back(L("Filter"));
    def->enum_labels.push_back(L("Limited filtering"));
    def->enum_labels.push_back(L("No filtering"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InternalBridgeFilter>(ibfDisabled));


    def = this->add("max_bridge_length", coFloat);
    def->label = L("Max bridge length");
    def->category = L("Support");
    def->tooltip = L("Max length of bridges that don't need support. Set it to 0 if you want all bridges to be supported, and set it to a very large value if you don't want any bridges to be supported.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10));

    def = this->add("machine_end_gcode", coString);
    def->label = L("End G-code");
    def->tooltip = L("End G-code when finishing the entire print.");
    def->multiline = true;
    def->full_width = true;
    def->height = 12;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString("M104 S0 ; turn off temperature\nG28 X0  ; home X axis\nM84     ; disable motors\n"));

    // Snapmaker tool changers (U1): ask the printer to unload every filament this job used once
    // the job is done. The flag does not live in the G-code - the printer's firmware refuses
    // SET_PRINT_PREFERENCES / SET_PRINT_TASK_PARAMETERS while print_stats.state is "printing" - so
    // it travels as a preset value the send path turns into END_UNLOAD_FILAMENT before the start.
    def = this->add("unload_filaments_at_end", coBool);
    def->label = L("Unload filaments after print");
    def->tooltip = L("Ask the printer to unload the filaments this print used once it has finished "
                     "(Snapmaker tool changers only). The printer does the unloading itself, at the "
                     "end of its own PRINT_END routine, and skips any toolhead holding a flexible "
                     "filament. This is sent with the print, so it only applies to prints started "
                     "from this slicer. This is only the default: the Send G-code to printer host "
                     "dialog can override it for a single print.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def             = this->add("printing_by_object_gcode", coString);
    def->label      = L("Between Object G-code");
    def->tooltip    = L("Insert G-code between objects. This parameter will only come into effect when you print your models object by object.");
    def->multiline  = true;
    def->full_width = true;
    def->height     = 12;
    def->mode       = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("filament_end_gcode", coStrings);
    def->label = L("End G-code");
    def->tooltip = L("End G-code when finishing the printing of this filament.");
    def->multiline = true;
    def->full_width = true;
    def->height = 120;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { " " });

    def = this->add("ensure_vertical_shell_thickness", coEnum);
    def->label = L("Ensure vertical shell thickness");
    def->category = L("Strength");
    def->tooltip  = L(
        "Add solid infill near sloping surfaces to guarantee the vertical shell thickness (top+bottom solid layers)\nNone: No solid infill "
         "will be added anywhere. Caution: Use this option carefully if your model has sloped surfaces\nCritical Only: Avoid adding solid infill for walls\nModerate: Add solid infill for heavily "
         "sloping surfaces only\nAll: Add solid infill for all suitable sloping surfaces\nDefault value is All.");
    def->enum_keys_map = &ConfigOptionEnum<EnsureVerticalShellThickness>::get_enum_values();
    def->enum_values.push_back("none");
    def->enum_values.push_back("ensure_critical_only");
    def->enum_values.push_back("ensure_moderate");
    def->enum_values.push_back("ensure_all");
    def->enum_labels.push_back(L("None"));
    def->enum_labels.push_back(L("Critical Only"));
    def->enum_labels.push_back(L("Moderate"));
    def->enum_labels.push_back(L("All"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<EnsureVerticalShellThickness>(EnsureVerticalShellThickness::evstAll));
    
    auto def_top_fill_pattern = def = this->add("top_surface_pattern", coEnum);
    def->label = L("Top surface pattern");
    def->category = L("Strength");
    def->tooltip = L("Line pattern of top surface infill.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("monotonic");
    def->enum_values.push_back("monotonicline");
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("alignedrectilinear");
    def->enum_values.push_back("concentric");
    def->enum_values.push_back("contourconcentric");
    def->enum_values.push_back("spiralinset");
    def->enum_values.push_back("hilbertcurve");
    def->enum_values.push_back("archimedeanchords");
    def->enum_values.push_back("octagramspiral");
    def->enum_labels.push_back(L("Monotonic"));
    def->enum_labels.push_back(L("Monotonic line"));
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Aligned Rectilinear"));
    def->enum_labels.push_back(L("Concentric"));
    def->enum_labels.push_back(L("Contour Concentric"));
    def->enum_labels.push_back(L("Spiral Inset"));
    def->enum_labels.push_back(L("Hilbert Curve"));
    def->enum_labels.push_back(L("Archimedean Chords"));
    def->enum_labels.push_back(L("Octagram Spiral"));
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipMonotonicLine));

    def = this->add("undertop_surface_pattern", coEnum);
    def->label = L("Undertop surface pattern");
    def->category = L("Strength");
    def->tooltip = L("This is the line pattern for undertop surface infill.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values = def_top_fill_pattern->enum_values;
    def->enum_labels = def_top_fill_pattern->enum_labels;
    def->enum_values.insert(def->enum_values.begin(), "default");
    def->enum_labels.insert(def->enum_labels.begin(), L("Solid default"));
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipCount));

    def = this->add("top_surface_expansion", coFloat);
    def->label = L("Top surface expansion");
    def->category = L("Strength");
    def->tooltip = L("Expands the top surfaces by this distance to connect distinct top surfaces and fill gaps.\n"
                     "Useful for cases where the top surface is interrupted by a raised feature, such as text on a plane."
                     "Expanding it removes the holes beneath these features and creates a continuous path with a better finish for printing on top."
                     "The expansion is applied to the original top surface, before any other processing such as bridging or overhang detection.");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("top_surface_expansion_margin", coFloat);
    def->label = L("Top expansion wall margin");
    def->category = L("Strength");
    def->tooltip = L("Using “Top surface expansion” may cause a surface that did not previously touch the model's outer walls to now do so.\n"
                     "This can cause contraction marks (such as the hull line) on the outer walls.\n"
                     "By adding a small margin, this contraction will not occur directly on the walls, thereby preventing a visible mark.");
    def->sidetext = L("mm");
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("top_surface_expansion_direction", coEnum);
    def->label = L("Top expansion direction");
    def->category = L("Strength");
    def->tooltip = L("Direction in which the top surface expansion grows.\n"
                     " - Inward grows into the holes and gaps left by features rising from the middle of a top surface.\n"
                     " - Outward grows the outer edge of the surface, connecting surfaces separated by features that can divide a surface, such as a lattice pattern.\n"
                     " - Inward and Outward does both.");
    def->enum_keys_map = &ConfigOptionEnum<TopSurfaceExpansionDirection>::get_enum_values();
    def->enum_values.push_back("inward_and_outward");
    def->enum_values.push_back("inward");
    def->enum_values.push_back("outward");
    def->enum_labels.push_back(L("Inward and Outward"));
    def->enum_labels.push_back(L("Inward"));
    def->enum_labels.push_back(L("Outward"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<TopSurfaceExpansionDirection>(TopSurfaceExpansionDirection::InwardAndOutward));

    def = this->add("bottom_surface_expansion", coFloat);
    def->label = L("Bottom surface expansion");
    def->category = L("Strength");
    def->tooltip = L("Expands the bottom surfaces above the first layer, bridges included, by this distance to connect distinct bottom surfaces and fill gaps.\n"
                     "Useful for cases where a bottom surface is interrupted by the part it rests on, such as a plate printed over posts. "
                     "Expanding it lets the bottom or bridge infill run across the posts as one continuous layer, anchored on them.\n"
                     "A bottom surface never grows into a top surface.");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("bottom_surface_expansion_margin", coFloat);
    def->label = L("Bottom expansion wall margin");
    def->category = L("Strength");
    def->tooltip = L("Using “Bottom surface expansion” may cause a surface that did not previously touch the model's outer walls to now do so.\n"
                     "This can cause contraction marks on the outer walls.\n"
                     "By adding a small margin, this contraction will not occur directly on the walls, thereby preventing a visible mark.");
    def->sidetext = L("mm");
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("bottom_surface_expansion_direction", coEnum);
    def->label = L("Bottom expansion direction");
    def->category = L("Strength");
    def->tooltip = L("Direction in which the bottom surface expansion grows.\n"
                     " - Inward grows into the holes and gaps left by the parts a bottom surface rests on, such as posts under a plate.\n"
                     " - Outward grows the outer edge of the surface further over the part it rests on, connecting surfaces that part separates.\n"
                     " - Inward and Outward does both.");
    def->enum_keys_map = &ConfigOptionEnum<TopSurfaceExpansionDirection>::get_enum_values();
    def->enum_values.push_back("inward_and_outward");
    def->enum_values.push_back("inward");
    def->enum_values.push_back("outward");
    def->enum_labels.push_back(L("Inward and Outward"));
    def->enum_labels.push_back(L("Inward"));
    def->enum_labels.push_back(L("Outward"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<TopSurfaceExpansionDirection>(TopSurfaceExpansionDirection::InwardAndOutward));

    def = this->add("bottom_surface_pattern", coEnum);
    def->label = L("Bottom surface pattern");
    def->category = L("Strength");
    def->tooltip = L("Line pattern of bottom surface infill, not bridge infill.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values = def_top_fill_pattern->enum_values;
    def->enum_labels = def_top_fill_pattern->enum_labels;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipMonotonic));

    auto def_top_fill_order = def = this->add("top_surface_fill_order", coEnum);
    def->label = L("Top surface fill order");
    def->category = L("Strength");
    def->tooltip = L("Direction in which top surfaces are filled when using a center-based pattern "
                     "(Concentric, Contour Concentric, Spiral Inset, Archimedean Chords, Octagram Spiral).\n"
                     "Outward starts at the center of the surface, so any excess material is pushed "
                     "towards the edge where it is least visible. Inward starts at the edge and ends "
                     "with the tight curves at the center.\n"
                     "Default uses shortest-path ordering, which may run in either direction.");
    def->enum_keys_map = &ConfigOptionEnum<SurfaceFillOrder>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("outward");
    def->enum_values.push_back("inward");
    def->enum_labels.push_back(L("Default"));
    def->enum_labels.push_back(L("Outward"));
    def->enum_labels.push_back(L("Inward"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SurfaceFillOrder>(SurfaceFillOrder::Default));

    def = this->add("bottom_surface_fill_order", coEnum);
    def->label = L("Bottom surface fill order");
    def->category = L("Strength");
    def->tooltip = L("Direction in which bottom surfaces are filled when using a center-based pattern "
                     "(Concentric, Contour Concentric, Spiral Inset, Archimedean Chords, Octagram Spiral).\n"
                     "Inward starts each surface with the wider outer curves, which improves first layer "
                     "adhesion on build plates where the tight curves at the center may not stick. "
                     "Outward starts at the center, pushing any excess material towards the edge.\n"
                     "Default uses shortest-path ordering, which may run in either direction.");
    def->enum_keys_map = &ConfigOptionEnum<SurfaceFillOrder>::get_enum_values();
    def->enum_values = def_top_fill_order->enum_values;
    def->enum_labels = def_top_fill_order->enum_labels;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SurfaceFillOrder>(SurfaceFillOrder::Default));

    def = this->add("top_surface_global_fill", coBool);
    def->label = L("Top surface global fill");
    def->category = L("Strength");
    def->tooltip = L("Fills each top surface in a single sweep across its holes, instead of filling the areas around the "
                     "holes one after the other. This avoids a visible line where those areas meet, but the extra travel "
                     "takes longer.\n"
                     "Available for the Monotonic line, Rectilinear, Aligned Rectilinear, Contour Concentric, "
                     "Archimedean Chords and Octagram Spiral patterns. The Outward and Inward fill orders already print this way.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("bottom_surface_global_fill", coBool);
    def->label = L("Bottom surface global fill");
    def->category = L("Strength");
    def->tooltip = L("Fills each bottom surface in a single sweep across its holes, instead of filling the areas around the "
                     "holes one after the other. This avoids a visible line where those areas meet, but the extra travel "
                     "takes longer.\n"
                     "Available for the Monotonic line, Rectilinear, Aligned Rectilinear, Contour Concentric, "
                     "Archimedean Chords and Octagram Spiral patterns. The Outward and Inward fill orders already print this way.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    auto def_bridge_pattern = def = this->add("bridge_pattern", coEnum);
    def->label = L("External bridge pattern");
    def->category = L("Strength");
    def->tooltip = L("Line pattern of external bridges.\n\n"
                     "- Auto: Rectilinear between supports, and Wave where the bridge is held from one side only, such as a ledge. "
                     "With supports enabled, Rectilinear everywhere.\n"
                     "- Rectilinear: Straight lines from support to support, in the bridge direction.\n"
                     "- One-way Rectilinear: The same lines, each printed on its own and all starting on the same side, so each one has "
                     "time to cool before the next. The extra travel takes longer.\n"
                     "- Contour Concentric: Loops that follow the outer edge of the bridge, interrupted at its holes.\n"
                     "- Spiral Inset: Loops that follow all the edges of the bridge, joined into a spiral.\n"
                     "- Wave: Lines that spread like waves from where the bridge rests on the layer below. They can also reach out into "
                     "the air from one side, so an overhang may need no support. The walls are printed after them.\n"
                     "- Wave Zig Zag: The same lines, joined at their ends.\n\n"
                     "The loops ignore the bridge direction, and each one holds on to the one before it. They suit openings with "
                     "walls all around, such as round ones.\n\n"
                     "Waves need time to cool: use a very low wave bridge speed and full cooling. With Thick wave bridges, their lines "
                     "are round and thicker than the layer, whatever Thick external bridges says.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("auto");
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("onewayrectilinear");
    def->enum_values.push_back("contourconcentric");
    def->enum_values.push_back("spiralinset");
    def->enum_values.push_back("wave");
    def->enum_values.push_back("wavezigzag");
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("One-way Rectilinear"));
    def->enum_labels.push_back(L("Contour Concentric"));
    def->enum_labels.push_back(L("Spiral Inset"));
    def->enum_labels.push_back(L("Wave"));
    def->enum_labels.push_back(L("Wave Zig Zag"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipRectilinear));

    def = this->add("cantilever_bridge_pattern", coEnum);
    def->aliases = { "one_sided_bridge_pattern" };
    def->label = L("Cantilever bridge pattern");
    def->category = L("Strength");
    def->tooltip = L("Line pattern of the external cantilever bridges where lines from support to support would end in the air: ledges "
                     "held from one side, caps on posts held in the middle, and bridges with holes that nothing holds.\n"
                     "By default, it is the same as the external bridge pattern. Auto uses Wave without supports and the external bridge "
                     "pattern with supports enabled. Wave always uses Wave. The other patterns are those of the external bridge pattern.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values = def_bridge_pattern->enum_values;
    def->enum_labels = def_bridge_pattern->enum_labels;
    def->enum_values.insert(def->enum_values.begin(), "same");
    def->enum_labels.insert(def->enum_labels.begin(), L("Same as external bridge pattern"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipSame));

    def = this->add("bridge_fill_order", coEnum);
    def->label = L("External bridge fill order");
    def->category = L("Strength");
    def->tooltip = L("Direction in which external bridges are filled with the Contour Concentric and Spiral Inset patterns.\n"
                     "Inward starts at the edge, for bridges held by the walls around them. Outward starts at the center, "
                     "for those held in the middle, such as a cap on a post.\n"
                     "Default is Inward.");
    def->enum_keys_map = &ConfigOptionEnum<SurfaceFillOrder>::get_enum_values();
    def->enum_values = def_top_fill_order->enum_values;
    def->enum_labels = def_top_fill_order->enum_labels;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SurfaceFillOrder>(SurfaceFillOrder::Default));

    def = this->add("bridge_global_fill", coBool);
    def->label = L("External bridge global fill");
    def->category = L("Strength");
    def->tooltip = L("Fills each external bridge in a single sweep across its holes, instead of filling the areas around the "
                     "holes one after the other, so every line is printed next to the one before it. The extra travel "
                     "takes longer.\n"
                     "Available for the Rectilinear pattern. One-way Rectilinear and Contour Concentric already print this way, and Spiral Inset "
                     "goes around the holes.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("thick_wave_bridges", coBool);
    def->label = L("Thick wave bridges");
    def->category = L("Quality");
    def->tooltip = L("If enabled, waves are round lines thicker than the layer, laid closer than they are wide so that each one melts "
                     "into the one before it, as in the wave overhang research.\n"
                     "If disabled, waves use the same lines as the other external bridges, which follow Thick external bridges.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

	def                = this->add("internal_solid_infill_pattern", coEnum);
    def->label         = L("Internal solid infill pattern");
    def->category      = L("Strength");
    def->tooltip       = L("Line pattern of internal solid infill. if the detect narrow internal solid infill be enabled, the concentric pattern will be used for the small area.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values   = def_top_fill_pattern->enum_values;
    def->enum_labels   = def_top_fill_pattern->enum_labels;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipMonotonic));
    
    def = this->add("outer_wall_line_width", coFloatOrPercent);
    def->label = L("Outer wall");
    def->category = L("Quality");
    def->tooltip = L("Line width of outer wall. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("outer_wall_speed", coFloats);
    def->label = L("Outer wall");
    def->category = L("Speed");
    def->tooltip = L("Speed of outer wall which is outermost and visible. "
                     "It's used to be slower than inner wall speed to get better quality.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 60 });

    def = this->add("small_perimeter_speed", coFloatsOrPercents);
    def->label = L("Small perimeters");
    def->category = L("Speed");
    def->tooltip = L("This separate setting will affect the speed of perimeters having radius <= small_perimeter_threshold "
                   "(usually holes). If expressed as percentage (for example: 80%) it will be calculated "
                   "on the outer wall speed setting above. Set to zero for auto.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "outer_wall_speed";
    def->min = 0; // 0 = auto (as the tooltip says); min 1 made the CLI reject projects saved by the GUI
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{50, true} });

    def = this->add("small_perimeter_threshold", coFloats);
    def->label = L("Small perimeters threshold");
    def->category = L("Speed");
    def->tooltip = L("Sets which walls count as small perimeters. A closed wall loop is printed at the "
                     "\"Small perimeters\" speed when it is no longer than the circumference of a circle of this "
                     "radius (2π × this value). For example, 1 mm covers round loops up to 2 mm in diameter. "
                     "Set to 0 to disable.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("wall_sequence", coEnum);
    def->label = L("Walls printing order");
    def->category = L("Quality");
    def->tooltip = L("Print sequence of the internal (inner) and external (outer) walls.\n\n"
                     "Use Inner/Outer for best overhangs. This is because the overhanging walls can adhere to a neighbouring perimeter while printing. "
                     "However, this option results in slightly reduced surface quality as the external perimeter is deformed by being squashed to the internal perimeter.\n\n"
                     "Use Inner/Outer/Inner for the best external surface finish and dimensional accuracy as the external wall is printed undisturbed from an internal perimeter. "
                     "However, overhang performance will reduce as there is no internal perimeter to print the external wall against. "
                     "This option requires a minimum of 3 walls to be effective as it prints the internal walls from the 3rd perimeter onwards first, "
                     "then the external perimeter and, finally, the first internal perimeter. "
                     "This option is recommended against the Outer/Inner option in most cases.\n\n"
                     "Use Outer/Inner for the same external wall quality and dimensional accuracy benefits of Inner/Outer/Inner option. "
                     "However, the z seams will appear less consistent as the first extrusion of a new layer starts on a visible surface.\n\n ");
    def->enum_keys_map = &ConfigOptionEnum<WallSequence>::get_enum_values();
    def->enum_values.push_back("inner wall/outer wall");
    def->enum_values.push_back("outer wall/inner wall");
    def->enum_values.push_back("inner-outer-inner wall");
    def->enum_labels.push_back(L("Inner/Outer"));
    def->enum_labels.push_back(L("Outer/Inner"));
    def->enum_labels.push_back(L("Inner/Outer/Inner"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<WallSequence>(WallSequence::InnerOuter));

    def = this->add("is_infill_first",coBool);
    def->label    = L("Print infill first");
    def->tooltip  = L("Order of wall/infill. When the tickbox is unchecked the walls are printed first, which works best in most cases.\n\nPrinting infill first may help with extreme overhangs as the walls have the neighbouring infill to adhere to. However, the infill will slightly push out the printed walls where it is attached to them, resulting in a worse external surface finish. It can also cause the infill to shine through the external surfaces of the part.\n\nThe first layer still prints its walls first, for bed adhesion, unless \"Print infill first on first layer\" is enabled.");
    def->category = L("Quality");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool{false});

    def = this->add("first_layer_infill_first", coBool);
    def->label    = L("Print infill first on first layer");
    def->tooltip  = L("Also print the infill before the walls on the first layer. When unchecked, the first layer always prints its walls first, which helps them stick to the bed.");
    def->category = L("Quality");
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionBool{false});

    def = this->add("wall_direction", coEnum);
    def->label = L("Wall loop direction");
    def->category = L("Quality");
    def->tooltip = L("The direction which the wall loops are extruded when looking down from the top.\n\nBy default all walls are extruded in counter-clockwise, unless Reverse on even is enabled. Set this to any option other than Auto will force the wall direction regardless of the Reverse on even.\n\nThis option will be disabled if spiral vase mode is enabled.");
    def->enum_keys_map = &ConfigOptionEnum<WallDirection>::get_enum_values();
    def->enum_values.push_back("auto");
    def->enum_values.push_back("ccw");
    def->enum_values.push_back("cw");
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Counter clockwise"));
    def->enum_labels.push_back(L("Clockwise"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<WallDirection>(WallDirection::Auto));

    def = this->add("extruder", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Extruder");
    def->category = L("Extruders");
    //def->tooltip = L("The extruder to use (unless more specific extruder settings are specified). "
    //               "This value overrides perimeter and infill extruders, but not the support extruders.");
    def->min = 0;  // 0 = inherit defaults
    def->enum_labels.push_back(L("default"));  // override label for item 0
    def->enum_labels.push_back("1");
    def->enum_labels.push_back("2");
    def->enum_labels.push_back("3");
    def->enum_labels.push_back("4");
    def->enum_labels.push_back("5");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt{0});

    // Orca: already carried by the BBL/Qidi/Geeetech/Eryone machine profiles, which inherited it from
    // the BambuStudio import; without a definition here it was parsed as an unknown key and dropped.
    def = this->add("extruder_clearance_dist_to_rod", coFloat);
    def->label = L("Distance to rod");
    def->tooltip = L("Horizontal distance of the nozzle tip to the rod's farther edge. Used for collision avoidance in by-object printing.");
    def->sidetext = L("mm");	// millimeters, CIS languages need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(40));

    def = this->add("extruder_clearance_height_to_rod", coFloat);
    def->label = L("Height to rod");
    def->tooltip = L("Distance of the nozzle tip to the lower rod. "
        "Used for collision avoidance in by-object printing.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(40));

    // BBS
    def = this->add("extruder_clearance_height_to_lid", coFloat);
    def->label = L("Height to lid");
    def->tooltip = L("Distance of the nozzle tip to the lid. "
        "Used for collision avoidance in by-object printing.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(120));

    // Bambu Studio's definition (PrintConfig.cpp, v02.08.04.57). Loaded from the BBL profiles as its own
    // key; a file that sets it without extruder_clearance_radius also feeds that key, as the rename
    // alias used to (BambuKeyAliases::load_fallbacks), so by-object clearance is unchanged.
    def           = this->add("extruder_clearance_max_radius", coFloat);
    def->label    = L("Max Radius");
    def->tooltip  = L("Max clearance radius around extruder. Used for collision avoidance in by-object printing.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(68));

    def = this->add("extruder_clearance_radius", coFloat);
    def->label = L("Radius");
    def->tooltip = L("Clearance radius around extruder. Used for collision avoidance in by-object printing.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(40));

    def = this->add("nozzle_height", coFloat);
    def->label = L("Nozzle height");
    def->tooltip = L("The height of nozzle tip.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloat(2.5));

    // EdgeSlicer, curved tops on any printer (tests/design_curved_tops_any_printer.md, 2.2 and 5.1). The user's own
    // print head values; read by the curved-tops planner and the head contact check (HeadClearance.cpp,
    // head_with_user_values). They act only when the nozzle protrusion is above 0.
    def = this->add("head_nozzle_protrusion", coFloat);
    def->label    = L("Nozzle protrusion");
    def->tooltip  = L("How far the nozzle tip stands below the lowest other part that moves with the print head. Curved tops "
                      "needs it on a printer EdgeSlicer has no checked head data for: a curved surface may rise at most this "
                      "much less 0.5 mm. 0 = not entered (curved tops then uses EdgeSlicer's own data for this printer, if "
                      "there is any).\n"
                      "The lowest part is often not the silicone sock. Check each of: the sock or heater block, the part-cooling "
                      "fan duct outlets, the bed probe (a stowed BLTouch pin, an inductive probe or a scanner), a second nozzle "
                      "on the same carriage, nozzle wiper arms, lights, a camera.\n"
                      "How to measure: home the printer with the heaters off and lower the nozzle until it just rests on the "
                      "bed (or on a sheet of paper). Then find the thickest feeler gauge or drill shank that still slides under "
                      "each of those parts. Enter the smallest of them. If unsure, enter less, not more.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 20;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("head_max_surface_angle", coFloat);
    def->label    = L("Max surface angle");
    def->tooltip  = L("Steepest surface slope the nozzle may follow on curved tops without its side touching the print. "
                      "0 = automatic: from EdgeSlicer's head data for this printer, otherwise 10 degrees. Never more than 20 "
                      "degrees is used, and never more than the curved tops max angle of the process. Used only when the "
                      "nozzle protrusion is entered.");
    def->sidetext = u8"°";	// degrees, don't need translation
    def->min      = 0;
    def->max      = 30;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("head_nozzle_contact_record", coFloat);
    def->label    = L("Nozzle contact printed cleanly");
    def->tooltip  = L("The deepest the hot nozzle has passed through already printed material on a curved tops print with "
                      "these head values on this printer, with no visible mark. It caps the process setting \"Nozzle contact "
                      "tolerance\". 0 = no such print yet: the nozzle may not touch printed material at all (strict), which "
                      "is the safe start. Raise it only after a print showed it, using the depth the slicing summary reported "
                      "for that print. Used only when the nozzle protrusion is entered.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 1;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def          = this->add("bed_mesh_min", coPoint);
    def->label   = L("Bed mesh min");
    def->tooltip = L(
        "This option sets the min point for the allowed bed mesh area. Due to the probe's XY offset, most printers are unable to probe the "
        "entire bed. To ensure the probe point does not go outside the bed area, the minimum and maximum points of the bed mesh should be "
        "set appropriately. EdgeSlicer ensures that adaptive_bed_mesh_min/adaptive_bed_mesh_max values do not exceed these min/max "
        "points. This information can usually be obtained from your printer manufacturer. The default setting is (-99999, -99999), which "
        "means there are no limits, thus allowing probing across the entire bed.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPoint(Vec2d(-99999, -99999)));

    def          = this->add("bed_mesh_max", coPoint);
    def->label   = L("Bed mesh max");
    def->tooltip = L(
        "This option sets the max point for the allowed bed mesh area. Due to the probe's XY offset, most printers are unable to probe the "
        "entire bed. To ensure the probe point does not go outside the bed area, the minimum and maximum points of the bed mesh should be "
        "set appropriately. EdgeSlicer ensures that adaptive_bed_mesh_min/adaptive_bed_mesh_max values do not exceed these min/max "
        "points. This information can usually be obtained from your printer manufacturer. The default setting is (99999, 99999), which "
        "means there are no limits, thus allowing probing across the entire bed.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPoint(Vec2d(99999, 99999)));

    def          = this->add("bed_mesh_probe_distance", coPoint);
    def->label   = L("Probe point distance");
    def->tooltip = L("This option sets the preferred distance between probe points (grid size) for the X and Y directions, with the "
                     "default being 50mm for both X and Y.");
    def->min     = 0;
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionPoint(Vec2d(50, 50)));

    def          = this->add("adaptive_bed_mesh_margin", coFloat);
    def->label   = L("Mesh margin");
    def->tooltip = L("This option determines the additional distance by which the adaptive bed mesh area should be expanded in the XY directions.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("extruder_colour", coStrings);
    def->label = L("Extruder Color");
    def->tooltip = L("Only used as a visual help on UI.");
    def->gui_type = ConfigOptionDef::GUIType::color;
    // Empty string means no color assigned yet.
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { "" });

    def = this->add("extruder_offset", coPoints);
    def->label = L("Extruder offset");
    //def->tooltip = L("If your firmware doesn't handle the extruder displacement you need the G-code "
    //               "to take it into account. This option lets you specify the displacement of each extruder "
    //               "with respect to the first one. It expects positive coordinates (they will be subtracted "
    //               "from the XY coordinate).");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPoints { Vec2d(0,0) });

    def = this->add("filament_flow_ratio", coFloats);
    def->label = L("Flow ratio");
    def->tooltip = L("The material may have volumetric change after switching between molten and crystalline states. "
                     "This setting changes all extrusion flow of this filament in G-code proportionally. "
                     "The recommended value range is between 0.95 and 1.05. "
                     "You may be able to tune this value to get a nice flat surface if there is slight overflow or underflow.");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 1. });

    def = this->add("print_flow_ratio", coFloat);
    def->label = L("Flow ratio");
    def->tooltip = L("The material may have volumetric change after switching between molten and crystalline states. "
                     "This setting changes all extrusion flow of this filament in G-code proportionally. "
                     "The recommended value range is between 0.95 and 1.05. "
                     "You may be able to tune this value to get a nice flat surface if there is slight overflow or underflow."
                     "\n\nThe final object flow ratio is this value multiplied by the filament flow ratio.");
    def->mode = comAdvanced;
    def->max = 2.f;
    def->min = 0.01f;
    def->set_default_value(new ConfigOptionFloat(1.f));

    def = this->add("enable_pressure_advance", coBools);
    def->label = L("Enable pressure advance");
    def->tooltip = L("Enable pressure advance, auto calibration result will be overwritten once enabled.");
    def->set_default_value(new ConfigOptionBools{ false });

    def = this->add("pressure_advance", coFloats);
    def->label = L("Pressure advance");
    def->tooltip = L("Pressure advance (Klipper) AKA Linear advance factor (Marlin).");
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0.02 });
    
    // Orca: Adaptive pressure advance option and calibration values
    def = this->add("adaptive_pressure_advance", coBools);
    def->label = L("Enable adaptive pressure advance (beta)");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("With increasing print speeds (and hence increasing volumetric flow through the nozzle) and increasing accelerations, "
                     "it has been observed that the effective PA value typically decreases. "
                     "This means that a single PA value is not always 100% optimal for all features and a compromise value is usually used "
                     "that does not cause too much bulging on features with lower flow speed and accelerations while also not causing gaps on faster features.\n\n"
                     "This feature aims to address this limitation by modeling the response of your printer's extrusion system depending "
                     "on the volumetric flow speed and acceleration it is printing at. Internally, it generates a fitted model that can extrapolate the needed pressure "
                     "advance for any given volumetric flow speed and acceleration, which is then emitted to the printer depending on the current print conditions.\n\n"
                     "When enabled, the pressure advance value above is overridden. However, a reasonable default value above is "
                     "strongly recommended to act as a fallback and for when tool changing.\n\n");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools{ false });

    // Orca: Adaptive pressure advance option and calibration values
    def = this->add("adaptive_pressure_advance_model", coStrings);
    def->label = L("Adaptive pressure advance measurements (beta)");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Add sets of pressure advance (PA) values, the volumetric flow speeds and accelerations they were measured at, separated by a comma. "
                     "One set of values per line. For example\n"
                     "0.04,3.96,3000\n0.033,3.96,10000\n0.029,7.91,3000\n0.026,7.91,10000\n\n"
                     "How to calibrate:\n"
                     "1. Run the pressure advance test for at least 3 speeds per acceleration value. It is recommended that the test is run "
                     "for at least the speed of the external perimeters, the speed of the internal perimeters and the fastest feature "
                     "print speed in your profile (usually its the sparse or solid infill). Then run them for the same speeds for the slowest and fastest print accelerations, "
                     "and no faster than the recommended maximum acceleration as given by the Klipper input shaper\n"
                     "2. Take note of the optimal PA value for each volumetric flow speed and acceleration. You can find the flow number by selecting "
                     "flow from the color scheme drop down and move the horizontal slider over the PA pattern lines. The number should be visible "
                     "at the bottom of the page. The ideal PA value should be decreasing the higher the volumetric flow is. "
                     "If it is not, confirm that your extruder is functioning correctly. The slower and with less acceleration you print, "
                     "the larger the range of acceptable PA values. If no difference is visible, use the PA value from the faster test\n"
                     "3. Enter the triplets of PA values, Flow and Accelerations in the text box here and save your filament profile");
    def->mode = comAdvanced;
    //def->gui_flags = "serialized";
    def->multiline = true;
    def->full_width = true;
    def->height = 15;
    def->set_default_value(new ConfigOptionStrings{"0,0,0\n0,0,0"});
    
    // xgettext:no-c-format, no-boost-format
    def = this->add("adaptive_pressure_advance_overhangs", coBools);
    def->label = L("Enable adaptive pressure advance within features (beta)");
    def->tooltip = L("Enable adaptive PA whenever there are flow changes in a feature, such as line width changes in a corner or overhangs.\n\n"
                     "Not compatible with Prusa printers as they pause to process PA changes, which causes delays and defects.\n\n"
                     "This is an experimental option, as if the PA profile is not set accurately, it will cause uniformity issues.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools{ false });

    def = this->add("adaptive_pressure_advance_bridges", coFloats);
    def->label = L("Static pressure advance for bridges");
    def->tooltip = L("Static pressure advance value for bridges. Set to 0 to apply the same pressure advance as "
                     "equivalent walls (using adaptive settings if enabled).\n\n"
                     "A lower PA value when printing bridges helps reduce the appearance of slight under-extrusion immediately after bridges. "
                     "This is caused by the pressure drop in the nozzle when printing in the air and a lower PA helps counteract this.");
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0.0 });

    def = this->add("line_width", coFloatOrPercent);
    def->label = L("Default");
    def->category = L("Quality");
    def->tooltip = L("Default line width if other line widths are set to 0. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0, false));

    def = this->add("reduce_fan_stop_start_freq", coBools);
    def->label = L("Keep fan always on");
    def->tooltip = L("Enabling this setting means that the part cooling fan will never stop completely "
                     "and will run at least at minimum speed to reduce the frequency of starting and stopping.");
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("dont_slow_down_outer_wall", coBools);
    def->label = L("Don't slow down outer walls");
    def->tooltip = L("If enabled, this setting will ensure external perimeters are not slowed down to meet the minimum layer time. "
                     "This is particularly helpful in the below scenarios:\n"
                     "1. To avoid changes in shine when printing glossy filaments\n"
                     "2. To avoid changes in external wall speed which may create slight wall artifacts that appear like Z banding\n"
                     "3. To avoid printing at speeds which cause VFAs (fine artifacts) on the external walls");
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("fan_cooling_layer_time", coFloats);
    def->label = L("Layer time");
    def->tooltip = L("Part cooling fan will be enabled for layers of which estimated time is shorter than this value. "
                     "Fan speed is interpolated between the minimum and maximum fan speeds according to layer printing time.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->max = 1000;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats{ 60.0f });

    def           = this->add("default_filament_colour", coStrings);
    def->label    = L("Default color");
    def->tooltip  = L("Default filament color.\n"
                      "Right click to reset value to system default.");
    def->gui_type = ConfigOptionDef::GUIType::color;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionStrings{""});

    def = this->add("filament_colour", coStrings);
    def->label = L("Color");
    def->tooltip = L("Only used as a visual help on UI.");
    def->gui_type = ConfigOptionDef::GUIType::color;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings{ "#F2754E" });

    def = this->add("filament_multi_colors", coStrings);
    def->label = L("Filament multi colors");
    def->tooltip = L("Serialized filament color sequence. Multiple colors are separated by '|'.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionStrings{ "" });

    def = this->add("filament_colour_mode", coInts);
    def->label = L("Filament color display mode");
    def->tooltip = L("Filament color display mode: 0 for split colors, 1 for gradient.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = 0;
    def->max = 1;
    def->set_default_value(new ConfigOptionInts{ 0 });

    // Multi-colour (coextruded) filaments, P1 (tests/design_multicolour_filament_view.md, 4.1).
    // Per slot, next to filament_multi_colors, and visual only: Print::apply() strips them
    // (visual_only_option_keys()), so they never reach the slicer, the G-code or a re-slice.
    // Deliberately not in the static PrintConfig, so print_config_diffs and the placeholder
    // parser cannot see them either.
    def = this->add("filament_colour_split", coStrings);
    def->label = L("Colour proportions");
    def->tooltip = L("Visual only. How much of the strand each colour of a multi-colour filament takes, in percent, "
                     "'|'-separated in the order of the colours. Empty means an equal split.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionStrings{ "" });

    def = this->add("filament_colour_angle", coFloats);
    def->label = L("Colour rotation");
    def->tooltip = L("Visual only. Which way the first colour of a multi-colour filament faces, in degrees "
                     "anticlockwise from the printer's front, seen from above.");
    def->sidetext = u8"°"; // degrees, don't need translation
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = -360;
    def->max = 360;
    def->set_default_value(new ConfigOptionFloats{ 0. });

    def = this->add("filament_colour_twist", coFloats);
    def->label = L("Colour twist");
    def->tooltip = L("Visual only. How far a multi-colour filament turns while it is extruded, in degrees per metre "
                     "of filament. 0 means it does not turn.");
    def->sidetext = u8"°/m"; // degrees per metre, don't need translation
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = -3600;
    def->max = 3600;
    def->set_default_value(new ConfigOptionFloats{ 0. });

    // Glow-in-the-dark filaments, G1 (tests/design_multicolour_filament_view.md section 10). The same
    // rules as the three keys above: visual only, project-only, stripped at Print::apply().
    def = this->add("filament_glow", coInts);
    def->label = L("Glow in the dark");
    def->tooltip = L("Visual only. Whether this filament glows in the dark in the lights-off views of Showcase and "
                     "Preview. -1 follows the preset (on for a preset whose name or type contains \"Glow\"), 0 is off, 1 is on.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = -1;
    def->max = 1;
    def->set_default_value(new ConfigOptionInts{ -1 });

    def = this->add("filament_glow_colour", coStrings);
    def->label = L("Glow colour");
    def->tooltip = L("Visual only. The colour a glow-in-the-dark filament shines in, as #RRGGBB. Empty means a more vibrant "
                     "version of the filament's own colour.");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionStrings{ "" });

    // One value for the whole project (not per slot): how strongly every glow filament shines.
    def = this->add("filament_glow_intensity", coFloat);
    def->label = L("Glow intensity");
    def->tooltip = L("Visual only. How strongly all glow-in-the-dark filaments shine in the lights-off views, in percent.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = 0;
    def->max = 300;
    def->set_default_value(new ConfigOptionFloat(100.));
    // P6: gradient filaments. Visual only like the three above: a gradient holds each colour for `dwell`
    // mm of filament, then blends to the next over `transition` mm. A negative value (the default) means
    // MultiColour::GRADIENT_DWELL_MM_DEFAULT / GRADIENT_TRANSITION_MM_DEFAULT.
    def = this->add("filament_gradient_dwell", coFloats);
    def->label = L("Gradient colour length");
    def->tooltip = L("Visual only. For a gradient filament: how many millimetres of filament each colour holds before "
                     "it starts changing to the next one. A negative value means the default.");
    def->sidetext = L("mm");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = -1;
    def->max = 100000;
    def->set_default_value(new ConfigOptionFloats{ -1. });

    def = this->add("filament_gradient_transition", coFloats);
    def->label = L("Gradient transition length");
    def->tooltip = L("Visual only. For a gradient filament: how many millimetres of filament the change from one colour "
                     "to the next takes. A negative value means the default.");
    def->sidetext = L("mm");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->min = -1;
    def->max = 100000;
    def->set_default_value(new ConfigOptionFloats{ -1. });

    def           = this->add("thumb0", coStrings);
    def->label    = L("small thumb");
    def->tooltip  = L("first small thumb");
    def->mode     = comSimple;
    def->set_default_value(new ConfigOptionString{""});

    def          = this->add("thumb1", coStrings);
    def->label   = L("big thumb");
    def->tooltip = L("first big thumb");
    def->mode    = comSimple;
    def->set_default_value(new ConfigOptionString{""});

    // PS
    def = this->add("filament_notes", coStrings);
    def->label = L("Filament notes");
    def->tooltip = L("You can put your notes regarding the filament here.");
    def->multiline = true;
    def->full_width = true;
    def->height = 13;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { "" });

    //bbs
    def          = this->add("required_nozzle_HRC", coInts);
    def->label   = L("Required nozzle HRC");
    def->tooltip = L("Minimum HRC of nozzle required to print the filament. Zero means no checking of nozzle's HRC.");
    def->min     = 0;
    def->max     = 500;
    def->mode    = comDevelop;
    def->set_default_value(new ConfigOptionInts{0});

    def = this->add("filament_max_volumetric_speed", coFloats);
    def->label = L("Max volumetric speed");
    def->tooltip = L("This setting stands for how much volume of filament can be melted and extruded per second. "
                     "Printing speed is limited by max volumetric speed, in case of too high and unreasonable speed setting. "
                     "Can't be zero.");
    def->sidetext = u8"mm³/s";	// cubic milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 2. });

    // Edge: a plain speed limit of the filament, whatever the feature, layer height or line width (the flow limit above
    // allows about twice the speed at half the layer height). Stored per flow variant, like filament_max_volumetric_speed.
    def = this->add("filament_max_print_speed", coFloats);
    def->label = L("Max print speed");
    def->tooltip = L("The fastest this filament is printed, in every feature and at every layer height. "
                     "Slower speeds stay as they are, and travel, purge and filament change moves are not limited. "
                     "0 means no limit.");
    def->sidetext = L("mm/s");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    // Orca #12688 / Bambu Studio 02.09.01.70: the flow cap fitted from layer height and line width.
    // Off by default; the stock presets all carry 0. Bambu shows it as an Advanced line; Orca keeps it in
    // developer mode with the note below. Stored per flow variant, like filament_max_volumetric_speed.
    def = this->add("filament_adaptive_volumetric_speed", coBools);
    def->label = L("Adaptive volumetric speed");
    def->tooltip = L("Limits the flow by layer height, for a filament that cannot take the same flow at every layer height. "
        "The table below says how much it takes at each height. It only lowers the flow: Max volumetric speed still applies.\n\n"
        "Some filament profiles come with a formula from Bambu Lab. The table then shows the values of the formula until you change them.");
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionBoolsNullable {false});

    // Six coefficients "a b c d e f" of f(h, w) = a*h^2 + b*w^2 + c*h*w + d*h + e*w + f, in mm3/s, for layer
    // height h and line width w. Written by Bambu's calibration; empty or all zero means no fit.
    def        = this->add("volumetric_speed_coefficients", coStrings);
    def->label = L("Max volumetric speed multinomial coefficients");
    def->set_default_value(new ConfigOptionStrings{""});

    // Edge: the user's own flow cap by layer height, "0.08=4.5 0.12=6 0.2=9" (mm = mm3/s), instead of the fit above. Per flow
    // variant. Empty (or malformed) is no table. Bambu Studio has no such key: a Bambu export leaves it out.
    def = this->add("filament_adaptive_flow_table", coStrings);
    def->label = L("Max flow by layer height");
    def->tooltip = L("How much the filament takes at each layer height. Type the flow, or the speed it gives for the line width shown: "
        "the other one follows. Between two rows the flow changes evenly, and outside the rows the nearest one is used. "
        "With no rows of your own, the values of the filament profile are shown.");
    def->mode = comAdvanced;
    def->gui_type = ConfigOptionDef::GUIType::flow_table;
    def->set_default_value(new ConfigOptionStrings{""});

    // BBS: per-filament flush settings (Bambu Studio PrintConfig.cpp 2547-2575). GCode.cpp turns them
    // into the flush_temperatures / flush_volumetric_speeds placeholders of the BBL change_filament
    // and machine_start templates (M620.10 ... T<temp> / F<speed>, M620.11 ... F<speed>). Nullable
    // like Bambu's (Anycubic profiles say ["nil"]) and stored per flow variant
    // (filament_flow_variant_options), as Bambu stores them per extruder variant.
    def = this->add("filament_flush_temp", coInts);
    def->label = L("Flush temperature");
    def->tooltip = L("temperature when flushing filament. 0 indicates the upper bound of the recommended nozzle temperature range");
    def->mode = comAdvanced;
    def->nullable = true;
    def->min = 0;
    def->max = max_temp;
    def->sidetext = "°C";
    def->set_default_value(new ConfigOptionIntsNullable { 0 });

    // BBS: the flush temperature used instead of filament_flush_temp when the project's
    // prime_volume_mode is Fast.
    def = this->add("filament_flush_temp_fast", coInts);
    def->label = L("Flush temperature");
    def->tooltip = L("Flush temperature used in fast purge mode.");
    def->mode = comAdvanced;
    def->nullable = true;
    def->min = 0;
    def->max = max_temp;
    def->sidetext = "°C";
    def->set_default_value(new ConfigOptionIntsNullable { 0 });

    def = this->add("filament_flush_volumetric_speed", coFloats);
    def->label = L("Flush volumetric speed");
    def->tooltip = L("Volumetric speed when flushing filament. 0 indicates the max volumetric speed");
    def->mode = comAdvanced;
    def->nullable = true;
    def->min = 0;
    def->max = 200;
    def->sidetext = u8"mm³/s";
    def->set_default_value(new ConfigOptionFloatsNullable { 0. });

    // BBS: the drop below the print temperature the hotend cools to before it enters the prime tower
    // (Bambu Studio PrintConfig.cpp 3034). The BBL change_filament templates read it as
    // M620.15 C{new_filament_temp - filament_cooling_before_tower[next_filament_id]} and in the
    // SYNC heat-up compensation; GCode.cpp publishes it per toolchange, 0 on the first layer.
    def = this->add("filament_cooling_before_tower", coFloats);
    def->label = L("Wipe tower cooling");
    def->tooltip = L("Temperature drop before entering filament tower");
    def->sidetext = "°C";
    def->mode = comDevelop;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable { 10. });

    // BBS 2.9.2 (P3C fdm_filament_template_p3c): idle-nozzle floor during pre-cooling, degrees C.
    // Negative: no extra floor (Bambu Studio PrintConfig.cpp default -1). The P3C template sets 80.
    def = this->add("min_temperature_when_ec", coFloats);
    def->label = L("Idle nozzle floor");
    def->tooltip = L("Lowest temperature an idle nozzle may cool to between uses. Negative disables the extra floor.");
    def->sidetext = "°C";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats { -1. });

    // Ultra (H2C rack): BambuStudio PrintConfig.cpp:3041. The nozzle-change pre-cool target,
    // read by the wipe tower's nozzle-change block (M104 T<e> S<t> N0 ;Wipe tower nozzle change
    // pre cooling). 0 disables it. The BBL H2C filament profiles in this tree already carry the
    // key (Bambu PLA Basic @BBL H2C.json: 180); without this def the loader dropped it.
    def = this->add("filament_pre_cooling_temperature_nc", coInts);
    def->label = L("Hotend change");
    def->tooltip = L("To prevent oozing, the nozzle temperature will be cooled during ramming. Note: only a cooldown command and fan activation are triggered, reaching the target temperature is not guaranteed. 0 means disabled.");
    def->sidetext = "°C";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { 0 });

    // BBS: BambuStudio PrintConfig.cpp:3029. The extruder-change counterpart of the key above: the
    // temperature the idle-nozzle pre-cooling (GCode/PreCoolingInjector) may drop the outgoing nozzle
    // to while it still extrudes on the tower. 0 disables that partial cooling; the idle-window
    // pre-cool itself does not need it. Read only when the printer sets enable_pre_heating.
    def = this->add("filament_pre_cooling_temperature", coInts);
    def->label = L("Extruder change");
    def->tooltip = L("To prevent oozing, the nozzle temperature will be cooled during ramming. Therefore, the ramming time must be greater than the cooldown time. 0 means disabled. "
                     "Other tool changers (Enable pre-heating and Ooze prevention on): the outgoing tool is set to this temperature "
                     "when it starts ramming on the prime tower, never below its standby temperature.");
    def->sidetext = "°C";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { 0 });

    // BBS 2.9.1 (PrintConfig.cpp 3094-3112, 3424-3444, 3640-3658): the prime tower's nozzle-change ramming
    // (WipeTower::ramming). On a nozzle change the outgoing filament extrudes this length on the tower before
    // the swap; the _nc twins are a hotend change on one extruder (H2C rack), the others an extruder change.
    def           = this->add("filament_change_length", coFloats);
    def->label    = L("Extruder change");
    def->tooltip  = L("When changing the extruder, it is recommended to extrude a certain length of filament from the original extruder. This helps minimize nozzle oozing.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{ 10. });

    def           = this->add("filament_change_length_nc", coFloats);
    def->label    = L("Hotend change");
    def->tooltip  = L("When changing the hotend, it is recommended to extrude a certain length of filament from the original nozzle. This helps minimize nozzle oozing.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{ 10. });

    def           = this->add("filament_ramming_travel_time", coFloats);
    def->label    = L("Extruder change");
    def->tooltip  = L("To prevent oozing, the nozzle will perform a reverse travel movement for a certain period after "
                      "the ramming is complete. The setting define the travel time. "
                      "Other tool changers: used with the precooling target, the outgoing tool travels over the prime tower "
                      "for this time while it cools, and a tool without ramming then visits the tower too.");
    def->sidetext = L("s");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0. });

    def           = this->add("filament_ramming_travel_time_nc", coFloats);
    def->label    = L("Hotend change");
    def->tooltip  = L("To prevent oozing, the nozzle will perform a reverse travel movement for a certain period after "
                      "the ramming is complete. The setting define the travel time.");
    def->sidetext = L("s");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0. });

    def           = this->add("filament_ramming_volumetric_speed", coFloats);
    def->label    = L("Extruder change");
    def->tooltip  = L("The maximum volumetric speed for ramming before extruder change, where -1 means using the maximum volumetric speed.");
    def->sidetext = L("mm³/s");
    def->min      = -1;
    def->max      = 200;
    def->mode     = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ -1. });

    def           = this->add("filament_ramming_volumetric_speed_nc", coFloats);
    def->label    = L("Hotend change");
    def->tooltip  = L("The maximum volumetric speed for ramming before a hotend change, where -1 means using the maximum volumetric speed.");
    def->sidetext = L("mm³/s");
    def->min      = -1;
    def->max      = 200;
    def->mode     = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ -1. });

    def          = this->add("filament_idle_travel_cooling_enabled", coBools);
    def->label   = L("Idle travel cooling");
    def->tooltip = L("When filament change length is zero, perform idle travel cooling to help the nozzle cool down. Disabling this will turn off the heater directly without idle travel, which saves print time but may cause stringing for some materials.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBools{ true });

    // BBS 2.9.1 (H3C): whether the idle-nozzle pass pre-heats a rack hotend before this filament's next use.
    def = this->add("filament_pre_heating_enabled", coBools);
    def->label   = L("Pre-heating when extruder change");
    def->tooltip = L("Heat the hotend of this filament back up before its next use.");
    def->mode    = comDevelop;
    def->set_default_value(new ConfigOptionBools{ true });

    // BBS: BambuStudio PrintConfig.cpp:2940. How far below its printing temperature the idle-nozzle
    // pre-heating brings a nozzle back before it prints again (the tower wipe finishes the heat-up).
    // Read only when the printer sets enable_pre_heating.
    def = this->add("filament_preheat_temperature_delta", coFloats);
    def->label = L("Preheat temperature delta");
    def->tooltip = L("Temperature delta applied during pre-heating before tool change.");
    def->sidetext = "°C";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats { 0. });

    // BBS (H2C rack): BambuStudio PrintConfig.cpp:4994. How far the firmware pulls the filament back
    // inside the OUTGOING hotend before a hotend change (M620.11 O1 T<len> in the H2C
    // change_filament_gcode). A racked nozzle has no electrical contact, so this has to happen while
    // it is still on the toolhead. 282 BBL filament profiles carry the key (H2C: 14-18); without this
    // def the loader dropped it and the template got a hard-coded 0.
    def = this->add("filament_retract_length_nc", coFloats);
    def->label = L("Length when change hotend");
    def->tooltip = L("When this retraction value is modified, it will be used as the amount of filament retracted "
                     "inside the hotend before changing hotends.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comDevelop;
    def->nullable = true;
    def->min = 0;
    def->max = 18;
    def->set_default_value(new ConfigOptionFloatsNullable { 10. });

    def = this->add("machine_load_filament_time", coFloat);
    def->label = L("Filament load time");
    def->tooltip = L("Time to load new filament when switch filament. It's usually applicable for single-extruder multi-material machines. "
                     "For tool changers or multi-tool machines, it's typically 0. For statistics only.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("machine_unload_filament_time", coFloat);
    def->label = L("Filament unload time");
    def->tooltip = L("Time to unload old filament when switch filament. It's usually applicable for single-extruder multi-material machines. "
                     "For tool changers or multi-tool machines, it's typically 0. For statistics only.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("machine_prepare_time", coFloat);
    def->label = L("Prepare time");
    def->tooltip = L("Fixed time added to the print time estimate to account for machine startup routines "
                     "(homing, bed mesh, nozzle purge, etc.). Added once to the total; does not affect the sliced G-code.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("machine_tool_change_time", coFloat);
    def->label = L("Tool change time");
    def->tooltip = L("Time taken to switch tools. It's usually applicable for tool changers or multi-tool machines. "
                     "For single-extruder multi-material machines, it's typically 0. For statistics only.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat { 0. });

    def = this->add("tool_change_temprature_wait", coBool);
    def->label = L("Wait for the temperature when changing tools");
    def->tooltip = L("It will use the M109 instead of M104 T[target] after changing tools if this is set to true");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));


    def = this->add("filament_diameter", coFloats);
    def->label = L("Diameter");
    def->tooltip = L("Filament diameter is used to calculate extrusion in G-code, so it is important and should be accurate.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->set_default_value(new ConfigOptionFloats { 1.75 });

    /*
        Large format printers with print volumes in the order of 1m^3 generally use pellets for printing.
        The overall tech is very similar to FDM printing. 
        It is FDM printing, but instead of filaments, it uses pellets.

        The difference here is that where filaments have a filament_diameter that is used to calculate 
        the volume of filament ingested, pellets have a particular flow_coefficient that is empirically 
        devised for that particular pellet.

        pellet_flow_coefficient is basically a measure of the packing density of a particular pellet.
        Shape, material and density of an individual pellet will determine the packing density and
        the only thing that matters for 3d printing is how much of that pellet material is extruded by 
        one turn of whatever feeding mehcanism/gear your printer uses. You can emperically derive that
        for your own pellets for a particular printer model.

        We are translating the pellet_flow_coefficient into filament_diameter so that everything works just like it 
        does already with very minor adjustments.

        filament_diameter = sqrt( (4 * pellet_flow_coefficient) / PI )

        sqrt just makes the relationship between flow_coefficient and volume linear.

        higher packing density -> more material extruded by single turn -> higher pellet_flow_coefficient -> treated as if a filament of larger diameter is being used
        All other calculations remain the same for slicing.
    */

    def = this->add("pellet_flow_coefficient", coFloats);
    def->label = L("Pellet flow coefficient");
    def->tooltip = L("Pellet flow coefficient is empirically derived and allows for volume calculation for pellet printers.\n\nInternally it is converted to filament_diameter. All other volume calculations remain the same.\n\nfilament_diameter = sqrt( (4 * pellet_flow_coefficient) / PI )");
    def->min = 0;
    def->set_default_value(new ConfigOptionFloats{ 0.4157 });

    def = this->add("filament_shrink", coPercents);
    def->label = L("Shrinkage (XY)");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Enter the shrinkage percentage that the filament will get after cooling (94% if you measure 94mm instead of 100mm)."
        " The part will be scaled in xy to compensate."
        " Only the filament used for the perimeter is taken into account."
        "\nBe sure to allow enough space between objects, as this compensation is done after the checks.");
    def->sidetext = "%";
    def->ratio_over = "";
    def->min = 50;
    def->max = 150;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercents{ 100 });
    
    def = this->add("filament_shrinkage_compensation_z", coPercents);
    def->label = L("Shrinkage (Z)");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Enter the shrinkage percentage that the filament will get after cooling (94% if you measure 94mm instead of 100mm)."
        " The part will be scaled in Z to compensate.");
    def->sidetext = "%";
    def->ratio_over = "";
    def->min = 50;
    def->max = 150;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercents{ 100 });

    def = this->add("filament_loading_speed", coFloats);
    def->label = L("Loading speed");
    def->tooltip = L("Speed used for loading the filament on the wipe tower.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 28. });

    def = this->add("filament_loading_speed_start", coFloats);
    def->label = L("Loading speed at the start");
    def->tooltip = L("Speed used at the very beginning of loading phase.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 3. });

    def = this->add("filament_unloading_speed", coFloats);
    def->label = L("Unloading speed");
    def->tooltip = L("Speed used for unloading the filament on the wipe tower (does not affect "
                      "initial part of unloading just after ramming).");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 90. });

    def = this->add("filament_unloading_speed_start", coFloats);
    def->label = L("Unloading speed at the start");
    def->tooltip = L("Speed used for unloading the tip of the filament immediately after ramming.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 100. });

    def = this->add("filament_toolchange_delay", coFloats);
    def->label = L("Delay after unloading");
    def->tooltip = L("Time to wait after the filament is unloaded. "
                   "May help to get reliable tool changes with flexible materials "
                   "that may need more time to shrink to original dimensions.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("filament_cooling_moves", coInts);
    def->label = L("Number of cooling moves");
    def->tooltip = L("Filament is cooled by being moved back and forth in the "
                   "cooling tubes. Specify desired number of these moves.");
    def->min = 0;
    def->max = 20;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { 4 });

    def = this->add("filament_stamping_loading_speed", coFloats);
    def->label = L("Stamping loading speed");
    def->tooltip = L("Speed used for stamping.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("filament_stamping_distance", coFloats);
    def->label = L("Stamping distance measured from the center of the cooling tube");
    def->tooltip = L("If set to non-zero value, filament is moved toward the nozzle between the individual cooling moves (\"stamping\"). "
                     "This option configures how long this movement should be before the filament is retracted again.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("filament_cooling_initial_speed", coFloats);
    def->label = L("Speed of the first cooling move");
    def->tooltip = L("Cooling moves are gradually accelerating beginning at this speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 2.2 });

    def = this->add("filament_minimal_purge_on_wipe_tower", coFloats);
    def->label = L("Minimal purge on wipe tower");
    def->tooltip = L("After a tool change, the exact position of the newly loaded filament inside "
                     "the nozzle may not be known, and the filament pressure is likely not yet stable. "
                     "Before purging the print head into an infill or a sacrificial object, EdgeSlicer will always prime "
                     "this amount of material into the wipe tower to produce successive infill or sacrificial object extrusions reliably.");
    def->sidetext = u8"mm³";	// cubic milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 15. });

    def = this->add("filament_cooling_final_speed", coFloats);
    def->label = L("Speed of the last cooling move");
    def->tooltip = L("Cooling moves are gradually accelerating towards this speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 3.4 });

    def = this->add("filament_ramming_parameters", coStrings);
    def->label = L("Ramming parameters");
    def->tooltip = L("This string is edited by RammingDialog and contains ramming specific parameters.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { "120 100 6.6 6.8 7.2 7.6 7.9 8.2 8.7 9.4 9.9 10.0|"
       " 0.05 6.6 0.45 6.8 0.95 7.8 1.45 8.3 1.95 9.7 2.45 10 2.95 7.6 3.45 7.6 3.95 7.6 4.45 7.6 4.95 7.6" });

    def = this->add("filament_multitool_ramming", coBools);
    def->label = L("Enable ramming for multi-tool setups");
    def->tooltip = L("Perform ramming when using multi-tool printer (i.e. when the 'Single Extruder Multimaterial' in Printer Settings is unchecked). "
                     "When checked, a small amount of filament is rapidly extruded on the wipe tower just before the tool change. "
                     "This option is only used when the wipe tower is enabled.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("filament_multitool_ramming_volume", coFloats);
    def->label = L("Multi-tool ramming volume");
    def->tooltip = L("The volume to be rammed before the tool change.");
    def->sidetext = u8"mm³";	// cubic milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 10. });

    def = this->add("filament_multitool_ramming_flow", coFloats);
    def->label = L("Multi-tool ramming flow");
    def->tooltip = L("Flow used for ramming the filament before the tool change.");
    def->sidetext = u8"mm³/s";	// cubic milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 10. });
    
    def = this->add("filament_density", coFloats);
    def->label = L("Density");
    def->tooltip = L("Filament density. For statistics only.");
    def->sidetext = u8"g/cm³";	// grams per cubic milimeter, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("filament_type", coStrings);
    def->label = L("Type");
    def->tooltip = L("The material type of filament.");
    def->gui_type = ConfigOptionDef::GUIType::f_enum_open;
    def->gui_flags = "show_value";

    def->enum_values.push_back("ABS");
    def->enum_values.push_back("ABS-GF");
    def->enum_values.push_back("ASA");
    def->enum_values.push_back("ASA-Aero");
    def->enum_values.push_back("BVOH");
    def->enum_values.push_back("PCTG");
    def->enum_values.push_back("EVA");
    def->enum_values.push_back("FLEX");
    def->enum_values.push_back("HIPS");
    def->enum_values.push_back("PA");
    def->enum_values.push_back("PA-CF");
    def->enum_values.push_back("PA-GF");
    def->enum_values.push_back("PA6-CF");
    def->enum_values.push_back("PA11-CF");
    def->enum_values.push_back("PC");
    def->enum_values.push_back("PC-CF");
    def->enum_values.push_back("PCTG");
    def->enum_values.push_back("PE");
    def->enum_values.push_back("PE-CF");
    def->enum_values.push_back("PET-CF");
    def->enum_values.push_back("PETG");
    def->enum_values.push_back("PETG-CF");
    def->enum_values.push_back("PETG-CF10");
    def->enum_values.push_back("PETG-GF");
    def->enum_values.push_back("PHA");
    def->enum_values.push_back("PLA");
    def->enum_values.push_back("PLA-AERO");
    def->enum_values.push_back("PLA-CF");
    def->enum_values.push_back("PP");
    def->enum_values.push_back("PP-CF");
    def->enum_values.push_back("PP-GF");
    def->enum_values.push_back("PPA-CF");
    def->enum_values.push_back("PPA-GF");
    def->enum_values.push_back("PPS");
    def->enum_values.push_back("PPS-CF");
    def->enum_values.push_back("PVA");
    def->enum_values.push_back("PVB");
    def->enum_values.push_back("SBS");
    def->enum_values.push_back("TPU");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionStrings { "PLA" });

    def = this->add("filament_soluble", coBools);
    def->label = L("Soluble material");
    def->tooltip = L("Soluble material is commonly used to print supports and support interfaces.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("filament_is_support", coBools);
    def->label = L("Support material");
    def->tooltip = L("Support material is commonly used to print supports and support interfaces.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    def          = this->add("filament_is_high_temperature", coBools);
    def->label   = L("Is high-temperature filament");
    def->tooltip = L("Indicates whether this is a high-temperature filament that requires elevated printing temperatures.");
    def->mode    = comSimple;
    def->set_default_value(new ConfigOptionBools{false});

    // BBS
    def = this->add("temperature_vitrification", coInts);
    def->label = L("Softening temperature");
    def->tooltip = L("The material softens at this temperature, so when the bed temperature is equal to or greater than this, "
                     "it's highly recommended to open the front door and/or remove the upper glass to avoid clogging.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts{ 100 });

    // BBS 2.9.1: per-filament safe hotend temperature for fin extrusion; only custom G-code reads it
    // ({fins_extrude_safe_temp[...]} in the H3C start / filament change templates). 0 = disabled.
    def = this->add("fins_extrude_safe_temp", coInts);
    def->label = L("Fin extrude safe temperature");
    def->tooltip = L("Safe hotend temperature for fin extrusion. 0 means disabled. Accessible in custom G-code via fins_extrude_safe_temp.");
    def->sidetext = u8"℃" /* °C */;
    def->mode = comAdvanced;
    def->min = 0;
    def->max = 350;
    def->set_default_value(new ConfigOptionInts{ 0 });

    // BBS 2.9.1: the volume primed on the tower after a change to this filament. Bambu Studio and Orca use it on
    // every Type 1 tower; Edge reads it on Bambu Lab printers and keeps the process prime_volume elsewhere.
    def = this->add("filament_prime_volume", coFloats);
    def->label = L("Prime volume on filament change");
    def->tooltip = L("The volume of this filament primed on the prime tower after a change to it, excluding a hotend "
                     "change. Used by the prime tower of Bambu Lab printers, in place of the process's prime volume. "
                     "The Saving prime volume mode primes 15 mm³ instead.");
    def->sidetext = L("mm³");
    def->min = 1.0;
    def->max = 1000.;
    // #1052 review S2 (owner): editable on the filament page of Bambu Lab printers (Tab: Multimaterial).
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats{ 45. });

    // Orca #14800 (Bambu Studio): the prime after a hotend change on one extruder (H2C rack).
    def = this->add("filament_prime_volume_nc", coFloats);
    def->label = L("Prime volume on hotend change");
    def->tooltip = L("The volume of this filament primed on the prime tower after a hotend change on one extruder "
                     "(a printer with a hotend rack). The Saving prime volume mode primes 15 mm³ instead.");
    def->sidetext = L("mm³");
    def->min = 1.0;
    def->max = 1000.;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats{ 60. });

    // Bambu Studio 2.9.1 (PrintConfig.cpp:3477): the speed ramp of the purge after a tool change.
    def          = this->add("filament_prime_tower_speed_factor_curve", coStrings);
    def->label   = L("Prime tower speed factor curve");
    def->tooltip = L("Controls the speed factor ramp when priming on the wipe tower after a tool change. "
                     "Enter comma-separated multipliers of the target speed, one per wipe line. "
                     "For example: \"0.33,0.375,0.458,0.875,0.875\" means the 1st line runs at 33%, "
                     "the 2nd at 37.5%, and so on. If fewer than 5 values are given, the last value "
                     "is reused for remaining lines. Each value is clamped to 0.01 ~ 5.0. "
                     "Leave empty to use the built-in default curve (0.33, 0.375, 0.458, 0.875, 0.875). "
                     "Bambu Lab printers (Type 1 tower) only.");
    def->mode    = comDevelop;
    def->set_default_value(new ConfigOptionStrings{ "" });

    // Orca #10780 (Bambu Studio): filaments of one category bond to each other. The Type 1 prime tower purges
    // every category into its own block, so PLA is never purged onto PETG, TPU or a support material.
    def = this->add("filament_adhesiveness_category", coInts);
    def->label = L("Adhesiveness category");
    def->tooltip = L("Filament category. The prime tower of Bambu Lab printers, and the Type 2 prime tower with "
                     "\"Separate materials\" on, purge filaments of different categories into separate blocks, so materials "
                     "that do not bond are not purged onto each other. 0 takes the category from the filament type (PLA, "
                     "PETG, TPU, ...); give two filaments the same value to purge them together, or different values to "
                     "keep them apart.");
    def->min = 0;
    def->mode = comAdvanced; // Edge D10 (Type 2 material blocks): was comDevelop
    def->set_default_value(new ConfigOptionInts{ 0 });

    // Bambu Studio 02.09.01.70 PrintConfig.cpp:3310-3327 (Filament > Basic information).
    def = this->add("filament_metal_stickiness", coEnums);
    def->label = L("Metal stickiness");
    def->tooltip = L("Indicates how strongly the filament tends to stick to the metal nozzle and leave residue. "
                     "\"None\" means untested or custom filament, behaves the same as Low. "
                     "Low: e.g. PLA - retraction can be safely skipped in infill areas. "
                     "Medium: moderate stickiness - use with caution. "
                     "High: e.g. PETG - retraction should not be skipped to avoid oozing artifacts on outer walls.");
    def->enum_keys_map = &ConfigOptionEnum<FilamentMetalStickiness>::get_enum_values();
    def->enum_values.push_back("None");
    def->enum_values.push_back("Low");
    def->enum_values.push_back("Medium");
    def->enum_values.push_back("High");
    def->enum_labels.push_back(L("None"));
    def->enum_labels.push_back(L("Low"));
    def->enum_labels.push_back(L("Medium"));
    def->enum_labels.push_back(L("High"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnumsGeneric{ fmsNone });

    // Ultra: per-filament additive Z offset (OrcaSlicer #4660)
    def = this->add("filament_z_offset", coFloats);
    def->label = L("Filament Z offset");
    def->category = L("Advanced");
    def->tooltip = L("Added to the printer's Z offset when printing with this filament. Useful for per-filament squish "
                     "or textured/smooth plate differences without editing the printer profile. Applied for the first "
                     "printing filament of a job.");
    def->sidetext = "mm";	// millimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("filament_cost", coFloats);
    def->label = L("Price");
    def->tooltip = L("Filament price. For statistics only.");
    def->sidetext = L("money/kg");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("filament_settings_id", coStrings);
    def->set_default_value(new ConfigOptionStrings { "" });
    //BBS: open this option to command line
    //def->cli = ConfigOptionDef::nocli;

    def = this->add("filament_ids", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("filament_vendor", coStrings);
    def->label = L("Vendor");
    def->tooltip = L("Vendor of filament. For show only.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings{L("(Undefined)")});
    def->cli = ConfigOptionDef::nocli;

    def = this->add("infill_direction", coFloat);
    def->label = L("Sparse infill direction");
    def->category = L("Strength");
    def->tooltip = L("Angle for sparse infill pattern, which controls the start or main direction of line.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 360;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(45));

    def = this->add("solid_infill_direction", coFloat);
    def->label = L("Solid infill direction");
    def->category = L("Strength");
    def->tooltip = L("Angle for solid infill pattern, which controls the start or main direction of line.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 360;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(45));

    def = this->add("top_layer_direction", coFloat);
    def->label = L("Top layer direction");
    def->category = L("Strength");
    def->tooltip = L("Optional absolute angle for top-layer infill and ironing base direction. Set to -1 to use the current solid infill direction behavior.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = -1;
    def->max = 360;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(-1));

    def = this->add("bottom_layer_direction", coFloat);
    def->label = L("Bottom layer direction");
    def->category = L("Strength");
    def->tooltip = L("Optional absolute angle for bottom-layer infill. Set to -1 to use the current solid infill direction behavior.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = -1;
    def->max = 360;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(-1));

    def = this->add("sparse_infill_density", coPercent);
    def->label = L("Sparse infill density");
    def->category = L("Strength");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Density of internal sparse infill, 100% turns all sparse infill into solid infill and internal solid infill pattern will be used.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->set_default_value(new ConfigOptionPercent(20));

    def           = this->add("under_top_infill_layers", coInt);
    def->label    = L("Denser infill below top shells");
    def->category = L("Strength");
    def->tooltip  = L("Number of consecutive sparse infill layers to reinforce directly beneath each selected top shell. "
                       "Zero disables reinforcement. Layers in the band are not combined. "
                       "Does not apply to Lightning, Adaptive Cubic, Support Cubic, Locked Zag, adaptive density or merged nozzle layers. "
                       "To grade the infill from every surface instead of only below tops, use Adaptive density (Gyroid and TPMS).");
    def->sidetext = L("layers");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def           = this->add("under_top_infill_density", coPercent);
    def->label    = L("Infill density below top shells");
    def->category = L("Strength");
    def->tooltip  = L("Target sparse infill density below the shell. Never reduces the existing density or fills empty regions. "
                       "For solid layers, increase Top shell layers instead.");
    def->sidetext = "%";
    def->min      = 1;
    def->max      = 99;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(40));

    def                = this->add("under_top_infill_scope", coEnum);
    def->label         = L("Top shells to reinforce");
    def->category      = L("Strength");
    def->tooltip       = L("Choose All exposed tops to follow steps and recesses, or Topmost only to reinforce "
                           "just the highest top surface of each object.");
    def->enum_keys_map = &ConfigOptionEnum<UnderTopInfillScope>::get_enum_values();
    def->enum_values   = {"all_exposed", "topmost"};
    def->enum_labels   = {L("All exposed tops"), L("Topmost only")};
    def->mode          = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<UnderTopInfillScope>(UnderTopInfillScope::AllExposed));

    def           = this->add("under_top_infill_min_width", coFloat);
    def->label    = L("Skip tops narrower than");
    def->category = L("Strength");
    def->tooltip  = L("Top surfaces narrower than this get no denser infill below them, for example the thin rings of a sloped "
                       "or curved top. Measured on the exposed top, so a wide top keeps its denser infill where the infill area "
                       "below it narrows. 0 reinforces every top, also small ones such as the floors of debossed text.");
    def->sidetext = "mm"; // milimeters, don't need translation
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def           = this->add("align_infill_direction_to_model", coBool);
    def->label    = L("Align infill direction to model");
    def->category = L("Strength");
    def->tooltip  = L("Aligns infill, bridge, ironing and surface fill directions to follow the model's orientation on the build plate.\n"
                      "When enabled, directions rotate with the model to maintain optimal strength characteristics.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def           = this->add("extra_solid_infills", coString);
    def->label    = L("Insert solid layers");
    def->category = L("Strength");
    def->tooltip  = L("Insert solid infill at specific layers. Use N to insert every Nth layer, N#K to insert K consecutive solid layers every N layers (K is optional, e.g. '5#' equals '5#1'), or a comma-separated list (e.g. 1,7,9) to insert at explicit layers. Layers are 1-based.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionString());


    // Infill multiline
    def             = this->add("fill_multiline", coInt);
    def->label      = L("Fill Multiline");
    def->tooltip    = L("Using multiple lines for the infill pattern, if supported by infill pattern.");
    def->min = 1;
    def->max = 5; // Maximum number of lines for infill pattern
    def->set_default_value(new ConfigOptionInt(1));

    // Orca #17645. EdgeSlicer: Default keeps EdgeSlicer's paths at every line count.
    def             = this->add("sparse_infill_strategy", coEnum);
    def->label      = L("Sparse infill strategy");
    def->category   = L("Strength");
    def->tooltip    = L("How the lines of the Grid, Triangles, Tri-hexagon, Cubic, Quarter Cubic, Adaptive Cubic and "
                        "Support Cubic patterns meet.\n"
                        " - Default: EdgeSlicer's usual infill. The lines run straight across each other. With multiline "
                        "infill, Adaptive Cubic and Support Cubic print copies of each line next to it and hook their "
                        "ends onto the other lines, as with a single line.\n"
                        " - Crossing: the lines run straight across each other. With multiline infill, each line is printed "
                        "as copies side by side, and the copies of two lines overlap where they cross.\n"
                        " - Non-crossing: the lines turn back where they meet instead of crossing, so the lines touch "
                        "without overlapping and no filament is laid twice at the crossings.");
    def->enum_keys_map = &ConfigOptionEnum<InfillStrategy>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("crossing");
    def->enum_values.push_back("non_crossing");
    def->enum_labels.push_back(L("Default"));
    def->enum_labels.push_back(L("Crossing"));
    def->enum_labels.push_back(L("Non-crossing"));
    def->mode       = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InfillStrategy>(InfillStrategy::Default));

    def             = this->add("adaptive_infill_mode", coEnum);
    def->label      = L("Adaptive density (experimental)");
    def->category   = L("Strength");
    def->tooltip    = L("Grades the Gyroid and TPMS infill inside the object: its cells grow from the surface of the "
                        "object towards its center. The sparse infill density is used at the surface and the interior "
                        "density at the center.\n"
                        "Distance warp, Smooth blend and Stepped shells follow the distance to the nearest surface, "
                        "including the top and bottom, with the interior density at the point farthest from it:\n"
                        " - Distance warp: one continuous pattern, stretched and sheared where the distance changes "
                        "across directions, as in plates and long parts.\n"
                        " - Smooth blend: the patterns of neighbouring densities blended into each other, with small "
                        "loops where they meet.\n"
                        " - Stepped shells: shells of the regular pattern at densities about 1.5 times apart, their "
                        "lines joined along the shell boundaries.\n"
                        " - Lobes: follows the 3D shape of the object, including its top and bottom. Every lobe, a part "
                        "joined to the rest by a narrower neck, is graded towards its own center.\n"
                        " - Normal Z, Y or X: follows the sections of the object normal to that axis, so the density "
                        "does not change along it.");
    def->enum_keys_map = &ConfigOptionEnum<AdaptiveInfillMode>::get_enum_values();
    def->enum_values.push_back("disabled");
    def->enum_values.push_back("distance_warp");
    def->enum_values.push_back("smooth_blend");
    def->enum_values.push_back("stepped_shells");
    def->enum_values.push_back("lobes");
    def->enum_values.push_back("normal_z");
    def->enum_values.push_back("normal_y");
    def->enum_values.push_back("normal_x");
    def->enum_labels.push_back(L("Disabled"));
    def->enum_labels.push_back(L("Distance warp"));
    def->enum_labels.push_back(L("Smooth blend"));
    def->enum_labels.push_back(L("Stepped shells"));
    def->enum_labels.push_back(L("Lobes"));
    def->enum_labels.push_back(L("Normal Z"));
    def->enum_labels.push_back(L("Normal Y"));
    def->enum_labels.push_back(L("Normal X"));
    def->mode       = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<AdaptiveInfillMode>(AdaptiveInfillMode::Disabled));

    def             = this->add("adaptive_infill_interior_density", coPercent);
    def->label      = L("Interior density");
    def->category   = L("Strength");
    def->tooltip    = L("Density of the adaptive infill at the center of the object.");
    def->sidetext   = "%";
    def->min        = 1;
    def->max        = 100;
    def->mode       = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(5));

    def             = this->add("adaptive_infill_gradient", coEnum);
    def->label      = L("Adaptive gradient");
    def->category   = L("Strength");
    def->tooltip    = L("How the density changes from the surface to the center of the object.\n"
                        "Linear: the density changes at a constant rate.\n"
                        "Quadratic: the density stays close to the sparse infill density near the surface and "
                        "changes faster towards the center.\n"
                        "Exponential: the density changes quickly just below the surface and levels off towards "
                        "the center.");
    def->enum_keys_map = &ConfigOptionEnum<AdaptiveInfillGradient>::get_enum_values();
    def->enum_values.push_back("linear");
    def->enum_values.push_back("quadratic");
    def->enum_values.push_back("exponential");
    def->enum_labels.push_back(L("Linear"));
    def->enum_labels.push_back(L("Quadratic"));
    def->enum_labels.push_back(L("Exponential"));
    def->mode       = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<AdaptiveInfillGradient>(AdaptiveInfillGradient::Linear));

    // Z-buckling bias optimization (experimental). Tightens the gyroid wave along the Z
    // (vertical) axis at low infill density to shorten the effective column length under
    // Z-axis compression. Filament use at the same `sparse_infill_density` setting is
    // preserved. No effect above ~30% density (formula clamps to no-op).
    def             = this->add("gyroid_optimized", coBool);
    def->label      = L("Z-buckling bias optimization (experimental)");
    def->category   = L("Strength");
    def->tooltip    = L("Tightens the gyroid wave along the Z (vertical) axis at low infill density "
                        "to shorten the effective vertical column length and improve Z-axis compression "
                        "buckling resistance. Filament use is preserved. No effect at ~30% sparse infill "
                        "density and above. Only applies when Sparse infill pattern is set to Gyroid.");
    def->mode       = comAdvanced; // owner 2026-11-25: not in Basic
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("sparse_infill_pattern", coEnum);
    def->label = L("Sparse infill pattern");
    def->category = L("Strength");
    def->tooltip = L("Line pattern for internal sparse infill.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("alignedrectilinear");
    def->enum_values.push_back("zigzag");
    def->enum_values.push_back("crosszag");
    def->enum_values.push_back("lockedzag");
    def->enum_values.push_back("line");
    def->enum_values.push_back("grid");
    def->enum_values.push_back("triangles");
    def->enum_values.push_back("tri-hexagon");
    def->enum_values.push_back("cubic");
    def->enum_values.push_back("adaptivecubic");
    def->enum_values.push_back("quartercubic");
    def->enum_values.push_back("supportcubic");
    def->enum_values.push_back("lightning");
    def->enum_values.push_back("honeycomb");
    def->enum_values.push_back("3dhoneycomb");
    def->enum_values.push_back("lateral-honeycomb");
    def->enum_values.push_back("lateral-lattice");
    def->enum_values.push_back("crosshatch");
    def->enum_values.push_back("tpmsd");
    def->enum_values.push_back("tpmsfk");
    def->enum_values.push_back("gyroid");
    def->enum_values.push_back("concentric");
    def->enum_values.push_back("hilbertcurve");
    def->enum_values.push_back("archimedeanchords");
    def->enum_values.push_back("octagramspiral");
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Aligned Rectilinear"));
    def->enum_labels.push_back(L("Zig Zag"));
    def->enum_labels.push_back(L("Cross Zag"));
    def->enum_labels.push_back(L("Locked Zag"));
    def->enum_labels.push_back(L("Line"));
    def->enum_labels.push_back(L("Grid"));
    def->enum_labels.push_back(L("Triangles"));
    def->enum_labels.push_back(L("Tri-hexagon"));
    def->enum_labels.push_back(L("Cubic"));
    def->enum_labels.push_back(L("Adaptive Cubic"));
    def->enum_labels.push_back(L("Quarter Cubic"));
    def->enum_labels.push_back(L("Support Cubic"));
    def->enum_labels.push_back(L("Lightning"));
    def->enum_labels.push_back(L("Honeycomb"));
    def->enum_labels.push_back(L("3D Honeycomb"));
    def->enum_labels.push_back(L("Lateral Honeycomb"));
    def->enum_labels.push_back(L("Lateral Lattice"));
    def->enum_labels.push_back(L("Cross Hatch"));
    def->enum_labels.push_back(L("TPMS-D"));
    def->enum_labels.push_back(L("TPMS-FK"));
    def->enum_labels.push_back(L("Gyroid"));
    def->enum_labels.push_back(L("Concentric"));
    def->enum_labels.push_back(L("Hilbert Curve"));
    def->enum_labels.push_back(L("Archimedean Chords"));
    def->enum_labels.push_back(L("Octagram Spiral"));
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipCrossHatch));

    def = this->add("sparse_infill_smooth_factor", coPercent);
    def->label = L("Sparse infill smooth factor");
    def->category = L("Strength");
    def->tooltip = L("Controls how strongly sparse infill corners are rounded. 0% keeps the original sharp path, "
                     "while 100% produces the largest possible curves between adjacent infill lines.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(0));

    def           = this->add("lateral_lattice_angle_1", coFloat);
    def->label    = L("Lateral lattice angle 1");
    def->category = L("Strength");
    def->tooltip  = L("The angle of the first set of Lateral lattice elements in the Z direction. Zero is vertical.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min      = -75;
    def->max      = 75;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(-45));

    def           = this->add("lateral_lattice_angle_2", coFloat);
    def->label    = L("Lateral lattice angle 2");
    def->category = L("Strength");
    def->tooltip  = L("The angle of the second set of Lateral lattice elements in the Z direction. Zero is vertical.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min      = -75;
    def->max      = 75;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(45));

    def           = this->add("infill_overhang_angle", coFloat);
    def->label    = L("Infill overhang angle");
    def->category = L("Strength");
    def->tooltip  = L("The angle of the infill angled lines. 60° will result in a pure honeycomb.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min      = 15;
    def->max      = 75;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(60));

    def           = this->add("lightning_overhang_angle", coFloat);
    def->label    = L("Lightning overhang angle");
    def->category = L("Strength");
    def->tooltip  = L("Maximum overhang angle for Lightning infill support propagation.");
    def->sidetext = u8"°";
    def->min      = 5;
    def->max      = 85;
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloat(45));

    def           = this->add("lightning_prune_angle", coFloat);
    def->label    = L("Prune angle");
    def->category = L("Strength");
    def->tooltip  = L("Controls how aggressively short or unsupported Lightning branches are pruned. This angle is converted internally to a per-layer distance.");
    def->sidetext = u8"°";
    def->min      = 5;
    def->max      = 85;
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloat(45));

    def           = this->add("lightning_straightening_angle", coFloat);
    def->label    = L("Straightening angle");
    def->category = L("Strength");
    def->tooltip  = L("Maximum straightening angle used to simplify Lightning branches.");
    def->sidetext = u8"°";
    def->min      = 5;
    def->max      = 85;
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloat(45));

    auto def_infill_anchor_min = def = this->add("infill_anchor", coFloatOrPercent);
    def->label = L("Sparse infill anchor length");
    def->category = L("Strength");
    def->tooltip = L("Connect an infill line to an internal perimeter with a short segment of an additional perimeter. "
                     "If expressed as percentage (example: 15%) it is calculated over infill extrusion width. "
                     "EdgeSlicer tries to connect two close infill lines to a short perimeter segment. If no such perimeter segment "
                     "shorter than infill_anchor_max is found, the infill line is connected to a perimeter segment at just one side "
                     "and the length of the perimeter segment taken is limited to this parameter, but no longer than anchor_length_max.\n"
                     "Set this parameter to zero to disable anchoring perimeters connected to a single infill line.");
    def->sidetext = L("mm or %");
    def->ratio_over = "sparse_infill_line_width";
    def->max_literal = 1000;
    def->gui_type = ConfigOptionDef::GUIType::f_enum_open;
    def->enum_values.push_back("0");
    def->enum_values.push_back("1");
    def->enum_values.push_back("2");
    def->enum_values.push_back("5");
    def->enum_values.push_back("10");
    def->enum_values.push_back("1000");
    def->enum_labels.push_back(L("0 (no open anchors)"));
    def->enum_labels.push_back("1 mm");
    def->enum_labels.push_back("2 mm");
    def->enum_labels.push_back("5 mm");
    def->enum_labels.push_back("10 mm");
    def->enum_labels.push_back(L("1000 (unlimited)"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(400, true));

    def = this->add("infill_anchor_max", coFloatOrPercent);
    def->label = L("Maximum length of the infill anchor");
    def->category = L("Strength");
    def->tooltip = L("Connect an infill line to an internal perimeter with a short segment of an additional perimeter. "
                     "If expressed as percentage (example: 15%) it is calculated over infill extrusion width. "
                     "EdgeSlicer tries to connect two close infill lines to a short perimeter segment. If no such perimeter segment "
                     "shorter than this parameter is found, the infill line is connected to a perimeter segment at just one side "
                     "and the length of the perimeter segment taken is limited to infill_anchor, but no longer than this parameter.\n"
                     "If set to 0, the old algorithm for infill connection will be used, it should create the same result as with 1000 & 0.");
    def->sidetext    = def_infill_anchor_min->sidetext;
    def->ratio_over  = def_infill_anchor_min->ratio_over;
    def->gui_type    = def_infill_anchor_min->gui_type;
    def->enum_values = def_infill_anchor_min->enum_values;
    def->max_literal = def_infill_anchor_min->max_literal;
    def->enum_labels.push_back(L("0 (Simple connect)"));
    def->enum_labels.push_back("1 mm");
    def->enum_labels.push_back("2 mm");
    def->enum_labels.push_back("5 mm");
    def->enum_labels.push_back("10 mm");
    def->enum_labels.push_back(L("1000 (unlimited)"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(20, false));

    def = this->add("inner_wall_acceleration", coFloats);
    def->label = L("Inner wall");
    def->tooltip = L("Acceleration of inner walls.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 10000 });

    def = this->add("travel_acceleration", coFloats);
    def->label = L("Travel");
    def->tooltip = L("Acceleration of travel moves.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 10000 });

    def = this->add("top_surface_acceleration", coFloats);
    def->label = L("Top surface");
    def->tooltip = L("Acceleration of top surface infill. Using a lower value may improve top surface quality.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 500 });

    def = this->add("outer_wall_acceleration", coFloats);
    def->label = L("Outer wall");
    def->tooltip = L("Acceleration of outer wall. Using a lower value can improve quality.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 500 });

    def = this->add("bridge_acceleration", coFloatsOrPercents);
    def->label = L("Bridge");
    def->tooltip = L("Acceleration of bridges. If the value is expressed as a percentage (e.g. 50%), it will be calculated based on the outer wall acceleration.");
    def->sidetext = L("mm/s² or %");
    def->min = 0;
    def->mode = comAdvanced;
    def->ratio_over = "outer_wall_acceleration";
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{50, true} });

    // EdgeSlicer: GCode::plan_overhang_ramp().
    def = this->add("overhang_ramp_acceleration", coFloatsOrPercents);
    def->label = L("Acceleration near overhangs");
    def->tooltip = L("Lower acceleration for the outer wall where it slows down for an overhang and where it speeds up again after it. "
                     "The printer then changes speed more gently there, which can reduce ripples and uneven extrusion next to "
                     "overhangs and holes. Speeds do not change. On shiny filament the longer speed change can show as a change in gloss. "
                     "If the value is expressed as a percentage (e.g. 30%), it will be calculated based on the outer wall acceleration. "
                     "0 turns it off. Try 2,000 mm/s². Anything below 500 mm/s² counts as 500 mm/s².");
    def->sidetext = L("mm/s² or %");
    def->min = 0;
    def->mode = comAdvanced;
    def->ratio_over = "outer_wall_acceleration";
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{0, false} });

    def = this->add("sparse_infill_acceleration", coFloatsOrPercents);
    def->label = L("Sparse infill");
    def->tooltip = L("Acceleration of sparse infill. If the value is expressed as a percentage (e.g. 100%), it will be calculated based on the default acceleration.");
    def->sidetext = L("mm/s² or %");
    def->min = 0;
    def->mode = comAdvanced;
    def->ratio_over = "default_acceleration";
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{100, true} });

    def = this->add("internal_solid_infill_acceleration", coFloatsOrPercents);
    def->label = L("Internal solid infill");
    def->tooltip = L("Acceleration of internal solid infill. If the value is expressed as a percentage (e.g. 100%), it will be calculated based on the default acceleration.");
    def->sidetext = L("mm/s² or %");
    def->min = 0;
    def->mode = comAdvanced;
    def->ratio_over = "default_acceleration";
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{100, true} });

    def = this->add("initial_layer_acceleration", coFloats);
    def->label = L("Initial layer");
    def->tooltip = L("Acceleration of initial layer. Using a lower value can improve build plate adhesion.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 300 });

    // Snapmaker #937 (with the #980 fix): first-layer travel acceleration. Upstream defaults to 100%
    // (of the travel acceleration) and treats 0 as "firmware default"; EdgeSlicer defaults to 0 and
    // treats 0 as "use the initial layer acceleration", which is what first-layer travels always used,
    // so existing presets and projects slice exactly as before.
    def = this->add("first_layer_travel_acceleration", coFloatOrPercent);
    def->label = L("First layer travel");
    def->tooltip = L("Acceleration of travel moves on the first layer. If expressed as a percentage (e.g. 50%), it is "
                     "calculated over the travel acceleration. 0 means first layer travels use the initial layer acceleration.");
    def->sidetext = L("mm/s² or %");
    def->ratio_over = "travel_acceleration";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    // BBS 2.9.1: Bambu's first-layer travel acceleration, one value per process extruder variant (its H2D/H2C/H3C
    // processes set 6000). It wins over first_layer_travel_acceleration when set. Bambu's default is 500; ours is 0
    // (unset), so printers whose presets do not carry it slice as before.
    def = this->add("initial_layer_travel_acceleration", coFloats);
    def->label = L("Initial layer travel");
    def->tooltip = L("The acceleration of travel of initial layer. 0 means First layer travel (above) decides.");
    def->sidetext = u8"mm/s²";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("accel_to_decel_enable", coBools);
    def->label = L("Enable accel_to_decel");
    def->tooltip = L("Klipper's max_accel_to_decel will be adjusted automatically. "
                     "The value is sent both as ACCEL_TO_DECEL and as the equivalent MINIMUM_CRUISE_RATIO "
                     "(1 - accel_to_decel factor), which replaced it in newer Klipper and overrides minimum_cruise_ratio in printer.cfg.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { true });
    
    def = this->add("accel_to_decel_factor", coPercents);
    def->label = L("accel_to_decel");
    def->tooltip = L("Klipper's max_accel_to_decel will be adjusted to this %% of acceleration. "
                     "Newer Klipper gets it as minimum_cruise_ratio = 1 - this value (50%% sends ACCEL_TO_DECEL = half the acceleration "
                     "and MINIMUM_CRUISE_RATIO=0.5).");
    def->sidetext = "%";
    def->min = 1;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercents { 50 });
    
    def = this->add("default_jerk", coFloats);
    def->label = L("Default");
    def->tooltip = L("Default jerk.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("default_junction_deviation", coFloats);
    def->label = L("Junction Deviation");
    def->tooltip = L("Marlin Firmware Junction Deviation (replaces the traditional XY Jerk setting).");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 0.5f; // Orca #11915: Marlin junction deviation tops out well below 0.5 mm
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("outer_wall_jerk", coFloats);
    def->label = L("Outer wall");
    def->tooltip = L("Jerk of outer walls.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 9 });

    def = this->add("inner_wall_jerk", coFloats);
    def->label = L("Inner wall");
    def->tooltip = L("Jerk of inner walls.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 9 });

    def = this->add("top_surface_jerk", coFloats);
    def->label = L("Top surface");
    def->tooltip = L("Jerk for top surface.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 9 });

    def = this->add("infill_jerk", coFloats);
    def->label = L("Infill");
    def->tooltip = L("Jerk for infill.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 9 });

    def = this->add("initial_layer_jerk", coFloats);
    def->label = L("Initial layer");
    def->tooltip = L("Jerk for initial layer.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 9 });

    def = this->add("travel_jerk", coFloats);
    def->label = L("Travel");
    def->tooltip = L("Jerk for travel.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 12 });

    // Snapmaker #937 / #980; 0 keeps the initial layer jerk (see first_layer_travel_acceleration).
    def = this->add("first_layer_travel_jerk", coFloatOrPercent);
    def->label = L("First layer travel");
    def->tooltip = L("Jerk of travel moves on the first layer. If expressed as a percentage (e.g. 50%), it is "
                     "calculated over the travel jerk. 0 means first layer travels use the initial layer jerk.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "travel_jerk";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("initial_layer_line_width", coFloatOrPercent);
    def->label = L("Initial layer");
    def->category = L("Quality");
    def->tooltip = L("Line width of initial layer. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    // Bambu Studio 02.09.01.70 (PrintConfig.cpp:3994-4005, used by PrintRegion::flow, PrintRegion.cpp:30-31).
    def = this->add("initial_layer_infill_line_width", coFloat);
    def->label = L("Initial layer infill");
    def->category = L("Quality");
    def->tooltip = L("Line width of the infill of initial layer, including sparse infill, solid infill and top surface. "
                     "Walls, support and everything else of the initial layer are not affected and keep using the line width "
                     "of initial layer. Zero means to use the line width of initial layer.");
    def->sidetext = L("mm");
    def->min = 0;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));


    def = this->add("initial_layer_print_height", coFloat);
    def->label = L("Initial layer height");
    def->category = L("Quality");
    def->tooltip = L("Height of initial layer. Making initial layer height to be thick slightly can improve build plate adhesion.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.2));

    //def = this->add("adaptive_layer_height", coBool);
    //def->label = L("Adaptive layer height");
    //def->category = L("Quality");
    //def->tooltip = L("Enabling this option means the height of every layer except the first will be automatically calculated "
    //    "during slicing according to the slope of the model’s surface.\n"
    //    "Note that this option only takes effect if no prime tower is generated in current plate.");
    //def->set_default_value(new ConfigOptionBool(0));

    def = this->add("initial_layer_speed", coFloats);
    def->label = L("Initial layer");
    def->tooltip = L("Speed of initial layer except the solid infill part. It also applies to support, support interface and the raft base on the first layer.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 30 });

    def = this->add("initial_layer_infill_speed", coFloats);
    def->label = L("Initial layer infill");
    def->tooltip = L("Speed of solid infill part of initial layer.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 60.0 });

    def = this->add("initial_layer_travel_speed", coFloatsOrPercents);
    def->label = L("Initial layer travel speed");
    def->tooltip = L("Travel speed of initial layer.");
    def->category = L("Speed");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "travel_speed";
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{100, true} });

    def = this->add("slow_down_layers", coInts);
    def->label = L("Number of slow layers");
    def->tooltip = L("The first few layers are printed slower than normal. "
                     "The speed is gradually increased in a linear fashion over the specified number of layers.");
    def->category = L("Speed");
    def->sidetext = L("layers"); // ORCA add side text
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { 0 });

    def = this->add("nozzle_temperature_initial_layer", coInts);
    def->label = L("Initial layer");
    def->full_label = L("Initial layer nozzle temperature");
    def->tooltip = L("Nozzle temperature for printing initial layer when using this filament.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts { 200 });

    def = this->add("full_fan_speed_layer", coInts);
    def->label = L("Full fan speed at layer");
    def->tooltip = L("Fan speed will be ramped up linearly from zero at layer \"close_fan_the_first_x_layers\" "
                  "to maximum at layer \"full_fan_speed_layer\". "
                  "\"full_fan_speed_layer\" will be ignored if lower than \"close_fan_the_first_x_layers\", in which case "
                  "the fan will be running at maximum allowed speed at layer \"close_fan_the_first_x_layers\" + 1.");
    def->sidetext = L("layer"); // ORCA add side text
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { 0 });

    // ORCA: explicit override for the part cooling fan speed on the first printed layer.
    def = this->add("initial_layer_fan_speed", coInts);
    def->label = L("First layer fan speed");
    def->tooltip = L("Sets an exact fan speed for the first layer, overriding all other cooling settings. "
                     "Useful for protecting 3D-printed toolhead parts (e.g. Voron-style ABS/ASA ducts) from "
                     "a hot bed. A small amount of airflow cools the ducts down, without using full cooling that "
                     "may in certain conditions hurt first-layer adhesion."
                     "\nFrom the second layer onwards, normal cooling resumes."
                     "\nIf \"Full fan speed at layer\" is also set, the fan ramps smoothly from this value "
                     "on the first layer up to your target by the chosen layer."
                     "\nOnly available when \"No cooling for the first\" is 0."
                     "\nSet to -1 to disable it.");
    def->sidetext = "%";
    def->min = -1;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts { -1 });

    def = this->add("support_material_interface_fan_speed", coInts);
    def->label = L("Support interface fan speed");
    def->tooltip = L("This part cooling fan speed is applied when printing support interfaces. Setting this parameter to a higher than regular speed "
                     "reduces the layer binding strength between supports and the supported part, making them easier to separate."
                    "\nSet to -1 to disable it."
                     "\nThis setting is overridden by disable_fan_first_layers.");
    def->sidetext = "%";
    def->min = -1;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts{ -1 });
    
    // ORCA: Add support for separate internal bridge fan speed control
    def = this->add("internal_bridge_fan_speed", coInts);
    def->label = L("Internal bridges fan speed");
    def->tooltip = L("The part cooling fan speed used for all internal bridges. Set to -1 to use the overhang fan speed settings instead.\n\n"
                     "Reducing the internal bridges fan speed, compared to your regular fan speed, can help reduce part warping due to excessive "
                     "cooling applied over a large surface for a prolonged period of time.");
    def->sidetext = "%";
    def->min = -1;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts{ -1 });
    
    def = this->add("ironing_fan_speed", coInts);
    def->label = L("Ironing fan speed");
    def->tooltip = L("This part cooling fan speed is applied when ironing. Setting this parameter to a lower than regular speed "
                     "reduces possible nozzle clogging due to the low volumetric flow rate, making the interface smoother."
                    "\nSet to -1 to disable it.");
    def->sidetext = "%";
    def->min = -1;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts{ -1 });

    // Orca #11194: filament ironing overrides. Nil (the default) means "use the process value".
    def = this->add("filament_ironing_flow", coPercents);
    def->label = L("Ironing flow");
    def->tooltip = L("Filament-specific override for ironing flow. This allows you to customize the ironing flow "
                     "for each filament type. Too high value results in overextrusion on the surface.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionPercentsNullable{ ConfigOptionPercentsNullable::nil_value() });

    def = this->add("filament_ironing_spacing", coFloats);
    def->label = L("Ironing line spacing");
    def->tooltip = L("Filament-specific override for ironing line spacing. This allows you to customize the spacing "
                     "between ironing lines for each filament type.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 1;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ ConfigOptionFloatsNullable::nil_value() });

    def = this->add("filament_ironing_inset", coFloats);
    def->label = L("Ironing inset");
    def->tooltip = L("Filament-specific override for ironing inset. This allows you to customize the distance to keep "
                     "from the edges when ironing for each filament type.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ ConfigOptionFloatsNullable::nil_value() });

    def = this->add("filament_ironing_speed", coFloats);
    def->label = L("Ironing speed");
    def->tooltip = L("Filament-specific override for ironing speed. This allows you to customize the print speed "
                     "of ironing lines for each filament type.");
    def->sidetext = "mm/s";
    def->min = 1;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ ConfigOptionFloatsNullable::nil_value() });

    def = this->add("fuzzy_skin", coEnum);
    def->label = L("Fuzzy Skin");
    def->category = L("Others");
    def->tooltip = L("Randomly jitter while printing the wall, so that the surface has a rough look. This setting controls "
                     "the fuzzy position.");
    def->enum_keys_map = &ConfigOptionEnum<FuzzySkinType>::get_enum_values();
    def->enum_values.push_back("none");
    def->enum_values.push_back("external");
    def->enum_values.push_back("hole");
    def->enum_values.push_back("all");
    def->enum_values.push_back("allwalls");
    def->enum_values.push_back("disabled_fuzzy");
    def->enum_labels.push_back(L("None (allow paint)"));
    def->enum_labels.push_back(L("Contour"));
    def->enum_labels.push_back(L("Hole"));
    def->enum_labels.push_back(L("Contour and hole"));
    def->enum_labels.push_back(L("All walls"));
    def->enum_labels.push_back(L("Disabled"));
    def->mode = comSimple;
    // Edge: keep None (allow paint) as the default; upstream #10312 defaults to Disabled, which
    // would ignore painted fuzzy skin on system presets that do not set fuzzy_skin.
    def->set_default_value(new ConfigOptionEnum<FuzzySkinType>(FuzzySkinType::None));

    def = this->add("fuzzy_skin_thickness", coFloat);
    def->label = L("Fuzzy skin thickness");
    def->category = L("Others");
    def->tooltip = L("The width within which to jitter. It's advised to be below outer wall line width.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 2;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("fuzzy_skin_point_distance", coFloat);
    def->label = L("Fuzzy skin point distance");
    def->category = L("Others");
    def->tooltip = L("The average distance between the random points introduced on each line segment.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0.01f; // point distance cannot be 0! Otherwise we get infinite loop + OOM due to infinite line division.
    def->max = 5.f;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(0.3));

    def = this->add("fuzzy_skin_first_layer", coBool);
    def->label = L("Apply fuzzy skin to first layer");
    def->category = L("Others");
    def->tooltip = L("Whether to apply fuzzy skin on the first layer.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(0));

    def = this->add("fuzzy_skin_mode", coEnum);
    def->label = L("Fuzzy skin generator mode");
    def->category = L("Others");
    def->tooltip = L("Fuzzy skin generation mode. Works only with Arachne!\n"
                     "Displacement: Сlassic mode when the pattern is formed by shifting the nozzle sideways from the original path.\n"
                     "Extrusion: The mode when the pattern formed by the amount of extruded plastic. "
                     "This is the fast and straight algorithm without unnecessary nozzle shake that gives a smooth pattern. "
                     "But it is more useful for forming loose walls in the entire they array.\n"
                     "Combined: Joint mode [Displacement] + [Extrusion]. The appearance of the walls is similar to [Displacement] Mode, but it leaves no pores between the perimeters.\n\n"
                     "Attention! The [Extrusion] and [Combined] modes works only the fuzzy_skin_thickness parameter not more than the thickness of printed loop. "
                     "At the same time, the width of the extrusion for a particular layer should also not be below a certain level. "
                     "It is usually equal 15-25%% of a layer height. Therefore, the maximum fuzzy skin thickness with a perimeter width of 0.4 mm and a layer height of 0.2 mm will be 0.4-(0.2*0.25)=±0.35mm! "
                     "If you enter a higher parameter than this, the error Flow::spacing() will displayed, and the model will not be sliced. You can choose this number until this error is repeated." );
    def->enum_keys_map = &ConfigOptionEnum<FuzzySkinMode>::get_enum_values();
    def->enum_values.push_back("displacement");
    def->enum_values.push_back("extrusion");
    def->enum_values.push_back("combined");
    def->enum_labels.push_back(L("Displacement"));
    def->enum_labels.push_back(L("Extrusion"));
    def->enum_labels.push_back(L("Combined"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<FuzzySkinMode>(FuzzySkinMode::Displacement));

    def = this->add("fuzzy_skin_noise_type", coEnum);
    def->label = L("Fuzzy skin noise type");
    def->category = L("Others");
    def->tooltip = L("Noise type to use for fuzzy skin generation:\n"
                     "Classic: Classic uniform random noise.\n"
                     "Perlin: Perlin noise, which gives a more consistent texture.\n"
                     "Billow: Similar to perlin noise, but clumpier.\n"
                     "Ridged Multifractal: Ridged noise with sharp, jagged features. Creates marble-like textures.\n"
                     "Voronoi: Divides the surface into voronoi cells, and displaces each one by a random amount. Creates a patchwork texture.\n"
                     "Ripple: Uniform ripple pattern that ripples left and right of the original path. Repeating pattern, woven appearance.");
    def->enum_keys_map = &ConfigOptionEnum<NoiseType>::get_enum_values();
    def->enum_values.push_back("classic");
    def->enum_values.push_back("perlin");
    def->enum_values.push_back("billow");
    def->enum_values.push_back("ridgedmulti");
    def->enum_values.push_back("voronoi");
    def->enum_values.push_back("ripple");
    def->enum_labels.push_back(L("Classic"));
    def->enum_labels.push_back(L("Perlin"));
    def->enum_labels.push_back(L("Billow"));
    def->enum_labels.push_back(L("Ridged Multifractal"));
    def->enum_labels.push_back(L("Voronoi"));
    def->enum_labels.push_back(L("Ripple"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<NoiseType>(NoiseType::Classic));

    def = this->add("fuzzy_skin_scale", coFloat);
    def->label = L("Fuzzy skin feature size");
    def->category = L("Others");
    def->tooltip = L("The base size of the coherent noise features, in mm. Higher values will result in larger features.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0.1;
    def->max = 500;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def = this->add("fuzzy_skin_octaves", coInt);
    def->label = L("Fuzzy Skin Noise Octaves");
    def->category = L("Others");
    def->tooltip = L("The number of octaves of coherent noise to use. Higher values increase the detail of the noise, but also increase computation time.");
    def->min = 1;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(4));

    def = this->add("fuzzy_skin_persistence", coFloat);
    def->label = L("Fuzzy skin noise persistence");
    def->category = L("Others");
    def->tooltip = L("The decay rate for higher octaves of the coherent noise. Lower values will result in smoother noise.");
    def->min = 0.01f;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.5));

    def = this->add("fuzzy_skin_skip_overhangs", coBool);
    def->label = L("Skip fuzzy skin on overhangs");
    def->category = L("Others");
    def->tooltip = L("Do not apply fuzzy skin to the parts of a wall that are not supported by the layer below. "
                     "Overhanging and bridging wall segments keep their original, unfuzzed path, so the jitter "
                     "does not push extrusion out into open air where it would curl. The displacement is faded "
                     "out over a couple of sample points on either side of the boundary, so there is no step "
                     "between the fuzzed and the clean part of the wall. The first layer is never treated as an "
                     "overhang.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("fuzzy_skin_ripples_per_layer", coInt);
    def->label = L("Number of ripples per layer");
    def->category = L("Others");
    def->tooltip  = L("Controls how many full cycles of ripples will be added per layer.");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(15));

    def = this->add("fuzzy_skin_ripple_offset", coPercent);
    def->label = L("Ripple offset");
    def->category = L("Others");
    def->tooltip = L("Shifts the ripple phase forward along the print path by the specified percentage of a wavelength each layer period.\n"
                     "- 0% keeps every layer identical.\n"
                     "- 50% shifts the pattern by half a wavelength, effectively inverting the phase.\n"
                     "- 100% shifts the pattern by a full wavelength, returning to the original phase.\n\n"
                     "The shift is applied once every number of layers set by Layers between ripple offset, so layers within the same group are printed identically.");
    def->min = 0;
    def->max = 100;
    def->sidetext = ("%");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(50));

    def = this->add("fuzzy_skin_layers_between_ripple_offset", coInt);
    def->label = L("Layers between ripple offset");
    def->category = L("Others");
    def->tooltip = L("Specifies how many consecutive layers share the same ripple phase before the offset is applied.\n"
                     "For example:\n"
                     "- 1 = Layer 1 is printed with the base ripple pattern, then layer 2 is shifted by the configured offset, then layer 3 returns to the base pattern, and so on.\n"
                     "- 3 = Layers 1 to 3 are printed with the base ripple pattern, then layers 4 to 6 are shifted by the configured offset, then layers 7 to 9 return to the base pattern, etc.");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("filter_out_gap_fill", coFloat);
    def->label = L("Filter out tiny gaps");
    def->category = L("Layers and Perimeters");
    def->tooltip = L("Don't print gap fill with a length is smaller than the threshold specified (in mm). This setting applies to top, "
                     "bottom and solid infill and, if using the classic perimeter generator, to wall gap fill.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));
    
    def = this->add("gap_infill_speed", coFloats);
    def->label = L("Gap infill");
    def->category = L("Speed");
    def->tooltip = L("Speed of gap infill. Gap usually has irregular line width and should be printed more slowly.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 30 });

    // BBS
    def          = this->add("precise_z_height", coBool);
    def->label   = L("Precise Z height");
    def->tooltip = L("Enable this to get precise z height of object after slicing. "
                     "It will get the precise object height by fine-tuning the layer heights of the last few layers. "
                     "Note that this is an experimental parameter.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(0));

    // BBS
    def = this->add("enable_arc_fitting", coBool);
    def->label = L("Arc fitting");
    def->tooltip = L("Enable this to get a G-code file which has G2 and G3 moves. "
                     "The fitting tolerance is same as the resolution.\n\n"
                     "Note: For Klipper machines, this option is recommended to be disabled. Klipper does not benefit from "
                     "arc commands as these are split again into line segments by the firmware. This results in a reduction "
                     "in surface quality as line segments are converted to arcs by the slicer and then back to line segments "
                     "by the firmware.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(0));
    // BBS
    def = this->add("gcode_add_line_number", coBool);
    def->label = L("Add line number");
    def->tooltip = L("Enable this to add line number(Nx) at the beginning of each G-code line.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(0));

    // BBS
    def = this->add("scan_first_layer", coBool);
    def->label = L("Scan first layer");
    def->tooltip = L("Enable this to enable the camera on printer to check the quality of first layer.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Orca #11582 / #11616. Bambu Lab printers turn it on in fdm_machine_common, which is what
    // they always did (M1003 S1 at the second layer, S0 at the end).
    def = this->add("enable_power_loss_recovery", coEnum);
    def->label = L("Power Loss Recovery");
    def->tooltip = L("Choose how to control power loss recovery. When set to Printer configuration, the slicer will not emit power loss recovery G-code and will leave the printer's configuration unchanged. Applicable to Bambu Lab or Marlin 2 firmware based printers.");
    def->mode = comAdvanced;
    def->enum_keys_map = &ConfigOptionEnum<PowerLossRecoveryMode>::get_enum_values();
    def->enum_values.push_back("printer_configuration");
    def->enum_values.push_back("enable");
    def->enum_values.push_back("disable");
    def->enum_labels.push_back(L("Printer configuration"));
    def->enum_labels.push_back(L("Enable"));
    def->enum_labels.push_back(L("Disable"));
    def->set_default_value(new ConfigOptionEnum<PowerLossRecoveryMode>(PowerLossRecoveryMode::PrinterConfiguration));


    //BBS
    // def = this->add("spaghetti_detector", coBool);
    // def->label = L("Enable spaghetti detector");
    // def->tooltip = L("Enable the camera on printer to check spaghetti.");
    // def->mode = comSimple;
    // def->set_default_value(new ConfigOptionBool(false));

    def = this->add("nozzle_type", coEnum);
    def->label = L("Nozzle type");
    def->tooltip = L("The metallic material of nozzle. This determines the abrasive resistance of nozzle, and "
                     "what kind of filament can be printed.");
    def->enum_keys_map = &ConfigOptionEnum<NozzleType>::get_enum_values();
    def->enum_values.push_back("undefine");
    def->enum_values.push_back("hardened_steel");
    def->enum_values.push_back("stainless_steel");
    def->enum_values.push_back("brass");
    def->enum_labels.push_back(L("Undefine"));
    def->enum_labels.push_back(L("Hardened steel"));
    def->enum_labels.push_back(L("Stainless steel"));
    def->enum_labels.push_back(L("Brass"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<NozzleType>(ntUndefine));

    // Ultra: nozzle flow variant (Standard / High Flow). Project-scoped, metadata only in
    // this fork (our presets aren't per-variant, so it drives no slicing math). Emitted into
    // the gcode CONFIG_BLOCK and slice_info.config so a Bambu print declares the installed
    // nozzle's flow type; auto-matched to the connected printer at print-send time.
    // Ultra: converted from single coEnum to BBS-faithful per-extruder coEnums for dual-nozzle
    // support. Single-nozzle machines carry a 1-element value; dual-nozzle (H2D/H2C) carry one per
    // physical extruder. First two indices/labels unchanged so existing presets round-trip.
    def = this->add("nozzle_volume_type", coEnums);
    def->label = L("Nozzle flow type");
    def->tooltip = L("The flow variant of each nozzle (Standard/High Flow/...). Declared to the "
                     "printer so the sliced file matches the installed nozzle(s). Matched to the "
                     "connected printer automatically; has no effect on non-Bambu printers.");
    def->enum_keys_map = &ConfigOptionEnum<NozzleVolumeType>::get_enum_values();
    def->enum_values.push_back("Standard");
    def->enum_values.push_back("High Flow");
    def->enum_values.push_back("Hybrid");
    def->enum_values.push_back("TPU High Flow");
    def->enum_values.push_back("TPU285");
    def->enum_values.push_back("E3D High Flow");
    def->enum_labels.push_back(L("Standard"));
    def->enum_labels.push_back(L("High Flow"));
    def->enum_labels.push_back(L("Hybrid"));
    def->enum_labels.push_back(L("TPU High Flow"));
    def->enum_labels.push_back(L("TPU285"));
    def->enum_labels.push_back(L("E3D High Flow"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnumsGeneric{ NozzleVolumeType::nvtStandard });

    // ============ Ultra: dual-nozzle / multi-extruder options (BBS-faithful port) ============
    // Config foundation for H2D/H2D Pro/H2C. The grouping engine (MultiNozzleUtils/FilamentGroup,
    // added in a later phase) reads these; profiles (fdm_bbl_3dp_002_common) carry them.
    def = this->add("extruder_type", coEnums);
    def->label = L("Extruder type");
    def->tooltip = L("Direct Drive or Bowden. Initial value for pressure-advance calibration; does not affect normal slicing.");
    def->enum_keys_map = &ConfigOptionEnum<ExtruderType>::get_enum_values();
    def->enum_values.push_back("Direct Drive");
    def->enum_values.push_back("Bowden");
    def->enum_labels.push_back(L("Direct Drive"));
    def->enum_labels.push_back(L("Bowden"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnumsGeneric{ ExtruderType::etDirectDrive });

    def = this->add("default_nozzle_volume_type", coEnums);
    def->label = L("Default nozzle volume type");
    def->tooltip = L("Default nozzle volume type for the extruders of this printer.");
    def->enum_keys_map = &ConfigOptionEnum<NozzleVolumeType>::get_enum_values();
    def->enum_values.push_back("Standard");
    def->enum_values.push_back("High Flow");
    def->enum_values.push_back("Hybrid");
    def->enum_values.push_back("TPU High Flow");
    def->enum_values.push_back("TPU285");
    def->enum_values.push_back("E3D High Flow");
    def->enum_labels.push_back(L("Standard"));
    def->enum_labels.push_back(L("High Flow"));
    def->enum_labels.push_back(L("Hybrid"));
    def->enum_labels.push_back(L("TPU High Flow"));
    def->enum_labels.push_back(L("TPU285"));
    def->enum_labels.push_back(L("E3D High Flow"));
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionEnumsGeneric{ NozzleVolumeType::nvtStandard });

    def = this->add("extruder_nozzle_volume_type", coEnums);
    def->label = L("Extruder nozzle volume type");
    def->tooltip = L("Per-extruder nozzle volume type.");
    def->enum_keys_map = &ConfigOptionEnum<NozzleVolumeType>::get_enum_values();
    def->enum_values.push_back("Standard");
    def->enum_values.push_back("High Flow");
    def->enum_values.push_back("Hybrid");
    def->enum_values.push_back("TPU High Flow");
    def->enum_values.push_back("TPU285");
    def->enum_values.push_back("E3D High Flow");
    def->enum_labels.push_back(L("Standard"));
    def->enum_labels.push_back(L("High Flow"));
    def->enum_labels.push_back(L("Hybrid"));
    def->enum_labels.push_back(L("TPU High Flow"));
    def->enum_labels.push_back(L("TPU285"));
    def->enum_labels.push_back(L("E3D High Flow"));
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionEnumsGeneric{ NozzleVolumeType::nvtStandard });

    def = this->add("extruder_variant_list", coStrings);
    def->label = "Extruder variant list";
    def->tooltip = "Extruder variant list";
    def->set_default_value(new ConfigOptionStrings { "Direct Drive Standard" });
    def->cli = ConfigOptionDef::nocli;

    def = this->add("extruder_ams_count", coStrings);
    def->label = "Extruder ams count";
    def->tooltip = "AMS counts per extruder";
    def->set_default_value(new ConfigOptionStrings { });

    def = this->add("enable_filament_dynamic_map", coBool);
    def->label = "Enable filament dynamic map";
    def->tooltip = "Support mapping filament to different nozzles";
    def->set_default_value(new ConfigOptionBool{ false });

    def = this->add("has_filament_switcher", coBool);
    def->label = "Has filament switcher";
    def->tooltip = "Whether a filament switcher is connected to the printer";
    def->set_default_value(new ConfigOptionBool{ false });

    // Bambu Studio 2.9.1 (H3C): every rack hotend keeps its own filament loaded, so changing to a
    // filament that already sits in its hotend is a hotend swap (machine_switch_extruder_time), not an
    // unload + load, and needs no flush. Printer profile key, no UI.
    def = this->add("handle_hotend_as_extruder", coBool);
    def->label = "Handle hotend as extruder";
    def->tooltip = "Each hotend keeps its own filament loaded, so switching to it is a hotend swap rather than a filament change";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool{ false });

    // Bambu Studio's purge mode (PurgeModeDialog), a project setting there. Edge: a process setting on the
    // Multimaterial page, shown on Bambu Lab printers (ConfigManipulation); a project's old value is read into the
    // process on open (PresetBundle::load_config_file_config). effective_prime_volume_mode() says what a slice uses.
    def = this->add("prime_volume_mode", coEnum);
    def->label = L("Purge mode");
    def->category = L("Multimaterial");
    def->tooltip = L("How a Bambu Lab printer purges at a filament change.\n"
                     "Standard: the prime tower primes each filament's prime volume (filament settings).\n"
                     "Prime saving: the prime tower primes 15 mm³ per change instead, so the tower is smaller and the print "
                     "faster. Bambu Studio offers it on H2C and H3C; it may mix colours slightly or leave small surface defects.\n"
                     "Fast: flushes at the filaments' fast purge temperature with the fast flush multiplier. Only on printers "
                     "that support fast purging (A2L 0.4 nozzle); elsewhere it slices as Standard.");
    def->enum_keys_map = &ConfigOptionEnum<PrimeVolumeMode>::get_enum_values();
    def->enum_values.push_back("Default");
    def->enum_values.push_back("Saving");
    def->enum_values.push_back("Fast");
    def->enum_labels.push_back(L("Standard"));
    def->enum_labels.push_back(L("Prime saving"));
    def->enum_labels.push_back(L("Fast"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<PrimeVolumeMode>{ PrimeVolumeMode::pvmDefault });

    // Bambu Studio printer key: the printer flushes in Fast purge mode (A2L 0.4 nozzle). Printer profile key, no UI.
    def = this->add("support_fast_purge_mode", coBool);
    def->label = "Support fast purge mode";
    def->tooltip = "The printer supports the Fast purge mode";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool{ false });

    def = this->add("extruder_nozzle_count", coInts);
    def->label = "Extruder nozzle count";
    def->tooltip = "Extruder nozzle count";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts{ 1 });

    def = this->add("extruder_max_nozzle_count", coInts);
    def->mode = comDevelop;
    def->nullable = true;
    def->set_default_value(new ConfigOptionIntsNullable{ 1 });

    def = this->add("printer_extruder_id", coInts);
    def->label = "Printer extruder id";
    def->tooltip = "Printer extruder id";
    def->set_default_value(new ConfigOptionInts { 1 });
    def->cli = ConfigOptionDef::nocli;

    def = this->add("printer_extruder_variant", coStrings);
    def->label = "Printer's extruder variant";
    def->tooltip = "Printer's extruder variant";
    def->set_default_value(new ConfigOptionStrings { "Direct Drive Standard" });
    def->cli = ConfigOptionDef::nocli;

    def = this->add("master_extruder_id", coInt);
    def->label = "Master extruder id";
    def->tooltip = "Default extruder id to place filament";
    def->set_default_value(new ConfigOptionInt{ 1 });

    def = this->add("print_extruder_id", coInts);
    def->label = "Print extruder id";
    def->tooltip = "Print extruder id";
    def->set_default_value(new ConfigOptionInts { 1 });
    def->cli = ConfigOptionDef::nocli;

    def = this->add("print_extruder_variant", coStrings);
    def->label = "Print's extruder variant";
    def->tooltip = "Print's extruder variant";
    def->set_default_value(new ConfigOptionStrings { "Direct Drive Standard" });
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P1 (tests/design_per_nozzle_process.md). Project-level: the plate's process
    // stays the process; these name, per physical extruder, the process whose speeds, accelerations and
    // jerk that extruder prints with. PresetBundle::full_fff_config / the CLI copy them into the
    // extruder's slots of the process keys (fill_nozzle_process_slots).
    def = this->add("nozzle_process_presets", coStrings);
    def->label = L("Process per nozzle");
    def->tooltip = L("The process preset each nozzle takes its speeds, accelerations and jerk from. "
                     "Empty for a nozzle that uses the plate's process.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});

    // Per-nozzle process P8 (NozzleProcess.hpp): project-level. Each tool's unsaved changes to its own process
    // profile, one entry per tool: the tool id ("T2") on the first line, then "key = value" lines. Ids are generic
    // so rack slots can be added later without a format change.
    def = this->add("nozzle_process_edits", coStrings);
    def->label = "Process changes per nozzle";
    def->tooltip = "Unsaved changes each nozzle's process profile carries in this project.";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P8: filled while the slicing config is assembled. The 1-based tools whose nozzle size the
    // plate's process is not made for and for which no process of that size exists; Print::validate refuses a job
    // that prints with one of them. Internal.
    def = this->add("nozzle_process_missing", coInts);
    def->label = "Nozzles without a process";
    def->tooltip = "Nozzles whose size no process fits (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts {});
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P8: per filament, the region settings of its tool's process ("key = value" lines). Internal.
    def = this->add("nozzle_region_values", coStrings);
    def->label = "Region settings per filament";
    def->tooltip = "Region settings per filament from the process of its nozzle (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});
    def->cli = ConfigOptionDef::nocli;

    // A process preset key: true once the user split the process's speeds per nozzle (left / right on the
    // Speed page). fill_nozzle_process_slots() also sets it in the slicing config when a per-nozzle process
    // brings values of its own. False - every system profile, every older preset - means every extruder
    // reads the flow-mode column, exactly as before per-extruder values existed.
    def = this->add("process_extruder_values", coBool);
    def->label = "Process values per extruder";
    def->tooltip = "The process keeps separate speeds, accelerations and jerk for each nozzle.";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P2 (tests/design_per_nozzle_process.md): which tool each filament prints on, on a
    // toolchanger (Snapmaker U1 and other printers with one nozzle per filament slot). Project-level, like the
    // filament colours. 0 (or no entry) = the filament's own tool, which is what every project did before.
    def = this->add("filament_nozzle_assignment", coInts);
    def->label = L("Filament nozzle");
    def->tooltip = L("The nozzle (tool) each filament prints on. 0 means the filament's own tool.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts {});

    // Per-nozzle process P2: the line widths of each filament's nozzle process, per filament (filled by
    // fill_nozzle_process_slots, stamped into the region / object widths). Internal.
    for (const char *key : { "nozzle_outer_wall_line_width", "nozzle_inner_wall_line_width", "nozzle_sparse_infill_line_width",
                             "nozzle_internal_solid_infill_line_width", "nozzle_top_surface_line_width",
                             "nozzle_support_line_width",
                             // P5
                             "nozzle_skin_infill_line_width", "nozzle_skeleton_infill_line_width", "nozzle_initial_layer_line_width",
                             // P6: also filled when the nozzles differ in size (resolve_nozzle_line_widths)
                             "nozzle_bridge_line_width", "nozzle_line_width" }) {
        def = this->add(key, coFloatsOrPercents);
        def->label = key;
        def->tooltip = "Line width per filament from the per-nozzle process of its nozzle (internal).";
        def->mode = comDevelop;
        def->set_default_value(new ConfigOptionFloatsOrPercents {});
        def->cli = ConfigOptionDef::nocli;
    }

    // Per-nozzle process P6 (NozzleProcess.hpp): process keys. Explicit line widths per nozzle size or tool
    // ("Line widths per nozzle" table), in the filament_nozzle_variants format:
    // "0.6: outer_wall_line_width=0.62, inner_wall_line_width=0.65 | T2: support_line_width=0.5".
    def = this->add("process_nozzle_line_widths", coString);
    def->label = L("Line widths per nozzle");
    def->tooltip = L("Line widths for particular nozzle sizes or tools. A width not set here follows the width above: a "
                     "percentage of the nozzle diameter as it is, a width in mm scaled to the nozzle's size when the printer "
                     "has nozzles of different sizes.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString(""));
    def->cli = ConfigOptionDef::nocli;

    def = this->add("line_width_nozzle_diameter", coFloat);
    def->label = L("Widths made for nozzle");
    def->sidetext = "mm";
    def->tooltip = L("The nozzle diameter this process's line widths in mm were made for. On a printer with nozzles of "
                     "different sizes they are scaled from it to each nozzle. 0 means the printer preset's nozzle size.");
    def->min = 0;
    def->max = 3;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    // Per-nozzle process P4 (tests/design_per_nozzle_process.md "P4: Generic N-tool"): the diameter dimension of
    // the process slot layout. One entry per print_extruder_id / print_extruder_variant slot: the nozzle
    // diameter the slot is for, 0 = any. A process carrying it holds values per (tool, flow, diameter) and every
    // filament reads the slot of its tool, flow type and nozzle diameter (ToolSlots.hpp).
    def = this->add("print_extruder_nozzle_diameter", coFloats);
    def->label = "Process slot nozzle diameter";
    def->tooltip = "The nozzle diameter each process slot is for, 0 for any.";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats { 0. }); // 0 = unused; an empty vector would load back as { 0 }
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P4: a printer that opts into the per-tool slot model. Its processes' slot layout
    // (print_extruder_id / _variant / _nozzle_diameter) is read for every filament by (tool, flow, diameter),
    // without "Edit nozzles separately", and replaces process_flow_support whenever the process has a layout.
    def = this->add("tool_slot_model", coBool);
    def->label = L("Per-tool process slots");
    def->tooltip = L("Experimental. The process keeps values per tool, flow type and nozzle diameter, and each filament "
                     "reads the values of the nozzle it prints on.");
    def->mode = comAdvanced; // P5: on the Printer tab's Multimaterial page
    def->set_default_value(new ConfigOptionBool(false));

    // Per-nozzle process P4 (K3 Tier C, tests/research_creality_k3.md item 7): a printer that maps filaments to
    // physical nozzles itself and wants the fitted nozzles declared in the G-code
    // ("; physical_nozzle_properties = 0.4-standard,0.6-high_flow,..."). CrealityPrint's key name.
    def = this->add("support_filament_nozzle_mapping", coBool);
    def->label = L("Declare physical nozzles");
    def->tooltip = L("Experimental. Write the diameter and flow type of every physical nozzle into the G-code "
                     "(physical_nozzle_properties) so the printer can check the fitted nozzles.");
    def->mode = comAdvanced; // P5: on the Printer tab's Multimaterial page
    def->set_default_value(new ConfigOptionBool(false));

    // Per-nozzle process P4 (spec 09-07 "Phase 4"): the diameters of the nozzles in an extruder's rack (H2C),
    // one entry per extruder, "0.4,0.4,0.2:high_flow,..." (a nozzle diameter, optionally ":<flow type>"); empty =
    // every rack nozzle has the extruder's nozzle_diameter, as before.
    def = this->add("extruder_rack_nozzle_diameter", coStrings);
    def->label = L("Rack nozzle diameters");
    def->tooltip = L("Experimental. The diameter of each nozzle in the extruder's nozzle rack, separated by commas. "
                     "Empty when every rack nozzle has the extruder's nozzle diameter.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});

    // Per-nozzle process P4: the rack nozzle size each filament prints with (project-level, like
    // filament_nozzle_assignment); 0 or no entry = its extruder's nozzle_diameter.
    def = this->add("filament_rack_nozzle_diameter", coFloats);
    def->label = L("Rack nozzle size");
    def->tooltip = L("The diameter of the rack nozzle each filament prints with. 0 means the extruder's nozzle diameter.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats { 0. }); // 0 = unused; an empty vector would load back as { 0 }

    // Per-nozzle process P9 (NozzleProcess.hpp "P9", H2C rack slots as tools): project-level. The rack slot (1-based, in
    // the order of the extruder's rack nozzle diameters) each filament is pinned to; 0 or no entry = none (its size decides).
    def = this->add("filament_rack_nozzle_slot", coInts);
    def->label = L("Rack slot");
    def->tooltip = L("The rack slot each filament prints with, counted from 1 in the order of the extruder's rack nozzles. "
                     "0 means any rack nozzle of the filament's size.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts { 0 }); // 0 = unused; an empty vector would load back as { 0 }

    // Per-nozzle process P9 (owner hand test 2026-11-02): project-level, Bambu's two-extruder machines. The side each filament is
    // pinned to: 0 = auto (the grouping decides), 1 = left, 2 = right. The pins are applied as the plate's manual filament map,
    // the unpinned filaments keeping the side the grouping gave them; a filament's pin never changes another's.
    def = this->add("filament_side_pin", coInts);
    def->label = L("Print on side");
    def->tooltip = L("The side (extruder) each filament is pinned to: 0 = auto, 1 = left, 2 = right.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts { 0 }); // 0 = unused; an empty vector would load back as { 0 }

    // Per-nozzle process P9: project-level. The process profile each rack slot uses, one entry per slot with a choice:
    // the slot id ("T2.3": extruder 2, slot 3) on the first line, the process preset's name on the second.
    def = this->add("nozzle_slot_process_presets", coStrings);
    def->label = "Process per rack slot";
    def->tooltip = "The process preset each rack slot uses (slot id, then the preset name).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P9: project-level, the P7 nozzle_diameter_override of the rack. One text per extruder in the
    // extruder_rack_nozzle_diameter format; "" = the printer preset's rack. Set in Printer settings or synced from the
    // printer; the printer preset is not changed.
    def = this->add("extruder_rack_nozzle_override", coStrings);
    def->label = L("Rack nozzles in this project");
    def->tooltip = L("The nozzle in each rack slot in this project, separated by commas, without changing the printer preset. "
                     "Empty means the printer preset's rack nozzle diameters.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});

    // Per-nozzle process P9: filled while the slicing config is assembled. The rack slot ids ("T2.3") whose size no process
    // fits; Print::validate refuses a job that prints on one of them. Internal.
    def = this->add("nozzle_slot_process_missing", coStrings);
    def->label = "Rack slots without a process";
    def->tooltip = "Rack slots whose size no process fits (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P9: filled by fill_nozzle_process_slots(). Per filament, the slot of the process layout
    // (print_extruder_id) its speeds are read from when its rack slot has a process of its own; -1 = its extruder's.
    // Internal.
    def = this->add("nozzle_filament_process_slot", coInts);
    def->label = "Process slot per filament";
    def->tooltip = "The process layout slot each filament reads (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts {});
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process chip-scope fix (2026-11-04): filled by fill_nozzle_process_slots() next to the per-filament arrays
    // (nozzle_*_line_width, nozzle_region_values, nozzle_filament_process_slot). Per filament, the tool its entries were
    // worked out for ("T1", "T2", "T2:0.6"). The plate's own filament map is applied after that fill, so Print::apply
    // compares it with where each filament prints now and moves the entries of a filament that changed tool
    // (realign_nozzle_filament_values). Internal.
    def = this->add("nozzle_filament_tool", coStrings);
    def->label = "Tool per filament";
    def->tooltip = "The tool each filament's per-nozzle values were worked out for (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});
    def->cli = ConfigOptionDef::nocli;

    // Filled by fill_nozzle_process_slots() on a Bambu grouping printer. Per extruder, then per other rack size, what a
    // filament on it takes from the per-nozzle processes, so realign_nozzle_filament_values() can move a filament to
    // a nozzle no other one was on. Written again by every fill; a version that knows only the extruders' entries ignores a
    // longer list. Internal.
    def = this->add("nozzle_tool_values", coStrings);
    def->label = "Per-nozzle values per extruder";
    def->tooltip = "The widths and settings a filament takes from each extruder's process (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings {});
    def->cli = ConfigOptionDef::nocli;

    // H3C fix (2026-11-06, NozzleProcess.hpp "Layer height per nozzle"): filled by fill_nozzle_process_slots(). Per filament, the
    // layer height of the process chosen for its nozzle (0 = none: the slab height follows the nozzle size). Read by the band
    // planner on mixed-diameter plates. Internal. Absolute mm in the nozzle_*_line_width per-filament array type, whose empty
    // value survives a 3MF round trip (an empty coFloats loads back as { 0 }).
    def = this->add("nozzle_layer_height", coFloatsOrPercents);
    def->label = "Layer height per filament";
    def->tooltip = "The layer height of the process chosen for each filament's nozzle (internal).";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloatsOrPercents {});
    def->cli = ConfigOptionDef::nocli;

    // Per-nozzle process P7 (NozzleOverride.hpp): the nozzle size each extruder really carries, set per project
    // (Prepare sidebar, Printer settings > Extruder N), one value per extruder; 0 = the printer preset's nozzle_diameter.
    def = this->add("nozzle_diameter_override", coFloats);
    def->label = L("Nozzle size in this project");
    def->tooltip = L("The nozzle diameter each extruder carries in this project, without changing the printer preset. "
                     "0 means the printer preset's nozzle diameter.");
    def->sidetext = L("mm");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. }); // 0 = unused; an empty vector would load back as { 0 }

    // Per-nozzle process P4 (spec 09-07 "Phase 5", Bambu filament_extruder_variant style): values a filament
    // preset takes on a particular nozzle. One string per filament: "<selector>: key=value, key=value | ...",
    // the selector a nozzle diameter ("0.6"), a flow type ("high_flow") and/or a tool ("T2"), e.g.
    // "0.6: nozzle_temperature=230, filament_max_volumetric_speed=30 | 0.2: filament_max_volumetric_speed=4".
    def = this->add("filament_nozzle_variants", coStrings);
    def->label = L("Values per nozzle");
    def->tooltip = L("Filament values for particular nozzles, used when the filament prints on a matching nozzle. "
                     "Entries are separated by \"|\". Each entry is a nozzle diameter (0.6), a flow type (high_flow) "
                     "and/or a tool (T2: tools are numbered as on the printer from T1, while the G-code counts from T0), "
                     "a colon, then key=value pairs separated by commas. "
                     "Example: 0.6: nozzle_temperature=230, filament_max_volumetric_speed=30");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { "" });

    def = this->add("filament_extruder_variant", coStrings);
    def->label = "Filament's extruder variant";
    def->tooltip = "Filament's extruder variant";
    def->set_default_value(new ConfigOptionStrings { "Direct Drive Standard" });
    def->cli = ConfigOptionDef::nocli;

    def = this->add("filament_self_index", coInts);
    def->label = "Filament self index";
    def->tooltip = "Filament self index";
    def->set_default_value(new ConfigOptionInts { 1 });
    def->cli = ConfigOptionDef::nocli;

    def = this->add("filament_map", coInts);
    def->label = L("Filament map to extruder");
    def->tooltip = L("Filament map to extruder (1-based).");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts{ 1 });

    def = this->add("filament_map_2", coInts);
    def->label = "Filament map plus for multi nozzle";
    def->tooltip = "Filament map to the index identified by extruder and nozzle_volume_type";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts{ 1 });

    def = this->add("filament_volume_map", coInts);
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts{ (int)(NozzleVolumeType::nvtStandard) });

    def = this->add("filament_nozzle_map", coInts);
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts{ 1 });

    def = this->add("physical_extruder_map", coInts);
    def->label = "Map the logical extruder to physical extruder";
    def->tooltip = "Map the logical extruder to physical extruder";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInts{ 0 });

    def = this->add("filament_map_mode", coEnum);
    def->label = L("Filament mapping mode");
    def->tooltip = "Filament mapping mode used as plate param";
    def->enum_keys_map = &ConfigOptionEnum<FilamentMapMode>::get_enum_values();
    def->enum_values.push_back("Auto For Flush");
    def->enum_values.push_back("Auto For Match");
    def->enum_values.push_back("Manual");
    def->enum_values.push_back("Nozzle Manual");
    def->enum_values.push_back("Auto For Quality");
    def->enum_labels.push_back(L("Auto For Flush"));
    def->enum_labels.push_back(L("Auto For Match"));
    def->enum_labels.push_back(L("Manual"));
    def->enum_labels.push_back(L("Nozzle Manual"));
    def->enum_labels.push_back(L("Auto For Quality"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<FilamentMapMode>(fmmAutoForFlush));

    def = this->add("extruder_printable_area", coPointsGroups);
    def->label = L("Extruder printable area");
    def->mode = comAdvanced;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionPointsGroups{});

    def           = this->add("extruder_printable_height", coFloats);
    def->label    = L("Extruder printable height");
    def->tooltip  = L("Maximum printable height of this extruder, limited by the printer mechanism.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 1000;
    def->mode     = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 0 });

    def = this->add("grab_length", coFloats);
    def->label = L("Grab length");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats({ 0 }));

    // Edge (tower cool phase 3, D2): also sizes the outgoing tool's dwell on the Type 2 prime tower of other tool changers
    // (WipeTower2), with tower_precool_max_time. Shown in Printer > Multimaterial > Advanced there (index 0, read for
    // every tool when the list has one value; a profile listing one per tool or variant, such as the Sovol M1D, keeps
    // the others); Bambu Lab printers keep one value per extruder variant and do not show it.
    def = this->add("hotend_cooling_rate", coFloats);
    def->label = L("Hotend cooling rate");
    def->tooltip = L("How fast an idle hotend cools, in degrees per second.\n"
                     "Tool changers with Enable pre-heating: the outgoing tool stays over the prime tower after its ram "
                     "for (print temperature - precooling target) / this rate seconds while it cools, at most the "
                     "Maximum tower cool-down time, plus the filament's Travel time after ramming. 0 means no computed time.\n"
                     "Consistent layer time's \"Cool the nozzle during long waits\" also reads it: a wait shorter than "
                     "the time to cool down and heat back up keeps the print temperature.");
    def->sidetext = "°C/s"; // no translation, as "°C"
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 2 });

    // Edge (tower cool phase 3, D3): the cap of the computed dwell above. 0 keeps the tower pre-cool of PR 2 (the
    // filament's travel time only).
    def = this->add("tower_precool_max_time", coFloat);
    def->label = L("Maximum tower cool-down time");
    def->tooltip = L("Tool changers with Enable pre-heating: the longest time the outgoing tool waits over the prime "
                     "tower, moving, for its nozzle to cool to the filament's precooling target (computed from the "
                     "Hotend cooling rate). Slicing shows a notice when this limit cuts the time. The filament's Travel "
                     "time after ramming is added on top. 0 means no computed cool-down time.");
    def->sidetext = L("s");
    def->min = 0;
    def->max = 300;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(15.));

    // Edge (consistent layer time PR 8, design 7): shown next to Hotend cooling rate on other printers; the nozzle
    // temperature dip of consistent layer time times its reheat by it.
    def = this->add("hotend_heating_rate", coFloats);
    def->label = L("Hotend heating rate");
    def->tooltip = L("How fast the hotend heats up, in degrees per second. Consistent layer time's \"Cool the nozzle "
                     "during long waits\" sets the print temperature back (dip / this rate) seconds before a wait ends. "
                     "Too high a value makes the nozzle come back cooler than the print temperature; when unsure, use a "
                     "lower value. 0 turns the dip off.");
    def->sidetext = "°C/s"; // no translation, as "°C"
    def->min = 0;
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 2 });

    // BBS 2.9.1 (H3C): how fast an idle hotend parked in the rack cools (degrees per second); the
    // pre-cooling pass falls back to hotend_cooling_rate without it.
    def = this->add("hotend_cooling_rate_on_rack", coFloats);
    def->nullable = true;
    def->set_default_value(new ConfigOptionFloatsNullable{ 2 });

    // BBS: BambuStudio PrintConfig.cpp:2642. The printer cools an idle nozzle between uses and
    // heats it back in time for its next use (GCode/PreCoolingInjector: "M104 T<hotend> S<t> N0
    // ;Multi extruder pre cooling/heating"). Set by the Bambu H2D, H2D Pro, H2C and X2D profiles.
    // Edge (U1 pre-cool design, D2): shown in Printer > Multimaterial > Advanced. On a non-Bambu tool
    // changer it turns on the prime tower pre-cool of the outgoing tool (WipeTower2, with ooze prevention).
    def = this->add("enable_pre_heating", coBool);
    def->label = L("Enable pre-heating");
    def->tooltip = L("Bambu Lab printers with several nozzles: the printer cools an idle nozzle between uses and heats it back "
                     "before it prints again.\n"
                     "Other tool changers: the outgoing tool starts cooling to its filament's precooling target "
                     "(Filament > Multimaterial) while it rams on the prime tower, before it is put away. This needs the "
                     "prime tower and Ooze prevention, which still sets the standby temperature and heats the tool back.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("nozzle_flush_dataset", coInts);
    def->nullable = true;
    def->set_default_value(new ConfigOptionIntsNullable{ 0 });


    def                = this->add("nozzle_hrc", coInt);
    def->label         = L("Nozzle HRC");
    def->tooltip       = L("The nozzle's hardness. Zero means no checking for nozzle's hardness during slicing.");
    def->sidetext      = L("HRC");
    def->min           = 0;
    def->max           = 500;
    def->mode          = comDevelop;
    def->set_default_value(new ConfigOptionInt{0});

    def = this->add("printer_structure", coEnum);
    def->label = L("Printer structure");
    def->tooltip = L("The physical arrangement and components of a printing device.");
    def->enum_keys_map = &ConfigOptionEnum<PrinterStructure>::get_enum_values();
    def->enum_values.push_back("undefine");
    def->enum_values.push_back("corexy");
    def->enum_values.push_back("i3");
    def->enum_values.push_back("hbot");
    def->enum_values.push_back("delta");
    def->enum_labels.push_back(L("Undefine"));
    def->enum_labels.push_back(L("CoreXY"));
    def->enum_labels.push_back(L("I3"));
    def->enum_labels.push_back(L("Hbot"));
    def->enum_labels.push_back(L("Delta"));
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionEnum<PrinterStructure>(psUndefine));

    def = this->add("best_object_pos", coPoint);
    def->label = L("Best object position");
    def->tooltip = L("Best auto arranging position in range [0,1] w.r.t. bed shape.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPoint(Vec2d(0.5, 0.5)));

    def = this->add("auxiliary_fan", coBool);
    def->label = L("Auxiliary part cooling fan");
    def->tooltip = L("Enable this option if machine has auxiliary part cooling fan. G-code command: M106 P2 S(0-255).");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Bambu Studio 02.09.01.70 (PrintConfig.cpp:4315-4340).
    def = this->add("sync_auxiliary_fan_to_second_fan", coBool);
    def->label = L("Sync auxiliary fan to second fan");
    def->tooltip = L("Enable this if the printer has a second auxiliary part cooling fan that should use the same speed as the auxiliary fan");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("aux_fan_independent_control", coBool);
    def->label = L("Independent optional auxiliary fan control");
    def->tooltip = L("Enable this if the printer has an optional auxiliary part cooling fan that can be adjusted separately from the standard one");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("aux_fan_standard_side", coEnum);
    def->label = L("Standard auxiliary fan side");
    def->tooltip = L("Physical side of the standard auxiliary part cooling fan. Only used to tell the two fans apart in the user interface");
    def->enum_keys_map = &ConfigOptionEnum<FanDirection>::get_enum_values();
    def->enum_values.push_back("undefine");
    def->enum_values.push_back("left");
    def->enum_values.push_back("right");
    def->enum_values.push_back("both");
    def->enum_labels.push_back(L("Undefine"));
    def->enum_labels.push_back(L("Left"));
    def->enum_labels.push_back(L("Right"));
    def->enum_labels.push_back(L("Both"));
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionEnum<FanDirection>(fdRight));

    def = this->add("fan_speedup_time", coFloat);
	// Label is set in Tab.cpp in the Line object.
    //def->label = L("Fan speed-up time");
    def->tooltip = L("Start the fan this number of seconds earlier than its target start time (you can use fractional seconds)."
        " It assumes infinite acceleration for this time estimation, and will only take into account G1 and G0 moves (arc fitting"
        " is unsupported)."
        "\nIt won't move fan commands from custom G-code (they act as a sort of 'barrier')."
        "\nIt won't move fan commands into the start G-code if the 'only custom start G-code' is activated."
        "\nUse 0 to deactivate.");
    def->sidetext = "s";	// seconds, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("fan_speedup_overhangs", coBool);
    def->label = L("Only overhangs");
    def->tooltip = L("Will only take into account the delay for the cooling of overhangs.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("fan_kickstart", coFloat);
    def->label = L("Fan kick-start time");
    def->tooltip = L("Emit a max fan speed command for this amount of seconds before reducing to target speed to kick-start the cooling fan."
                    "\nThis is useful for fans where a low PWM/power may be insufficient to get the fan started spinning from a stop, or to "
                    "get the fan up to speed faster."
                    "\nSet to 0 to deactivate.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // ORCA: minimum non-zero part cooling fan speed.
    def = this->add("part_cooling_fan_min_pwm", coInt);
    def->label = L("Minimum non-zero part cooling fan speed");
    def->tooltip = L("Some part-cooling fans cannot start spinning when commanded below a certain PWM duty cycle. "
                     "When set above 0, any non-zero part-cooling fan command will be raised to at least this percentage "
                     "so the fan reliably starts. A fan command of 0 (fan off) is always honoured exactly. "
                     "This clamp is applied after every other fan calculation (first-layer ramp, layer-time interpolation, "
                     "overhang/bridge/support-interface/ironing overrides), so scaling still operates within the range "
                     "[this value, 100%]."
                     "\nIf your firmware already disables the fan below a threshold (for example Klipper's "
                     "[fan] off_below: 0.10 shuts the fan off whenever the commanded duty cycle is below 10%), "
                     "this option and the firmware threshold should ideally be set to the same value. Matching them "
                     "(e.g. off_below: 0.10 in Klipper and 10% here) guarantees the slicer never emits a non-zero "
                     "value that the firmware would silently drop, and the fan never receives a value below the one "
                     "you know it can actually spool at."
                     "\nSet to 0 to deactivate.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    // EdgeSlicer: part fan per tool (Sovol M1D and other Klipper machines whose tools have their own part fans).
    def = this->add("tool_part_fan_name", coStrings);
    def->label = L("Part fan name (Klipper)");
    def->tooltip = L("For printers whose tools have their own part cooling fans, controlled by Klipper's SET_FAN_SPEED: "
                     "the name of this tool's fan in the printer's Klipper configuration (for example fan0). "
                     "At every tool change the fan of the tool that takes over is set to the current part cooling "
                     "fan speed, and the other tools' fans are switched off. "
                     "Leave it empty for printers whose firmware handles this itself. Used only with Klipper "
                     "G-code and when at least two different fan names are set.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { "" });


    def = this->add("time_cost", coFloat);
    def->label = L("Time cost");
    def->tooltip = L("The printer cost per hour.");
    def->sidetext = L("money/h");
    def->min     = 0;
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // Orca: may remove this option later
    def =this->add("support_chamber_temp_control",coBool);
    def->label=L("Support control chamber temperature");
    def->tooltip=L("This option is enabled if machine support controlling chamber temperature\nG-code command: M141 S(0-255)");
    def->mode=comDevelop;
    def->set_default_value(new ConfigOptionBool(true));
    def->readonly=false;

    def =this->add("support_air_filtration",coBool);
    def->label=L("Support air filtration");
    def->tooltip=L("Enable this if printer support air filtration\nG-code command: M106 P3 S(0-255)");
    def->mode=comDevelop;
    def->set_default_value(new ConfigOptionBool(true));

    // Orca #14685 / Bambu Studio 02.09.01.70: printer capability flag that switches the accessory UI between
    // air filtration and the cooling filter (the two share one duct, a printer has one or the other).
    def = this->add("support_cooling_filter", coBool);
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("cooling_filter_enabled", coBool);
    def->label = L("Use cooling filter");
    def->tooltip = L("Enable this if the printer supports a cooling filter");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("gcode_flavor", coEnum);
    def->label = L("G-code flavor");
    def->tooltip = L("What kind of G-code the printer is compatible with.");
    def->enum_keys_map = &ConfigOptionEnum<GCodeFlavor>::get_enum_values();
    def->enum_values.push_back("marlin");
    def->enum_values.push_back("klipper");
    def->enum_values.push_back("reprapfirmware");
    def->enum_values.push_back("repetier");
    def->enum_values.push_back("marlin2");
    //def->enum_values.push_back("reprap");
    //def->enum_values.push_back("teacup");
    //def->enum_values.push_back("makerware");
    //def->enum_values.push_back("sailfish");
    //def->enum_values.push_back("mach3");
    //def->enum_values.push_back("machinekit");
    //def->enum_values.push_back("smoothie");
    //def->enum_values.push_back("no-extrusion");
    def->enum_labels.push_back("Marlin(legacy)");
    def->enum_labels.push_back(L("Klipper"));
    def->enum_labels.push_back("RepRapFirmware");
    def->enum_labels.push_back("Repetier");
    def->enum_labels.push_back("Marlin 2");
    //def->enum_labels.push_back("RepRap/Sprinter");
    //def->enum_labels.push_back("Teacup");
    //def->enum_labels.push_back("MakerWare (MakerBot)");
    //def->enum_labels.push_back("Sailfish (MakerBot)");
    //def->enum_labels.push_back("Mach3/LinuxCNC");
    //def->enum_labels.push_back("Machinekit");
    //def->enum_labels.push_back("Smoothie");
    //def->enum_labels.push_back(L("No extrusion"));
    def->mode = comAdvanced;
    def->readonly = false;
    def->set_default_value(new ConfigOptionEnum<GCodeFlavor>(gcfMarlinLegacy));

    def = this->add("gcode_skip_config_block", coBool);
    def->label = L("Skip G-code config block");
    def->tooltip = L("Do not write the CONFIG_BLOCK (slicer configuration key/value pairs) into the G-code file. "
                   "This can help with printers whose firmware crashes when parsing these comment lines "
                   "(e.g. Anycubic go-klipper). Note: the G-code file will no longer contain slicer settings, "
                   "so importing it back into OrcaSlicer will not restore the configuration.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def          = this->add("pellet_modded_printer", coBool);
    def->label   = L("Pellet Modded Printer");
    def->tooltip = L("Enable this option if your printer uses pellets instead of filaments.");
    def->mode    = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_multi_bed_types", coBool);
    def->label = L("Support multi bed types");
    def->tooltip = L("Enable this option if you want to use multiple bed types.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("gcode_label_objects", coBool);
    def->label = L("Label objects");
    def->tooltip = L("Enable this to add comments into the G-code labeling print moves with what object they belong to,"
                   " which is useful for the Octoprint CancelObject plugin. This settings is NOT compatible with "
                   "Single Extruder Multi Material setup and Wipe into Object / Wipe into Infill.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(1));

    def = this->add("exclude_object", coBool);
    def->label = L("Exclude objects");
    def->tooltip = L("Enable this option to add EXCLUDE OBJECT command in G-code.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Orca #16503. EDGE: the default is 0.5 mm, the Douglas-Peucker tolerance PrintInstance::get_convex_hull_2d()
    // always used here (upstream's was 0.1 mm), so existing projects keep writing the same outlines.
    def = this->add("exclude_object_tolerance", coFloat);
    def->label = L("Outline tolerance");
    def->tooltip = L("Maximum deviation of the object outline written to EXCLUDE_OBJECT_DEFINE from the "
                     "original outline. Larger values give fewer points, which helps firmware that stalls "
                     "while parsing G-code with many objects. 0 keeps every point. The points are rounded "
                     "to 0.1 mm either way.");
    def->sidetext = L("mm");
    def->min = 0;
    def->max = 5;
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloat(0.5));

    def = this->add("gcode_comments", coBool);
    def->label = L("Verbose G-code");
    def->tooltip = L("Enable this to get a commented G-code file, with each line explained by a descriptive text. "
                   "If you print from SD card, the additional weight of the file could make your firmware "
                   "slow down.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(0));
    
    //BBS
    def = this->add("infill_combination", coBool);
    def->label = L("Infill combination");
    def->category = L("Strength");
    def->tooltip = L("Automatically Combine sparse infill of several layers to print together to reduce time. Wall is still printed "
                     "with original layer height.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def           = this->add("infill_shift_step", coFloat);
    def->label    = L("Infill shift step");
    def->category = L("Strength");
    def->tooltip  = L("This parameter adds a slight displacement to each layer of infill to create a cross texture.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 10;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.4));

    //Orca
    def           = this->add("sparse_infill_rotate_template", coString);
    def->label    = L("Sparse infill rotation template");
    def->category = L("Strength");
    def->tooltip  = L("Rotate the sparse infill direction per layer using a template of angles. "
                      "Enter comma-separated degrees (e.g., '0,30,60,90'). "
                      "Angles are applied in order by layer and repeat when the list ends. "
                      "Advanced syntax is supported: '+5' rotates +5° every layer; '+5#5' rotates +5° every 5 layers. See the Wiki for details. "
                      "When a template is set, the standard infill direction setting is ignored. "
                      "Note: some infill patterns (e.g., Gyroid) control rotation themselves; use with care.");
    def->sidetext = L("°");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionString(""));

    //Orca
    def           = this->add("solid_infill_rotate_template", coString);
    def->label    = L("Solid infill rotation template");
    def->category = L("Strength");
    def->tooltip  = L("This parameter adds a rotation of solid infill direction to each layer according to the specified template. "
                      "The template is a comma-separated list of angles in degrees, e.g. '0,90'. "
                      "The first angle is applied to the first layer, the second angle to the second layer, and so on. "
                      "If there are more layers than angles, the angles will be repeated. Note that not all solid infill patterns support rotation.");
    def->sidetext = "°";	// degrees, don't need translation
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionString(""));

    def           = this->add("skeleton_infill_density", coPercent);
    def->label    = L("Skeleton infill density");
    def->category = L("Strength");
    def->tooltip  = L("The remaining part of the model contour after removing a certain depth from the surface is called the skeleton. "
                      "This parameter is used to adjust the density of this section. "
                      "When two regions have the same sparse infill settings but different skeleton densities, their skeleton areas will develop overlapping sections. "
                      "Default is as same as infill density.");
    def->sidetext = "%";
    def->min      = 0;
    def->max      = 100;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(25));

    def           = this->add("skin_infill_density", coPercent);
    def->label    = L("Skin infill density");
    def->category = L("Strength");
    def->tooltip  = L("The portion of the model's outer surface within a certain depth range is called the skin. "
                      "This parameter is used to adjust the density of this section. "
                      "When two regions have the same sparse infill settings but different skin densities, this area will not be split into two separate regions. "
                      "Default is as same as infill density.");
    def->sidetext = "%";
    def->min  = 0;
    def->max  = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(25));

    def           = this->add("skin_infill_depth", coFloat);
    def->label    = L("Skin infill depth");
    def->category = L("Strength");
    def->tooltip  = L("The parameter sets the depth of skin.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 100;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.0));

    def           = this->add("infill_lock_depth", coFloat);
    def->label    = L("Infill lock depth");
    def->category = L("Strength");
    def->tooltip  = L("The parameter sets the overlapping depth between the interior and skin.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 100;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def           = this->add("skin_infill_line_width", coFloatOrPercent);
    def->label    = L("Skin line width");
    def->category = L("Strength");
    def->tooltip  = L("Adjust the line width of the selected skin paths.");
    def->sidetext = L("mm");
    def->ratio_over = "nozzle_diameter";
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(100, true));

    def           = this->add("skeleton_infill_line_width", coFloatOrPercent);
    def->label    = L("Skeleton line width");
    def->category = L("Strength");
    def->tooltip  = L("Adjust the line width of the selected skeleton paths.");
    def->sidetext = L("mm");
    def->ratio_over = "nozzle_diameter";
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(100, true));

    // Locked Zag per-band patterns. Key names match BambuStudio's so a Bambu preset or 3MF that
    // carries them imports here unchanged (handle_legacy maps Bambu's "zig-zag" spelling of
    // rectilinear, which this tree does not use). The default is "default" = ipCount = "keep the
    // sparse infill pattern", which is what Locked Zag did before this feature existed, so an
    // existing profile slices byte for byte the same until the user changes one of these.
    // See docs/superpowers/specs/2026-09-10-locked-zag-skin-skeleton.md.
    def           = this->add("locked_skin_infill_pattern", coEnum);
    def->label    = L("Skin infill pattern");
    def->category = L("Strength");
    def->tooltip  = L("Line pattern drawn in the skin band - the shell of sparse infill within "
                      "\"Skin infill depth\" of the model surface. \"Same as sparse infill\" uses the "
                      "sparse infill pattern, so only density and line width tell the two bands apart.");
    def->mode     = comAdvanced;
    // Same sub-pattern menu for both bands. It is deliberately NOT the full sparse_infill_pattern
    // list: a sub-filler is built by Fill::new_from_type() inside FillLockedZag and only inherits
    // the state FillLockedZag itself carries, so the three patterns that need per-object state
    // built elsewhere in the pipeline are excluded:
    //   * adaptivecubic / supportcubic - PrintObject::prepare_adaptive_infill_data() only builds
    //     an octree when a region's own sparse_infill_pattern asks for one, so with lockedzag
    //     selected Fill::adapt_fill_octree is null and FillAdaptive::Filler dereferences it.
    //   * lightning - same story via prepare_lightning_infill_data(); the generator is null.
    //   * lockedzag itself - it would recurse into a second skin/skeleton split.
    // Everything else is stateless given layer_id/z/spacing/angle/bounding_box, which
    // FillLockedZag::copy_fill_data() hands over (concentric additionally gets the print configs).
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("alignedrectilinear");
    def->enum_values.push_back("zigzag");
    def->enum_values.push_back("crosszag");
    def->enum_values.push_back("line");
    def->enum_values.push_back("grid");
    def->enum_values.push_back("triangles");
    def->enum_values.push_back("tri-hexagon");
    def->enum_values.push_back("cubic");
    def->enum_values.push_back("quartercubic");
    def->enum_values.push_back("honeycomb");
    def->enum_values.push_back("3dhoneycomb");
    def->enum_values.push_back("lateral-honeycomb");
    def->enum_values.push_back("lateral-lattice");
    def->enum_values.push_back("crosshatch");
    def->enum_values.push_back("tpmsd");
    def->enum_values.push_back("tpmsfk");
    def->enum_values.push_back("gyroid");
    def->enum_values.push_back("concentric");
    def->enum_values.push_back("hilbertcurve");
    def->enum_values.push_back("archimedeanchords");
    def->enum_values.push_back("octagramspiral");
    def->enum_labels.push_back(L("Same as sparse infill"));
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Aligned Rectilinear"));
    def->enum_labels.push_back(L("Zig Zag"));
    def->enum_labels.push_back(L("Cross Zag"));
    def->enum_labels.push_back(L("Line"));
    def->enum_labels.push_back(L("Grid"));
    def->enum_labels.push_back(L("Triangles"));
    def->enum_labels.push_back(L("Tri-hexagon"));
    def->enum_labels.push_back(L("Cubic"));
    def->enum_labels.push_back(L("Quarter Cubic"));
    def->enum_labels.push_back(L("Honeycomb"));
    def->enum_labels.push_back(L("3D Honeycomb"));
    def->enum_labels.push_back(L("Lateral Honeycomb"));
    def->enum_labels.push_back(L("Lateral Lattice"));
    def->enum_labels.push_back(L("Cross Hatch"));
    def->enum_labels.push_back(L("TPMS-D"));
    def->enum_labels.push_back(L("TPMS-FK"));
    def->enum_labels.push_back(L("Gyroid"));
    def->enum_labels.push_back(L("Concentric"));
    def->enum_labels.push_back(L("Hilbert Curve"));
    def->enum_labels.push_back(L("Archimedean Chords"));
    def->enum_labels.push_back(L("Octagram Spiral"));
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipCount));

    def           = this->add("locked_skeleton_infill_pattern", coEnum);
    def->label    = L("Skeleton infill pattern");
    def->category = L("Strength");
    def->tooltip  = L("Line pattern drawn in the skeleton band - everything deeper inside the model "
                      "than the skin. \"Same as sparse infill\" uses the sparse infill pattern, so only "
                      "density and line width tell the two bands apart.");
    def->mode     = comAdvanced;
    // Same sub-pattern menu for both bands. It is deliberately NOT the full sparse_infill_pattern
    // list: a sub-filler is built by Fill::new_from_type() inside FillLockedZag and only inherits
    // the state FillLockedZag itself carries, so the three patterns that need per-object state
    // built elsewhere in the pipeline are excluded:
    //   * adaptivecubic / supportcubic - PrintObject::prepare_adaptive_infill_data() only builds
    //     an octree when a region's own sparse_infill_pattern asks for one, so with lockedzag
    //     selected Fill::adapt_fill_octree is null and FillAdaptive::Filler dereferences it.
    //   * lightning - same story via prepare_lightning_infill_data(); the generator is null.
    //   * lockedzag itself - it would recurse into a second skin/skeleton split.
    // Everything else is stateless given layer_id/z/spacing/angle/bounding_box, which
    // FillLockedZag::copy_fill_data() hands over (concentric additionally gets the print configs).
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("alignedrectilinear");
    def->enum_values.push_back("zigzag");
    def->enum_values.push_back("crosszag");
    def->enum_values.push_back("line");
    def->enum_values.push_back("grid");
    def->enum_values.push_back("triangles");
    def->enum_values.push_back("tri-hexagon");
    def->enum_values.push_back("cubic");
    def->enum_values.push_back("quartercubic");
    def->enum_values.push_back("honeycomb");
    def->enum_values.push_back("3dhoneycomb");
    def->enum_values.push_back("lateral-honeycomb");
    def->enum_values.push_back("lateral-lattice");
    def->enum_values.push_back("crosshatch");
    def->enum_values.push_back("tpmsd");
    def->enum_values.push_back("tpmsfk");
    def->enum_values.push_back("gyroid");
    def->enum_values.push_back("concentric");
    def->enum_values.push_back("hilbertcurve");
    def->enum_values.push_back("archimedeanchords");
    def->enum_values.push_back("octagramspiral");
    def->enum_labels.push_back(L("Same as sparse infill"));
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Aligned Rectilinear"));
    def->enum_labels.push_back(L("Zig Zag"));
    def->enum_labels.push_back(L("Cross Zag"));
    def->enum_labels.push_back(L("Line"));
    def->enum_labels.push_back(L("Grid"));
    def->enum_labels.push_back(L("Triangles"));
    def->enum_labels.push_back(L("Tri-hexagon"));
    def->enum_labels.push_back(L("Cubic"));
    def->enum_labels.push_back(L("Quarter Cubic"));
    def->enum_labels.push_back(L("Honeycomb"));
    def->enum_labels.push_back(L("3D Honeycomb"));
    def->enum_labels.push_back(L("Lateral Honeycomb"));
    def->enum_labels.push_back(L("Lateral Lattice"));
    def->enum_labels.push_back(L("Cross Hatch"));
    def->enum_labels.push_back(L("TPMS-D"));
    def->enum_labels.push_back(L("TPMS-FK"));
    def->enum_labels.push_back(L("Gyroid"));
    def->enum_labels.push_back(L("Concentric"));
    def->enum_labels.push_back(L("Hilbert Curve"));
    def->enum_labels.push_back(L("Archimedean Chords"));
    def->enum_labels.push_back(L("Octagram Spiral"));
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipCount));

    // Ported from BambuStudio (Layer::set_outlook_range, src/libslic3r/Fill/Fill.cpp) - both trees
    // are AGPL-3.0; re-implemented against this tree's shapes rather than copied.
    def           = this->add("infill_instead_top_bottom_surfaces", coBool);
    def->label    = L("Skin follows the surface");
    def->category = L("Strength");
    def->tooltip  = L("Locked Zag only. Fills the model's top and bottom surfaces with the skin band "
                      "instead of solid infill, so the skin hugs the contour of the model rather than "
                      "sitting in a band of uniform depth below it. Turn off for a plain depth-offset skin.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def           = this->add("symmetric_infill_y_axis", coBool);
    def->label    = L("Symmetric infill Y axis");
    def->category = L("Strength");
    def->tooltip  = L("If the model has two parts that are symmetric about the Y axis,"
                      " and you want these parts to have symmetric textures, please click this option on one of the parts.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def           = this->add("infill_complete_top", coBool);
    def->label    = L("Fill pattern tops");
    def->category = L("Strength");
    def->tooltip  = L("Choose this option if you want to completely fill in the tops of the infill pattern");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Orca: max layer height for combined infill
    def = this->add("infill_combination_max_layer_height", coFloatOrPercent);
    def->label = L("Infill combination - Max layer height");
    def->category = L("Strength");
    def->tooltip = L("Maximum layer height for the combined sparse infill.\n\n"
                     "Set it to 0 or 100% to use the nozzle diameter (for maximum reduction in print time) or a value of ~80% to maximize sparse infill strength.\n\n"
                     "The number of layers over which infill is combined is derived by dividing this value with the layer height and rounded down to the nearest decimal.\n\n"
                     "Use either absolute mm values (eg. 0.32mm for a 0.4mm nozzle) or % values (eg 80%). This value must not be larger "
                     "than the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(100., true));

    def = this->add("sparse_infill_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Infill");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print internal sparse infill.");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("sparse_infill_line_width", coFloatOrPercent);
    def->label = L("Sparse infill");
    def->category = L("Quality");
    def->tooltip = L("Line width of internal sparse infill. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("infill_wall_overlap", coPercent);
    def->label = L("Infill/Wall overlap");
    def->category = L("Strength");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Infill area is enlarged slightly to overlap with wall for better bonding. "
                     "The percentage value is relative to line width of sparse infill. "
                     "Set this value to ~10-15% to minimize potential over extrusion and accumulation of "
                     "material resulting in rough top surfaces.");
    def->sidetext = "%";
    def->ratio_over = "inner_wall_line_width";
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(15));
    
    def = this->add("top_bottom_infill_wall_overlap", coPercent);
    def->label = L("Top/Bottom solid infill/wall overlap");
    def->category = L("Strength");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Top solid infill area is enlarged slightly to overlap with wall for better bonding "
                     "and to minimize the appearance of pinholes where the top infill meets the walls. "
                     "A value of 25-30% is a good starting point, minimizing the appearance of pinholes. "
                     "The percentage value is relative to line width of sparse infill.");
    def->sidetext = "%";
    def->ratio_over = "inner_wall_line_width";
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(25));

    def = this->add("sparse_infill_speed", coFloats);
    def->label = L("Sparse infill");
    def->category = L("Speed");
    def->tooltip = L("Speed of internal sparse infill.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 100 });

    def = this->add("inherits", coString);
    def->label = L("Inherits profile");
    def->tooltip = L("Name of parent profile.");
    def->full_width = true;
    def->height = 5;
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    // The following value is to be stored into the project file (AMF, 3MF, Config ...)
    // and it contains a sum of "inherits" values over the print and filament profiles.
    def = this->add("inherits_group", coStrings);
    def->set_default_value(new ConfigOptionStrings());
    def->cli = ConfigOptionDef::nocli;

    // Ported from BambuStudio (dba0b39d7 + d0d0fab7f). Off by default so the carve order stays
    // byte-identical to what this fork has always produced; on, an overlapping pair of normal
    // parts is resolved by bounding-box volume instead of by position in ModelObject::volumes.
    def = this->add("enable_order_independent_overlap_carving", coBool);
    def->label = L("Order-independent overlap carving");
    def->tooltip = L("When two normal parts of the same object overlap, the smaller part carves the "
                     "larger one, no matter which order the parts appear in the object list. With this "
                     "off the part listed later always carves the one listed earlier, so a small part "
                     "sitting inside a bigger one is erased outright when it happens to be listed first. "
                     "Useful for multi-body STEP imports, where the exporting CAD program decides the "
                     "body order.");
    def->category = L("Quality");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("interface_shells", coBool);
    def->label = L("Interface shells");
    def->tooltip = L("Force the generation of solid shells between adjacent materials/volumes. "
                  "Useful for multi-extruder prints with translucent materials or manual soluble "
                  "support material.");
    def->category = L("Quality");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Paint Depth Stage 1: mmu_segmented_region_max_width stays defined (legacy-
    // parse-only) so old project/preset files still deserialize this key without
    // erroring - see PrintConfigDef::handle_legacy_composite below, which migrates a
    // nonzero stored value into {paint_depth_mode=millimeters, paint_depth_mm=value}
    // (zero, or absent, falls through to paint_depth_mode's default, which is unlimited
    // again since 2026-11-03; it was walls between Paint Depth Stage 1 and then). The
    // segmentation code (MultiMaterialSegmentation.cpp) is wired to the new options
    // directly, not to this one; it is deliberately no longer exposed on the
    // Multimaterial settings page (see Tab.cpp) in favor of paint_depth_mode/
    // paint_depth_walls/paint_depth_mm below.
    def           = this->add("mmu_segmented_region_max_width", coFloat);
    def->label    = L("Maximum width of a segmented region");
    def->tooltip  = L("Maximum width of a segmented region. Zero disables this feature.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def           = this->add("paint_depth_mode", coEnum);
    def->label    = L("Paint depth mode");
    // WAVE B / Option N (.superpowers/sdd/2026-08-31-paint-depth/curved-gap-design.md): the depth
    // is now a THICKNESS MEASURED PERPENDICULAR TO THE PAINTED SURFACE, the same everywhere -
    // vertical walls, curves and flat tops alike - rather than "a lateral distance from the sliced
    // boundary" that thinned to nothing on shallow slopes. The tooltips say so, and name
    // "Limited by distance" as the direct control, because it is the one whose number the user
    // reads back as millimetres of colour.
    def->tooltip  = L("Controls how thick a painted (multi-material/multi-color) claim is before "
                    "the object reverts to its base filament for walls, solid infill and sparse "
                    "infill. The depth is measured perpendicular to the painted surface, so it is "
                    "the same on a vertical wall, on a curve and on a flat top. Without a bound, a "
                    "small dark painted spot can extrude dark filament all the way to the object's "
                    "core, showing through light-colored walls/infill above and around it. "
                    "\"Limited by distance\" sets that thickness directly in millimeters and is the "
                    "control to reach for; \"Limited by walls\" converts a wall count into the same "
                    "millimeter thickness; \"Unlimited\" (the default) does not bound the painted claim, "
                    "so it reaches the object's medial axis and the inside follows the paint.");
    def->enum_keys_map = &ConfigOptionEnum<PaintDepthMode>::get_enum_values();
    def->enum_values.emplace_back("unlimited");
    def->enum_values.emplace_back("walls");
    def->enum_values.emplace_back("millimeters");
    def->enum_labels.emplace_back(L("Unlimited"));
    def->enum_labels.emplace_back(L("Limited by walls"));
    def->enum_labels.emplace_back(L("Limited by distance"));
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    // Default is unlimited (owner decision 2026-11-03; it was walls since Paint Depth Stage 1).
    // On CAD models where a part's filament and the painting disagree, "limited by walls" left
    // the inside in the part filament and confused users. Projects and presets that saved
    // paint_depth_mode explicitly keep their value.
    def->set_default_value(new ConfigOptionEnum<PaintDepthMode>(pdmUnlimited));

    // Image Fill (Phase 2). See PrintConfig.hpp for why these two keys exist and no more.
    def           = this->add("image_fill_params", coString);
    def->label    = L("Image fill");
    def->tooltip  = L("How an image was applied to this part: the image's content hash, the "
                    "projection, the axis, the filaments it was allowed to use and the "
                    "subdivision depth. Written by the Image fill dialog so the settings can be "
                    "recovered when the project is reopened. The paint itself is stored with the "
                    "part's other painting; editing this by hand does not change what is "
                    "printed.");
    def->mode     = comDevelop;
    def->cli      = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString(""));

    def           = this->add("image_fill_detail", coFloat);
    def->label    = L("Image fill detail");
    def->tooltip  = L("The facet size the Image fill dialog starts from, in millimetres. Smaller "
                    "values subdivide the model further, so the picture is not limited by how "
                    "coarsely the part was modelled - at the cost of more triangles. 0 uses the "
                    "dialog's subdivision level as it stands.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def           = this->add("paint_depth_walls", coInt);
    def->label    = L("Paint depth walls");
    // Fix-wave F3: the tooltip described the old `ext_width + (walls-1)*spacing` band, which
    // is no longer the formula (see paint_depth_band_mm, PaintDepth.hpp).
    //
    // WAVE B: the number is UNCHANGED, its promise is not. F3 sized it against Arachne's bead-count
    // windows, and on a vertical wall Arachne does deliver N loops across it - but the user runs
    // the CLASSIC generator, where process_classic tiles the band with two external-width loops
    // plus at most one gap-fill line for anything in the 1.3-1.5mm range regardless of this
    // setting (classic-generator-investigation.md section 2d). Promising "N wall loops" to every
    // user was therefore false for half of them. It is honest as a THICKNESS - "about N wall
    // widths of material" - so that is what it now says, with "Paint depth distance" named as the
    // control that means exactly what it says on either generator.
    def->tooltip  = L("Thickness of a painted claim, expressed as a number of wall widths, when "
                    "\"Paint depth mode\" is \"Limited by walls\". This is converted to about that "
                    "many wall widths of material measured perpendicular to the painted surface: "
                    "one perimeter spacing per wall, plus the inset the wall generator applies "
                    "before laying its outer loop, plus a margin so the thickness does not sit on "
                    "a rounding boundary. It is a thickness, not a promise of a loop count - how "
                    "many loops fit inside it is decided by \"Wall generator\" (the classic "
                    "generator tiles a band with an even number of loops plus a gap-fill line, and "
                    "Arachne will not produce more than twice \"Wall loops\" loops in any region, "
                    "so depth beyond that prints as painted solid/sparse infill). If you want an "
                    "exact thickness in millimeters, use \"Limited by distance\" instead.");
    def->sidetext = L("walls");
    def->min      = 1;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(3));

    def           = this->add("paint_depth_mm", coFloat);
    def->label    = L("Paint depth distance");
    // WAVE B / Option N: this is now the headline control, and it means one thing - how thick the
    // colour is, measured perpendicular to the surface the user painted. Value unchanged at 1.5mm
    // (standing decision: no default VALUES move in this wave); only the meaning is stated
    // correctly. On a flat top the claim is now that thickness deep rather than
    // "top_shell_layers" deep, which is the honest consequence of a constant thickness and costs
    // one tool change per newly-painted layer - see the Wave B report.
    def->tooltip  = L("How thick a painted claim is, measured perpendicular to the painted "
                    "surface, when \"Paint depth mode\" is \"Limited by distance\". The same "
                    "everywhere: a vertical wall gets this much colour measured horizontally, a "
                    "flat top gets it measured vertically, and a slope gets it measured along its "
                    "own normal - so a painted region behaves like a shell of the color rather "
                    "than thinning out on shallow curves. Zero behaves the same as \"Paint depth "
                    "mode\" = \"Unlimited\": no clamp is applied on any layer.");
    def->sidetext = "mm";	// milimeters, don't need translation
    // Fix-wave F4: min stays 0 rather than being raised, because 0 is coherent here - see
    // cut_segmented_layers's fix-wave F1 comment (MultiMaterialSegmentation.cpp): a zero
    // band makes interlocking_cut_width clamp to 0 on every layer regardless of the
    // interlocking depth setting, so the claim is left unbounded on both even and odd
    // layers alike (matching pdmUnlimited's geometry, just without that mode's cheaper
    // early-out at the :2170 gate). Previously (pre-F1) a zero band was incoherent: even
    // layers still clamped to a 0.3mm sliver while odd layers were unbounded.
    def->min      = 0;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.5));

    def           = this->add("paint_infill_override", coBool);
    def->label    = L("Paint sparse infill");
    def->tooltip  = L("If enabled (default), a painted claim's sparse infill is printed in the "
                    "painted filament, matching walls and solid infill. If disabled, a bounded "
                    "painted claim (\"Paint depth mode\" other than \"Unlimited\") keeps its "
                    "sparse infill in the object's base filament - walls and solid infill (which "
                    "can be visible on top surfaces) still print in the painted filament.");
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    // Paint Depth follow-up (item 1, .superpowers/sdd/2026-08-31-paint-depth/interclaim-
    // absorb-report.md "still open" / shell-setting-and-gapfill-report.md, user decision
    // 2026-09-01, default ON): has_bounded_paint_depth() (Print.hpp) has always
    // unconditionally OR'd into interface_shells's effective value at four read sites
    // (PrintObject.cpp's detect_surfaces_type()/discover_vertical_shells(),
    // PerimeterGenerator.cpp x2) to stop color bleeding through Z-boundaries - see
    // Print.hpp's has_bounded_paint_depth() comment. That is also what creates many
    // narrow internal-solid patches at every color boundary layer, which
    // detect_narrow_internal_solid_infill (default true) reroutes to ipConcentricInternal
    // - the "erratic square infill" symptom, costing solid material and time. This option
    // gates that forcing at all four sites; default true is zero behavior change.
    def           = this->add("paint_depth_solid_interfaces", coBool);
    def->label    = L("Paint depth solid interfaces");
    def->tooltip  = L("Print solid shells at colour boundaries inside the object so the base "
                    "colour cannot show through painted areas from above/below. Turning this "
                    "off saves solid material and time but can let the base colour bleed "
                    "through thin painted skins.");
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    // Greyed out (ConfigManipulation.cpp) whenever paint depth is unbounded (paint_depth_
    // mode == unlimited), same condition as paint_infill_override, since it has no effect
    // there either - has_bounded_paint_depth() is false for the whole object in that mode.
    def->set_default_value(new ConfigOptionBool(true));

    def           = this->add("mmu_segmented_region_interlocking_depth", coFloat);
    def->label    = L("Interlocking depth of a segmented region");
    // Fix-wave F5: the old tooltip named mmu_segmented_region_max_width as the gate and as
    // an "ignored if bigger than" bound - neither is true anymore. That key is legacy-parse-
    // only (see its own def comment above); the real gate is "Paint depth mode" (unlimited
    // disables interlocking entirely - see multi_material_segmentation_by_painting's mode
    // gate, MultiMaterialSegmentation.cpp). A depth that reaches or exceeds the paint depth
    // band is not ignored/rejected either: cut_segmented_layers clamps the even-layer cut to
    // max(band - depth, 0), so an over-large depth simply saturates at a full-band cut on
    // even layers rather than erroring or being skipped (see its fix-wave F1 comment).
    // Fix-wave F4: the tooltip now also documents the effective-depth clamp, because a user
    // who types 0.5 here and measures 0.107 in the preview would otherwise have no way to
    // know why. See paint_depth_interlocking_depth_mm (PaintDepth.hpp) for the reasoning.
    //
    // Wave A fix-wave / I-4 (.superpowers/sdd/2026-08-31-paint-depth/wave-a-review.md): the cap
    // is WALLS-MODE ONLY (paint_depth_interlocking_depth_mm), but this sentence stated it
    // unconditionally - false in millimetres mode, where a hand-set notch is honoured verbatim
    // and, set large relative to the configured depth, can reintroduce the same alternating-
    // layer loop-count difference the cap exists to prevent in walls mode.
    def->tooltip  = L("Interlocking depth of a segmented region. Only active when \"Paint depth "
                    "mode\" is not \"Unlimited\". Zero disables this feature. When \"Paint depth "
                    "mode\" is \"Limited by walls\", the effective depth is capped at a quarter "
                    "of one perimeter spacing (about 0.11mm at a 0.45mm line width), because a "
                    "deeper notch would narrow the painted band on alternating layers by more "
                    "than a whole wall loop - so \"Paint depth walls\" would silently deliver one "
                    "wall fewer on every other layer. That cap does not apply when \"Paint depth "
                    "mode\" is \"Limited by distance\": the value there is used exactly as "
                    "entered, and setting it large relative to \"Paint depth distance\" can "
                    "narrow the band on alternating layers enough to cost a loop there too - keep "
                    "it small relative to that depth if you want the same loop count on every "
                    "layer.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    // Paint Depth Stage 1 (spec decision 3): default flipped 0 -> nonzero when depth was
    // bounded by default. Since 2026-11-03 paint_depth_mode defaults to unlimited again, so
    // this value is inactive until the user picks a bounded mode; the default is kept (not
    // reset to 0) so that choosing walls/distance gets the tuned 0.1mm tooth with no extra
    // step. The gate that makes it only active when the depth clamp applies is unchanged.
    //
    // Fix-wave F4 (.superpowers/sdd/2026-08-31-paint-depth/wall-count-investigation.md
    // section 3): that Stage-1 default was 0.3mm - roughly 0.70 * perimeter_spacing, i.e.
    // most of a whole Arachne bead-count window, and 3.6x-5.3x the margin the band had. It
    // dropped the painted region from N wall loops to N-1 on every even-indexed layer
    // (cut_segmented_layers :1164/:1169), producing the 3/2/3/2 alternation the user
    // reported as "clearly only 1-2 walls being used". 0.1mm is a real mechanical tooth
    // that sits inside the band's own count-window margin at stock flows, so it cannot cost
    // a loop; paint_depth_interlocking_depth_mm enforces that bound for any value set here.
    def->set_default_value(new ConfigOptionFloat(0.1));

    def           = this->add("interlocking_beam", coBool);
    def->label    = L("Use beam interlocking");
    def->tooltip  = L("Generate interlocking beam structure at the locations where different filaments touch. This improves the adhesion between filaments, especially models printed in different materials.");
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def           = this->add("interlocking_beam_width", coFloat);
    def->label    = L("Interlocking beam width");
    def->tooltip  = L("The width of the interlocking structure beams.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0.01;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.8));

    def           = this->add("interlocking_orientation", coFloat);
    def->label    = L("Interlocking direction");
    def->tooltip  = L("Orientation of interlock beams.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min      = 0;
    def->max      = 360;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(22.5));

    def           = this->add("interlocking_beam_layer_count", coInt);
    def->label    = L("Interlocking beam layers");
    def->tooltip  = L("The height of the beams of the interlocking structure, measured in number of layers. Less layers is stronger, but more prone to defects.");
    def->min      = 1;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    def           = this->add("interlocking_depth", coInt);
    def->label    = L("Interlocking depth");
    def->tooltip  = L("The distance from the boundary between filaments to generate interlocking structure, measured in cells. Too few cells will result in poor adhesion.");
    def->min      = 1;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    def           = this->add("interlocking_boundary_avoidance", coInt);
    def->label    = L("Interlocking boundary avoidance");
    def->tooltip  = L("The distance from the outside of a model where interlocking structures will not be generated, measured in cells.");
    def->min      = 0;
    def->category = L("Advanced");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    // ORCA: special flag for flow rate calibration
    def           = this->add("calib_flowrate_topinfill_special_order", coBool);
    def->mode     = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("ironing_type", coEnum);
    def->label = L("Ironing Type");
    def->category = L("Quality");
    def->tooltip = L("Ironing is using small flow to print on same height of surface again to make flat surface more smooth. "
                     "This setting controls which layer being ironed");
    def->enum_keys_map = &ConfigOptionEnum<IroningType>::get_enum_values();
    def->enum_values.push_back("no ironing");
    def->enum_values.push_back("top");
    def->enum_values.push_back("topmost");
    def->enum_values.push_back("solid");
    def->enum_labels.push_back(L("No ironing"));
    def->enum_labels.push_back(L("Top surfaces"));
    def->enum_labels.push_back(L("Topmost surface"));
    def->enum_labels.push_back(L("All solid layer"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<IroningType>(IroningType::NoIroning));

    def                = this->add("ironing_pattern", coEnum);
    def->label         = L("Ironing Pattern");
    def->tooltip       = L("The pattern that will be used when ironing.");
    def->category      = L("Quality");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("concentric");
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Concentric"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipRectilinear));
    
    def = this->add("ironing_flow", coPercent);
    def->label = L("Ironing flow");
    def->category = L("Quality");
    def->tooltip = L("The amount of material to extrude during ironing. Relative to flow of normal layer height. "
                     "Too high value results in overextrusion on the surface.");
    def->sidetext = "%";
    def->ratio_over = "layer_height";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(10));

    def = this->add("ironing_spacing", coFloat);
    def->label = L("Ironing line spacing");
    def->category = L("Quality");
    def->tooltip = L("The distance between the lines of ironing.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.1));

    def           = this->add("ironing_inset", coFloat);
    def->label    = L("Ironing inset");
    def->category = L("Quality");
    def->tooltip  = L("The distance to keep from the edges. A value of 0 sets this to half of the nozzle diameter.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0;
    def->max      = 100;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("ironing_speed", coFloats);
    def->label = L("Ironing speed");
    def->category = L("Quality");
    def->tooltip = L("Print speed of ironing lines.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 20 });

    def           = this->add("ironing_angle", coFloat);
    def->label    = L("Ironing angle offset");
    def->category = L("Quality");
    def->tooltip  = L("The angle of ironing lines offset from the top surface.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min      = 0;
    def->max      = 359;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // Orca #11195
    def           = this->add("ironing_angle_fixed", coBool);
    def->label    = L("Fixed ironing angle");
    def->category = L("Quality");
    def->tooltip  = L("Use a fixed absolute angle for ironing.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("zaa_enabled", coBool);
    def->label    = L("Z contouring enabled");
    def->category = L("Quality");
    def->tooltip  = L("Enable Z-layer contouring (aka Z-layer anti-aliasing).");
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("zaa_minimize_perimeter_height", coFloat);
    def->label    = L("Minimize wall height angle");
    def->category = L("Quality");
    def->tooltip  = L("Reduce the height of top-surface perimeters to match the model edge height.\n"
                      "Affects perimeters with a slope less than this angle (degrees).\n"
                      "A reasonable value is 35. Set to 0 to disable.");
    def->sidetext = u8"\u00b0";	// degrees, don't need translation
    def->min      = 0;
    def->max      = 90;
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloat(35));

    def = this->add("zaa_dont_alternate_fill_direction", coBool);
    def->label    = L("Don't alternate fill direction");
    def->category = L("Quality");
    def->tooltip  = L("Disable alternating fill direction when using Z contouring.");
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("zaa_min_z", coFloat);
    def->label    = L("Minimum Z height");
    def->category = L("Quality");
    def->tooltip  = L("Minimum Z-layer height.\n"
                      "Also controls the slicing plane.");
    def->sidetext = L("mm");	// millimeters, CIS languages need translation
    def->min      = 0;
    def->max      = 100;
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloat(0.05));

    def = this->add("zaa_speed_scaling", coBool);
    def->label    = L("Constant flow speed scaling");
    def->category = L("Quality");
    def->tooltip  = L("Keep volumetric flow constant on contoured moves by slowing thin segments.\n"
                      "A contoured bead varies between the minimum Z height and the layer height, so at "
                      "the role's unchanged speed the thin end is starved of material and the Z axis has "
                      "least time exactly where it moves most. This scales the feed rate by "
                      "(local height / layer height), so every contoured segment extrudes at the same "
                      "rate the role would at the nominal layer height. Contoured segments are only ever "
                      "slowed, never sped up beyond the role's speed, and never below 10 mm/s.\n"
                      "At 0.2 mm layers a minimum Z height of 0.08 keeps the slowdown to 2.5x; the 0.05 "
                      "default asks for 4x on the thinnest segments.");
    def->mode     = comAdvanced;   // alongside the other zaa_* keys
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("zaa_max_segment_rate", coFloat);
    def->label    = L("Max contoured segments per second");
    def->category = L("Quality");
    def->tooltip  = L("Upper limit on how many short contoured moves per second Z contouring may send.\n"
                      "Contouring samples the surface every 0.1 mm, and a fast top surface can then ask the "
                      "firmware for thousands of moves a second; a printer whose planner cannot keep up stutters "
                      "and leaves blobs. With a limit, contoured paths drop intermediate samples so that no "
                      "segment is shorter than the feature's speed divided by this rate. The path's own corners "
                      "are always kept; only the added height samples are thinned.\n"
                      "0 = no limit. Klipper and Bambu printers rarely need one; try 300-500 for Marlin.");
    def->sidetext = L("1/s");
    def->min      = 0;
    def->max      = 100000;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // EdgeSlicer: curved (non-planar) top surfaces, experimental. See src/libslic3r/CurvedTops.cpp.
    def = this->add("curved_tops_enabled", coBool);
    def->label    = L("Curved tops (experimental)");
    def->category = L("Quality");
    def->tooltip  = L("EXPERIMENTAL. Print the last top layers of gently curved top surfaces as non-planar layers "
                      "that follow the surface, instead of a staircase of flat layers.\n"
                      "Needs the print head's clearance for the printer. It has been checked by a print on the Elegoo "
                      "Centauri Carbon and the Bambu Lab X1 Carbon. On any other printer, enter the nozzle protrusion in "
                      "Printer settings > Basic information > Head clearance (EdgeSlicer's own estimate is used where it has "
                      "one), then press Slice and accept the risk once for that printer. Without values the top layers stay "
                      "flat and a slicing warning says so.\n"
                      "Only surfaces flatter than the maximum angle are bent. A surface taller than the print "
                      "head's nozzle clearance is curved over its upper part and printed flat below it. "
                      "Supports are allowed as long as they stay out of the print head's way near the curved "
                      "layers. One object, one nozzle only. Watch the first print.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("curved_tops_layers", coInt);
    def->label    = L("Curved top layers");
    def->category = L("Quality");
    def->tooltip  = L("How many layers under a curved top surface are printed following the surface.");
    def->min      = 1;
    def->max      = 6;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(3));

    def = this->add("curved_tops_max_angle", coFloat);
    def->label    = L("Curved tops max angle");
    def->category = L("Quality");
    def->tooltip  = L("Steepest surface slope that is printed curved. It is further limited by the print "
                      "head's clearance for this printer, and never more than 20 degrees are used: a higher "
                      "value acts as 20 (or as the head's limit, if lower), and the slicing summary says so.");
    def->sidetext = u8"°";	// degrees, don't need translation
    def->min      = 1;
    // Up to 60 for the developer override of the 20 degree ceiling (P3); without it 20 is still the most used.
    def->max      = 60;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(15));

    // EdgeSlicer, curved tops P4. 0.4 mm: a third below the deepest nozzle contact printed cleanly so far
    // (0.61 mm, Elegoo Centauri Carbon, PLA, 2026-11-17).
    def = this->add("curved_tops_nozzle_tolerance", coFloat);
    def->label    = L("Nozzle contact tolerance");
    def->category = L("Quality");
    def->tooltip  = L("How deep the hot nozzle (its tip and the cone just above it, nothing else of the print head) may "
                      "pass through material that is already printed while it lays the curved layers. The lowest curved "
                      "layers run below the top of the flat layers beside the curved surface, so the nozzle grazes "
                      "them; in PLA up to about 0.6 mm printed cleanly. Within this tolerance such contact is allowed "
                      "and reported; deeper, or by any other head part (sock, heater block, fan duct), the G-code is "
                      "not exported. 0 = no nozzle contact allowed.\n"
                      "Capped by what has been printed with the printer's print head: never more than the deepest nozzle "
                      "contact its head data records from a clean print (0.61 mm on the Elegoo Centauri Carbon, 0.44 mm on "
                      "the Bambu Lab X1 Carbon), and not applied at all on a print head with no such print recorded. The "
                      "slicing summary says when the value is capped or not applied.");
    def->sidetext = L("mm");
    def->min      = 0;
    def->max      = 1.0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.4));

    def = this->add("curved_tops_pattern", coEnum);
    def->label    = L("Curved tops pattern");
    def->category = L("Quality");
    def->tooltip  = L("How the curved layers are filled inside their wall loop.\n"
                      "Monotonic: straight lines, crossing direction every layer, always laid next to the line before "
                      "in one direction.\n"
                      "Concentric: loops following the outline of the curved surface inward, with variable line "
                      "width in the middle so the centre is neither left open nor over-filled.\n"
                      "Spiral: the same loops joined into one continuous path that runs inward from the wall loop, "
                      "moving from one loop to the next a little at a time: no seam on every loop and no lift between "
                      "loops (a part that splits into several gets one spiral each).\n"
                      "The curved layers make their own paths: one wall loop (outer wall line width) and this fill (top "
                      "surface line width), with their own gap fill. They do not follow the top surface pattern, the wall "
                      "and top wall counts, \"Only one wall on top surfaces\", the wall generator or the gap fill setting, "
                      "and they are not ironed. The flow ratios (print, filament, top surface) apply as usual.");
    def->enum_keys_map = &ConfigOptionEnum<CurvedTopsPattern>::get_enum_values();
    def->enum_values.push_back("monotonic");
    def->enum_values.push_back("concentric");
    def->enum_values.push_back("spiral");
    def->enum_labels.push_back(L("Monotonic"));
    def->enum_labels.push_back(L("Concentric"));
    def->enum_labels.push_back(L("Spiral"));
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<CurvedTopsPattern>(ctpMonotonic));

    // EdgeSlicer, curved tops P3: developer overrides. Shown only in Developer mode (comDevelop) and
    // ignored by the slicer unless Developer mode is on (CurvedTops.hpp, curved_tops_developer_mode()).
    // Every default is today's built-in value, so a key left at its default overrides nothing.
    auto dev_float = [this](const char *key, const char *label, const char *tooltip, const char *sidetext, double min, double max,
                            double value) {
        ConfigOptionDef *d = this->add(key, coFloat);
        d->label           = label;
        d->category        = L("Quality");
        d->tooltip         = tooltip;
        d->sidetext        = sidetext;
        d->min             = min;
        d->max             = max;
        d->mode            = comDevelop;
        d->set_default_value(new ConfigOptionFloat(value));
    };
    auto dev_bool = [this](const char *key, const char *label, const char *tooltip) {
        ConfigOptionDef *d = this->add(key, coBool);
        d->label           = label;
        d->category        = L("Quality");
        d->tooltip         = tooltip;
        d->mode            = comDevelop;
        d->set_default_value(new ConfigOptionBool(false));
    };
    dev_float("curved_tops_dev_angle_ceiling", L("Angle ceiling"),
              L("DEVELOPER OVERRIDE. The steepest slope curved tops ever uses, whatever the head allows (built in: 20). "
                "Curved tops max angle and the head's flank still limit it."),
              u8"°", 1, 60, 20);
    dev_float("curved_tops_dev_head_lowest_part", L("Lowest head part above the tip"),
              L("DEVELOPER OVERRIDE. Height of the lowest print head part (sock, heater block) above the nozzle tip, used "
                "instead of the head data for the allowed rise. 0 = from the head data. Required when the printer has no "
                "head data. The head check still uses the head data."),
              L("mm"), 0, 50, 0);
    dev_float("curved_tops_dev_clearance_margin", L("Clearance margin"),
              L("DEVELOPER OVERRIDE. Taken off the lowest head part for the allowed rise (built in: 0.5 mm)."), L("mm"), 0, 5,
              0.5);
    dev_float("curved_tops_dev_flank_margin", L("Flank margin"),
              L("DEVELOPER OVERRIDE. Taken off the nozzle flank's angle for the head's slope limit (built in: 5 degrees)."),
              u8"°", 0, 30, 5);
    dev_float("curved_tops_dev_land_tolerance", L("Land tolerance"),
              L("DEVELOPER OVERRIDE. Nozzle outline points this close above the tip count as the tip land when the flank's "
                "angle is measured (built in: 0.1 mm)."),
              L("mm"), 0, 1, 0.1);
    dev_float("curved_tops_dev_reach_margin", L("Reach margin"),
              L("DEVELOPER OVERRIDE. Added to the head's reach when supports are checked against the curved layers (built "
                "in: 0.5 mm)."),
              L("mm"), 0, 20, 0.5);
    dev_float("curved_tops_dev_speed_cap", L("Curved move speed cap"),
              L("DEVELOPER OVERRIDE. Fastest curved extrusion (built in: 40 mm/s)."), L("mm/s"), 1, 500, 40);
    dev_float("curved_tops_dev_wipe_speed_cap", L("Curved wipe speed cap"),
              L("DEVELOPER OVERRIDE. Fastest wipe back along a curved line (built in: 40 mm/s)."), L("mm/s"), 1, 500, 40);
    dev_float("curved_tops_dev_safe_lift", L("Travel and exit lift"),
              L("DEVELOPER OVERRIDE. How far above the highest curved point travels in and out of the curved block run "
                "(built in: 1 mm). The travel height must stay within the printable height."),
              L("mm"), 0.2, 20, 1);
    dev_bool("curved_tops_dev_contact_warning_only", L("Head contact is a warning only"),
             L("DEVELOPER OVERRIDE. A head contact found by the head check on a curved print no longer stops the export: it is "
               "reported as a critical warning (count, deepest contact, positions) and the G-code is exported. Do not print "
               "such a file unattended."));
    dev_bool("curved_tops_dev_allow_multiple_objects", L("Allow several objects or copies"),
             L("DEVELOPER OVERRIDE. Curve the top even when the plate holds more than one object or copy."));
    dev_bool("curved_tops_dev_allow_by_object", L("Allow by-object sequence"),
             L("DEVELOPER OVERRIDE. Curve the top even when the plate prints by object."));
    dev_bool("curved_tops_dev_allow_multi_filament", L("Allow several filaments or a prime tower"),
             L("DEVELOPER OVERRIDE. Curve the top even when the plate uses more than one filament or has a prime tower."));
    dev_bool("curved_tops_dev_allow_supports_in_reach", L("Allow supports within the head's reach"),
             L("DEVELOPER OVERRIDE. Curve the top even when supports or side stabilizers reach into the curved layers within "
               "the head's reach."));
    dev_bool("curved_tops_dev_allow_material_beside", L("Allow material beside the surface"),
             L("DEVELOPER OVERRIDE. Material next to the curved surface no longer raises where the curved layers start or "
               "refuses the top: the surface is curved over the whole allowed rise anyway. Without it the lowest curved "
               "layers already pass through the flat material beside the surface by up to the nozzle contact tolerance, so "
               "this only matters beyond that tolerance. They then pass deeper through the walls beside the surface, which "
               "are already printed to full height: expect nozzle contact that the head check reports."));
    dev_bool("curved_tops_dev_allow_z_contouring", L("Allow Z contouring on the same object"),
             L("DEVELOPER OVERRIDE. Curve the top even when Z contouring is on for the object."));
    dev_bool("curved_tops_dev_allow_raft", L("Allow a raft"), L("DEVELOPER OVERRIDE. Curve the top even when the object has a raft."));
    dev_bool("curved_tops_dev_allow_variable_layer_height", L("Allow variable layer height"),
             L("DEVELOPER OVERRIDE. Curve the top even when the object has a variable layer height."));
    dev_bool("curved_tops_dev_allow_tall_skirt", L("Allow a draft shield or a tall skirt"),
             L("DEVELOPER OVERRIDE. Curve the top even with a draft shield or a skirt taller than one layer."));
    dev_bool("curved_tops_dev_allow_unverified_head", L("Allow unverified or missing head data"),
             L("DEVELOPER OVERRIDE. Curve the top on a printer whose head data no curved print has checked, or that has no head "
               "data at all (then set the lowest head part above the tip; the head check cannot run and says so)."));
    dev_bool("curved_tops_dev_nozzle_tolerance_unrecorded", L("Apply the nozzle tolerance without a printed record"),
             L("DEVELOPER OVERRIDE. Apply the nozzle contact tolerance as set, even on a print head whose data records no "
               "nozzle contact print, or above the depth it records. Use it to print the contact test that establishes such a "
               "record."));

    def = this->add("layer_change_gcode", coString);
    def->label = L("Layer change G-code");
    def->tooltip = L("This G-code is inserted at every layer change after the Z lift.");
    def->multiline = true;
    def->full_width = true;
    def->height = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("time_lapse_gcode",coString);
    def->label = L("Timelapse G-code");
    def->multiline = true;
    def->full_width = true;
    def->height =5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("silent_mode", coBool);
    def->label = L("Supports silent mode");
    def->tooltip = L("Whether the machine supports silent mode in which machine use lower acceleration to print.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("emit_machine_limits_to_gcode", coBool);
    def->label = L("Emit limits to G-code");
    def->category = L("Machine limits");
    def->tooltip  = L("If enabled, the machine limits will be emitted to G-code file.\nThis option will be ignored if the G-code flavor is "
                       "set to Klipper.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("machine_pause_gcode", coString);
    def->label = L("Pause G-code");
    def->tooltip = L("This G-code will be used as a code for the pause print. Users can insert pause G-code in the G-code viewer.");
    def->multiline = true;
    def->full_width = true;
    def->height = 12;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("template_custom_gcode", coString);
    def->label = L("Custom G-code");
    def->tooltip = L("This G-code will be used as a custom code.");
    def->multiline = true;
    def->full_width = true;
    def->height = 12;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("small_area_infill_flow_compensation", coBool);
    def->label = L("Small area flow compensation (beta)");
    def->tooltip = L("Enable flow compensation for small infill areas.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("small_area_infill_flow_compensation_model", coStrings);
    def->gui_type = ConfigOptionDef::GUIType::curve;
    def->label = L("Flow Compensation Model");
    def->tooltip = L(
        "Flow Compensation Model, used to adjust the flow for small infill "
        "areas. The model is a curve through points, each a pair of an "
        "extrusion length in mm and a flow correction factor. An extrusion "
        "gets the factor the curve gives for its length. The points are "
        "edited on a graph or in a table in the editor that the button opens.");
    def->mode = comAdvanced;
    def->gui_flags = "serialized";
    // Edited in a dialog, not in a text box. Still marked as multi-line text for
    // scripts/orca_profile_tool.py, which reads this mark from this file.
    def->multiline = true;
    def->set_default_value(new ConfigOptionStrings{"0,0", "\n0.2,0.4444", "\n0.4,0.6145", "\n0.6,0.7059", "\n0.8,0.7619", "\n1.5,0.8571", "\n2,0.8889", "\n3,0.9231", "\n5,0.9520", "\n10,1"});

    def = this->add("has_scarf_joint_seam", coBool);
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    {
        struct AxisDefault {
            std::string         name;
            std::vector<double> max_feedrate;
            std::vector<double> max_acceleration;
            std::vector<double> max_jerk;
        };
        std::vector<AxisDefault> axes {
            // name, max_feedrate,  max_acceleration, max_jerk
            { "x", { 500., 200. }, {  1000., 1000. }, { 10. , 10.  } },
            { "y", { 500., 200. }, {  1000., 1000. }, { 10. , 10.  } },
            { "z", {  12.,  12. }, {   500.,  200. }, {  0.2,  0.4 } },
            { "e", { 120., 120. }, {  5000., 5000. }, {  2.5,  2.5 } }
        };
        for (const AxisDefault &axis : axes) {
            std::string axis_upper = boost::to_upper_copy<std::string>(axis.name);
            // Add the machine feedrate limits for XYZE axes. (M203)
            def = this->add("machine_max_speed_" + axis.name, coFloats);
            def->full_label = (boost::format("Maximum speed %1%") % axis_upper).str();
            (void)L("Maximum speed X");
            (void)L("Maximum speed Y");
            (void)L("Maximum speed Z");
            (void)L("Maximum speed E");
            def->category = L("Machine limits");
            def->readonly = false;
            def->tooltip  = (boost::format("Maximum speed of %1% axis") % axis_upper).str();
            (void)L("Maximum speed of X axis");
            (void)L("Maximum speed of Y axis");
            (void)L("Maximum speed of Z axis");
            (void)L("Maximum speed of E axis");
            def->sidetext = "mm/s";	// milimeters per second, don't need translation
            def->min = 0;
            def->mode = comSimple;
            def->set_default_value(new ConfigOptionFloats(axis.max_feedrate));
            // Add the machine acceleration limits for XYZE axes (M201)
            def = this->add("machine_max_acceleration_" + axis.name, coFloats);
            def->full_label = (boost::format("Maximum acceleration %1%") % axis_upper).str();
            (void)L("Maximum acceleration X");
            (void)L("Maximum acceleration Y");
            (void)L("Maximum acceleration Z");
            (void)L("Maximum acceleration E");
            def->category = L("Machine limits");
            def->readonly = false;
            def->tooltip  = (boost::format("Maximum acceleration of the %1% axis") % axis_upper).str();
            (void)L("Maximum acceleration of the X axis");
            (void)L("Maximum acceleration of the Y axis");
            (void)L("Maximum acceleration of the Z axis");
            (void)L("Maximum acceleration of the E axis");
            def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
            def->min = 0;
            def->mode = comSimple;
            def->set_default_value(new ConfigOptionFloats(axis.max_acceleration));
            // Add the machine jerk limits for XYZE axes (M205)
            def = this->add("machine_max_jerk_" + axis.name, coFloats);
            def->full_label = (boost::format("Maximum jerk %1%") % axis_upper).str();
            (void)L("Maximum jerk X");
            (void)L("Maximum jerk Y");
            (void)L("Maximum jerk Z");
            (void)L("Maximum jerk E");
            def->category = L("Machine limits");
            def->readonly = false;
            def->tooltip  = (boost::format("Maximum jerk of the %1% axis") % axis_upper).str();
            (void)L("Maximum jerk of the X axis");
            (void)L("Maximum jerk of the Y axis");
            (void)L("Maximum jerk of the Z axis");
            (void)L("Maximum jerk of the E axis");
            def->sidetext = "mm/s";	// milimeters per second, don't need translation
            def->min = 0;
            def->mode = comSimple;
            def->set_default_value(new ConfigOptionFloats(axis.max_jerk));
        }
    }
    // M205 J... [mm] machine junction deviation limits
    def = this->add("machine_max_junction_deviation", coFloats);
    def->full_label = L("Maximum Junction Deviation");
    def->category = L("Machine limits");
    def->tooltip = L("Maximum junction deviation (M205 J, only apply if JD > 0 for Marlin Firmware\nIf your Marlin 2 printer uses Classic Jerk set this value to 0.)");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 0.5f; // Orca #11915: Marlin junction deviation tops out well below 0.5 mm
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{0. ,0. });

    // M205 S... [mm/sec]
    def = this->add("machine_min_extruding_rate", coFloats);
    def->full_label = L("Minimum speed for extruding");
    def->category = L("Machine limits");
    def->tooltip = L("Minimum speed for extruding (M205 S)");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{ 0., 0. });

    // M205 T... [mm/sec]
    def = this->add("machine_min_travel_rate", coFloats);
    def->full_label = L("Minimum travel speed");
    def->category = L("Machine limits");
    def->tooltip = L("Minimum travel speed (M205 T)");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{ 0., 0. });

    // Bed-slinger mass model (Bambu Studio, Bambu Lab A2L): the Y axis drives the bed and the part on
    // it with a limited force, so its usable acceleration falls as the printed mass grows. Read by
    // GCode::mass_load_limited_machine_acceleration, which hands the result to layer_change_gcode as
    // curr_y_acceleration_limit (with curr_accumulated_mass and curr_layer_mass). 0 = not modelled:
    // the limit is then just the machine's Y acceleration limit.
    def = this->add("machine_max_force_Y", coFloat);
    def->full_label = L("Maximum force of the Y axis");
    def->category   = L("Machine limits");
    def->tooltip    = L("The allowed maximum output force of Y axis");
    def->sidetext   = "N"; // Newton
    def->min        = 0;
    def->mode       = comDevelop;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("machine_bed_mass_Y", coFloat);
    def->full_label = L("Bed mass of the Y axis");
    def->category   = L("Machine limits");
    def->tooltip    = L("The machine bed mass load of Y axis");
    def->sidetext   = "g"; // gram
    def->min        = 0;
    def->mode       = comDevelop;
    def->set_default_value(new ConfigOptionFloat(0));

    // M204 P... [mm/sec^2]
    def = this->add("machine_max_acceleration_extruding", coFloats);
    def->full_label = L("Maximum acceleration for extruding");
    def->category = L("Machine limits");
    def->tooltip = L("Maximum acceleration for extruding (M204 P)");
    //                 "Marlin (legacy) firmware flavor will use this also "
    //                 "as travel acceleration (M204 T).");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->readonly = false;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats{ 1500., 1250. });


    // M204 R... [mm/sec^2]
    def = this->add("machine_max_acceleration_retracting", coFloats);
    def->full_label = L("Maximum acceleration for retracting");
    def->category = L("Machine limits");
    def->tooltip = L("Maximum acceleration for retracting (M204 R)");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->readonly = false;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats{ 1500., 1250. });

    // M204 T... [mm/sec^2]
    def = this->add("machine_max_acceleration_travel", coFloats);
    def->full_label = L("Maximum acceleration for travel");
    def->category = L("Machine limits");
    def->tooltip = L("Maximum acceleration for travel (M204 T), it only applies to Marlin 2.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min = 0;
    def->readonly = false;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{ 0., 0. });

    // resonance avoidance ported over from qidi slicer
    def          = this->add("resonance_avoidance", coBool);
    def->label   = L("Resonance avoidance");
    def->tooltip = L("By reducing the speed of the outer wall to avoid the resonance zone of the printer, ringing on the surface of the "
                     "model are avoided.\n"
                     "Please turn this option off when testing ringing.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def           = this->add("min_resonance_avoidance_speed", coFloat);
    def->label    = L("Min");
    def->tooltip  = L("Minimum speed of resonance avoidance.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(70));

    def           = this->add("max_resonance_avoidance_speed", coFloat);
    def->label    = L("Max");
    def->tooltip  = L("Maximum speed of resonance avoidance.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(120));

    // Orca: Input Shaping support
    def          = this->add("input_shaping_emit", coBool);
    def->label   = L("Emit input shaping");
    def->tooltip = L("Override firmware input shaping settings.\nIf disabled, firmware settings are used.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def               = this->add("input_shaping_type", coEnum);
    def->label        = L("Input shaper type");
    def->tooltip      = L("Choose the input shaper algorithm.\nDefault uses the firmware default settings.\nDisable turns off input shaping in the firmware.");
    def->enum_keys_map = &ConfigOptionEnum<InputShaperType>::get_enum_values();
    def->enum_values  = {"Default", "MZV", "ZV", "ZVD", "ZVDD", "ZVDDD", "EI", "EI2", "2HUMP_EI", "EI3", "3HUMP_EI", "DAA", "Disable"};
    def->enum_labels  = {L("Default"), L("MZV"), L("ZV"), L("ZVD"), L("ZVDD"), L("ZVDDD"), L("EI"), L("EI2"), L("2HUMP_EI"), L("EI3"), L("3HUMP_EI"), L("DAA"), L("Disable")};
    def->mode         = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InputShaperType>(InputShaperType::Default));

    def           = this->add("input_shaping_freq_x", coFloat);
    def->label    = L("X");
    def->tooltip  = L("Resonant frequency for the X axis input shaper.\nZero will use the firmware frequency.\nTo disable input shaping, use the Disable type.\nRRF: X and Y values are equal.");
    def->sidetext = "Hz";
    def->min      = 0;
    def->max      = 1000;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def           = this->add("input_shaping_freq_y", coFloat);
    def->label    = L("Y");
    def->tooltip  = L("Resonant frequency for the Y axis input shaper.\nZero will use the firmware frequency.\nTo disable input shaping, use the Disable type.");
    def->sidetext = "Hz";
    def->min      = 0;
    def->max      = 1000;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def          = this->add("input_shaping_damp_x", coFloat);
    def->label   = L("X");
    def->tooltip = L("Damping ratio for the X axis input shaper.\nZero will use the firmware damping ratio.\nTo disable input shaping, use the Disable type.\nRRF: X and Y values are equal.");
    def->min     = 0;
    def->max     = 1;
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.1));

    def          = this->add("input_shaping_damp_y", coFloat);
    def->label   = L("Y");
    def->tooltip = L("Damping ratio for the Y axis input shaper.\nZero will use the firmware damping ratio.\nTo disable input shaping, use the Disable type.");
    def->min     = 0;
    def->max     = 1;
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.1));

    def = this->add("fan_max_speed", coFloats);
    def->label = L("Fan speed");
    def->tooltip = L("Part cooling fan speed may be increased when auto cooling is enabled. "
                     "This is the maximum speed for the part cooling fan.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats { 100 });

    def = this->add("max_layer_height", coFloats);
    def->label = L("Max");
    def->tooltip = L("The highest printable layer height for the extruder. "
                     "Used to limit the maximum layer height when enable adaptive layer height.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("max_volumetric_extrusion_rate_slope", coFloats);
    def->label = L("Extrusion rate smoothing");
    def->tooltip = L("This parameter smooths out sudden extrusion rate changes that happen when " 
                     "the printer transitions from printing a high flow (high speed/larger width) "
                     "extrusion to a lower flow (lower speed/smaller width) extrusion and vice versa.\n\n"
                     "It defines the maximum rate by which the extruded volumetric flow in mm³/s can change over time. "
                     "Higher values mean higher extrusion rate changes are allowed, resulting in faster speed transitions.\n\n" 
                     "A value of 0 disables the feature.\n\n"
                     "For a high speed, high flow direct drive printer (like the Bambu lab or Voron) this value is usually not needed. "
                     "However it can provide some marginal benefit in certain cases where feature speeds vary greatly. For example, "
                     "when there are aggressive slowdowns due to overhangs. In these cases a high value of around 300-350 mm³/s² is "
                     "recommended as this allows for just enough smoothing to assist pressure advance achieve a smoother flow transition.\n\n"
                     "For slower printers without pressure advance, the value should be set much lower. "
                     "A value of 10-15 mm³/s² is a good starting point for direct drive extruders and 5-10 mm³/s² for Bowden style.\n\n"
                     "This feature is known as Pressure Equalizer in Prusa slicer.\n\n"
                     "Note: this parameter disables arc fitting.");
    def->sidetext = u8"mm³/s²";	// cubic milimeters per second per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("max_volumetric_extrusion_rate_slope_segment_length", coFloats);
    def->label = L("Smoothing segment length");
    def->tooltip = L("A lower value results in smoother extrusion rate transitions. "
                     "However, this results in a significantly larger G-code file and more instructions for the printer to process.\n\n"
                     "Default value of 3 works well for most cases. If your printer is stuttering, increase this value to reduce the number of adjustments made.\n\n"
                     "Allowed values: 0.5-5");
    def->min = 0.5;
    def->max = 5;
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 3.0 });
    
    def = this->add("extrusion_rate_smoothing_external_perimeter_only", coBools);
    def->label = L("Apply only on external features");
    def->tooltip = L("Applies extrusion rate smoothing only on external perimeters and overhangs. This can help reduce artefacts due to sharp speed transitions on externally visible "
                     "overhangs without impacting the print speed of features that will not be visible to the user.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    // Edge: layer-time speed smoothing (process / Speed tab). Keys are layer_time_speed_*, not Bambu's
    // layer_time_smoothing. Mode A/B speed up long layers; Mode C is optional slowdown.
    // Plan: 09-concept-layer-time-speed-smoothing.md. Inspiration only: BambuStudio#12224.
    def = this->add("layer_time_speed_smoothing", coEnum);
    def->label = L("Layer time speed smoothing");
    def->full_label = L("Layer time speed smoothing");
    def->category = L("Speed");
    def->tooltip = L("Limit how much estimated print time may jump from one layer to the next, which otherwise "
                     "shows up as banding on glossy and high-shrinkage filaments.\n\n"
                     "Off leaves speeds unchanged.\n"
                     "Speed up (exclude outer walls) shortens long layers so they sit inside the neighbour variation "
                     "band, without touching outer-wall feedrates.\n"
                     "Speed up (all) does the same for every extrusion.\n"
                     "Slow down lengthens short layers instead (optional; similar in spirit to Bambu Studio's "
                     "layer-time smoothing, but a separate Edge option).");
    def->enum_keys_map = &ConfigOptionEnum<LayerTimeSpeedSmoothMode>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("speed_up_exclude_outer");
    def->enum_values.push_back("speed_up_all");
    def->enum_values.push_back("slow_down");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Speed up (exclude outer walls)"));
    def->enum_labels.push_back(L("Speed up (all)"));
    def->enum_labels.push_back(L("Slow down"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<LayerTimeSpeedSmoothMode>(ltssmOff));

    def = this->add("layer_time_speed_max_variation", coPercent);
    def->label = L("Max layer time variation");
    def->category = L("Speed");
    def->tooltip = L("Maximum allowed relative change of estimated print time between adjacent layers. "
                     "At 25%, a neighbour may be at most 25% shorter than a layer (the longer layer is at most "
                     "1 / 0.75 times the shorter). Smaller values produce a gentler ramp and cost more time "
                     "(slow down) or more speed-up of the long layers.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(25));

    def = this->add("layer_time_speed_max_speedup", coPercent);
    def->label = L("Max speed-up");
    def->category = L("Speed");
    def->tooltip = L("Cap on how much a single long layer may be sped up (Modes Speed up). "
                     "100% means the layer may print at most twice as fast (time may be halved). "
                     "Short layers are never lengthened.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(100));

    def = this->add("layer_time_speed_max_slowdown", coPercent);
    def->label = L("Max slowdown");
    def->category = L("Speed");
    def->tooltip = L("Cap on how much a single short layer may be slowed down (Slow down mode). "
                     "200% means the layer may take up to three times as long.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(200));

    def = this->add("layer_time_speed_max_time_increase", coPercent);
    def->label = L("Max print time increase");
    def->category = L("Speed");
    def->tooltip = L("Cap on the growth of the summed layer times (Slow down mode). "
                     "If the variation limit would exceed this budget, the allowed variation is relaxed "
                     "until the increase fits.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 500;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(20));

    def = this->add("layer_time_speed_slowdown_scope", coEnum);
    def->label = L("Slowdown scope");
    def->category = L("Speed");
    def->tooltip = L("Which extrusions Slow down mode may stretch. "
                     "Exclude outer walls keeps outer-wall speed and gloss unchanged and only lengthens "
                     "inner walls, infill and other internal extrusions. "
                     "This is an apply-side choice; the time solver itself is extrusion-agnostic.");
    def->enum_keys_map = &ConfigOptionEnum<LayerTimeSlowdownScope>::get_enum_values();
    def->enum_values.push_back("all");
    def->enum_values.push_back("exclude_outer_walls");
    def->enum_labels.push_back(L("All extrusions"));
    def->enum_labels.push_back(L("Exclude outer walls"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<LayerTimeSlowdownScope>(ltssExcludeOuterWalls));

    // Edge: consistent layer time (tests/design_consistent_layer_time.md, PR 2). The G-code stage brings every
    // controlled layer to one target time by retiming inner features only; outer walls keep their speed.
    def = this->add("consistent_layer_time", coBool);
    def->label = L("Consistent layer time");
    def->category = L("Speed");
    def->tooltip = L("Bring every layer to the same print time, for glossy and silk filaments whose sheen changes "
                     "with layer time. Only inner walls, sparse and internal solid infill and support are sped up "
                     "or slowed down; outer walls are never retimed, and the part fan runs at the one speed the "
                     "filament's fan settings give for the target time. Layers that cannot reach the target are "
                     "left as close as the limits allow and reported in the G-code. Overhang, small perimeter and "
                     "curled perimeter slowdowns still change outer-wall speed by geometry. While this is on, "
                     "layer time speed smoothing is ignored. With more than one filament, or when printing by object, "
                     "speeds are not evened out: layers shorter than the target only wait (\"Wait for the rest\"). "
                     "Not in spiral vase mode. Recommended with the inner/outer wall order.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("consistent_layer_time_target", coFloat);
    def->label = L("Target layer time");
    def->category = L("Speed");
    def->tooltip = L("The print time every layer is brought to. It is raised to the longest minimum layer time "
                     "(\"Slow printing down for better layer cooling\") of the filaments in use. 0 = automatic: the "
                     "shortest time that the share of layers set in \"Automatic target covers\" can reach, within "
                     "\"Max print time increase\". Not in Low RAM mode, which refuses the automatic target (the mode "
                     "then does nothing). With more than one filament, or when printing by object, 0 uses the longest "
                     "minimum layer time of the filaments.");
    def->sidetext = "s";
    def->min = 0;
    def->max = 600;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // Edge: consistent layer time PR 7 (design 6.1, 6.3, D4, D6): the automatic target and its time budget.
    def = this->add("consistent_layer_time_auto_percentile", coPercent);
    def->label = L("Automatic target covers");
    def->category = L("Speed");
    def->tooltip = L("With an automatic target (target layer time 0): the share of the layers the target is chosen for. "
                     "The target is the shortest time this share of the layers can reach with their inner features at the "
                     "fastest the speed-up allows; the remaining, longer layers (usually a wide base) are left as they are. "
                     "100% brings every layer into the band, which can make the target as long as the longest layer.");
    def->sidetext = "%";
    def->min = 50;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(90));

    def = this->add("consistent_layer_time_max_time_increase", coPercent);
    def->label = L("Max print time increase");
    def->category = L("Speed");
    def->tooltip = L("With an automatic target: when one target for every layer would add more than this share of the "
                     "print time (against the same print with consistent layer time off), the target follows the layers "
                     "instead, changing by at most 2% from one layer to the next, so the sheen changes as a slow gradient "
                     "rather than a band. A notice says so. Raise it to keep one target. A manual target has no limit.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(100));

    def = this->add("consistent_layer_time_tolerance", coFloat);
    def->label = L("Tolerance");
    def->category = L("Speed");
    def->tooltip = L("A layer within this many seconds of the target is left as it is.");
    def->sidetext = "s";
    def->min = 0.5;
    def->max = 30;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2));

    def = this->add("consistent_layer_time_start_layer", coInt);
    def->label = L("Start at layer");
    def->category = L("Speed");
    def->tooltip = L("The first layer brought to the target time (the first layer is 1). Set it above the solid "
                     "bottom layers and any wide base, which usually cannot be made fast enough.");
    def->min = 2;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    def = this->add("consistent_layer_time_max_speedup", coPercent);
    def->label = L("Max inner speed-up");
    def->category = L("Speed");
    def->tooltip = L("How much faster inner walls, infill and support may print on a layer longer than the target. "
                     "50% means up to 1.5 times their speed, never above the filament's maximum volumetric speed.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 300;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(50));

    def = this->add("consistent_layer_time_max_slowdown", coPercent);
    def->label = L("Max inner slowdown");
    def->category = L("Speed");
    def->tooltip = L("How much slower inner walls, infill and support may print on a layer shorter than the target. "
                     "100% means down to half their speed, never below the filament's minimum print speed. The wait "
                     "below covers the rest. With the wait off, a layer still shorter than the filament's minimum "
                     "layer time is slowed further, down to the minimum print speed, to keep its cooling.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 500;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(100));

    // Edge: consistent layer time PR 3. A layer still short of the target after the inner-feature slowdown waits
    // for the rest: a park-and-return block (GCode/MinLayerTimePause.hpp), filled in from the solved layer time.
    def = this->add("consistent_layer_time_wait", coEnum);
    def->label = L("Wait for the rest");
    def->category = L("Speed");
    def->tooltip = L("Where a layer still shorter than the target (by more than the tolerance, or under the "
                     "filament's minimum layer time) waits for the time it lacks. The head retracts, lifts, moves "
                     "there, waits with the fan running, then comes back and carries on; the outer wall is not "
                     "changed. Over the prime tower: above the middle of the prime tower, so ooze falls on the "
                     "tower, not the part; without a prime tower it waits away from the print. Away from the "
                     "print: the nearest free bed edge or corner, clear of the objects, the prime tower and "
                     "excluded areas. When printing by object, the head always waits beside the current object. "
                     "Off: no wait; a short layer is slowed down to the filament's minimum layer time where its "
                     "inner features allow it and otherwise stays short. Not after the last layer.");
    def->enum_keys_map = &ConfigOptionEnum<ConsistentLayerTimeWait>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("prime_tower");
    def->enum_values.push_back("away");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Over the prime tower"));
    def->enum_labels.push_back(L("Away from the print"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<ConsistentLayerTimeWait>(cltwPrimeTower));

    def = this->add("consistent_layer_time_wait_retract", coFloat);
    def->label = L("Extra retraction while waiting");
    def->category = L("Speed");
    def->tooltip = L("Filament pulled back on top of the normal retraction once the head has reached the wait "
                     "position, and pushed back there after the wait, before the head returns. Less ooze while "
                     "waiting; the extra is given back over the wait position, not over the part. 0 = the normal "
                     "retraction only. Not with firmware retraction.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // Edge: consistent layer time PR 8 (design 6.4, D12). Opt-in: the only setting of the mode that can change the
    // temperature the outer wall is printed at (design 6.6).
    def = this->add("consistent_layer_time_dip", coInt);
    def->label = L("Cool the nozzle during long waits");
    def->category = L("Speed");
    def->tooltip = L("Lower the nozzle temperature by this much while a layer waits over the prime tower, to reduce "
                     "ooze, and set it back in time to be at the print temperature again when the wait ends. The time "
                     "comes from the printer's Hotend cooling rate and Hotend heating rate; the printer is never told to "
                     "wait for the temperature. Only for waits at least as long as \"Shortest wait to cool for\" and "
                     "long enough to cool down and heat back up, only with the prime tower printed after the wait, and "
                     "never below the filament's lowest recommended nozzle temperature. Not on Bambu Lab printers yet.\n"
                     "Warning: if the heater is slower than the Hotend heating rate says, the wall printed after a long "
                     "wait, the outer wall included, can start cooler than the print temperature. 0 = off.");
    def->sidetext = "°C"; // no translation, as "°C"
    def->min = 0;
    def->max = 80;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("consistent_layer_time_dip_min_wait", coFloat);
    def->label = L("Shortest wait to cool for");
    def->category = L("Speed");
    def->tooltip = L("With \"Cool the nozzle during long waits\": a shorter wait keeps the print temperature.");
    def->sidetext = L("s");
    def->min = 10;
    def->max = 600;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(30));

    // Edge: consistent layer time PR 4. The single-filament time tower: with the mode on, a Bambu-style (Type 1)
    // prime tower is printed on every layer even with one filament, last in each controlled layer; its loops are
    // the time sink the solver paces before it waits.
    def = this->add("consistent_layer_time_tower", coBool);
    def->label = L("Use the prime tower");
    def->category = L("Speed");
    def->tooltip = L("Print a prime tower on every layer, also with a single filament, and spend the time a layer "
                     "lacks there: first by printing the tower's loops more slowly, then by waiting over the tower. "
                     "The tower is printed last in each layer, after any wait, so the head always primes on the "
                     "tower before it returns to the part; the last loop runs at the outer wall's flow rate. Needs "
                     "\"Enable prime tower\" on. On printers with the Orca-style prime tower (Snapmaker U1 and others) the "
                     "wait over the tower is a slow travel above it instead of a standing stop.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("consistent_layer_time_tower_loops", coInt);
    def->label = L("Extra tower loops");
    def->category = L("Speed");
    def->tooltip = L("Loops printed inside the prime tower's wall on every layer of a single-filament print. More "
                     "loops can take up more time without waiting, at the cost of filament. The wall and all loops "
                     "but the last are slowed down as the layer needs; the last loop keeps the outer wall's flow "
                     "rate. Not used on a print with several filaments.");
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    def = this->add("consistent_layer_time_tower_min_speed", coFloat);
    def->label = L("Slowest tower speed");
    def->category = L("Speed");
    def->tooltip = L("The tower's loops are never slowed down below this speed; the wait covers the rest. "
                     "On printers with the Orca-style prime tower the travel of the wait over the tower is no "
                     "faster either.");
    def->sidetext = L("mm/s");
    def->min = 2;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10));

    // Edge: consistent layer time PR 10 (design 6.7, path 1): spend a short layer's missing time on more sparse
    // infill instead of the tower or a wait. Decided per layer at slice time from a prediction of the layer's time.
    def = this->add("consistent_layer_time_infill_lines_max", coInt);
    def->label = L("Up to this many infill lines");
    def->category = L("Speed");
    def->tooltip = L("On layers that print faster than the target layer time, print each sparse infill line as up to "
                     "this many lines side by side, on the same centres as the other layers, so the layer takes "
                     "longer and the tower or the wait has less time to fill. The lines never stack differently "
                     "from layer to layer, but a layer with more infill lines is stronger and heavier. 1 or the "
                     "infill's own \"Fill Multiline\" = off. Needs a target layer time above 0 and one object on "
                     "the plate; works with the Grid, Rectilinear, Aligned Rectilinear, Cubic, Tri-hexagon, Honeycomb, "
                     "Gyroid, TPMS and Cross Hatch patterns.");
    def->min = 1;
    def->max = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("consistent_layer_time_infill_density_max", coPercent);
    def->label = L("Up to this infill density");
    def->category = L("Speed");
    def->tooltip = L("On layers that are still short of the target layer time after the extra infill lines, raise "
                     "the sparse infill density up to this value, by at most 5 percentage points from one layer to "
                     "the next. Only for the Rectilinear and Line patterns without a rotation template, whose lines "
                     "cross the layer below, so a change of density does not break how the lines stack. 0 or the infill's own density = off.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(0));



    def = this->add("fan_min_speed", coFloats);
    def->label = L("Fan speed");
    def->tooltip = L("Minimum speed for part cooling fan.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats { 20 });

    def = this->add("additional_cooling_fan_speed", coInts);
    def->label = L("Fan speed");
    def->tooltip = L("Speed of auxiliary part cooling fan. Auxiliary fan will run at this speed during printing except the first several layers "
                     "which is defined by no cooling layers.\nPlease enable auxiliary_fan in printer settings to use this feature. G-code command: M106 P2 S(0-255)");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInts { 0 });

    def = this->add("min_layer_height", coFloats);
    def->label = L("Min");
    def->tooltip = L("The lowest printable layer height for the extruder. "
                     "Used to limit the minimum layer height when enable adaptive layer height.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0.07 });

    def = this->add("slow_down_min_speed", coFloats);
    def->label = L("Min print speed");
    def->tooltip = L("The minimum print speed to which the printer slows down to maintain the minimum layer time defined above "
                     "when the slowdown for better layer cooling is enabled.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 10. });

    def = this->add("nozzle_diameter", coFloats);
    def->label = L("Nozzle diameter");
    def->tooltip = L("The diameter of nozzle.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->max = 100;
    def->set_default_value(new ConfigOptionFloats { 0.4 });

    def = this->add("notes", coString);
    def->label = L("Configuration notes");
    def->tooltip = L("You can put here your personal notes. This text will be added to the G-code "
                   "header comments.");
    def->multiline = true;
    def->full_width = true;
    def->height = 13;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("host_type", coEnum);
    def->label = L("Host Type");
    def->tooltip = L("EdgeSlicer can upload G-code files to a printer host. This field must contain "
                   "the kind of the host.");
    def->enum_keys_map = &ConfigOptionEnum<PrintHostType>::get_enum_values();
    def->enum_values.push_back("prusalink");
    def->enum_values.push_back("prusaconnect");
    def->enum_values.push_back("octoprint");
    def->enum_values.push_back("duet");
    def->enum_values.push_back("flashair");
    def->enum_values.push_back("astrobox");
    def->enum_values.push_back("repetier");
    def->enum_values.push_back("mks");
    def->enum_values.push_back("esp3d");
    def->enum_values.push_back("crealityprint");
    def->enum_values.push_back("obico");
    def->enum_values.push_back("flashforge");
    def->enum_values.push_back("simplyprint");
    def->enum_values.push_back("elegoolink");
    def->enum_labels.push_back("PrusaLink");
    def->enum_labels.push_back("PrusaConnect");
    def->enum_labels.push_back("Octo/Klipper");
    def->enum_labels.push_back("Duet");
    def->enum_labels.push_back("FlashAir");
    def->enum_labels.push_back("AstroBox");
    def->enum_labels.push_back("Repetier");
    def->enum_labels.push_back("MKS");
    def->enum_labels.push_back("ESP3D");
    def->enum_labels.push_back("CrealityPrint");
    def->enum_labels.push_back("Obico");
    def->enum_labels.push_back("Flashforge");
    def->enum_labels.push_back("SimplyPrint");
    def->enum_labels.push_back("Elegoo Link");
    def->mode = comAdvanced;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionEnum<PrintHostType>(htOctoPrint));
    

    def = this->add("nozzle_volume", coFloat);
    def->label = L("Nozzle volume");
    def->tooltip = L("Volume of nozzle between the cutter and the end of nozzle.");
    def->sidetext = u8"mm³";	// cubic milimeters, don't need translation
    def->mode = comAdvanced;
    def->readonly = false;
    def->set_default_value(new ConfigOptionFloat { 0.0 });


    // Snapmaker: flow-variant support -------------------------------------------------------------
    def = this->add("filament_volume_type", coEnums);
    def->label = L("Filament volume type");
    def->tooltip = L("Flow type of each filament (one entry per filament, e.g. standard / high_flow). "
                     "The GUI writes its filament-to-flow-type mapping here; flow-variant array options "
                     "are read at the index the filament's flow type resolves to in the corresponding "
                     "*_flow_support list.");
    def->enum_keys_map = &ConfigOptionEnum<FilamentVolumeType>::get_enum_values();
    def->enum_values.push_back(FLOW_MODE_STANDARD);
    def->enum_values.push_back(FLOW_MODE_HIGH_FLOW);
    def->enum_labels.push_back(L("Standard"));
    def->enum_labels.push_back(L("High flow"));
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionEnumsGeneric { fvtStandard });

    const ProjectSchemaDefinition& project_schema = ProjectSchemaRegistry::definition();
    def = this->add(project_schema.config_key, coInt);
    def->label = L("Project schema version");
    def->tooltip = L("Version of the project configuration schema stored in the 3MF project.");
    def->min = 1;
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionInt(project_schema.current_version));

    def = this->add("filament_flow_support", coStrings);
    def->label = L("Filament flow support");
    def->tooltip = L("Flow variants this filament preset provides values for. Multi-valued filament "
                     "options are ordered accordingly, the first value belongs to the standard mode.");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionStrings { FLOW_MODE_STANDARD });

    def = this->add("process_flow_support", coStrings);
    def->label = L("Process flow support");
    def->tooltip = L("Flow variants this process preset provides values for. Multi-valued process "
                     "options are ordered accordingly, the first value belongs to the standard mode.");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionStrings { FLOW_MODE_STANDARD });

    def = this->add("printer_flow_support", coStrings);
    def->label = L("Printer flow support");
    def->tooltip = L("Flow variants this printer preset provides values for. Multi-valued printer "
                     "options are ordered accordingly, the first value belongs to the standard mode.");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionStrings { FLOW_MODE_STANDARD });

    def = this->add("filament_grouping_mode", coString);
    def->label = L("Filament grouping mode");
    def->tooltip = L("Slicing mode chosen from the slice-button hover popup: standard keeps every "
                     "filament on standard flow; custom uses the mapping from the custom filament "
                     "grouping dialog.");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionString(FILAMENT_GROUPING_STANDARD));

    def = this->add("filament_flow_step_size", coInts);
    def->label = L("Filament flow step size");
    def->tooltip = L("Segment length (number of declared flow variants) of each filament inside the "
                     "interleaved filament arrays of a composed config. Filament i owns the segment "
                     "starting at the sum of the preceding step sizes. Generated when the full config "
                     "is composed, not part of any preset.");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionInts { 1 });
    // end Snapmaker: flow-variant support -------------------------------------------------------------

    def = this->add("cooling_tube_retraction", coFloat);
    def->label = L("Cooling tube position");
    def->tooltip = L("Distance of the center-point of the cooling tube from the extruder tip.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(91.5));

    def = this->add("cooling_tube_length", coFloat);
    def->label = L("Cooling tube length");
    def->tooltip = L("Length of the cooling tube to limit space for cooling moves inside it.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5.));

    def = this->add("high_current_on_filament_swap", coBool);
    def->label = L("High extruder current on filament swap");
    def->tooltip = L("It may be beneficial to increase the extruder motor current during the filament exchange"
                   " sequence to allow for rapid ramming feed rates and to overcome resistance when loading"
                   " a filament with an ugly shaped tip.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(0));

    def = this->add("parking_pos_retraction", coFloat);
    def->label = L("Filament parking position");
    def->tooltip = L("Distance of the extruder tip from the position where the filament is parked "
                      "when unloaded. This should match the value in printer firmware.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(92.));

    def = this->add("extra_loading_move", coFloat);
    def->label = L("Extra loading distance");
    def->tooltip = L("When set to zero, the distance the filament is moved from parking position during load "
                      "is exactly the same as it was moved back during unload. When positive, it is loaded further, "
                      "if negative, the loading move is shorter than unloading.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(-2.));

    def = this->add("start_end_points", coPoints);
    def->label = L("Start end points");
    def->tooltip  = L("The start and end points which is from cutter area to garbage can.");
    def->mode     = comDevelop;
    def->readonly = true;
    // start and end point is from the change_filament_gcode
    def->set_default_value(new ConfigOptionPoints{Vec2d(30, -3), Vec2d(54, 245)});

    // Bambu Studio 02.09.01.70 PrintConfig.cpp:5272-5289. Replaced our reduce_infill_retraction bool
    // (handle_legacy maps it: 1 -> Enabled, 0 -> Disabled). Our default stays Disabled, the old bool's
    // false (Bambu's is Auto), so profiles that never set it slice as before.
    def = this->add("reduce_infill_retraction_mode", coEnum);
    def->label = L("Reduce infill retraction");
    def->tooltip = L("Controls whether retraction is skipped when traveling within the infill area. "
                     "\"Auto\" enables this optimization for filaments with low metal stickiness (e.g. PLA) "
                     "and disables it for medium/high metal stickiness filaments (e.g. PETG) to avoid oozing artifacts. "
                     "\"Enabled\" always skips retraction in infill areas regardless of filament type. "
                     "\"Disabled\" always retracts normally.");
    def->enum_keys_map = &ConfigOptionEnum<ReduceInfillRetractionMode>::get_enum_values();
    def->enum_values.push_back("Disabled");
    def->enum_values.push_back("Auto");
    def->enum_values.push_back("Enabled");
    def->enum_labels.push_back(L("Disabled"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Enabled"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<ReduceInfillRetractionMode>(rirDisabled));

    def = this->add("ooze_prevention", coBool);
    def->label = L("Enable");
    def->tooltip = L("This option will drop the temperature of the inactive extruders to prevent oozing.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("filename_format", coString);
    def->label = L("Filename format");
    def->tooltip = L("Users can define the project file name when exporting.");
    def->full_width = true;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString("{input_filename_base}_{filament_type[initial_tool]}_{print_time}.gcode"));

    def = this->add("make_overhang_printable", coBool);
    def->label = L("Make overhangs printable");
    def->category = L("Quality");
    def->tooltip = L("Modify the geometry to print overhangs without support material.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("make_overhang_printable_angle", coFloat);
    def->label = L("Make overhangs printable - Maximum angle");
    def->category = L("Quality");
    def->tooltip = L("Maximum angle of overhangs to allow after making more steep overhangs printable."
                     "90° will not change the model at all and allow any overhang, while 0 will "
                     "replace all overhangs with conical material.");
    def->sidetext = "°";	// degrees, don't need translation
    def->mode = comAdvanced;
    def->min = 0.;
    def->max = 90.;
    def->set_default_value(new ConfigOptionFloat(55.));

    def = this->add("make_overhang_printable_hole_size", coFloat);
    def->label = L("Make overhangs printable - Hole area");
    def->category = L("Quality");
    def->tooltip = L("Maximum area of a hole in the base of the model before it's filled by conical material. "
                     "A value of 0 will fill all the holes in the model base.");
    def->sidetext = "mm²";	// square milimeters, don't need translation
    def->mode = comAdvanced;
    def->min = 0.;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("detect_overhang_wall", coBool);
    def->label = L("Detect overhang wall");
    def->category = L("Quality");
    def->tooltip = L("Detect the overhang percentage relative to line width and use different speed to print. "
                     "For 100%% overhang, bridge speed is used.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("unsupported_wall_last", coBool);
    def->label = L("Print unsupported walls last");
    def->category = L("Quality");
    def->tooltip = L("Wall loops that lie entirely in mid air are printed once something can hold them:\n"
                     "they are extruded after the other walls of their island, innermost first, whatever the wall order is\n"
                     "A loop that only the bridges of this layer can anchor waits until those bridges are printed, while a loop running "
                     "alongside a supported wall keeps its place before the infill, which needs it as an anchor.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("wall_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Walls");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print walls.");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(1));

    // Ultra: outer walls can use their own filament; 0 (Default) follows the Walls filament.
    def = this->add("outer_wall_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Outer wall");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print outer walls. \"Default\" uses the Walls filament.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    // Stored per modifier ModelVolume only (right-click > Override paint); NOT in Preset::print_options(),
    // so it never reaches a process preset, and GCode::append_full_config() leaves it out of the
    // CONFIG_BLOCK. No category, so is_improper_category() keeps it out of the "Add settings" menus.
    def = this->add("override_paint", coBool);
    def->label = L("Override paint");
    def->tooltip = L("Inside this modifier its filament replaces painted colour.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));
    def->cli = ConfigOptionDef::nocli;

    def = this->add("inner_wall_line_width", coFloatOrPercent);
    def->label = L("Inner wall");
    def->category = L("Quality");
    def->tooltip = L("Line width of inner wall. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("inner_wall_speed", coFloats);
    def->label = L("Inner wall");
    def->category = L("Speed");
    def->tooltip = L("Speed of inner wall.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->aliases = { "perimeter_feed_rate" };
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 60 });

    def = this->add("wall_loops", coInt);
    def->label = L("Wall loops");
    def->category = L("Strength");
    def->tooltip = L("Number of walls of every layer.");
    def->min = 0;
    def->max = 1000;
    def->set_default_value(new ConfigOptionInt(2));
    
    def = this->add("alternate_extra_wall", coBool);
    def->label = L("Alternate extra wall");
    def->category = L("Strength");
    def->tooltip = L("This setting adds an extra wall to every other layer. This way the infill gets wedged vertically between the walls, resulting in stronger prints.\n\n"
                     "When this option is enabled, the ensure vertical shell thickness option needs to be disabled.\n\n"
                     "Using lightning infill together with this option is not recommended as there is limited infill to anchor the extra perimeters to.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));
    
    def = this->add("post_process", coStrings);
    def->label = L("Post-processing Scripts");
    def->tooltip = L("If you want to process the output G-code through custom scripts, "
                   "just list their absolute paths here. Separate multiple scripts with a semicolon. "
                   "Scripts will be passed the absolute path to the G-code file as the first argument, "
                   "and they can access the EdgeSlicer config settings by reading environment variables.");
    def->gui_flags = "serialized";
    def->multiline = true;
    def->full_width = true;
    def->height = 6;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("plugins", coStrings);
    def->label = L("Plugins Used");
    def->tooltip = L("Plugin capabilities referenced by this preset, stored as name;uuid;capability.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("slicing_pipeline_plugin", coStrings);
    def->label = L("Slicing Pipeline Plugin");
    def->tooltip = L("Python plugins invoked at each slicing pipeline step to read and modify intermediate slicing data, "
                   "including a final G-code post-processing step. Early steps run unsandboxed in-process.");
    def->gui_type = ConfigOptionDef::GUIType::plugin_picker;
    def->plugin_type = "slicing-pipeline";
    def->full_width = true;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings());

    for (const char* key : {"print_plugin_config_overrides", "printer_plugin_config_overrides", "filament_plugin_config_overrides"}) {
        def = this->add(key, coString);
        def->label = L("Capabilities");
        def->tooltip = L("Configuration for the plugin capabilities this preset uses, overriding the global "
                         "Capabilities configuration. Stored as a raw JSON array and edited through the dialog "
                         "behind the button, never typed in directly.");
        def->gui_type = ConfigOptionDef::GUIType::plugin_config;
        def->mode = comAdvanced;
        def->cli = ConfigOptionDef::nocli;
        def->set_default_value(new ConfigOptionString(""));
    }

    def = this->add("mixed_color_layer_height_a", coFloat);
    def->label = L("Dithering cadence height A");
    def->category = L("Others");
    def->tooltip = L("Layer height contribution of component A for dithering virtual filaments. "
                     "Set to 0 to use normal 1-layer A / 1-layer B alternation.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->sidetext = "mm";
    def->min = 0.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("mixed_color_layer_height_b", coFloat);
    def->label = L("Dithering cadence height B");
    def->category = L("Others");
    def->tooltip = L("Layer height contribution of component B for dithering virtual filaments. "
                     "Set to 0 to use normal 1-layer A / 1-layer B alternation.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->sidetext = "mm";
    def->min = 0.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("mixed_filament_gradient_mode", coBool);
    def->label = L("Height-weighted cadence");
    def->category = L("Others");
    def->tooltip = L("Enable height-weighted cadence for mixed filaments. "
                     "Limitation: only one height-weighted mixed color should be present at a given Z plane, "
                     "because independent per-color layer heights are not supported and the resulting layer height applies to the whole plane. "
                     "When disabled, layer-cycle cadence is used.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("mixed_filament_height_lower_bound", coFloat);
    def->label = L("Local-Z lower height bound");
    def->category = L("Others");
    def->tooltip = L("Lower bound used when Local-Z mixed-filament dithering chooses per-color sublayer heights.\n\n"
                     "Smaller values let Local-Z use thinner sublayers for a color when needed.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->sidetext = "mm";
    def->min = 0.01;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.04));

    def = this->add("mixed_filament_height_upper_bound", coFloat);
    def->label = L("Local-Z upper height bound");
    def->category = L("Others");
    def->tooltip = L("Upper bound used when Local-Z mixed-filament dithering chooses per-color sublayer heights.\n\n"
                     "Larger values let Local-Z use thicker sublayers for a color when needed.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->sidetext = "mm";
    def->min = 0.01;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.16));

    def = this->add("mixed_filament_advanced_dithering", coBool);
    def->label = L("Advanced dithering");
    def->category = L("Others");
    def->tooltip = L("Distribute mixed filament layer-cycle cadence using an advanced ordered dithering pattern "
                     "instead of a simple contiguous A-then-B run. This can reduce visible striping for some hues.\n\n"
                     "This is an even more experimental mode and the perceived color may differ from normal dithering "
                     "for the same filament pair and ratio.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("mixed_filament_pointillism_pixel_size", coFloat);
    def->label = L("Pointillisme pixel size");
    def->category = L("Others");
    def->tooltip = L("Length of one pointillisme segment along an extrusion path for same-layer pointillisme mode. "
                     "Set to 0 to use automatic nozzle-based sizing.\n\n"
                     "Warning: Same-layer pointillisme is extremely experimental and may produce unusable results.");
    def->sidetext = "mm";
    def->min = 0.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("mixed_filament_pointillism_line_gap", coFloat);
    def->label = L("Pointillisme line gap");
    def->category = L("Others");
    def->tooltip = L("Optional non-extruded spacing between adjacent pointillisme segments. "
                     "Increase carefully to improve separation and print quality.\n\n"
                     "Warning: Same-layer pointillisme is extremely experimental and may produce unusable results.");
    def->sidetext = "mm";
    def->min = 0.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("mixed_filament_component_bias_enabled", coBool);
    def->label = L("Enable mixed filament bias");
    def->category = L("Others");
    def->tooltip = L("Show and apply the per-row mixed filament Bias control.\n\n"
                     "When enabled, the selected filament in a mixed pair is recessed slightly so the other component becomes more visible.\n\n"
                     "Bias is ignored for grouped wall patterns, same-layer pointillisme, and Local Z dithering.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("mixed_filament_surface_indentation", coFloat);
    def->label = L("Selective Expansion contraction");
    def->category = L("Others");
    def->tooltip = L("XY offset applied to mixed-filament painted regions before region assignment.\n\n"
                     "Positive values contract the mixed zone inward. Negative values expand it outward.\n\n"
                     "This applies to mixed filament usage in layer cadence, height cadence, same-layer pointillisme, and local Z dithering.");
    def->sidetext = "mm";
    def->min = -2.0;
    def->max = 2.0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("mixed_filament_region_collapse", coBool);
    def->label = L("Collapse same-color mixed regions");
    def->category = L("Others");
    def->tooltip = L("Merge ordinary mixed-filament painted regions into a single area when they resolve to the same physical filament on a layer.\n\n"
                     "This improves continuity for adjacent same-color areas.\n\n"
                     "Subdivide Mix Layer disables this behavior, and gradient mixed regions also bypass it because they use the Local-Z pipeline.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("mixed_filament_definitions", coString);
    def->label = L("Mixed filament custom definitions");
    def->tooltip = L("Serialized custom mixed filament rows.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->gui_flags = "serialized";
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("mixed_filament_auto_gradient_choice", coInt);
    def->label = L("Remembered auto-gradient choice");
    def->tooltip = L("Project-specific remembered response to the large auto-gradient confirmation.");
    def->gui_flags = "serialized";
    def->min = -1;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(-1));

    def = this->add("mixed_filament_auto_gradient_physical_count", coInt);
    def->label = L("Remembered auto-gradient physical filament count");
    def->tooltip = L("Physical filament count for which the project-specific auto-gradient response was remembered.");
    def->gui_flags = "serialized";
    def->min = 0;
    def->max = MAXIMUM_FILAMENT_NUMBER;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("dithering_z_step_size", coFloat);
    def->label = L("Dithering Z step size");
    def->category = L("Others");
    def->tooltip = L("Layer height used in Z zones painted with dithering (mixed virtual filaments). "
                     "Set to 0 to keep normal layer height in those zones.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->sidetext = "mm";
    def->min = 0.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("dithering_local_z_mode", coBool);
    def->label = L("Subdivide Mix Layer");
    def->category = L("Material");
    def->tooltip  = L("Enable \"Subdivide Mix Layer\" for mixing areas. Layer height will be subdivided for better color mixing results.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Bambu Studio 2.9.1 (v02.09.01.70 PrintConfig.cpp:6902): same key, default and category, so Bambu Studio
    // process presets and projects carry it over. In Edge it is the process default for mixed rows whose
    // sub-layer method is Auto: one pass per component, each ratio x layer height (MixedSublayer.hpp).
    // Subdivide Mix Layer wins when both are on. design_mixed_color_sublayer.md D1/D3.
    def = this->add("enable_mixed_color_sublayer", coBool);
    def->label = L("Mixed color sublayer");
    def->category = L("Quality");
    def->tooltip = L("Enable mixed color sublayer splitting. When enabled, layers containing mixed color "
                     "filaments will be split into sub-layers to achieve color mixing effects: one pass per "
                     "component filament, each as thick as that filament's share of the layer height.\n\n"
                     "Subdivide Mix Layer takes precedence when both are enabled.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("dithering_local_z_whole_objects", coBool);
    def->label = L("Full domain");
    def->category = L("Others");
    def->tooltip = L("Experimental. Apply Local-Z thinning across whole mixed-color regions instead of limiting the effect strictly to painted mixed masks.\n\n"
                     "Only available when Subdivide Mix Layer is enabled.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("dithering_local_z_infill", coBool);
    def->label = L("Apply subdivision to infill");
    def->category = L("Material");
    def->tooltip = L("Experimental. When Subdivide Mix Layer is enabled, also apply the same subdivision to infill inside mixed-color areas.\n\n"
                     "This is enabled automatically with Subdivide Mix Layer. Turn it off to keep infill on the normal layer height.\n\n"
                     "It can improve internal color mixing, but may add toolchanges and affect infill behavior.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("dithering_local_z_direct_multicolor", coBool);
    def->label = L("Use direct multicolor Local-Z solver");
    def->category = L("Others");
    def->tooltip = L("Experimental. For mixed rows with 3 or more physical filaments, allocate Local-Z sublayers directly across all components with carry-over error between layers instead of collapsing them into pair cadence.\n\n"
                     "This can reduce visible banding in multicolor Local-Z blends at the cost of more toolchanges. It is ignored when explicit Local-Z A/B heights are set.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("dithering_step_painted_zones_only", coBool);
    def->label = L("Use step size in painted zones only");
    def->category = L("Others");
    def->tooltip = L("When enabled, dithering Z step size is applied only where mixed filament is painted. "
                     "Unpainted zones keep their original layer height.\n\n"
                     "Detailed mixed filament setting explanations will be published once the project wiki is available.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));
    
    def = this->add("printer_model", coString);
    def->label = L("Printer type");
    def->tooltip = L("Type of the printer.");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("printer_notes", coString);
    def->label = L("Printer notes");
    def->tooltip = L("You can put your notes regarding the printer here.");
    def->multiline = true;
    def->full_width = true;
    def->height = 13;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());
    
    def = this->add("printer_variant", coString);
    def->label = L("Printer variant");
    //def->tooltip = L("Name of the printer variant. For example, the printer variants may be differentiated by a nozzle diameter.");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("print_settings_id", coString);
    def->set_default_value(new ConfigOptionString());
    //BBS: open this option to command line
    //def->cli = ConfigOptionDef::nocli;

    def = this->add("printer_settings_id", coString);
    def->set_default_value(new ConfigOptionString());
    //BBS: open this option to command line
    //def->cli = ConfigOptionDef::nocli;

    def = this->add("raft_contact_distance", coFloat);
    def->label = L("Raft contact Z distance");
    def->category = L("Support");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->tooltip = L("Z gap between raft and object. "
                    "If Support Top Z Distance is 0, this value is ignored and "
                    "the object is printed in direct contact with the raft (no gap).");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.1));

    def = this->add("raft_expansion", coFloat);
    def->label = L("Raft expansion");
    def->category = L("Support");
    def->tooltip = L("Expand all raft layers in XY plane.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.5));

    def = this->add("raft_first_layer_density", coPercent);
    def->label = L("Initial layer density");
    def->category = L("Support");
    def->tooltip = L("Density of the first raft or support layer.");
    def->sidetext = "%";
    def->min = 10;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(90));

    def = this->add("raft_first_layer_expansion", coFloat);
    def->label = L("Initial layer expansion");
    def->category = L("Support");
    def->tooltip = L("Expand the first raft or support layer to improve bed plate adhesion.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    //BBS: change from 3.0 to 2.0
    def->set_default_value(new ConfigOptionFloat(2.0));

    def = this->add("raft_layers", coInt);
    def->label = L("Raft layers");
    def->category = L("Support");
    def->tooltip = L("Object will be raised by this number of support layers. "
                     "Use this function to avoid warping when printing ABS.");
    def->sidetext = L("layers");
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("resolution", coFloat);
    def->label = L("Resolution");
    def->tooltip = L("The G-code path is generated after simplifying the contour of models to avoid too many points and G-code lines. "
                     "Smaller value means higher resolution and more time to slice.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.01));

    def = this->add("retraction_minimum_travel", coFloats);
    def->label = L("Travel distance threshold");
    def->tooltip = L("Only trigger retraction when the travel distance is longer than this threshold.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 2. });

    def = this->add("retract_before_wipe", coPercents);
    def->label = L("Retract amount before wipe");
    def->tooltip = L("The length of fast retraction before wipe, relative to retraction length.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercents { 100 });

    // Orca:
    def = this->add("retract_after_wipe", coPercents);
    def->label = L("Retract amount after wipe");
    def->tooltip = L("The length of fast retraction after wipe, relative to retraction length.\n"
                     "The value will be clamped by 100% minus the retract amount before the wipe value.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionPercents { 0 });

    def = this->add("retract_when_changing_layer", coBools);
    def->label = L("Retract when change layer");
    def->tooltip = L("Force a retraction when changes layer.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("retraction_length", coFloats);
    def->label = L("Length");
    def->full_label = L("Retraction Length");
    def->tooltip = L("Some amount of material in extruder is pulled back to avoid ooze during long travel. "
                     "Set zero to disable retraction.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats { 0.8 });

    def = this->add("enable_long_retraction_when_cut",coInt);
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInt {0});

    def = this->add("long_retractions_when_cut", coBools);
    def->label = L("Long retraction when cut (beta)");
    def->tooltip = L("Experimental feature: Retracting and cutting off the filament at a longer distance during changes to minimize purge. "
                     "While this reduces flush significantly, it may also raise the risk of nozzle clogs or other printing problems.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBools {false});

    def = this->add("retraction_distances_when_cut",coFloats);
    def->label = L("Retraction distance when cut");
    def->tooltip = L("Experimental feature: Retraction length before cutting off during filament change. "
                     "Set zero to disable the long retraction.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comDevelop;
    // Bambu's cutter takes 10-18 mm, but other vendors ship 0 (no cutter: Anycubic, Creality
    // filament switchers) or more (Creality SPARKX i7 28, K2 30). Accept them rather than abort
    // the slice; 0 means no cut retraction at all (see long_retraction_when_cut_active, GCode.cpp).
    def->min = 0;
    def->max = 100;
    def->set_default_value(new ConfigOptionFloats {18});

    // BBS: per-filament long retraction performed by the firmware when the active extruder changes
    // on a dual-nozzle machine (H2D and friends). Feeds the long_retraction_when_ec /
    // retraction_distance_when_ec placeholders consumed by change_filament_gcode's M620.11 K/R line.
    // Nullable so that a filament preset which does not mention the key stays nil (= feature off)
    // instead of silently inheriting another filament's value.
    def = this->add("long_retractions_when_ec", coBools);
    def->label = L("Long retraction when extruder change");
    def->tooltip = L("Experimental feature: perform a long retraction when the printer switches to the "
                     "other extruder, so the idle filament is parked instead of being fully unloaded.");
    def->mode = comAdvanced;
    def->nullable = true;
    def->set_default_value(new ConfigOptionBoolsNullable {false});

    def = this->add("retraction_distances_when_ec", coFloats);
    def->label = L("Retraction distance when extruder change");
    def->tooltip = L("Experimental feature: retraction length used when the printer switches to the other extruder.");
    def->mode = comAdvanced;
    def->nullable = true;
    def->min = 0;
    def->max = 10;
    def->sidetext = "mm";	// milimeters, don't need translation
    def->set_default_value(new ConfigOptionFloatsNullable {10});

    def = this->add("retract_length_toolchange", coFloats);
    def->label = L("Retraction Length (Toolchange)");
    //def->full_label = L("Retraction Length (Toolchange)");
    def->full_label = "Retraction Length (Toolchange)";
    //def->tooltip = L("When retraction is triggered before changing tool, filament is pulled back "
    //               "by the specified amount (the length is measured on raw filament, before it enters "
    //               "the extruder).");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 10. });

    def = this->add("z_hop", coFloats);
    def->label = L("Z-hop height");
    def->tooltip = L("Whenever the retraction is done, the nozzle is lifted a little to create clearance between nozzle and the print. "
                     "It prevents nozzle from hitting the print when travel move. "
                     "Using spiral lines to lift Z can prevent stringing.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comSimple;
    def->min = 0;
    def->max = 5;
    def->set_default_value(new ConfigOptionFloats { 0.4 });

    def = this->add("z_hop_types", coEnums);
    def->label = L("Z-hop type");
    def->tooltip = L("Type of Z-hop.");
    def->enum_keys_map = &ConfigOptionEnum<ZHopType>::get_enum_values();
    def->enum_values.push_back("Auto Lift");
    def->enum_values.push_back("Normal Lift");
    def->enum_values.push_back("Slope Lift");
    def->enum_values.push_back("Spiral Lift");
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Normal"));
    def->enum_labels.push_back(L("Slope"));
    def->enum_labels.push_back(L("Spiral"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnumsGeneric{ ZHopType::zhtSlope });

    def = this->add("z_hop_when_prime", coBools);
    def->label = L("Z hop when moving to tower");
    def->mode  = comAdvanced;
    def->set_default_value(new ConfigOptionBools{true});

    def = this->add("travel_slope", coFloats);
    def->label = L("Traveling angle");
    def->tooltip = L("Traveling angle for Slope and Spiral Z-hop type. Setting it to 90° results in Normal Lift.");
    def->sidetext = "°";	// degrees, don't need translation
    def->mode = comAdvanced;
    def->min = 1;
    def->max = 90;
    def->set_default_value(new ConfigOptionFloats { 3 });

    def = this->add("retract_lift_above", coFloats);
    def->label = L("Only lift Z above");
    def->tooltip = L("If you set this to a positive value, Z lift will only take place above the specified absolute Z.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->min = 0; // from the earlier, removed registration of this key, which this one overrode otherwise
    def->set_default_value(new ConfigOptionFloats{0.});

    def = this->add("retract_lift_below", coFloats);
    def->label = L("Only lift Z below");
    def->tooltip = L("If you set this to a positive value, Z lift will only take place below the specified absolute Z.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->min = 0; // from the earlier, removed registration of this key, which this one overrode otherwise
    def->set_default_value(new ConfigOptionFloats{0.});

    def = this->add("retract_lift_enforce", coEnums);
    def->label = L("On surfaces");
    def->tooltip = L("Enforce Z-Hop behavior. This setting is impacted by the above settings (Only lift Z above/below).");
    def->enum_keys_map = &ConfigOptionEnum<RetractLiftEnforceType>::get_enum_values();
    def->enum_values.push_back("All Surfaces");
    def->enum_values.push_back("Top Only");
    def->enum_values.push_back("Bottom Only");
    def->enum_values.push_back("Top and Bottom");
    def->enum_labels.push_back(L("All Surfaces"));
    def->enum_labels.push_back(L("Top Only"));
    def->enum_labels.push_back(L("Bottom Only"));
    def->enum_labels.push_back(L("Top and Bottom"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnumsGeneric{RetractLiftEnforceType ::rletAllSurfaces});

    def = this->add("retract_restart_extra", coFloats);
    def->label = L("Extra length on restart");
    def->tooltip = L("When the retraction is compensated after the travel move, the extruder will push "
                  "this additional amount of filament. This setting is rarely needed.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("retract_restart_extra_toolchange", coFloats);
    def->label = L("Extra length on restart");
    def->tooltip = L("When the retraction is compensated after changing tool, the extruder will push "
                  "this additional amount of filament.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("retraction_speed", coFloats);
    def->label = L("Retraction Speed");
    def->full_label = L("Retraction Speed");
    def->tooltip = L("Speed for retracting filament from the nozzle.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 30. });

    def = this->add("deretraction_speed", coFloats);
    def->label = L("De-retraction Speed");
    def->full_label = L("De-retraction Speed");
    def->tooltip = L("Speed for reloading filament into the nozzle. Zero means same speed of retraction.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0. });

    def = this->add("use_firmware_retraction", coBool);
    def->label = L("Use firmware retraction");
    def->tooltip = L("This experimental setting uses G10 and G11 commands to have the firmware "
                   "handle the retraction. This is only supported in recent Marlin.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("bbl_calib_mark_logo", coBool);
    def->label = L("Show auto-calibration marks");
    //def->tooltip = L("");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("disable_m73", coBool);
    def->label = L("Disable set remaining print time");
    def->tooltip = L("Disable generating of the M73: Set remaining print time in the final G-code.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer: the tool a multi-tool printer's start G-code homes Z and probes the bed with. 0 = Auto (the first tool
    // the print uses), N = tool N (one-based, like the filament selectors). The start G-code reads it through the
    // bed_leveling_extruder placeholder; a value above the printer's tool count slices as Auto with a warning.
    def = this->add("bed_leveling_tool", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Bed leveling tool");
    def->tooltip = L("For troubleshooting bed meshes on a multi-tool printer. Auto levels with the first tool the print uses. "
                     "Pick a tool to have that nozzle cleaned, home Z and probe the bed instead; the print then switches to "
                     "its first tool. Only takes effect when the printer's start G-code uses the bed_leveling_extruder "
                     "placeholder (the Snapmaker U1 profiles do).");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    // EdgeSlicer print modes (Sovol M1D: tool 0 is the left nozzle, tools 1-6 the right nozzle's filament slots). The
    // mode and its tool are project settings (s_project_options), like the plate type; the printer says whether it has
    // them. The machine G-code writes each mode's commands through the print_mode_name / print_mode_extruder /
    // print_mode_temperature(_initial_layer) placeholders (GCode.cpp), which follow the effective mode (PrintMode.hpp).
    def = this->add("print_mode_support", coBool);
    def->label = L("Print modes");
    def->tooltip = L("The printer offers the print modes Multi, Single, Copy and Mirror (Sovol M1D). Off: the mode "
                     "settings are ignored and every print is Multi.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("print_mode_copy_exclude_area", coPoints);
    def->label = L("Copy mode exclude area");
    def->tooltip = L("In Copy mode, the bed exclude area: the part of the bed the left nozzle cannot print on because the "
                     "right nozzle prints the copy there. Same format as Bed exclude area.");
    def->mode = comDevelop;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionPoints{ Vec2d(0, 0) });

    def = this->add("print_mode_mirror_exclude_area", coPoints);
    def->label = L("Mirror mode exclude area");
    def->tooltip = L("In Mirror mode, the bed exclude area: the part of the bed the left nozzle cannot print on because the "
                     "right nozzle prints the mirrored copy there. Same format as Bed exclude area.");
    def->mode = comDevelop;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionPoints{ Vec2d(0, 0) });

    def = this->add("print_mode", coEnum);
    def->label = L("Print mode");
    def->tooltip = L("Multi: every filament, with tool changes. Single: one tool prints everything. Copy: the left nozzle "
                     "prints with filament 1 and the right nozzle prints a copy beside it. Mirror: as Copy, the copy "
                     "mirrored. Only on printers that offer print modes.");
    def->enum_keys_map = &ConfigOptionEnum<PrintModeType>::get_enum_values();
    def->enum_values.push_back("multi");
    def->enum_values.push_back("single");
    def->enum_values.push_back("copy");
    def->enum_values.push_back("mirror");
    def->enum_labels.push_back(L("Multi"));
    def->enum_labels.push_back(L("Single"));
    def->enum_labels.push_back(L("Copy"));
    def->enum_labels.push_back(L("Mirror"));
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionEnum<PrintModeType>(pmMulti));

    def = this->add("print_mode_tool", coInt);
    def->label = L("Print mode tool");
    def->tooltip = L("Single: the tool that prints everything (0 = left nozzle). Copy and Mirror: the right nozzle's slot "
                     "that prints the copy (1 or more; 0 means 1).");
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("seam_position", coEnum);
    def->label = L("Seam position");
    def->category = L("Quality");
    def->tooltip = L("The start position to print each part of outer wall. "
                     "Back places the seam toward the back of the bed. "
                     "Aligned front/left/right work like Aligned back, but bias the seam toward the "
                     "front/left/right of the bed instead: hidden and low-visibility points on that "
                     "side of the model are still preferred over an exposed point.");
    def->enum_keys_map = &ConfigOptionEnum<SeamPosition>::get_enum_values();
    // The settings combo box maps the enum's NUMBER straight to the list index (Choice::set_value /
    // get_value in Field.cpp), so this list must follow the SeamPosition order exactly: a value
    // inserted in the middle makes every later one show - and save - as its neighbour.
    // test_config.cpp checks it for every enum option.
    def->enum_values.push_back("nearest");       // spNearest
    def->enum_values.push_back("aligned");       // spAligned
    def->enum_values.push_back("aligned_back");  // spAlignedBack
    def->enum_values.push_back("back");          // spRear
    def->enum_values.push_back("random");        // spRandom
    def->enum_values.push_back("left");          // spLeft
    def->enum_values.push_back("right");         // spRight
    def->enum_values.push_back("aligned_front"); // spAlignedFront
    def->enum_labels.push_back(L("Nearest"));
    def->enum_labels.push_back(L("Aligned"));
    def->enum_labels.push_back(L("Aligned back"));
    def->enum_labels.push_back(L("Back"));
    def->enum_labels.push_back(L("Random"));
    def->enum_labels.push_back(L("Aligned left"));
    def->enum_labels.push_back(L("Aligned right"));
    def->enum_labels.push_back(L("Aligned front"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<SeamPosition>(spAligned));

    def = this->add("staggered_inner_seams", coBool);
    def->label = L("Staggered inner seams");
    def->tooltip = L("This option causes the inner seams to be shifted backwards based on their depth, forming a zigzag pattern.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("seam_prefer_part_joints", coBool);
    def->label = L("Hide seam in part joints");
    def->category = L("Quality");
    def->tooltip = L("For the Aligned seam positions (Aligned, Aligned back, Aligned front, Aligned left and Aligned right): when an object is an "
                     "assembly of parts, or touches another object, put the seam on the line where two parts meet, "
                     "so it hides in the joint instead of on a corner elsewhere. Painted seam enforcers and blockers "
                     "still take priority. Objects made of a single part are not affected.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("seam_gap", coFloatOrPercent);
    def->label = L("Seam gap");
    def->tooltip = L("In order to reduce the visibility of the seam in a closed loop extrusion, the loop is interrupted and shortened by a specified amount.\n"
                     "This amount can be specified in millimeters or as a percentage of the nozzle diameter. The default value for this parameter is 10%.");
    def->sidetext = L("mm or %");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(10,true));

    def = this->add("seam_slope_type", coEnum);
    def->label = L("Scarf joint seam (beta)");
    def->tooltip = L("Use scarf joint to minimize seam visibility and increase seam strength.");
    def->enum_keys_map = &ConfigOptionEnum<SeamScarfType>::get_enum_values();
    def->enum_values.push_back("none");
    def->enum_values.push_back("external");
    def->enum_values.push_back("all");
    def->enum_labels.push_back(L("None"));
    def->enum_labels.push_back(L("Contour"));
    def->enum_labels.push_back(L("Contour and hole"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SeamScarfType>(SeamScarfType::None));

    def = this->add("seam_slope_conditional", coBool);
    def->label = L("Conditional scarf joint");
    def->tooltip = L("Apply scarf joints only to smooth perimeters where traditional seams do not conceal the seams at sharp corners effectively.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("scarf_angle_threshold", coInt);
    def->label = L("Conditional angle threshold");
    def->tooltip = L(
        "This option sets the threshold angle for applying a conditional scarf joint seam.\nIf the maximum angle within the perimeter loop "
        "exceeds this value (indicating the absence of sharp corners), a scarf joint seam will be used. The default value is 155°.");
    def->mode = comAdvanced;
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 180;
    def->set_default_value(new ConfigOptionInt(155));

    def = this->add("scarf_overhang_threshold", coPercent);
    def->label = L("Conditional overhang threshold");
    def->category = L("Quality");
    // xgettext:no-c-format, no-boost-format
    def->tooltip  = L("This option determines the overhang threshold for the application of scarf joint seams. If the unsupported portion "
                       "of the perimeter is less than this threshold, scarf joint seams will be applied. The default threshold is set at 40% "
                       "of the external wall's width. Due to performance considerations, the degree of overhang is estimated.");
    def->sidetext = "%";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(40));

    def = this->add("scarf_joint_speed", coFloatOrPercent);
    def->label = L("Scarf joint speed");
    def->category = L("Quality");
    def->tooltip  = L(
        "This option sets the printing speed for scarf joints. It is recommended to print scarf joints at a slow speed (less than 100 "
         "mm/s). It's also advisable to enable 'Extrusion rate smoothing' if the set speed varies significantly from the speed of the "
         "outer or inner walls. If the speed specified here is higher than the speed of the outer or inner walls, the printer will default "
         "to the slower of the two speeds. When specified as a percentage (e.g., 80%), the speed is calculated based on the respective "
         "outer or inner wall speed. The default value is set to 100%.");
    def->sidetext = L("mm/s or %");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(100, true));

    def = this->add("scarf_joint_flow_ratio", coFloat);
    def->label = L("Scarf joint flow ratio");
    def->tooltip = L("This factor affects the amount of material for scarf joints.");
    def->mode = comDevelop;
    def->max = 2;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("seam_slope_start_height", coFloatOrPercent);
    def->label = L("Scarf start height");
    def->tooltip = L("Start height of the scarf.\n"
                     "This amount can be specified in millimeters or as a percentage of the current layer height. The default value for this parameter is 0.");
    def->sidetext = L("mm or %");
    def->ratio_over = "layer_height";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0, false));

    def = this->add("seam_slope_entire_loop", coBool);
    def->label = L("Scarf around entire wall");
    def->tooltip = L("The scarf extends to the entire length of the wall.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("seam_slope_min_length", coFloat);
    def->label = L("Scarf length");
    def->tooltip = L("Length of the scarf. Setting this parameter to zero effectively disables the scarf.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(20));

    def = this->add("seam_slope_steps", coInt);
    def->label = L("Scarf steps");
    def->tooltip = L("Minimum number of segments of each scarf.");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(10));

    def = this->add("seam_slope_inner_walls", coBool);
    def->label = L("Scarf joint for inner walls");
    def->tooltip = L("Use scarf joint for inner walls as well.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("role_based_wipe_speed", coBool);
    def->label = L("Role base wipe speed");
    def->tooltip = L("The wipe speed is determined by the speed of the current extrusion role. "
                     "e.g. if a wipe action is executed immediately following an outer wall extrusion, the speed of the outer wall extrusion will be utilized for the wipe action.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));
    
    def = this->add("wipe_on_loops", coBool);
    def->label = L("Wipe on loops");
    def->tooltip = L("To minimize the visibility of the seam in a closed loop extrusion, a small inward movement is executed before the extruder leaves the loop.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("wipe_inward", coBool);
    def->label = L("Wipe inward");
    def->category = L("Quality");
    def->tooltip = L("Applies only to external walls, including hole boundaries. Moves the hot nozzle toward the "
                     "inner walls during wiping to reduce reheating of freshly printed plastic and seam marks.\n\n"
                     "Especially useful at layer heights below 0.1 mm, where wipe marks are more visible.\n\n"
                     "Uses the regular wipe where the outer wall has no adjacent inner wall, such as in single-wall "
                     "areas, or if no supported inward path can be found, for example at tight corners or seam gaps.");
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("wipe_inward_distance", coFloatOrPercent);
    def->label = L("Wipe inward distance");
    def->category = L("Quality");
    def->tooltip = L("The distance the wipe path is shifted away from the external perimeter, specified in millimeters "
                     "or as a percentage of the actual outer-wall extrusion width.\n\n"
                     "For example, 50% shifts the path by half of the outer-wall width. The effective offset is limited "
                     "by both the actual outer-wall width and the available spacing to the adjacent wall, so values "
                     "above 100% or an equivalent absolute distance have no additional effect. "
                     "Set to 0 to disable the offset.\n\n"
                     "With Outer/Inner or Inner/Outer/Inner wall order, the offset is limited to 50% of the actual "
                     "outer-wall width because the adjacent inner wall is printed after the outer wall. "
                     "This also applies to equivalent distances specified in millimeters.");
    def->sidetext = L("mm or %");
    def->ratio_over = "outer_wall_line_width";
    def->min = 0;
    def->max = 100;
    def->max_literal = 2; // Orca: G-code generation also clamps literal values to the actual outer-wall width.
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionFloatOrPercent(50, true));

    def = this->add("wipe_before_external_loop", coBool);
    def->label = L("Wipe before external loop");
    def->tooltip = L("To minimize visibility of potential overextrusion at the start of an external perimeter when printing with "
                     "Outer/Inner or Inner/Outer/Inner wall print order, the de-retraction is performed slightly on the inside from the "
                     "start of the external perimeter. That way any potential over extrusion is hidden from the outside surface.\n\n"
                     "This is useful when printing with Outer/Inner or Inner/Outer/Inner wall print order as in these modes it is more likely "
                     "an external perimeter is printed immediately after a de-retraction move.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("retract_after_outer_wall", coBool);
    def->label = L("Retract after outer wall");
    def->category = L("Quality");
    def->tooltip = L("Always retract when the nozzle leaves an outer wall, even if the travel is shorter than the "
                     "travel distance threshold.\n\n"
                     "Without a retraction, a very short travel, for example to gap infill inside a thin wall, can drag "
                     "the end of the outer wall inward and leave a visible dent at the seam.");
    // Orca #16982 turns this on for everyone and hides it (comDevelop). EdgeSlicer keeps it off by default
    // (owner, 2026-11-09), so default G-code is unchanged, and shows it as an advanced option to turn on.
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("wipe_speed", coFloatOrPercent);
    def->label = L("Wipe speed");
    def->tooltip = L("The wipe speed is determined by the speed setting specified in this configuration. "
                     "If the value is expressed as a percentage (e.g. 80%), it will be calculated based on the travel speed setting above. "
                     "The default value for this parameter is 80%.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "travel_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(80,true));

    def = this->add("skirt_distance", coFloat);
    def->label = L("Skirt distance");
    def->tooltip = L("The distance from the skirt to the brim or the object.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 60;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2));

    def = this->add("skirt_start_angle", coFloat);
    def->label = L("Skirt start point");
    def->tooltip = L("Angle from the object center to skirt start point. Zero is the most right position, counter clockwise is positive angle.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = -180;
    def->max = 180;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(-135));

    def = this->add("skirt_height", coInt);
    def->label = L("Skirt height");
    def->tooltip = L("How many layers of skirt. Usually only one layer.");
    def->sidetext = L("layers");
    def->mode = comSimple;
    def->max = 10000;
    def->set_default_value(new ConfigOptionInt(1));
    
    def = this->add("single_loop_draft_shield", coBool);
    def->label = L("Single loop after first layer");
    def->tooltip = L("Limits the skirt/draft shield loops to one wall after the first layer. This is useful, on occasion, to conserve filament but may cause the draft shield/skirt to warp / crack.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("draft_shield", coEnum);
    def->label = L("Draft shield");
    def->tooltip = L("A draft shield is useful to protect an ABS or ASA print from warping and detaching from print bed due to wind draft. "
                     "It is usually needed only with open frame printers, i.e. without an enclosure.\n\n"
                     "Enabled = skirt is as tall as the highest printed object. Otherwise 'Skirt height' is used.\n"
                     "Note: With the draft shield active, the skirt will be printed at skirt distance from the object. "
                     "Therefore, if brims are active it may intersect with them. To avoid this, increase the skirt distance value.\n");
    def->enum_keys_map = &ConfigOptionEnum<DraftShield>::get_enum_values();
    def->enum_values.push_back("disabled");
    def->enum_values.push_back("enabled");
    def->enum_labels.push_back(L("Disabled"));
    def->enum_labels.push_back(L("Enabled"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<DraftShield>(dsDisabled));

    def = this->add("skirt_type", coEnum);
    def->label = L("Skirt type");
    def->full_label = L("Skirt type");
    def->tooltip = L("Combined - single skirt for all objects, Per object - individual object skirt.");
    def->enum_keys_map = &ConfigOptionEnum<SkirtType>::get_enum_values();
    def->enum_values.push_back("combined");
    def->enum_values.push_back("perobject");
    def->enum_labels.push_back(L("Combined"));
    def->enum_labels.push_back(L("Per object"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SkirtType>(stCombined));
    
    def = this->add("skirt_loops", coInt);
    def->label = L("Skirt loops");
    def->full_label = L("Skirt loops");
    def->tooltip = L("Number of loops for the skirt. Zero means disabling skirt.");
    def->min = 0;
    def->max = 10;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("skirt_speed", coFloat);
    def->label = L("Skirt speed");
    def->full_label = L("Skirt speed");
    def->tooltip = L("Speed of skirt, in mm/s. Zero means use default layer extrusion speed.");
    def->min = 0;
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(50.0));

    def = this->add("min_skirt_length", coFloat);
    def->label = L("Skirt minimum extrusion length");
    def->full_label = L("Skirt minimum extrusion length");
    def->tooltip = L("Minimum filament extrusion length in mm when printing the skirt. Zero means this feature is disabled.\n\n"
                     "Using a non-zero value is useful if the printer is set up to print without a prime line.\n"
                     "Final number of loops is not taking into account while arranging or validating objects distance. Increase loop number in such case.");
    def->min = 0;
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("slow_down_layer_time", coFloats);
    def->label = L("Layer time");
    def->tooltip = L("The printing speed in exported G-code will be slowed down when the estimated layer time is "
                     "shorter than this value in order to get better cooling for these layers.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->max = 1000;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloats { 5.0f });

    def = this->add("minimum_sparse_infill_area", coFloat);
    def->label = L("Minimum sparse infill threshold");
    def->category = L("Strength");
    def->tooltip = L("Sparse infill area which is smaller than threshold value is replaced by internal solid infill.");
    def->sidetext = "mm²";	// square milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(15));

    def = this->add("solid_infill_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Solid infill");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print solid infill.");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(1));

    // EdgeSlicer surface filaments: the visible top and bottom skins. 0 (Default) follows the outer wall
    // (outer_wall_filament, or wall_filament when that is 0 too), so the skins match the walls around them.
    // The solid layers under the top skin and above the bottom skin keep solid_infill_filament.
    def = this->add("top_surface_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Top surface");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print the top surface (the topmost skin; ironing on it follows it unless the Ironing filament is set). \"Same as walls\" uses the outer wall filament. "
                     "The solid infill layers under the top surface keep the solid infill filament.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("bottom_surface_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Bottom surface");
    def->category = L("Extruders");
    def->tooltip = L("Filament to print the bottom surface (the bottommost skin, including bottom surfaces bridged over air or "
                     "printed on support). \"Same as walls\" uses the outer wall filament. The solid infill layers above the bottom "
                     "surface keep the solid infill filament.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    // EdgeSlicer: 0 (Default) irons with the filament of the surface being ironed (top / bottom surface filament,
    // solid infill filament for internal solid layers).
    def = this->add("ironing_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Ironing");
    def->category = L("Extruders");
    def->tooltip = L("Filament to iron with. \"Same as the ironed surface\" irons each surface with the filament that printed it: the top "
                     "surface filament on top surfaces, the solid infill filament on other solid layers.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("internal_solid_infill_line_width", coFloatOrPercent);
    def->label = L("Internal solid infill");
    def->category = L("Quality");
    def->tooltip = L("Line width of internal solid infill. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("internal_solid_infill_speed", coFloats);
    def->label = L("Internal solid infill");
    def->category = L("Speed");
    def->tooltip = L("Speed of internal solid infill, not the top and bottom surface.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 100 });

    def = this->add("spiral_mode", coBool);
    def->label = L("Spiral vase");
    def->tooltip = L("Spiralize smooths out the z moves of the outer contour. "
                     "And turns a solid model into a single walled print with solid bottom layers. "
                     "The final generated model has no seam.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("spiral_mode_smooth", coBool);
    def->label = L("Smooth Spiral");
    def->tooltip = L("Smooth Spiral smooths out X and Y moves as well, "
                     "resulting in no visible seam at all, even in the XY directions on walls that are not vertical.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("spiral_mode_max_xy_smoothing", coFloatOrPercent);
    def->label = L("Max XY Smoothing");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Maximum distance to move points in XY to try to achieve a smooth spiral. "
                     "If expressed as a %, it will be computed over nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(200, true));

    def = this->add("spiral_starting_flow_ratio", coFloat);
    def->label = L("Spiral starting flow ratio");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Sets the starting flow ratio while transitioning from the last bottom layer to the spiral. "
                    "Normally the spiral transition scales the flow ratio from 0% to 100% during the first loop "
                    "which can in some cases lead to under extrusion at the start of the spiral.");
    def->min = 0;
    def->max = 1;
    def->set_default_value(new ConfigOptionFloat(0));
    def->mode = comAdvanced;

    def = this->add("spiral_finishing_flow_ratio", coFloat);
    def->label = L("Spiral finishing flow ratio");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Sets the finishing flow ratio while ending the spiral. "
                    "Normally the spiral transition scales the flow ratio from 100% to 0% during the last loop "
                    "which can in some cases lead to under extrusion at the end of the spiral.");
    def->min = 0;
    def->max = 1;
    def->set_default_value(new ConfigOptionFloat(0));
    def->mode = comAdvanced;

    // Bambu Studio 2.8 (set by the BBL machine profiles, not shown in the UI).
    def = this->add("farthest_point_timelapse", coBool);
    def->label = L("Farthest point timelapse");
    def->tooltip = L("When enabled, the timelapse snapshot is taken at the farthest point from camera "
                     "instead of traveling to the wipe tower or excess chute. "
                     "Only effective in instant timelapse mode on non-I3 printers.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("timelapse_type", coEnum);
    def->label = L("Timelapse");
    def->tooltip = L("If smooth or traditional mode is selected, a timelapse video will be generated for each print. "
                     "After each layer is printed, a snapshot is taken with the chamber camera. "
                     "All of these snapshots are composed into a timelapse video when printing completes. "
                     "If smooth mode is selected, the toolhead will move to the excess chute after each layer is printed "
                     "and then take a snapshot. "
                     "Since the melt filament may leak from the nozzle during the process of taking a snapshot, "
                     "prime tower is required for smooth mode to wipe nozzle.");
    def->enum_keys_map = &ConfigOptionEnum<TimelapseType>::get_enum_values();
    def->enum_values.emplace_back("0");
    def->enum_values.emplace_back("1");
    def->enum_labels.emplace_back(L("Traditional"));
    def->enum_labels.emplace_back(L("Smooth"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<TimelapseType>(tlTraditional));

    def = this->add("standby_temperature_delta", coInt);
    def->label = L("Temperature variation");
    // TRN PrintSettings : "Ooze prevention" > "Temperature variation"
    def->tooltip = L("Temperature difference to be applied when an extruder is not active. "
                     "The value is not used when 'idle_temperature' in filament settings "
                     "is set to non-zero value.");
    def->sidetext = u8"∆\u2103";	// delta degrees Celsius, don't need translation
    def->min = -max_temp;
    def->max = max_temp;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(-5));

    def = this->add("preheat_time", coFloat);
    def->label = L("Preheat time");
    def->tooltip = L("To reduce the waiting time after tool change, Orca can preheat the next tool while the current tool is still in use. "
                     "This setting specifies the time in seconds to preheat the next tool. Orca will insert a M104 command to preheat the tool in advance.");
    def->sidetext = "s";	// seconds, don't need translation
    def->min = 0;
    def->max = 120;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(30.0));


    def = this->add("delta_temperature", coInt);
    def->label = L("Preheat delta temperature");
    def->tooltip = L("Allow user to set the Preheat temperature. If target temperature is 220 and Preheat delta temperature is -30, then "
                     "the preheat temperature will be 190");
    def->sidetext = "∆°C";
    def->min     = -50;
    def->max     = 50;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));


    def = this->add("preheat_steps", coInt);
    def->label = L("Preheat steps");
    def->tooltip = L("Insert multiple preheat commands (e.g. M104.1). Only useful for Prusa XL. For other printers, please set it to 1.");
    //def->sidetext = "";
    def->min = 1;
    def->max = 10;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInt(1));


    def = this->add("file_start_gcode", coString);
    def->label = L("File header G-code");
    def->tooltip = L("G-code written at the very top of the output file, before any other content. "
                     "Useful for adding metadata that printer firmware reads from the first lines of the file "
                     "(e.g. estimated print time, filament usage). "
                     "Supports placeholders like {print_time_total_sec}, {print_time_day}, {print_time_hour}, {print_time_minute}, {print_time_sec} and {used_filament_length}.");
    def->multiline = true;
    def->full_width = true;
    def->height = 8;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("machine_start_gcode", coString);
    def->label = L("Start G-code");
    def->tooltip = L("Start G-code when starting the entire print.");
    def->multiline = true;
    def->full_width = true;
    def->height = 12;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString("G28 ; home all axes\nG1 Z5 F5000 ; lift nozzle\n"));

    def = this->add("filament_start_gcode", coStrings);
    def->label = L("Start G-code");
    def->tooltip = L("Start G-code when starting the printing of this filament.");
    def->multiline = true;
    def->full_width = true;
    def->height = 12;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings { " " });

    def = this->add("single_extruder_multi_material", coBool);
    def->label = L("Single Extruder Multi Material");
    def->tooltip = L("Use single nozzle to print multi filament.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("manual_filament_change", coBool);
    def->label = L("Manual Filament Change");
    def->tooltip = L("Enable this option to omit the custom Change filament G-code only at the beginning of the print. "
                    "The tool change command (e.g., T0) will be skipped throughout the entire print. "
                    "This is useful for manual multi-material printing, where we use M600/PAUSE to trigger the manual filament change action.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // U1 multiACE (docs/wiki/U1-multiACE.md, GCode/MultiAcePurge.hpp): ACE_SET_PURGE around each tool change.
    def = this->add("multiace_purge_from_flush_volumes", coBool);
    def->label = L("Send flushing volumes to multiACE");
    def->tooltip = L("For a printer with multiACE: before each tool change that swaps the filament on a head, set multiACE's "
                     "flush length from the flushing volumes (ACE_SET_PURGE LENGTH=..., up to 200 mm), and reset it after "
                     "the change. multiACE uses these lengths only when its own purge matrix setting is on. For multiACE's multi mode "
                     "(slot N of every changer feeds head N); leave it off in head mode. "
                     "Off: multiACE flushes by its own settings.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Orca #12781. Bambu Lab printers always use Type 1 and never show the option; every other
    // printer defaults to Type 2, which is what they sliced with before the option existed.
    def = this->add("wipe_tower_type", coEnum);
    def->label = L("Wipe tower type");
    def->tooltip = L("Choose the wipe tower implementation for multi-material prints. "
                     "Type 1 suits printers that cut the filament and purge the old one into the tower, as Bambu Lab printers do. "
                     "Type 1 purges through your printer's change filament G-code (flush_length); if that G-code doesn't use it, "
                     "only the prime volume is purged and there is no ramming. "
                     "Type 2 suits MMU, ramming and tool-changer setups, and is the safe choice for most printers.");
    def->enum_keys_map = &ConfigOptionEnum<WipeTowerType>::get_enum_values();
    def->enum_values.emplace_back("type1");
    def->enum_values.emplace_back("type2");
    def->enum_labels.emplace_back(L("Type 1"));
    def->enum_labels.emplace_back(L("Type 2"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<WipeTowerType>(WipeTowerType::Type2));

    def = this->add("purge_in_prime_tower", coBool);
    def->label = L("Purge in prime tower");
    def->tooltip = L("Purge remaining filament into prime tower.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("enable_filament_ramming", coBool);
    def->label = L("Enable filament ramming");
    def->tooltip = L("Enable filament ramming");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("tool_change_on_wipe_tower", coBool);
    def->label = L("Tool change on wipe tower");
    def->tooltip = L("Force the toolhead to travel to the wipe tower before issuing the tool change command (Tx). "
                     "Only relevant for multi-extruder (multi-toolhead) printers using a Type 2 wipe tower. "
                     "By default Orca skips the travel on multi-toolhead machines because the firmware handles the head swap, "
                     "which can result in the Tx command being issued above the printed part. "
                     "Enable this option if you want the tool change to always be issued above the wipe tower instead.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Orca #15144.
    def = this->add("wait_for_temp_on_wipe_tower", coBool);
    def->label = L("Wait for temperature on wipe tower");
    def->tooltip = L("Pick up the new tool without waiting for it to reach printing temperature, travel to the wipe "
                     "tower, and wait for the temperature there, right before purging. Ooze from the heat-up lands on "
                     "the tower instead of the model, and the travel overlaps with the heating. "
                     "Only relevant for multi-extruder (multi-toolhead) printers using a Type 2 wipe tower. "
                     "The firmware or tool change macro must not wait for the temperature itself. "
                     "When disabled, the temperature wait is issued right after the tool change command.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer (PrimeIntoModel.hpp). A capability of the printer, set by its profile.
    def = this->add("toolchange_prime_in_model", coBool);
    def->label = L("Prime in the model without a prime tower");
    def->tooltip = L("With the prime tower off, \"Flush into objects' infill\" primes each tool in the infill of its layer, before it "
                     "prints walls. With \"Flush into objects' support\" on as well, it also uses the support. "
                     "Only for tool changers whose tool change G-code waits until the new tool is hot.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("ramming_line_width_ratio", coFloat);
    def->label = L("Ramming line width ratio");
    def->tooltip = L(
        "This is used to decide the line width of wipe tower when ramming, ramming line width = [this ratio] * extruder * 1.25");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.0));

    def = this->add("enable_change_pressure_when_wiping", coBool);
    def->label = L("Enable change pressure advance when wiping");
    def->tooltip = L("If it's set to false, the pressure advance value will not be changed.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("ramming_pressure_advance_value", coFloat);
    def->label = L("Pressure advance value when ramming");
    def->tooltip = L("Set_Pressure_advance [this value] when ramming on wipe tower");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("wipe_tower_no_sparse_layers", coBool);
    def->label = L("No sparse layers (beta)");
    def->tooltip = L("If enabled, the wipe tower will not be printed on layers with no tool changes. "
                    "On layers with a tool change, extruder will travel downward to print the wipe tower, "
                    "so the tower ends up below the model and the toolhead has to reach down to it. "
                    "Layouts where that would collide with an already printed object are rejected. "
                    "Has no effect with smooth timelapse, which needs a tower on every layer. "
                    "\"Prime tower per object\" does not use it either.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Orca #15841.
    def = this->add("wipe_tower_sparse_layers_combination", coBool);
    def->label = L("Combine sparse layers");
    def->tooltip = L("If enabled, consecutive layers on which the prime tower has no filament change are printed as a single "
                     "thicker tower layer instead of one thin layer each, the same way infill combination merges sparse infill. "
                     "The merged layer is printed at the top of the run, at the height of everything it covers.\n\n"
                     "Only whole layers are merged, and never past the maximum layer height of the nozzle printing the tower "
                     "(three quarters of the nozzle diameter when that is left at 0). Two or more layers therefore have to fit "
                     "under that limit before anything changes at all: at a 0.2 mm layer height under a 0.3 mm maximum nothing "
                     "is merged, while at 0.1 mm three layers become one.\n\n"
                     "Unlike \"No sparse layers\" the tower keeps following the model, so the toolhead never has to reach down to it. "
                     "Has no effect with \"No sparse layers\" or smooth timelapse, which needs a tower on every layer.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("single_extruder_multi_material_priming", coBool);
    def->label = L("Prime all printing extruders");
    def->tooltip = L("If enabled, all printing extruders will be primed at the front edge of the print bed at the start of the print.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("toolchange_ordering", coEnum);
    def->label = L("Toolchange ordering");
    def->category = L("Advanced");
    def->tooltip = L(
        "Determines the order of tool changes on each layer.\n"
        "- Default: Starts with the last used extruder to minimize tool changes.\n"
        "- Cyclic: Uses a fixed tool sequence each layer. This sacrifices speed for better surface quality, as the extra toolchanges allow layers more time to cool."
    );
    def->mode = comAdvanced;
    def->enum_keys_map = &ConfigOptionEnum<ToolChangeOrderingType>::get_enum_values();
    def->enum_values.emplace_back("default");
    def->enum_values.emplace_back("cyclic");
    def->enum_labels.emplace_back(L("Default"));
    def->enum_labels.emplace_back(L("Cyclic"));
    def->set_default_value(new ConfigOptionEnum<ToolChangeOrderingType>(ToolChangeOrderingType::Default));

    def = this->add("toolchange_cyclic_order", coString);
    def->label = L("Cyclic order");
    def->category = L("Advanced");
    def->tooltip = L(
        "Custom filament sequence used by the cyclic toolchange ordering, as filament numbers separated by commas (e.g. \"3,2,1,4\").\n"
        "Each layer prints its filaments following this sequence; filaments not listed are printed last, in ascending order.\n"
        "Leave empty to use the customized filament sequence set for the plate (Other layers filament sequence) when one exists, "
        "and to cycle through the filaments in ascending order otherwise."
    );
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("toolchange_cyclic_first_layer", coBool);
    def->label = L("Apply cyclic order to first layer");
    def->category = L("Advanced");
    def->tooltip = L(
        "Applies the cyclic toolchange order to the first layer as well.\n"
        "By default this is disabled, because the first layer is instead ordered for the best bed "
        "adhesion: filaments that print small, fragile first-layer features are printed last, so the "
        "following tool changes and travel moves are less likely to knock those weakly anchored parts "
        "loose. This first-layer order also honors a custom first layer filament sequence when one is set. "
        "The cyclic order's benefit (extra tool changes give each layer more time to cool) does not apply "
        "to the first layer, which is printed slowly and hot for adhesion.\n"
        "Enable this only if you need the exact same tool sequence on every layer, including the first, at "
        "the cost of that adhesion optimization."
    );
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("slice_closing_radius", coFloat);
    def->label = L("Slice gap closing radius");
    def->category = L("Quality");
    def->tooltip = L("Cracks smaller than 2x gap closing radius are being filled during the triangle mesh slicing. "
        "The gap closing operation may reduce the final print resolution, therefore it is advisable to keep the value reasonably low.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.049));

    def = this->add("slicing_mode", coEnum);
    def->label = L("Slicing Mode");
    def->category = L("Other");
    def->tooltip = L("Use \"Even-odd\" for 3DLabPrint airplane models. Use \"Close holes\" to close all holes in the model.");
    def->enum_keys_map = &ConfigOptionEnum<SlicingMode>::get_enum_values();
    def->enum_values.push_back("regular");
    def->enum_values.push_back("even_odd");
    def->enum_values.push_back("close_holes");
    def->enum_labels.push_back(L("Regular"));
    def->enum_labels.push_back(L("Even-odd"));
    def->enum_labels.push_back(L("Close holes"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SlicingMode>(SlicingMode::Regular));

    def = this->add("z_offset", coFloat);
    def->label = L("Z offset");
    def->tooltip = L("This value will be added (or subtracted) from all the Z coordinates "
                   "in the output G-code. It is used to compensate for bad Z endstop position: "
                   "for example, if your endstop zero actually leaves the nozzle 0.3mm far "
                   "from the print bed, set this to -0.3 (or fix your endstop).");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));
    
    def = this->add("enable_support", coBool);
    //BBS: remove material behind support
    def->label = L("Enable support");
    def->category = L("Support");
    def->tooltip = L("Enable support generation.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_type", coEnum);
    def->label = L("Type");
    def->category = L("Support");
    def->tooltip = L("Normal (auto) and Tree (auto) are used to generate support automatically. "
                     "If Normal (manual) or Tree (manual) is selected, only support enforcers are generated.");
    def->enum_keys_map = &ConfigOptionEnum<SupportType>::get_enum_values();
    def->enum_values.push_back("normal(auto)");
    def->enum_values.push_back("tree(auto)");
    def->enum_values.push_back("normal(manual)");
    def->enum_values.push_back("tree(manual)");
    def->enum_labels.push_back(L("Normal (auto)"));
    def->enum_labels.push_back(L("Tree (auto)"));
    def->enum_labels.push_back(L("Normal (manual)"));
    def->enum_labels.push_back(L("Tree (manual)"));
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionEnum<SupportType>(stNormalAuto));

    def = this->add("support_object_xy_distance", coFloat);
    def->label = L("Support/object xy distance");
    def->category = L("Support");
    def->tooltip = L("XY separation between an object and its support.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    //Support with too small spacing may touch the object and difficult to remove.
    def->set_default_value(new ConfigOptionFloat(0.35));

    def = this->add("support_object_first_layer_gap", coFloat);
    def->label = L("Support/object first layer gap");
    def->category = L("Support");
    def->tooltip = L("XY separation between an object and its support at the first layer.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    //Support with too small spacing may touch the object and difficult to remove.
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("support_angle", coFloat);
    def->label = L("Pattern angle");
    def->category = L("Support");
    def->tooltip = L("Use this setting to rotate the support pattern on the horizontal plane.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 359;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("support_on_build_plate_only", coBool);
    def->label = L("On build plate only");
    def->category = L("Support");
    def->tooltip = L("Don't create support on model surface, only on build plate.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    // BBS
    def           = this->add("support_critical_regions_only", coBool);
    def->label    = L("Support critical regions only");
    def->category = L("Support");
    def->tooltip  = L("Only create support for critical regions including sharp tail, cantilever, etc.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_remove_small_overhang", coBool);
    def->label = L("Remove small overhangs");
    def->category = L("Support");
    def->tooltip = L("Remove small overhangs that possibly need no supports.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    // BBS: change type to common float.
    // It may be rounded to mulitple layer height when independent_support_layer_height is false.
    def = this->add("support_top_z_distance", coFloat);
    //def->gui_type = ConfigOptionDef::GUIType::f_enum_open;
    def->label = L("Top Z distance");
    def->min = 0;
    def->category = L("Support");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->tooltip = L("Z gap between the support's top and object.");
//    def->min = 0;
#if 0
    //def->enum_values.push_back("0");
    //def->enum_values.push_back("0.1");
    //def->enum_values.push_back("0.2");
    //def->enum_labels.push_back(L("0 (soluble)"));
    //def->enum_labels.push_back(L("0.1 (semi-detachable)"));
    //def->enum_labels.push_back(L("0.2 (detachable)"));
#endif
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("support_bottom_z_distance", coFloat);
    def->label = L("Bottom Z distance");
    def->category = L("Support");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->tooltip = L("Z gap between the object and the support bottom. "
                    "If Support Top Z Distance is 0 and the bottom has interface layers, this value "
                    "is ignored and the support is printed in direct contact with the object (no gap).");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("enforce_support_layers", coInt);
    //def->label = L("Enforce support for the first");
    def->category = L("Support");
    //def->tooltip = L("Generate support material for the specified number of layers counting from bottom, "
    //               "regardless of whether normal support material is enabled or not and regardless "
    //               "of any angle threshold. This is useful for getting more adhesion of objects "
    //               "having a very thin or poor footprint on the build plate.");
    def->sidetext = L("layers");
    //def->full_label = L("Enforce support for the first n layers");
    def->min = 0;
    def->max = 5000;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("support_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label    = L("Support/raft base");
    def->category = L("Support");
    def->tooltip = L("Filament to print support base and raft. \"Default\" means no specific filament for support and current filament is used.");
    def->min = 0;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("support_interface_not_for_body",coBool);
    def->label    = L("Avoid interface filament for base");
    def->category = L("Support");
    def->tooltip = L("Avoid using support interface filament to print support base if possible.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(true));

    // EdgeSlicer: support interface interlock ("woven band"), phase 1.
    // tests/design_support_interface_interlock.md, owner decisions D1-D7 (2026-10-26).
    def = this->add("support_interface_interlock", coBool);
    def->label    = L("Interlock interface with support body");
    def->category = L("Support");
    def->tooltip  = L("When the support interface is printed in a different filament from the support body, "
                      "weave the interface layers under the top one into the body: they are cut into stripes "
                      "that alternate the body and the interface filament, and each layer's stripes are turned "
                      "90 degrees from the layer below. The interface then cannot peel off the body. "
                      "The top interface layer, the one that touches the model, is not changed.\n"
                      "Applies to the top interfaces of normal and tree supports (all tree styles). Needs at least one top "
                      "interface layer more than the woven layers.\n"
                      "Cannot run together with \"Support Filament Matching\": turning one on offers to turn the other off.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_interface_interlock_layers", coInt);
    def->label    = L("Woven layers");
    def->category = L("Support");
    def->tooltip  = L("Number of interface layers under the top one that are woven into the support body. "
                      "Top interface layers must be at least this plus one.\n"
                      "With exactly one more top interface layer, the bottom (bonding) layer is woven too, "
                      "which adds about 2 filament changes per height where a support roof starts on "
                      "single-nozzle printers. With two or more extra layers and a non-soluble interface the weave adds no filament changes.");
    def->sidetext = L("layers");
    def->min      = 2;
    def->max      = 4;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    def = this->add("support_interface_interlock_beam_lines", coInt);
    def->label    = L("Stripe width");
    def->category = L("Support");
    def->tooltip  = L("Width of each woven stripe, in support lines. Islands narrower than two stripes are not woven.");
    def->sidetext = L("lines");
    def->min      = 1;
    def->max      = 4;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(2));

    // EdgeSlicer: support interface temperature (tests/design_support_upgrades_2026-11-14.md 1B,
    // owner decisions D2-D4 of 2026-11-14).
    def = this->add("support_interface_nozzle_temperature", coInt);
    def->label    = L("Interface temperature");
    def->category = L("Support");
    def->tooltip  = L("Nozzle temperature of the support interface filament, for every layer including the first. "
                      "0 prints the interface at the filament's own temperatures.\n"
                      "Use it to print an interface hotter or colder than its filament profile (for example a cooler "
                      "PETG interface under PLA, so it peels more easily) without making a copy of the filament.\n"
                      "The temperature belongs to the filament, so it applies only when the interface filament prints "
                      "nothing but support on this plate; support body printed with that filament uses it too. "
                      "When the filament also prints part of a model, its own temperatures are kept and a warning is shown. "
                      "A temperature outside the filament's recommended range is also warned about.");
    def->sidetext = u8"℃" /* °C */; // degrees Celsius, don't need translation
    def->min      = 0;
    def->max      = max_temp;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("support_line_width", coFloatOrPercent);
    def->label = L("Support");
    def->category = L("Quality");
    def->tooltip = L("Line width of support. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("support_interface_loop_pattern", coBool);
    def->label = L("Interface use loop pattern");
    def->category = L("Support");
    def->tooltip = L("Cover the top contact layer of the supports with loops. Disabled by default.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_interface_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label    = L("Support/raft interface");
    def->category = L("Support");
    def->tooltip = L("Filament to print support interface. \"Default\" means no specific filament for support interface and current filament is used.");
    def->min = 0;
    // BBS
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInt(0));

    // Ultra (support groups): the name of the support group this part belongs to. Empty or
    // absent = the object's own Support settings (the default group). Stored per ModelVolume
    // only; deliberately NOT a member of PrintObjectConfig or PrintRegionConfig and not in
    // Preset::print_options(), so it never reaches the process preset, the project config or the
    // G-code CONFIG_BLOCK - the same shape as "extruder". Label and category are left empty so
    // is_improper_category (GUI_Factories.cpp) keeps it out of the "Add settings" menu.
    // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md 3.1.
    def = this->add("support_group", coString);
    def->tooltip = L("Name of the support group this part belongs to. Empty means the object's own support settings.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("support_filament_matching", coBool);
    def->label = L("Support Filament Matching");
    def->category = L("Support");
    def->tooltip = L("When enabled, support material matches the filament of the model it "
                     "touches or stands beside: interfaces and ironing take the color of the "
                     "surface they support, and support walls near a painted wall take that "
                     "wall's color. Reduces color contamination between supports and the "
                     "model. Any support geometry left over after matching keeps the color "
                     "already assigned to it and will not be repainted by Flush into objects' "
                     "support.\n"
                     "Cannot run together with \"Interlock interface with support body\": turning one on "
                     "offers to turn the other off.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer: a plain number (spin box) rather than the 0-3 drop-down, so 4, 5 or more
    // interface layers can be entered (the support interface interlock needs woven layers + 1).
    def = this->add("support_interface_top_layers", coInt);
    def->label = L("Top interface layers");
    def->category = L("Support");
    def->tooltip = L("Number of top interface layers.");
    def->sidetext = L("layers");
    def->min = 0;
    def->max = 20;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(3));

    // EdgeSlicer: stays an editable drop-down for its "Same as top" (-1) entry; the list runs to
    // 10 and any other number up to the maximum can be typed.
    def = this->add("support_interface_bottom_layers", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Bottom interface layers");
    def->category = L("Support");
    def->tooltip = L("Number of bottom interface layers. \"Same as top\" (-1) uses the top interface layer count.");
    def->sidetext = L("layers");
    def->min = -1;
    def->max = 20;
    def->enum_values.push_back("-1");
    def->enum_labels.push_back(L("Same as top"));
    for (int i = 0; i <= 10; ++ i) {
        def->enum_values.push_back(std::to_string(i));
        def->enum_labels.push_back(std::to_string(i));
    }
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("support_interface_spacing", coFloat);
    def->label = L("Top interface spacing");
    def->category = L("Support");
    def->tooltip = L("Spacing of interface lines. Zero means solid interface.\n"
                     "Force using solid interface when support ironing is enabled.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.5));

    //BBS
    def = this->add("support_bottom_interface_spacing", coFloat);
    def->label = L("Bottom interface spacing");
    def->category = L("Support");
    def->tooltip = L("Spacing of bottom interface lines. Zero means solid interface.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.5));

    def = this->add("support_interface_speed", coFloats);
    def->label = L("Support interface");
    def->category = L("Speed");
    def->tooltip = L("Speed of support interface.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 80 });

    def = this->add("support_base_pattern", coEnum);
    def->label = L("Base pattern");
    def->category = L("Support");
    def->tooltip = L("Line pattern of support.\n\n"
                     "The Default option for Tree supports is Hollow, which means no base pattern. "
                     "For other support types, the Default option is the Rectilinear pattern.\n\n"
                     "NOTE: For Organic supports, the two walls are supported only with the Hollow/Default base pattern. "
                     "The Lightning base pattern is supported only by Tree Slim/Strong/Hybrid supports. "
                     "For the other support types, the Rectilinear will be used instead of Lightning.");
    def->enum_keys_map = &ConfigOptionEnum<SupportMaterialPattern>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("rectilinear-grid");
    def->enum_values.push_back("honeycomb");
    def->enum_values.push_back("lightning");
    def->enum_values.push_back("hollow");
    def->enum_labels.push_back(L("Default"));
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Rectilinear grid"));
    def->enum_labels.push_back(L("Honeycomb"));
    def->enum_labels.push_back(L("Lightning"));
    def->enum_labels.push_back(L("Hollow"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportMaterialPattern>(smpDefault));

    def = this->add("support_interface_pattern", coEnum);
    def->label = L("Interface pattern");
    def->category = L("Support");
    def->tooltip = L("Line pattern of support interface. "
                     "Default pattern for non-soluble support interface is Rectilinear, "
                     "while default pattern for soluble support interface is Concentric.");
    def->enum_keys_map = &ConfigOptionEnum<SupportMaterialInterfacePattern>::get_enum_values();
    def->enum_values.push_back("auto");
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("concentric");
    def->enum_values.push_back("spiralinset");
    def->enum_values.push_back("rectilinear_interlaced");
    def->enum_values.push_back("grid");
    def->enum_labels.push_back(L("Default"));
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Concentric"));
    def->enum_labels.push_back(L("Spiral Inset"));
    def->enum_labels.push_back(L("Rectilinear Interlaced"));
    def->enum_labels.push_back(L("Grid"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportMaterialInterfacePattern>(smipAuto));

    def = this->add("support_base_pattern_spacing", coFloat);
    def->label = L("Base pattern spacing");
    def->category = L("Support");
    def->tooltip = L("Spacing between support lines.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.5));

    def = this->add("support_expansion", coFloat);
    def->label = L("Normal Support expansion");
    def->category = L("Support");
    def->tooltip = L("Expand (+) or shrink (-) the horizontal span of normal support.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("support_speed", coFloats);
    def->label = L("Support");
    def->category = L("Speed");
    def->tooltip = L("Speed of support.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 80 });

    // OrcaSlicer #13459. Edge: per flow variant like support_speed / small_perimeter_speed (not nullable),
    // min 0 because 0 = auto, and the percentage is taken over the support (interface) speed.
    def = this->add("small_support_perimeter_speed", coFloatsOrPercents);
    def->label = L("Small support perimeters");
    def->category = L("Speed");
    def->tooltip = L("Same as \"Small perimeters\", but for supports. "
                    "This separate setting will affect the speed of support for areas <= `small_support_perimeter_threshold`. "
                    "If expressed as a percentage (for example: 80%), it will be calculated on the support or support interface speed setting above. "
                    "Set to zero for auto.");
    def->sidetext = L("mm/s or %");
    def->ratio_over = "support_speed";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatsOrPercents { FloatOrPercent{50, true} });

    def = this->add("small_support_perimeter_threshold", coFloats);
    def->label = L("Small support perimeters threshold");
    def->category = L("Speed");
    def->tooltip = L("This sets the threshold for small support perimeter length. The default threshold is 0mm.");
    def->sidetext = L("mm");	// millimeters, CIS languages need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 0 });

    def = this->add("support_style", coEnum);
    def->label = L("Style");
    def->category = L("Support");
    def->tooltip = L("Style and shape of the support. For normal support, projecting the supports into a regular grid "
                     "will create more stable supports (default), while snug support towers will save material and reduce "
                     "object scarring.\n"
                     "For tree support, slim and organic style will merge branches more aggressively and save "
                     "a lot of material (default organic), while hybrid style will create similar structure to normal support "
                     "under large flat overhangs.");
    def->enum_keys_map = &ConfigOptionEnum<SupportMaterialStyle>::get_enum_values();
    def->enum_values.push_back("default");
    def->enum_values.push_back("grid");
    def->enum_values.push_back("snug");
    def->enum_values.push_back("organic");
    def->enum_values.push_back("tree_slim");
    def->enum_values.push_back("tree_strong");
    def->enum_values.push_back("tree_hybrid");
    def->enum_labels.push_back(L("Default (Grid/Organic)"));
    def->enum_labels.push_back(L("Grid"));
    def->enum_labels.push_back(L("Snug"));
    def->enum_labels.push_back(L("Organic"));
    def->enum_labels.push_back(L("Tree Slim"));
    def->enum_labels.push_back(L("Tree Strong"));
    def->enum_labels.push_back(L("Tree Hybrid"));

    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));

    // Ultra: offset layers (interlocked half-layer-shifted odd walls)
    def           = this->add("offset_layers", coBool);
    def->label    = L("Offset layers (experimental)");
    def->category = L("Strength");
    def->tooltip  = L("Print odd-numbered walls shifted by half a layer height so layers interlock, improving layer adhesion and part strength. "
                      "Experimental: works with either wall generator, and requires equal first layer and layer heights, matching top surface / outer wall line widths, "
                      "and spiral vase mode off. Adaptive layer height is not supported.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // BBS port: give top-z-distance priority over xy distance under overhangs
    def           = this->add("top_z_overrides_xy_distance", coBool);
    def->label    = L("Z overrides X/Y");
    def->category = L("Support");
    def->tooltip  = L("When top z distance overrides support/object xy distance, give priority to ensuring that supports are generated beneath overhangs, "
                       "and a gap of the same size as top z distance is leaved with the model. Whereas in the opposite case, the gap between supports "
                       "and the model follows support/object xy distance all the time. Only recommended to enable when using HybridTree.");
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("independent_support_layer_height", coBool);
    def->label = L("Independent support layer height");
    def->category = L("Support");
    def->tooltip = L("Support layer uses layer height independent with object layer. This is to support customizing z-gap and save print time. "
                     "This option will be invalid when the prime tower is enabled.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_threshold_angle", coInt);
    def->label = L("Threshold angle");
    def->category = L("Support");
    def->tooltip = L("Support will be generated for overhangs whose slope angle is below the threshold.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 90;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionInt(30));

    def = this->add("support_threshold_overlap", coFloatOrPercent);
    def->label = L("Threshold overlap");
    def->category = L("Support");
    def->tooltip = L("If threshold angle is zero, support will be generated for overhangs whose overlap is below the threshold. The smaller this value is, the steeper the overhang that can be printed without support.");
    def->sidetext = L("mm or %");
    def->min = 0;
    def->max = 100;
    def->max_literal = 0.5;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloatOrPercent(50., true));

    def = this->add("tree_support_branch_angle", coFloat);
    def->label = L("Tree support branch angle");
    def->category = L("Support");
    def->tooltip = L("This setting determines the maximum overhang angle that the branches of tree support are allowed to make. "
                     "If the angle is increased, the branches can be printed more horizontally, allowing them to reach farther.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 60;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(40.));

    def = this->add("tree_support_branch_angle_organic", coFloat);
    def->label = L("Tree support branch angle");
    def->category = L("Support");
    def->tooltip = L("This setting determines the maximum overhang angle that the branches of tree support are allowed to make. "
                     "If the angle is increased, the branches can be printed more horizontally, allowing them to reach farther.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 60;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(40.));

    def = this->add("tree_support_angle_slow", coFloat);
    def->label = L("Preferred Branch Angle");
    def->category = L("Support");
    // TRN PrintSettings: "Organic supports" > "Preferred Branch Angle"
    def->tooltip = L("The preferred angle of the branches, when they do not have to avoid the model. "
                     "Use a lower angle to make them more vertical and more stable. Use a higher angle for branches to merge faster.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 10;
    def->max = 85;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(25));

    def           = this->add("tree_support_branch_distance", coFloat);
    def->label    = L("Tree support branch distance");
    def->category = L("Support");
    def->tooltip  = L("This setting determines the distance between neighboring tree support nodes.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 1.0;
    def->max      = 10;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5.));

    def           = this->add("tree_support_branch_distance_organic", coFloat);
    def->label    = L("Tree support branch distance");
    def->category = L("Support");
    def->tooltip  = L("This setting determines the distance between neighboring tree support nodes.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 1.0;
    def->max      = 10;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("tree_support_top_rate", coPercent);
    def->label = L("Branch Density");
    def->category = L("Support");
    // TRN PrintSettings: "Organic supports" > "Branch Density"
    def->tooltip = L("Adjusts the density of the support structure used to generate the tips of the branches. "
                     "A higher value results in better overhangs but the supports are harder to remove, "
                     "thus it is recommended to enable top support interfaces instead of a high branch density value "
                     "if dense interfaces are needed.");
    def->sidetext = "%";
    def->min = 5;
    def->max_literal = 35;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(30));

    def = this->add("tree_support_auto_brim", coBool);
    def->label = L("Auto brim width");
    def->category = L("Quality");
    def->tooltip = L("Enabling this option means the width of the brim for tree support will be automatically calculated.");
    def->set_default_value(new ConfigOptionBool(1));
    
    def = this->add("tree_support_brim_width", coFloat);
    def->label = L("Tree support brim width");
    def->category = L("Quality");
    def->min      = 0.0;
    def->tooltip = L("Distance from tree branch to the outermost brim line.");
    def->set_default_value(new ConfigOptionFloat(3));

    def = this->add("tree_support_tip_diameter", coFloat);
    def->label = L("Tip Diameter");
    def->category = L("Support");
    // TRN PrintSettings: "Organic supports" > "Tip Diameter"
    def->tooltip = L("Branch tip diameter for organic supports.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0.1f;
    def->max = 100.f;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.8));

    def           = this->add("tree_support_branch_diameter", coFloat);
    def->label    = L("Tree support branch diameter");
    def->category = L("Support");
    def->tooltip  = L("This setting determines the initial diameter of support nodes.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 1.0;
    def->max      = 10;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5.));

    def = this->add("tree_support_branch_diameter_angle", coFloat);
    // TRN PrintSettings: #lmFIXME 
    def->label = L("Branch Diameter Angle");
    def->category = L("Support");
    // TRN PrintSettings: "Organic supports" > "Branch Diameter Angle"
    def->tooltip = L("The angle of the branches' diameter as they gradually become thicker towards the bottom. "
                     "An angle of 0 will cause the branches to have uniform thickness over their length. "
                     "A bit of an angle can increase stability of the organic support.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = 0;
    def->max = 15;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5));

    def           = this->add("tree_support_branch_diameter_organic", coFloat);
    def->label    = L("Tree support branch diameter");
    def->category = L("Support");
    def->tooltip  = L("This setting determines the initial diameter of support nodes.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 1.0;
    def->max      = 10;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.));

    def = this->add("tree_support_wall_count", coInt);
    def->label = L("Support wall loops");
    def->category = L("Support");
    def->tooltip = L("This setting specifies the count of support walls in the range of [0,2]. 0 means auto.");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    // Side stabilizers: pinpoint struts on pillars that touch tall, thin parts on their sides
    // (Support/Stabilizers.hpp).
    def = this->add("stabilizer_supports", coEnum);
    def->label = L("Side stabilizers");
    def->category = L("Support");
    def->tooltip = L("Add thin struts that touch tall, slender parts on their sides with a small pinpoint tip "
                     "and stand on the build plate next to it. They keep the part from wobbling while it prints "
                     "and snap off at the tip afterwards. Printed with the support filament, speed and line width; "
                     "Enable supports does not need to be on.\n\n"
                     "Off: no stabilizers.\n"
                     "Auto: rings of touch points up the part's height, plus any stabilizer points painted with "
                     "the support painting tool.\n"
                     "Manual: only the painted stabilizer points.");
    def->enum_keys_map = &ConfigOptionEnum<StabilizerMode>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("auto");
    def->enum_values.push_back("manual");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Manual"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<StabilizerMode>(smOff));

    def = this->add("stabilizer_ring_spacing", coFloat);
    def->label = L("Stabilizer ring spacing");
    def->category = L("Support");
    def->tooltip = L("Height between two rings of side touch points. The first ring is this high above the plate.");
    def->sidetext = "mm";
    def->min = 2;
    def->max = 200;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(15.));

    def = this->add("stabilizer_points_per_ring", coInt);
    def->label = L("Touch points per ring");
    def->category = L("Support");
    def->tooltip = L("How many struts touch the part in each ring, spread evenly around it. "
                     "Every ring uses the same angles, so each pillar carries one strut per ring.");
    def->min = 1;
    def->max = 12;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(3));

    def = this->add("stabilizer_tip_diameter", coFloat);
    def->label = L("Stabilizer tip diameter");
    def->category = L("Support");
    def->tooltip = L("Diameter of the pinpoint tip where a strut touches the part. Smaller leaves a smaller mark "
                     "but holds less; keep it at least about twice the line width.");
    def->sidetext = "mm";
    def->min = 0.3;
    def->max = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.8));

    def = this->add("stabilizer_tip_gap", coFloat);
    def->label = L("Stabilizer tip gap");
    def->category = L("Support");
    def->tooltip = L("Space left between each tip and the part. 0 makes the tips touch the part, which is what "
                     "stabilizes it; a small gap leaves no mark but only catches the part once it starts to sway.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("stabilizer_pillar_diameter", coFloat);
    def->label = L("Stabilizer pillar diameter");
    def->category = L("Support");
    def->tooltip = L("Diameter of the pillars that carry the tips down to the build plate. "
                     "A pillar is never thinner than four support lines, two on each side.");
    def->sidetext = "mm";
    def->min = 1;
    def->max = 15;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.));

    def = this->add("stabilizer_max_island_width", coFloat);
    def->label = L("Stabilize parts up to width");
    def->category = L("Support");
    def->tooltip = L("Only sections of the part narrower than this get touch points, so a wide base under a thin "
                     "spire stays unmarked. 0 means every section.");
    def->sidetext = "mm";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(20.));

    // Side stabilizers v2: tapered pillars, pillar-to-pillar bracing, rounded-rectangle columns and
    // walls / infill for the stabilizer bodies. Every default leaves the v1 stabilizers unchanged.
    def = this->add("stabilizer_pillar_base_diameter", coFloat);
    def->label = L("Stabilizer pillar base diameter");
    def->category = L("Support");
    def->tooltip = L("Diameter of the stabilizer pillars at the build plate. Pillars taper from this diameter at the "
                     "plate to the pillar diameter at their top, like tree supports, which makes tall pillars much "
                     "stiffer. 0, or anything not larger than the pillar diameter, keeps the pillars straight.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 20;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("stabilizer_bracing", coBool);
    def->label = L("Brace stabilizer pillars");
    def->category = L("Support");
    def->tooltip = L("Tie neighbouring stabilizer pillars together with 45 degree diagonal braces wherever a pillar "
                     "would otherwise stand unbraced for longer than the maximum unbraced height. Braces climb at "
                     "45 degrees from one pillar to the next, so they print without bridges, and never pass closer "
                     "to the part than the support XY distance.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("stabilizer_brace_max_unbraced", coFloat);
    def->label = L("Max unbraced pillar height");
    def->category = L("Support");
    def->tooltip = L("The longest stretch of a stabilizer pillar between two ties - the plate, a strut or a brace - "
                     "before a brace is added. Also what the Auto column shape calls a long unbraced pillar.");
    def->sidetext = "mm";
    def->min = 3;
    def->max = 200;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10.));

    def = this->add("stabilizer_brace_max_span", coFloat);
    def->label = L("Max bracing span");
    def->category = L("Support");
    def->tooltip = L("Pillars farther apart than this (axis to axis) are never braced to each other. A brace "
                     "rises as much as it spans, so a long span also needs a long stretch of both pillars.");
    def->sidetext = "mm";
    def->min = 2;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(25.));

    def = this->add("stabilizer_column_shape", coEnum);
    def->label = L("Stabilizer column shape");
    def->category = L("Support");
    def->tooltip = L("Cross-section of the stabilizer pillars.\n\n"
                     "Round: round pillars.\n"
                     "Rounded rectangle: every pillar is a column with a filleted rectangular cross-section, like a "
                     "prime tower, which is much stiffer than a thin round pillar.\n"
                     "Auto: round pillars, and a rounded-rectangle column for a pillar at least the column height "
                     "tall that stands alone or still has a stretch longer than the max unbraced height.\n"
                     "Rib: no struts or pillars. An edge-on rib stands on the plate against the part's side in each "
                     "stabilizer direction, up to the highest ring: 15% of its height deep at the plate, narrowing to a "
                     "4 mm flat top, 1.2 mm thick plus 0.004 mm per mm of height (at most 2.4 mm). It keeps the tip gap "
                     "(at least 0.2 mm) off the part, and one-layer tines bridge that gap every rib tine spacing.");
    def->enum_keys_map = &ConfigOptionEnum<StabilizerColumnShape>::get_enum_values();
    def->enum_values.push_back("round");
    def->enum_values.push_back("rounded_rect");
    def->enum_values.push_back("auto");
    def->enum_values.push_back("rib");
    def->enum_labels.push_back(L("Round"));
    def->enum_labels.push_back(L("Rounded rectangle"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Rib"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<StabilizerColumnShape>(scsRound));

    def = this->add("stabilizer_column_width", coFloat);
    def->label = L("Stabilizer column width");
    def->category = L("Support");
    def->tooltip = L("Size of a rounded-rectangle column along its struts, towards the part. The column's side "
                     "facing the part stays where a round pillar's would, so a wider column grows away from the part. "
                     "Never less than the pillar diameter.");
    def->sidetext = "mm";
    def->min = 1;
    def->max = 30;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(6.));

    def = this->add("stabilizer_column_length", coFloat);
    def->label = L("Stabilizer column length");
    def->category = L("Support");
    def->tooltip = L("Size of a rounded-rectangle column across its struts, along the part's side. "
                     "Never less than the pillar diameter.");
    def->sidetext = "mm";
    def->min = 1;
    def->max = 50;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10.));

    def = this->add("stabilizer_column_min_height", coFloat);
    def->label = L("Auto column height");
    def->category = L("Support");
    def->tooltip = L("With the Auto column shape, only pillars at least this tall can become rounded-rectangle columns.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 500;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(30.));

    def = this->add("stabilizer_wall_loops", coInt);
    def->label = L("Stabilizer walls");
    def->category = L("Support");
    def->tooltip = L("Number of walls around the stabilizer pillars, columns and braces, with sparse infill inside. "
                     "0 prints them solid. Parts too narrow for infill (thin pillars and the tips) always print solid.");
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("stabilizer_infill_density", coPercent);
    def->label = L("Stabilizer infill density");
    def->category = L("Support");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Density of the sparse infill inside the stabilizer walls. 100% prints them solid.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(15));

    def = this->add("stabilizer_infill_pattern", coEnum);
    def->label = L("Stabilizer infill pattern");
    def->category = L("Support");
    def->tooltip = L("Line pattern of the sparse infill inside the stabilizer walls.");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("grid");
    def->enum_values.push_back("honeycomb");
    def->enum_values.push_back("gyroid");
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Grid"));
    def->enum_labels.push_back(L("Honeycomb"));
    def->enum_labels.push_back(L("Gyroid"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipRectilinear));

    // Rib stabilizers (stabilizer_column_shape = rib): the tine comb. The technique (sway braces with an
    // evenly spaced tine comb) follows Support Fins (gittrahan/support-fins, MIT); EdgeSlicer's own code.
    def = this->add("stabilizer_rib_tine_spacing", coFloat);
    def->label = L("Rib tine spacing");
    def->category = L("Support");
    def->tooltip = L("With the Rib column shape: the height between two tines of a rib. A tine is a single bead, one "
                     "layer tall, that bridges the gap between the rib and the part and fuses a little into the part, "
                     "so the part cannot sway away from the rib; it snaps off by bending. 0 prints plain ribs without tines.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(6.));

    def = this->add("stabilizer_rib_grip_from", coFloat);
    def->label = L("Rib tines from");
    def->category = L("Support");
    def->tooltip = L("With the Rib column shape: the height above the plate of the first rib tine; the others follow "
                     "every rib tine spacing above it. Never on the first layer. Raise it to keep tine marks off the "
                     "bottom of the part.");
    def->sidetext = "mm";
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    // Support fins (Support/Fins.hpp). The fin keys share OrcaSlicer PR #15839's support_fin_* names where the
    // meaning is the same (thickness, height, spacing, tine spacing and depth, base rows, lean side only), so a
    // later upstream merge maps cleanly; the switch, depth and gap are EdgeSlicer's own.
    def = this->add("support_fins", coEnum);
    def->label = L("Support fins");
    def->category = L("Support");
    def->tooltip = L("Thin breakaway walls that stand on the build plate beside a part printed tilted onto an edge or a "
                     "corner, with one-layer tines that bridge the gap and fuse into the part every few millimetres, "
                     "so the part cannot tip away from them. Printed with the support filament, speed and line width; "
                     "Enable supports does not need to be on. Not with a raft.\n\n"
                     "Off: no fins.\n"
                     "Auto: fins on the side the part leans to (both sides when it is balanced on its edge), plus any "
                     "fin spots painted with the support painting tool.\n"
                     "Painted: only the painted fin spots.");
    def->enum_keys_map = &ConfigOptionEnum<SupportFinsMode>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("auto");
    def->enum_values.push_back("painted");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Painted"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportFinsMode>(sfmOff));

    def = this->add("support_fin_thickness", coFloat);
    def->label = L("Fin thickness");
    def->category = L("Support");
    def->tooltip = L("Thickness of each fin wall. Fins get a wider foot on their first millimetre.");
    def->sidetext = L("mm");
    def->min = 0.4;
    def->max = 10.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.2));

    def = this->add("support_fin_depth", coFloat);
    def->label = L("Fin depth");
    def->category = L("Support");
    def->tooltip = L("How far a fin reaches out from the part on the build plate. Deeper fins stand steadier.");
    def->sidetext = L("mm");
    def->min = 1.;
    def->max = 100.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(8.));

    def = this->add("support_fin_height", coFloat);
    def->label = L("Fin height");
    def->category = L("Support");
    def->tooltip = L("Fins are generated up to this height above the bed. Set to 0 to generate them up to the height of "
                     "the part's centre of mass.");
    def->sidetext = L("mm");
    def->min = 0.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("support_fin_spacing", coFloat);
    def->label = L("Fin spacing");
    def->category = L("Support");
    def->tooltip = L("Largest distance between neighbouring fins along the part. A part shorter than half of it gets one fin "
                     "in the middle, a longer one a fin near each end and more between them.");
    def->sidetext = L("mm");
    def->min = 2.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(15.));

    def = this->add("support_fin_gap", coFloat);
    def->label = L("Fin gap");
    def->category = L("Support");
    def->tooltip = L("Space between a fin and the part, beside it and under it. Only the tines cross it.");
    def->sidetext = L("mm");
    def->min = 0.1;
    def->max = 2.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("support_fin_tine_spacing", coFloat);
    def->label = L("Tine spacing");
    def->category = L("Support");
    def->tooltip = L("Vertical distance between tines. A tine is a one-layer bead that bridges the gap and fuses the fin "
                     "to the part, always on one of the part's own layers.");
    def->sidetext = L("mm");
    def->min = 0.5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(3.));

    def = this->add("support_fin_tine_depth", coFloat);
    def->label = L("Tine depth");
    def->category = L("Support");
    def->tooltip = L("How far a tine reaches into the part. Deeper tines hold better but leave a larger mark after removal.");
    def->sidetext = L("mm");
    def->min = 0.;
    def->max = 2.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.3));

    def = this->add("support_fin_tine_base_rows", coBool);
    def->label = L("Extra tines near the bed");
    def->category = L("Support");
    def->tooltip = L("Tines on every other layer up to 2 mm above the bed, where the part is least stable, before the "
                     "tine spacing takes over.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("support_fin_lean_side_only", coBool);
    def->label = L("Lean side only");
    def->category = L("Support");
    def->tooltip = L("Only generate fins on the side the part leans to (where its centre of mass lies beyond its bed "
                     "contact). A part balanced on its edge gets fins on both sides either way.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    // Overhang fin walls (Support/FinWalls.hpp). Credit: Support Fins (gittrahan/support-fins, printfins.com, MIT).
    def = this->add("support_fin_walls", coEnum);
    def->label = L("Fin walls under overhangs");
    def->category = L("Support");
    def->tooltip = L("Thin breakaway walls that stand on the build plate under an overhang, in rows across it and along "
                     "its free edge, their tops one fin gap under its underside. Where a wall meets a sloped underside "
                     "from the side it gets one-layer tines, like the support fins. The overhangs the walls hold get no "
                     "other support; supports, when on, still cover the rest. Printed with the support filament, speed "
                     "and line width; Enable supports does not need to be on. Not with a raft. The fin thickness, gap "
                     "and tine settings apply to the walls too, and the gap under the overhang is rounded up to whole "
                     "layers (0.28 mm at 0.28 mm layers).\n\n"
                     "Off: no walls.\n"
                     "Auto: walls standing on the build plate under the overhangs they can reach.\n"
                     "Full: also walls standing on the part's own top surfaces (one fin gap above them, in whole "
                     "layers), short walls under small overhangs and fill rows under whatever Auto left bare, so the "
                     "part should need no other support. Holes and slots narrower than 6 mm get no walls, since a "
                     "wall inside one cannot be pulled out.");
    def->enum_keys_map = &ConfigOptionEnum<SupportFinWallsMode>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("auto");
    def->enum_values.push_back("full");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Full"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportFinWallsMode>(sfwOff));

    def = this->add("support_fin_wall_spacing", coFloat);
    def->label = L("Fin wall spacing");
    def->category = L("Support");
    def->tooltip = L("Largest distance between neighbouring fin walls under an overhang. The overhang bridges between them.");
    def->sidetext = L("mm");
    def->min = 3.;
    def->max = 30.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10.));

    // Cutouts through the fin walls (FinWalls.hpp). Credit: Support Fins (gittrahan/support-fins, printfins.com, MIT).
    def = this->add("support_fin_wall_cutouts", coEnum);
    def->label = L("Fin wall cutouts");
    def->category = L("Support");
    def->tooltip = L("Windows through the fin walls, to save filament and make the walls easier to break away.\n\n"
                     "None: solid walls.\n"
                     "Diamond: diamond windows 3 to 6 mm wide through walls with room for them. Each window's roof "
                     "rises at 60 degrees, so it prints without bridging. Solid rails stay along the foot and under "
                     "the top (1.2 mm each), 2 mm posts at the wall's ends and corners and 1.6 mm webs between the "
                     "windows. Walls too short or too low for a 3 mm window stay solid, and no window is cut near a "
                     "tine.");
    def->enum_keys_map = &ConfigOptionEnum<SupportFinWallCutouts>::get_enum_values();
    def->enum_values.push_back("none");
    def->enum_values.push_back("diamond");
    def->enum_labels.push_back(L("None"));
    def->enum_labels.push_back(L("Diamond"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportFinWallCutouts>(sfwcNone));

    // Support anchors (Support/SupportAnchors.hpp, tests/design_support_anchor_tines.md): tines of interface
    // material that fill the support's top Z gap under the lowest points of a part the bed does not hold.
    def = this->add("support_anchors", coEnum);
    def->label = L("Support anchors");
    def->category = L("Support");
    def->tooltip = L("Small tines of support interface material that fill the top Z gap between the support and the "
                     "part at a few points, so a part that prints entirely on supports is held to them and its first "
                     "layer is laid onto material that touches it. Needs Enable supports.\n\n"
                     "Off: no anchors.\n"
                     "Auto: anchors under the lowest supported points of an object the build plate does not hold "
                     "(lifted above the bed, or resting on it on a point or a sliver), plus every patch painted with "
                     "\"Paint anchor points\" in Support painting. A tine needs an underside wider than its tip, so a "
                     "rounded or steep bottom (a ball) gets no vertical tine; horizontal ones (Anchor direction) can hold it.\n"
                     "Painted: only the painted patches.\n"
                     "With Auto or Painted the painted patches also act as support enforcers: support is made under "
                     "them, exactly as under enforcer paint (which also wins over support blockers), so they need no "
                     "enforcer paint of their own.\n\n"
                     "Each layer that holds tines gets one more visit by each interface filament they print with that "
                     "would not print there otherwise (a tool change on multi-filament printers; support groups may "
                     "each have their own interface filament).");
    def->enum_keys_map = &ConfigOptionEnum<SupportAnchorsMode>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("auto");
    def->enum_values.push_back("painted");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Auto"));
    def->enum_labels.push_back(L("Painted"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportAnchorsMode>(samOff));

    def = this->add("support_anchor_direction", coEnum);
    def->label = L("Anchor direction");
    def->category = L("Support");
    def->tooltip = L("Which anchors are made.\n"
                     "Vertical: dots of interface material in the top Z gap under the part.\n"
                     "Horizontal: short beads across the XY gap from the support beside the part to its outer wall, on its "
                     "lowest supported layers. They hold rounded and tilted parts sideways; a flat bottom has no support "
                     "beside it and gets none.\n"
                     "Both: both kinds.\n"
                     "A point painted on a steep side asks for a horizontal anchor whatever this says.");
    def->enum_keys_map = &ConfigOptionEnum<SupportAnchorDirection>::get_enum_values();
    def->enum_values.push_back("vertical");
    def->enum_values.push_back("horizontal");
    def->enum_values.push_back("both");
    def->enum_labels.push_back(L("Vertical"));
    def->enum_labels.push_back(L("Horizontal"));
    def->enum_labels.push_back(L("Both"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SupportAnchorDirection>(sadVertical));

    def = this->add("support_anchor_tip_diameter", coFloat);
    def->label = L("Anchor tip diameter");
    def->category = L("Support");
    def->tooltip = L("Diameter of the tip of each anchor where it meets the part. A tip narrower than two interface "
                     "lines prints as one small closed loop (or a short stroke under one line wide).");
    def->sidetext = L("mm");
    def->min = 0.4;
    def->max = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.8));

    def = this->add("support_anchor_gap", coFloat);
    def->label = L("Anchor gap");
    def->category = L("Support");
    def->tooltip = L("Distance between the anchor tips and the part. 0 = touching. Vertical anchors: rounded up to whole "
                     "layers; a gap equal to or larger than the top Z distance makes no vertical anchors. Horizontal "
                     "anchors: the exact sideways gap to the part's wall (at most the support XY distance); they always "
                     "touch the layer above them. With 0 and the same material as the part (or no support interface "
                     "filament set) the tips weld to the part.");
    def->sidetext = L("mm");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("support_anchor_count", coInt);
    def->label = L("Anchors per site");
    def->category = L("Support");
    def->tooltip = L("Most anchors at each anchor site, the first (lowest) one included. 1 = only the lowest point.");
    def->min = 1;
    def->max = 50;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(6));

    def = this->add("support_anchor_spacing", coFloat);
    def->label = L("Anchor spacing");
    def->category = L("Support");
    def->tooltip = L("Least distance between two anchors of a site. Never less than twice the tip diameter.");
    def->sidetext = L("mm");
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5.));

    // FDM hollowing: an even-thickness shell around an empty cavity (FDMHollowing.hpp).
    def = this->add("hollow_interior", coBool);
    def->label = L("Hollow interior");
    def->category = L("Strength");
    def->tooltip = L("Print the part as a closed shell of even thickness with an empty cavity inside. The shell follows "
                     "the surface in 3D, so sloped and curved faces get the same thickness as walls, unlike top and bottom "
                     "shell layers. The cavity's ceiling is bridged. Can be set per part: a part's own setting "
                     "overrides the object's.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("hollow_shell_thickness", coFloat);
    def->label = L("Hollow shell thickness");
    def->category = L("Strength");
    def->tooltip = L("Thickness of the shell left around the cavity, measured into the part from its surface. "
                     "A part has to be thicker than about twice this plus 4 mm to leave a cavity; the slicer warns "
                     "about parts it could not hollow. Can be set per part.");
    def->sidetext = "mm";
    def->min = 0.5;
    def->max = 50;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(3.));

    def = this->add("tree_support_with_infill", coBool);
    def->label = L("Tree support with infill");
    def->category = L("Support");
    def->tooltip = L("This setting specifies whether to add infill inside large hollows of tree support.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));
    
    def = this->add("support_ironing", coBool);
    def->label = L("Ironing Support Interface");
    def->category = L("Support");
    def->tooltip = L("Ironing is using small flow to print on same height of support interface again to make it more smooth. "
                     "This setting controls whether support interface being ironed. When enabled, support interface will be extruded as solid too.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def                = this->add("support_ironing_pattern", coEnum);
    def->label         = L("Support Ironing Pattern");
    def->tooltip       = L("The pattern that will be used when ironing.");
    def->category      = L("Support");
    def->enum_keys_map = &ConfigOptionEnum<InfillPattern>::get_enum_values();
    def->enum_values.push_back("rectilinear");
    def->enum_values.push_back("concentric");
    def->enum_labels.push_back(L("Rectilinear"));
    def->enum_labels.push_back(L("Concentric"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<InfillPattern>(ipRectilinear));
    
    def = this->add("support_ironing_flow", coPercent);
    def->label = L("Support Ironing flow");
    def->category = L("Support");
    def->tooltip = L("The amount of material to extrude during ironing. Relative to flow of normal support interface layer height. "
                     "Too high value results in overextrusion on the surface.");
    def->sidetext = "%";
    def->ratio_over = "layer_height";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(10));

    def = this->add("support_ironing_spacing", coFloat);
    def->label = L("Support Ironing line spacing");
    def->category = L("Support");
    def->tooltip = L("The distance between the lines of ironing.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.1));

    // Bambu Studio 2.9.1 (PrintConfig.cpp:6489-6516). Defaults keep what this fork printed before:
    // Bambu's speed default is 20 mm/s, ours 0 = the ironing speed.
    def           = this->add("support_ironing_inset", coFloat);
    def->label    = L("Support ironing inset");
    def->category = L("Support");
    def->tooltip  = L("The distance to keep the support ironing lines from the edges of the ironed interface. 0 means no inset.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0;
    def->max      = 100;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def           = this->add("support_ironing_speed", coFloat);
    def->label    = L("Support ironing speed");
    def->category = L("Support");
    def->tooltip  = L("Print speed of the support ironing lines. 0 means the ironing speed.");
    def->sidetext = L("mm/s");
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def           = this->add("support_ironing_direction", coFloat);
    def->label    = L("Support ironing direction");
    def->category = L("Support");
    def->tooltip  = L("Angle of the support ironing lines relative to the support interface lines.");
    def->sidetext = u8"°";	// degrees, don't need translation
    def->min      = 0;
    def->max      = 360;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // Ultra (over-support surfaces). Category "Support" on purpose: that is what puts the three
    // keys on the process tab's Support page AND makes them join support_set_keys(), which is
    // derived from "every PrintObjectConfig key whose category is Support".
    // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
    def = this->add("over_support_surfaces", coBool);
    def->label = L("Over-support surfaces");
    def->category = L("Support");
    def->tooltip = L("Print the object's bottom surfaces that rest on support material with their own flow and speed "
                     "instead of the bridge settings.\n\n"
                     "With a top Z distance above 0 those surfaces are treated as bridges today, so they take Bridge flow ratio, "
                     "Bridge speed, bridge density and Thick bridges - the same settings as a real unsupported span. They are not "
                     "unsupported though, they are lying on the support interface, and they are usually the most visible faces of "
                     "the print. Turn this on to print them like a bottom shell instead: the normal bottom surface pattern and "
                     "density, no thick bridges, with Over-support flow and Over-support speed. True bridges over air are not "
                     "affected.\n\n"
                     "The affected surfaces show up as \"Bottom surface over support\" in the preview's feature type view.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("over_support_flow", coFloat);
    def->label = L("Over-support flow");
    def->category = L("Support");
    def->tooltip = L("Flow ratio for bottom surfaces that rest on support material, when \"Over-support surfaces\" is on.\n\n"
                     "1 means the normal flow for a solid layer of this height. Lower it a little if the surface over the support "
                     "comes out rough or over-extruded; it replaces Bridge flow ratio for these surfaces.");
    def->min = 0;
    def->max = 2;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("over_support_speed", coFloat);
    def->label = L("Over-support speed");
    def->category = L("Support");
    def->tooltip = L("Print speed for bottom surfaces that rest on support material, when \"Over-support surfaces\" is on.\n\n"
                     "0 means follow the outer wall speed of the same layer, so the surface matches the walls around it - which is "
                     "the point of the feature. Any other value is used as it is. It replaces Bridge speed for these surfaces.");
    def->sidetext = "mm/s";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("activate_chamber_temp_control",coBools);
    def->label = L("Activate temperature control");
    def->tooltip = L("Enable this option for automated chamber temperature control. "
                     "This option activates the emitting of an M191 command before the \"machine_start_gcode\"\n which sets the chamber temperature and waits until it is reached. "
                     "In addition, it emits an M141 command at the end of the print to turn off the chamber heater, if present.\n\n"
                     "This option relies on the firmware supporting the M191 and M141 commands either via macros or natively and is usually used when an active chamber heater is installed.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBools{false});

    def = this->add("chamber_temperature", coInts);
    def->label = L("Chamber temperature");
    def->tooltip = L("For high-temperature materials like ABS, ASA, PC, and PA, a higher chamber temperature can help "
                     "suppress or reduce warping and potentially lead to higher interlayer bonding strength. "
                     "However, at the same time, a higher chamber temperature will reduce the efficiency of air "
                     "filtration for ABS and ASA.\n\n"
                     "For PLA, PETG, TPU, PVA, and other low-temperature materials, this option should be disabled "
                     "(set to 0) as the chamber temperature should be low to avoid extruder clogging caused by "
                     "material softening at the heat break.\n\n"
                     "If enabled, this parameter also sets a G-code variable named chamber_temperature, which can be "
                     "used to pass the desired chamber temperature to your print start macro, or a heat soak macro "
                     "like this: PRINT_START (other variables) CHAMBER_TEMP=[chamber_temperature]. "
                     "This may be useful if your printer does not support M141/M191 commands, or if you desire "
                     "to handle heat soaking in the print start macro if no active chamber heater is installed."
                    );
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Chamber temperature");
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts{0});

    def = this->add("chamber_minimal_temperature", coInts);
    def->label = L("Minimal");
    def->tooltip = L("This is the chamber temperature at which printing should start, while the chamber continues heating "
                     "toward the \"Target\" chamber temperature. For example, set the Target to 60 and the Minimal to 50 to "
                     "begin printing once the chamber reaches 50℃, without waiting for the full 60℃.\n\n"
                     "It sets a G-code variable named chamber_minimal_temperature, which can be passed to your print start macro "
                     "or a heat soak macro, like this: PRINT_START (other variables) CHAMBER_MIN_TEMP=[chamber_minimal_temperature].\n\n"
                     "Unlike the \"Target\" chamber temperature, this option does not emit any M141/M191 commands; it only exposes "
                     "the value to your custom G-code. It should not exceed the \"Target\" chamber temperature.");
    def->sidetext = u8"℃" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Chamber minimal temperature");
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts{0});

    def = this->add("nozzle_temperature", coInts);
    def->label = L("Other layers");
    def->tooltip = L("Nozzle temperature for layers after the initial one.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->full_label = L("Nozzle temperature");
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts { 200 });

    def = this->add("nozzle_temperature_range_low", coInts);
    def->label = L("Min");
    //def->tooltip = L("");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts { 190 });

    def = this->add("nozzle_temperature_range_high", coInts);
    def->label = L("Max");
    //def->tooltip = L("");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts { 240 });

    def = this->add("head_wrap_detect_zone", coPoints);
    def->label = "Head wrap detect zone"; //do not need translation
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionPoints{});

    def = this->add("detect_thin_wall", coBool);
    def->label = L("Detect thin wall");
    def->category = L("Strength");
    // EdgeSlicer (Fine detail P1): say what it does and which generator it belongs to.
    def->tooltip = L("Classic wall generator only. Parts thinner than two lines are printed as one line of their own width, "
                     "down to a third of the nozzle, instead of being left out. Such a line is open, with its own start and end. "
                     "Fine detail turns this on by itself.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer, Fine detail (tests/design_arachne_thin_features.md, P2). Region keys: global, per object and
    // per modifier. Off (the default and what every older project and preset loads as) is the walls as before.
    def = this->add("fine_detail", coEnum);
    def->label = L("Fine detail");
    def->category = L("Quality");
    def->tooltip = L("Lets features narrower than a wall, such as thin text strokes, print with a thinner line instead of "
                     "being widened to the Thinnest line. Walls of a normal thickness are printed exactly as with Off.\n"
                     "Off: as before.\n"
                     "Balanced: thin features may go down to 60% of the nozzle (a 0.28 mm line on a 0.4 nozzle).\n"
                     "Fine text: down to 45% of the nozzle (a 0.22 mm line on a 0.4 nozzle), and features down to 15% of "
                     "the nozzle are printed instead of skipped.\n"
                     "Custom: use the two values below.\n"
                     "A line is never made narrower than the layer is tall, so for the finest text lower the layer height. "
                     "The first layer keeps its own Thinnest line, first layer. "
                     "With the Classic wall generator any level other than Off turns on Detect thin wall. "
                     "Thin lines print no faster than Fine detail speed.");
    def->enum_keys_map = &ConfigOptionEnum<FineDetailLevel>::get_enum_values();
    def->enum_values.push_back("off");
    def->enum_values.push_back("balanced");
    def->enum_values.push_back("fine_text");
    def->enum_values.push_back("custom");
    def->enum_labels.push_back(L("Off"));
    def->enum_labels.push_back(L("Balanced"));
    def->enum_labels.push_back(L("Fine text"));
    def->enum_labels.push_back(L("Custom"));
    def->mode = comAdvanced; // owner 2026-11-25: the Thin features group is not in Basic
    def->set_default_value(new ConfigOptionEnum<FineDetailLevel>(FineDetailLevel::Off));

    def = this->add("thin_feature_line_width", coPercent);
    def->label = L("Thinnest line for thin features");
    def->category = L("Quality");
    def->tooltip = L("Used while Fine detail is on. The narrowest line a feature thinner than a wall is printed with; "
                     "a feature between this and the Thinnest line is printed at its own width. It does not change "
                     "when a wall splits into two lines. Values above the Thinnest line act as the Thinnest line, and the "
                     "line is never narrower than the layer is tall. "
                     "Choosing Balanced or Fine text writes its value here; changing it sets Fine detail to Custom. "
                     "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 10;
    def->max = 100;
    def->set_default_value(new ConfigOptionPercent(60));

    def = this->add("thin_feature_min_size", coPercent);
    def->label = L("Skip thin features thinner than");
    def->category = L("Quality");
    def->tooltip = L("Used while Fine detail is on. Features thinner than this are not printed. 0 means the same as "
                     "Skip features thinner than; a larger value than that acts as that. "
                     "Choosing Balanced or Fine text writes its value here; changing it sets Fine detail to Custom. "
                     "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->max = 100;
    def->set_default_value(new ConfigOptionPercent(0));

    def = this->add("fine_detail_speed", coFloat);
    def->label = L("Fine detail speed");
    def->category = L("Quality");
    def->tooltip = L("Used while Fine detail is on. Wall lines narrower than the Thinnest line print no faster than this. "
                     "A line narrower than the nozzle needs a slower speed to come out clean. 0 leaves their speed alone.");
    def->sidetext = L("mm/s");
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(50.));

    def = this->add("change_filament_gcode", coString);
    def->label = L("Change filament G-code");
    def->tooltip = L("This G-code is inserted when filament is changed, including T commands to trigger tool change.");
    def->multiline = true;
    def->full_width = true;
    def->height = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("change_extrusion_role_gcode", coString);
    def->label = L("Change extrusion role G-code");
    def->tooltip = L("This G-code is inserted when the extrusion role is changed.");
    def->multiline = true;
    def->full_width = true;
    def->height = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("process_change_extrusion_role_gcode", coString);
    def->label = L("Change extrusion role G-code (process)");
    def->tooltip = L("This G-code is inserted when the extrusion role is changed. It runs after the machine and filament extrusion role G-code.");
    def->multiline = true;
    def->full_width = true;
    def->height = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionString());

    def = this->add("filament_change_extrusion_role_gcode", coStrings);
    def->label = L("Change extrusion role G-code (filament)");
    def->tooltip = L("This G-code is inserted when the extrusion role is changed for the active filament.");
    def->multiline = true;
    def->full_width = true;
    def->height = 5;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionStrings{ "" });

    def = this->add("top_surface_line_width", coFloatOrPercent);
    def->label = L("Top surface");
    def->category = L("Quality");
    def->tooltip = L("Line width for top surfaces. If expressed as a %, it will be computed over the nozzle diameter.");
    def->sidetext = L("mm or %");
    def->ratio_over = "nozzle_diameter";
    def->min = 0;
    def->max = 1000;
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0., false));

    def = this->add("top_surface_speed", coFloats);
    def->label = L("Top surface");
    def->category = L("Speed");
    def->tooltip = L("Speed of top surface infill which is solid.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 100 });

    def = this->add("top_shell_layers", coInt);
    def->label = L("Top shell layers");
    def->category = L("Strength");
    def->sidetext = L("layers"); // ORCA add side text
    def->tooltip = L("This is the number of solid layers of top shell, including the top "
                     "surface layer. When the thickness calculated by this value is thinner "
                     "than top shell thickness, the top shell layers will be increased.");
    def->full_label = L("Top solid layers");
    def->min = 0;
    def->set_default_value(new ConfigOptionInt(4));

    def = this->add("resin_well_mode", coEnum);
    def->label = L("Resin wells");
    def->category = L("Strength");
    def->tooltip = L("Make flat areas hold poured resin. The walls around each well are at least two lines wide and have no seam gap, "
                     "and its floor is solid. Set it on the whole object, or on one part to fill only that part.\n"
                     "Seal recesses: only tighten the recesses the model already has. Also done with every other choice.\n"
                     "Lower the highest tops: cut a pocket into each flat top at the full height of the object or part, for example "
                     "the letters.\n"
                     "Lower the backdrop: cut a pocket into each flat top below that. What stands on it stays.\n"
                     "Lower all tops: both.\n"
                     "Border: add a wall along the outer edge and around holes, from the backdrop up to the top of the object.\n"
                     "Areas that can't hold resin are left as they are. Printed walls can still leak: test with water or a thin first "
                     "coat.");
    def->enum_keys_map = &ConfigOptionEnum<ResinWellMode>::get_enum_values();
    def->enum_values = {"off", "seal", "lower_highest", "lower_backdrop", "lower_all", "border"};
    def->enum_labels = {L("Off"), L("Seal recesses"), L("Lower the highest tops"), L("Lower the backdrop"), L("Lower all tops"), L("Border")};
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<ResinWellMode>(ResinWellMode::Off));

    def = this->add("resin_rim_layers", coInt);
    def->label = L("Well depth");
    def->category = L("Strength");
    def->sidetext = L("layers");
    def->tooltip = L("How many layers the \"Lower\" choices of Resin wells cut into a top. The object keeps its height. "
                     "A well is cut less deep where fewer than three solid layers would remain below it. 0 uses 3 layers.");
    def->min = 0;
    def->mode = comAdvanced;
    // Without a mode the depth does nothing, so a project that stores neither key has no wells.
    def->set_default_value(new ConfigOptionInt(ResinWells::DEFAULT_DEPTH));

    def = this->add("resin_rim_wall_loops", coInt);
    def->label = L("Well wall loops");
    def->category = L("Strength");
    def->tooltip = L("Number of walls around a resin well, at least 2. The wall left or added at an outer edge is this many lines wide. "
                     "Set to 0 to use Wall loops.");
    def->min = 0;
    def->max = 1000;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("inset_depth", coFloat);
    def->label = L("Inset depth");
    def->category = L("Strength");
    def->sidetext = L("mm");	// millimeters, CIS languages need translation
    def->tooltip = L("How far the painted area is sunk, measured square to the surface. Flat tops use whole layers. "
                     "In a side face, the ceiling may sag above about 2 mm.");
    def->min = 0.05;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.6));

    // More depths, for the other paint of the Inset tool. 0: not set, as Depth 1.
    for (const auto &[key, label] : { std::pair<const char *, const char *>{ "inset_depth_2", L("Inset depth 2") },
                                      std::pair<const char *, const char *>{ "inset_depth_3", L("Inset depth 3") },
                                      std::pair<const char *, const char *>{ "inset_depth_4", L("Inset depth 4") } }) {
        def = this->add(key, coFloat);
        def->label = label;
        def->category = L("Strength");
        def->sidetext = L("mm");	// millimeters, CIS languages need translation
        def->tooltip = L("One more depth for painted insets, for the areas painted with it. 0 uses Inset depth.");
        def->min = 0;
        def->max = 10;
        def->mode = comAdvanced;
        def->set_default_value(new ConfigOptionFloat(0.));
    }

    def = this->add("inset_edge_wall", coBool);
    def->label = L("Keep a wall at the edge");
    def->category = L("Strength");
    def->tooltip = L("Leaves a wall along the outside and around holes, so a painted top becomes a pocket.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("top_shell_thickness", coFloat);
    def->label = L("Top shell thickness");
    def->category = L("Strength");
    def->tooltip = L("The number of top solid layers is increased when slicing if the thickness calculated by top shell layers is "
                     "thinner than this value. This can avoid having too thin shell when layer height is small. 0 means that "
                     "this setting is disabled and thickness of top shell is absolutely determined by top shell layers.");
    def->full_label = L("Top shell thickness");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.6));

    // Bambu Studio's key, same name and type so Bambu projects/presets import 1:1. Bambu's own
    // definition is min 1 / default 4 and always sets the depth; ours adds 0 = "follow the top
    // shell" (today's behaviour, the default), so an EdgeSlicer project slices exactly as before
    // until the user sets a value. A Bambu value (always >= 1) is taken as-is on import; Export
    // Bambu 3MF writes the depth our shell settings give in place of 0 (BambuExport.cpp).
    // Consumed by MultiMaterialSegmentation.cpp's compute_layer_color_stat().
    def = this->add("top_color_penetration_layers", coInt);
    def->label = L("Top paint penetration layers");
    def->category = L("Strength");
    def->sidetext = L("layers");
    def->tooltip = L("How many layers deep the colour painted on a top surface is carried into the object, "
                     "counting the top surface layer itself.\n"
                     "0 means the same depth as the top shell (top shell layers or top shell thickness, "
                     "whichever is deeper).\n"
                     "More layers give a more solid colour, but cost more filament changes and purge.");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("top_surface_density", coPercent);
    def->label = L("Top surface density");
    def->category = L("Strength");
    def->tooltip = L("Density of top surface layer. A value of 100% creates a fully solid, smooth top layer. "
                     "Reducing this value results in a textured top surface, according to the chosen top surface pattern. "
                     "A value of 0% will result in only the walls on the top layer being created. "
                     "For walls-only layers more than one layer deep, with a real top surface below them, use Resin wells. "
                     "Intended for aesthetic or functional purposes, not to fix issues such as over-extrusion.");
    def->sidetext = ("%");
    def->min = 0;
    def->max = 100;
    def->set_default_value(new ConfigOptionPercent(100));

    def           = this->add("bottom_surface_density", coPercent);
    def->label    = L("Bottom surface density");
    def->category = L("Strength");
    def->tooltip = L("Density of the bottom surface layer. "
                     "Intended for aesthetic or functional purposes, not to fix issues such as over-extrusion.\n"
                     "WARNING: Lowering this value may negatively affect bed adhesion.");
    def->sidetext = ("%");
    def->min      = 10;
    def->max      = 100;
    def->set_default_value(new ConfigOptionPercent(100));

    def           = this->add("separated_infills", coBool);
    def->label    = L("Separated infills");
    def->category = L("Strength");
    def->tooltip  = L("Centers the internal infill of each part on itself, as if it were sliced on its own, instead of on the "
                       "whole assembly. Parts that touch or overlap are treated as one body and share a center; separate parts "
                       "(or distinct 3D objects) each get their own.\n"
                       "Useful when an assembly groups several objects that should each keep a consistent, self-centered infill.\n"
                       "Adaptive Cubic and Support Cubic always center each part on itself, and Lightning infill is generated for "
                       "the whole object and is unaffected.");
    def->mode     = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionBool(false));

    def                = this->add("center_of_surface_pattern", coEnum);
    def->label         = L("Center surface pattern on");
    def->category      = L("Strength");
    def->tooltip       = L("Chooses where the centering point of centered top/bottom surface patterns (Archimedean Chords, "
                                 "Octagram Spiral) is placed.\n"
                                 " - Each Surface: centers the pattern on every individual surface region, so each island is symmetric on its own.\n"
                                 " - Each Model: centers the pattern on each connected body. Parts that touch or overlap share one center; "
                                 "parts detached from the rest each get their own.\n"
                                 " - Each Assembly: uses a single shared center for the whole object or assembly.");
    def->enum_keys_map = &ConfigOptionEnum<CenterOfSurfacePattern>::get_enum_values();
    def->enum_values.push_back("each_surface");
    def->enum_values.push_back("each_model");
    def->enum_values.push_back("each_assembly");
    def->enum_labels.push_back(L("Each Surface"));
    def->enum_labels.push_back(L("Each Model"));
    def->enum_labels.push_back(L("Each Assembly"));
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->set_default_value(new ConfigOptionEnum<CenterOfSurfacePattern>(CenterOfSurfacePattern::Each_Surface));

    def = this->add("travel_speed", coFloats);
    def->label = L("Travel");
    def->tooltip = L("Speed of travel which is faster and without extrusion.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 120 });

    def = this->add("travel_speed_z", coFloat);
    //def->label = L("Z travel");
    //def->tooltip = L("Speed of vertical travel along z axis. "
    //                 "This is typically lower because build plate or gantry is hard to be moved. "
    //                 "Zero uses the active travel speed. Z travel is capped by a positive machine_max_speed_z.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("wipe", coBools);
    def->label = L("Wipe while retracting");
    def->tooltip = L("Move nozzle along the last extrusion path when retracting to clean any leaked material on the nozzle. "
                     "This can minimize blobs when printing a new part after traveling.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBools { false });

    def = this->add("wipe_distance", coFloats);
    def->label = L("Wipe Distance");
    def->tooltip = L("Describe how long the nozzle will move along the last path when retracting.\n\n"
                     "Depending on how long the wipe operation lasts, how fast and long the extruder/filament retraction settings are, "
                     "a retraction move may be needed to retract the remaining filament.\n\n"
                     "Setting a value in the retract amount before wipe setting below will perform any excess retraction before the wipe, else it will be performed after.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats { 1. });

    def = this->add("enable_prime_tower", coBool);
    def->label = L("Enable");
    def->tooltip = L("The wiping tower can be used to clean up the residue on the nozzle and stabilize the chamber pressure inside the nozzle, "
                    "in order to avoid appearance defects when printing objects.");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    // H2 preload: load every filament the plate uses during the first layer, through the prime
    // tower, instead of at the layer where each one is first needed. Dual-extruder Bambu machines
    // (H2D/H2C/X2D) only - the UI hides it elsewhere and ToolOrdering gates on the same condition
    // (DynamicPrintConfig::support_different_extruders), the way preheat_time is dual-extruder only.
    // See docs/superpowers/specs/2026-09-07-h2-preload-filaments.md.
    def = this->add("preload_all_filaments", coBool);
    def->label = L("Preload all filaments");
    def->tooltip = L("Loads every filament used on the plate during the first layer through the prime tower, "
                     "so later colour changes do not pause mid-layer. Costs one purge per filament at the start "
                     "of the print. Requires the prime tower.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Per-object prime towers (tests/design_per_object_prime_towers.md, PR 3): print by object with more than one copy
    // turns the prime tower off (normalize_fdm_2). With this on, a Bambu-style (Type 1) tower stays on and every copy
    // that changes filament gets its own small tower beside it, printed inside that copy's block.
    def = this->add("prime_tower_per_object", coBool);
    def->label = L("Prime tower per object");
    def->tooltip = L("With print sequence By object, give each multi-colour object its own small prime tower beside it, "
                     "printed with that object. At most 4 towers per plate.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Per-object prime towers, PR 5: the object setting that drops one object's tower (design D13), and where the user
    // dragged a tower (offset from the copy's bounding-box centre to the tower's front left corner; 0, 0 is automatic).
    def = this->add("object_prime_tower", coBool);
    def->label = L("Prime tower for this object");
    def->category = L("Support");
    def->tooltip = L("With Prime tower per object on, this object gets its own prime tower. Turn it off for an object "
                     "whose colour changes need no priming.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("prime_tower_offset_x", coFloat);
    def->label = L("Prime tower offset X");
    def->tooltip = L("Where this object's prime tower was moved to, from the object's centre. 0 places it automatically.");
    def->sidetext = L("mm");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("prime_tower_offset_y", coFloat);
    def->label = L("Prime tower offset Y");
    def->tooltip = L("Where this object's prime tower was moved to, from the object's centre. 0 places it automatically.");
    def->sidetext = L("mm");
    def->mode = comDevelop;
    def->cli = ConfigOptionDef::nocli;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("flush_volumes_vector", coFloats);
    // BBS: remove _L()
    def->label = ("Purging volumes - load/unload volumes");
    //def->tooltip = L("This vector saves required volumes to change from/to each tool used on the "
    //                 "wipe tower. These values are used to simplify creation of the full purging "
    //                 "volumes below.");

    // BBS: change 70.f => 140.f
    def->set_default_value(new ConfigOptionFloats { 140.f, 140.f, 140.f, 140.f, 140.f, 140.f, 140.f, 140.f });

    def = this->add("flush_volumes_matrix", coFloats);
    def->label = L("Purging volumes");
    //def->tooltip = L("This matrix describes volumes (in cubic milimetres) required to purge the"
    //                 " new filament on the wipe tower for any given pair of tools.");
    // BBS: change 140.f => 280.f
    def->set_default_value(new ConfigOptionFloats {   0.f, 280.f, 280.f, 280.f,
                                                    280.f,   0.f, 280.f, 280.f,
                                                    280.f, 280.f,   0.f, 280.f,
                                                    280.f, 280.f, 280.f,   0.f });

    def = this->add("flush_multiplier", coFloat);
    def->label = L("Flush multiplier");
    def->tooltip = L("The actual flushing volumes is equal to the flush multiplier multiplied by the flushing volumes in the table.");
    //def->sidetext = "";
    // Edge: 1.0, as in Bambu Studio and ElegooSlicer (upstream Orca uses 0.3). A new project starts with the
    // printer's printer_flush_multiplier (PresetBundle::resolve_flush_multiplier); a project file keeps its own.
    def->set_default_value(new ConfigOptionFloat(1.0));

    // Edge: the printer's own flush multiplier. A vendor profile may set it (Anycubic Kobra X: 0.7). A change made
    // in the Flushing volumes dialog is kept per printer in the app config and wins over this value.
    def = this->add("printer_flush_multiplier", coFloat);
    def->label = L("Flush multiplier");
    def->tooltip = L("The flush multiplier a project starts with on this printer. The actual flushing volumes are "
                     "the flushing volumes in the table multiplied by the flush multiplier.");
    def->min = 0;
    def->max = 3;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloat(1.0));

    // Ultra (dual-nozzle): keys consumed by the filament->nozzle grouping compute (get_recommended_filament_maps).
    def = this->add("flush_multiplier_fast", coFloats);
    def->label = L("Flush multiplier (Fast mode)");
    def->tooltip = L("The flush multiplier used in fast purge mode.");
    def->set_default_value(new ConfigOptionFloats{1.2});

    def = this->add("group_algo_with_time", coBool);
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("machine_switch_extruder_time", coFloat);
    def->label = L("Extruder switch time");
    def->tooltip = L("Time to switch extruder. For statistics only");
    def->min = 0;
    def->sidetext = L("s");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5));

    // NOTE: filament_ids already has an option def earlier in this file; do NOT re-add it here (a second
    // this->add would just be a redundant registration). Only the struct member (PrintConfig.hpp) was missing.

    def = this->add("extruder_nozzle_stats", coStrings);
    def->set_default_value(new ConfigOptionStrings{});

    // BBS
    def = this->add("prime_volume", coFloat);
    def->label = L("Prime volume");
    // Review S2 (#1052): greyed out on Bambu Lab printers (ConfigManipulation), whose tower primes the filament value.
    def->tooltip = L("The volume of material to prime extruder on tower.\n\n"
                     "Not used on Bambu Lab printers: their prime tower primes each filament's own volume, "
                     "\"Prime volume on filament change\" on the filament's Multimaterial page.");
    def->sidetext = u8"mm³";	// cubic milimeters, don't need translation
    def->min = 1.0;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(45.));

    def = this->add("wipe_tower_x", coFloats);
    //def->label = L("Position X");
    //def->tooltip = L("X coordinate of the left front corner of a wipe tower.");
    //def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comDevelop;
    // BBS: change data type to floats to add partplate logic
    def->set_default_value(new ConfigOptionFloats{ 15. });

    def = this->add("wipe_tower_y", coFloats);
    //def->label = L("Position Y");
    //def->tooltip = L("Y coordinate of the left front corner of a wipe tower.");
    //def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comDevelop;
    // BBS: change data type to floats to add partplate logic
    def->set_default_value(new ConfigOptionFloats{ 220. });

    def = this->add("prime_tower_width", coFloat);
    def->label = L("Width");
    def->tooltip = L("Width of the prime tower.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 2.0;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(60.));

    def = this->add("wipe_tower_rotation_angle", coFloat);
    def->label = L("Wipe tower rotation angle");
    def->tooltip = L("Wipe tower rotation angle with respect to X axis. The tower turns about its front left corner; "
                     "the Rotate tool (R) on the tower in the 3D view sets this angle too, turning the tower about its centre.\n"
                     "Not available for the Bambu Lab prime tower used on Bambu Lab printers, which is always printed unrotated.");
    def->sidetext = "°";	// degrees, don't need translation
    def->min = -360.;
    def->max = 360.;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("prime_tower_brim_width", coFloat);
    def->label = L("Brim width");
    def->tooltip = L("Width of the brim. A negative value is the \"auto\" sentinel used by the Bambu Lab, Flashforge and Qidi process profiles: the brim then grows with the tower height (8 mm from 100 mm up).");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    // 128 of the process profiles shipped in resources/profiles (107 BBL, 12 Qidi, 9 Flashforge)
    // set this to -1, upstream BambuStudio's "auto" sentinel (upstream PrintConfig.cpp:6247 also
    // declares min = -1). The GUI has always sliced them with that value; only the CLI runs the
    // range check in Slic3r::validate() (PrintConfig.cpp, "Out of range validation"), so declaring
    // min = 0 made every BBL/Qidi/Flashforge preset unsliceable from the command line without an
    // override. Declaring the range the shipped data actually uses fixes the CLI and leaves the
    // GUI slicing result untouched. The Bambu Lab generator (WipeTower) resolves -1 to Bambu Studio's
    // height-based auto brim, like estimate_wipe_tower_footprint(); WipeTower2 still prints no brim.
    def->min = -1.;
    def->set_default_value(new ConfigOptionFloat(3.));

    def = this->add("prime_tower_brim_chamfer", coBool);
    def->label = L("Brim chamfer");
    def->tooltip = L("Enable gradual layer-by-layer reduction of the brim around the prime tower. "
                     "This creates a chamfered/tapered effect, reducing material usage while "
                     "maintaining first layer adhesion.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("prime_tower_brim_chamfer_max_width", coFloat);
    def->label = L("Max chamfer width");
    def->tooltip = L("Maximum width of the chamfer zone measured from the tower perimeter. "
                     "The brim will reduce within this distance. Larger values create a more "
                     "gradual taper but take more layers to complete.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comDevelop;
    def->min = 0.;
    def->set_default_value(new ConfigOptionFloat(4.0));

    def = this->add("wipe_tower_cone_angle", coFloat);
    def->label = L("Stabilization cone apex angle");
    def->tooltip = L("Angle at the apex of the cone that is used to stabilize the wipe tower. "
                     "Larger angle means wider base.");
    def->sidetext = "°";	// degrees, don't need translation
    def->mode = comAdvanced;
    def->min = 0.;
    def->max = 90.;
    def->set_default_value(new ConfigOptionFloat(30.0));
    
    def = this->add("wipe_tower_max_purge_speed", coFloat);
    def->label = L("Maximum wipe tower print speed of out wall");
    def->tooltip = L("Maximum wipe tower print speed of out wall.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->mode = comAdvanced;
    def->min = 10;
    def->set_default_value(new ConfigOptionFloat(90.));

    // Bambu Studio 2.9.1 prime tower options (PrintConfig.cpp:7119-7160) that the Type 1 tower
    // (Bambu Lab printers) honours here. All default to 0 = the behaviour before they existed.
    def           = this->add("prime_tower_acceleration", coFloat);
    def->label    = L("Prime tower acceleration");
    def->tooltip  = L("The acceleration used for prime tower extrusions, with travels inside the tower at the travel "
                      "acceleration. Does not affect the first layer. 0 means the tower sets no acceleration of its own. "
                      "Bambu Lab printers (Type 1 tower) only.");
    def->sidetext = u8"mm/s²";	// milimeters per second per second, don't need translation
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def           = this->add("prime_tower_line_width", coFloat);
    def->label    = L("Prime tower line width");
    def->tooltip  = L("Line width of the prime tower walls, purge lines and brim. 0 means 1.25 times the nozzle diameter. "
                      "Bambu Lab printers (Type 1 tower) only.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0;
    def->max      = 5;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    // Orca #10780 / #15035 (Bambu Studio): Type 1 tower block planner options.
    def           = this->add("prime_tower_infill_gap", coPercent);
    def->label    = L("Infill gap");
    def->tooltip  = L("Spacing of the purge lines in the prime tower, as a percentage of the line width. "
                      "Bambu Lab printers (Type 1 tower) only.");
    def->sidetext = "%";
    def->min      = 100;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(150));

    def          = this->add("prime_tower_enable_framework", coBool);
    def->label   = L("Internal ribs");
    def->tooltip = L("Enable internal ribs to increase the stability of the prime tower: every layer keeps the purge "
                     "blocks of the first layer. Bambu Lab printers (Type 1 tower) only.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def          = this->add("prime_tower_flat_ironing", coBool);
    def->label   = L("Flat ironing");
    def->tooltip = L("Iron the start of each purge flat with a small spiral travel after the wall gap. "
                     "Needs the wall gap. Bambu Lab printers (Type 1 tower) only.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Bambu Studio 2.9.1 (PrintConfig.cpp:7094-7312): the H3C tower speed model, the end-of-visit slowdown,
    // the purge-start line ironing and the side scrape after a tool change. Defaults are Bambu's, and are
    // the behaviour before these options existed.
    def           = this->add("prime_tower_feedrate_factor", coFloat);
    def->label    = L("Prime tower feedrate factor");
    def->tooltip  = L("Feedrate scaling factor for prime/wipe tower extrusion when hotends are handled as extruders. "
                      "It does not affect all tower travel moves. 1.0 means no change; values below 1.0 slow down, above 1.0 speed up. "
                      "On these printers the tower speed follows the filament's maximum volumetric speed instead of the "
                      "prime tower maximum speed.");
    def->mode     = comAdvanced;
    def->min      = 0.01;
    def->set_default_value(new ConfigOptionFloat(1.));

    def           = this->add("prime_tower_tail_speed_factor", coPercent);
    def->label    = L("Tail speed factor");
    def->tooltip  = L("Scale the printing speed of the last section printed each time before the toolhead leaves the prime tower "
                      "(the length is set by the tail slowdown volume) relative to the tower printing speed. That trailing section "
                      "may be the outer wall, a tool-change wipe or infill, whichever comes last. Lower values slow it down to soften "
                      "the flow change when moving back to the model. Does not affect the first layer. Printers that handle hotends "
                      "as extruders only.");
    def->sidetext = "%";
    def->mode     = comAdvanced;
    def->min      = 10;
    def->max      = 100;
    def->set_default_value(new ConfigOptionPercent(100));

    def           = this->add("prime_tower_tail_slowdown_volume", coFloat);
    def->label    = L("Tail slowdown volume");
    def->tooltip  = L("Only the final part printed each time before the toolhead leaves the prime tower, measured as this extruded "
                      "volume, is slowed down by the tail speed factor; the rest keeps the normal tower speed. That trailing part may "
                      "be the outer wall, a tool-change wipe or infill. Set to 0 to slow down the whole tower path of each visit. "
                      "Does not affect the first layer.");
    def->sidetext = u8"mm³";
    def->mode     = comAdvanced;
    def->min      = 0;
    def->set_default_value(new ConfigOptionFloat(10));

    def          = this->add("prime_tower_line_ironing", coBool);
    def->label   = L("Line ironing");
    def->tooltip = L("Enable line ironing for prime tower wipe paths: the start of each purge is ironed into the wall gap. "
                     "Bambu Lab printers (Type 1 tower) only.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def           = this->add("prime_tower_ironing_speed", coFloat);
    def->label    = L("Ironing speed");
    def->tooltip  = L("Speed of prime tower ironing movements.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->mode     = comAdvanced;
    def->min      = 1;
    def->max      = 100;
    def->set_default_value(new ConfigOptionFloat(10.));

    def          = this->add("prime_tower_side_scrape", coBool);
    def->label   = L("Side scrape after tool change");
    def->tooltip = L("After a tool change and before the wipe line, move the nozzle to the prime tower side wall and "
                     "do a diagonal lift scrape (travel only, no extrusion). This scrapes the oozed filament stub onto "
                     "the side wall instead of letting it pile up on the prime tower top surface. "
                     "Bambu Lab printers (Type 1 tower) only.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def                = this->add("prime_tower_side_scrape_face", coEnum);
    def->label         = L("Side scrape walls");
    def->tooltip       = L("Which pair of opposite prime tower walls the diagonal scrape runs on. "
                           "Note that enabling the side scrape always disables depth shrinkage of the prime "
                           "tower (the outer wall stays at the full depth on every layer), regardless of this "
                           "setting, so that the scrape can descend safely outside the walls.");
    def->enum_keys_map = &ConfigOptionEnum<SideScrapeFace>::get_enum_values();
    def->enum_values.emplace_back("left_right");
    def->enum_values.emplace_back("front_back");
    def->enum_labels.emplace_back(L("Left and right"));
    def->enum_labels.emplace_back(L("Front and back"));
    def->mode          = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SideScrapeFace>(sssfFrontBack));

    def           = this->add("prime_tower_side_scrape_length", coFloat);
    def->label    = L("Side scrape length");
    def->tooltip  = L("Horizontal distance the nozzle travels inward from the prime tower side wall during the diagonal scrape.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode     = comAdvanced;
    def->min      = 0.1;
    def->max      = 20;
    def->set_default_value(new ConfigOptionFloat(2.));

    def           = this->add("prime_tower_side_scrape_height", coFloat);
    def->label    = L("Side scrape lift height");
    def->tooltip  = L("How far the nozzle descends below the current wipe-tower top before the "
                      "diagonal scrape. The actual descent is clamped so the nozzle stays above the "
                      "wipe tower's brim and first layer (avoids hitting the brim or the bed when the "
                      "tower is still short). Layers with no room left for a descent get no scrape.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode     = comAdvanced;
    def->min      = 0.1;
    def->max      = 10;
    def->set_default_value(new ConfigOptionFloat(1.5));

    def           = this->add("prime_tower_side_scrape_speed", coFloat);
    def->label    = L("Side scrape speed");
    def->tooltip  = L("Movement speed of the diagonal side scrape.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->mode     = comAdvanced;
    def->min      = 1;
    def->max      = 2000;
    def->set_default_value(new ConfigOptionFloat(1400.));

    def           = this->add("prime_tower_side_scrape_wall_gap", coFloat);
    def->label    = L("Side scrape wall gap");
    def->tooltip  = L("Distance kept between the diagonal side scrape line and the prime tower outer wall. "
                      "A positive value keeps the scrape outside the wall; the outer wall position is taken as "
                      "the outermost of the current and previous layer walls at the scrape location so the "
                      "scrape never cuts into the tower.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode     = comAdvanced;
    def->min      = -2;
    def->max      = 10;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def           = this->add("prime_tower_side_scrape_point_spacing", coFloat);
    def->label    = L("Side scrape point spacing");
    def->tooltip  = L("Target distance between consecutive side scrape start points along one side wall. "
                      "Scrape starts are spread over both side walls so the ooze stubs do not pile up at a "
                      "single spot. The number of points is derived from this spacing and the length of the "
                      "straight part of the side wall, so the effective spacing can be smaller than requested "
                      "when the straight part is short.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode     = comAdvanced;
    def->min      = 0.5;
    def->max      = 50;
    def->set_default_value(new ConfigOptionFloat(1.));

    def           = this->add("prime_tower_side_scrape_along_length", coFloat);
    def->label    = L("Side scrape along-wall length");
    def->tooltip  = L("Upper bound for the empty travel along the side wall performed right after the diagonal "
                      "scrape, before the nozzle moves to the wipe line start. It smears the ooze stub further "
                      "along the wall. The travel never leaves the straight part of the side wall, so the actual "
                      "length is only the room left between the scrape start and the end of that straight part. "
                      "On a rib prime tower the straight part can be just a few millimetres, in which case the "
                      "travel is much shorter than the value set here.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode     = comAdvanced;
    def->min      = 0;
    def->max      = 50;
    def->set_default_value(new ConfigOptionFloat(2.));

    def           = this->add("prime_tower_wipe_speed", coFloat);
    def->label    = L("Tool change wipe speed");
    def->tooltip  = L("Speed of the wipe before a tool change, on the way to the prime tower. 0 means the normal wipe speed.");
    def->sidetext = "mm/s";	// milimeters per second, don't need translation
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def           = this->add("prime_tower_wipe_distance", coFloat);
    def->label    = L("Tool change wipe distance");
    def->tooltip  = L("Length of the wipe before a tool change. 0 means the filament's wipe distance.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min      = 0;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("wipe_tower_wall_type", coEnum);
    def->label = L("Wall type");
    def->tooltip = L("Wipe tower outer wall type.\n"
                    "1. Rectangle: The default wall type, a rectangle with fixed width and height.\n"
                    "2. Cone: A cone with a fillet at the bottom to help stabilize the wipe tower.\n"
                    "3. Rib: Adds four ribs to the tower wall for enhanced stability.");
    def->enum_keys_map = &ConfigOptionEnum<WipeTowerWallType>::get_enum_values();
    def->enum_values.emplace_back("rectangle");
    def->enum_values.emplace_back("cone");
    def->enum_values.emplace_back("rib");
    def->enum_labels.emplace_back("Rectangle");
    def->enum_labels.emplace_back("Cone");
    def->enum_labels.emplace_back("Rib");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<WipeTowerWallType>(wtwRectangle));

    def           = this->add("wipe_tower_extra_rib_length", coFloat);
    def->label    = L("Extra rib length");
    def->tooltip  = L("Positive values can increase the size of the rib wall, while negative values can reduce the size. "
                       "However, the size of the rib wall can not be smaller than that determined by the cleaning volume.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->max      = 300;
    def->mode     = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def           = this->add("wipe_tower_rib_width", coFloat);
    def->label    = L("Rib width");
    def->tooltip  = L("Rib width.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode     = comAdvanced;
    def->min      = 0;
    def->set_default_value(new ConfigOptionFloat(8));

    def          = this->add("wipe_tower_fillet_wall", coBool);
    def->label   = L("Fillet wall");
    def->tooltip = L("The wall of prime tower will fillet.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("wipe_tower_filament", coInt);
    def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
    def->label = L("Wipe tower");
    def->category = L("Extruders");
    def->tooltip = L("The extruder to use when printing perimeter of the wipe tower. "
                     "Set to 0 to use the one that is available (non-soluble would be preferred).");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(0));

    def          = this->add("wipe_tower_wall_gap", coBool);
    def->label   = L("Wall gap");
    def->tooltip = L("Create small gaps in the wipe tower outer wall at tool change entry points. "
                     "The first extrusion path after a filament change will enter through the gap, "
                     "leaving the filament blob on the gap edge instead of on the outer wall surface.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def          = this->add("wipe_tower_stagger_toolchange_start", coBool);
    def->label   = L("Stagger toolchange start");
    def->tooltip = L("Vary the prime tower entry point for toolchange wiping between layers. "
                     "This spreads startup ooze and ironing marks across several purge lines instead "
                     "of stacking them at the same wall gap.\n"
                     "The tower's first layer, local-Z dithering tool changes, and tower-interface "
                     "run-in changes keep the legacy start so the wall gap and the purge stay aligned.\n"
                     "On the Bambu Lab tower each block's tool changes take the four corners of the tower in turn "
                     "(the wall changes at every visit), with the wall gap and the purge direction following; "
                     "a plate with merged slabs of mixed nozzle sizes always does this.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Tower interface options: three behaviours of Bambu Studio's enable_tower_interface_features,
    // each on its own and for both tower generators. See GCode/WipeTowerInterface.hpp.
    def          = this->add("wipe_tower_interface_trigger", coEnum);
    def->label   = L("Interface features apply on");
    def->tooltip = L("Which prime tower tool changes count as a tower interface, where one material is purged onto a "
                     "different one, for the three tower interface options below.\n"
                     "Every tool change: all of them.\n"
                     "Material change: the two filaments differ in filament type, or only one of them is a support filament.\n"
                     "Material family change: the two filaments belong to different material families "
                     "(PLA and PLA-CF are one family, so are ABS and ASA, PETG and PCTG, the PA grades, TPU grades, PVA and BVOH; "
                     "support filaments form their own family). This is closest to Bambu Studio, which applies its interface "
                     "features where a different adhesion category starts on the tower.\n"
                     "The tower's first layer is never an interface.");
    def->enum_keys_map = &ConfigOptionEnum<TowerInterfaceTrigger>::get_enum_values();
    def->enum_values.emplace_back("every_toolchange");
    def->enum_values.emplace_back("material_change");
    def->enum_values.emplace_back("material_family_change");
    def->enum_labels.emplace_back(L("Every tool change"));
    def->enum_labels.emplace_back(L("Material change"));
    def->enum_labels.emplace_back(L("Material family change"));
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<TowerInterfaceTrigger>(titMaterialChange));

    // Orca #12266 (PrintConfig.cpp:8476).
    def          = this->add("enable_tower_interface_cooldown_during_tower", coBool);
    def->label   = L("Cool down from interface boost during prime tower");
    def->tooltip = L("When a tower interface raises the nozzle to the filament's tower interface temperature (\"Enable tower "
                     "interface features\" on the Bambu Lab tower, or \"Heat up for tower interfaces\"), set the print "
                     "temperature back right after that heat-up, at the start of the prime tower purge, so the nozzle cools "
                     "during the purge, instead of after it.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def          = this->add("wipe_tower_interface_temp", coBool);
    def->label   = L("Heat up for tower interfaces");
    def->tooltip = L("At a tower interface tool change, wait for the new filament's tower interface temperature (filament "
                     "setting) before purging it on the prime tower, and set the normal nozzle temperature again right after "
                     "the purge. A hotter first line bonds better onto a different material. Costs one heat-up wait per "
                     "interface.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def          = this->add("wipe_tower_interface_run_in", coBool);
    def->label   = L("Run in from outside the tower");
    def->tooltip = L("Start the purge outside the side of the tower and extrude from there into it, so the blob that "
                     "builds up while the pressure returns does not land on the tower. \"Run in type\" picks the tool changes.\n"
                     "This needs \"Wall gap\": the run-in line only ever enters the tower through a gap in its outer wall, "
                     "so it is greyed out and does nothing while wall gaps are off.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Edge (design_h2d_ooze_cooldown.md Rev 2): the run-in's own trigger, so it can work without the interface options.
    def          = this->add("wipe_tower_run_in_trigger", coEnum);
    def->label   = L("Run in type");
    def->tooltip = L("Default: runs on the tool changes \"Interface features apply on\" picks. The purge starts the "
                     "filament's full tower interface run-in distance outside the tower and runs in through a wall gap cut "
                     "on that layer and the three below, so the tower's area grows by that distance. Not used while "
                     "\"Enable tower interface features\" is on.\n\n"
                     "Nozzle changes: runs on every switch to the other nozzle, whatever the material (Bambu Lab tower). "
                     "The nozzle comes down just outside the tower wall, restoring the retracted filament on the way down, "
                     "and runs a thin line into the purge start, as long as the filament's tower interface run-in "
                     "distance. The tower's area grows by that distance.");
    def->enum_keys_map = &ConfigOptionEnum<TowerRunInTrigger>::get_enum_values();
    def->enum_values.emplace_back("interface");
    def->enum_values.emplace_back("nozzle_change");
    def->enum_labels.emplace_back(L("Default"));
    def->enum_labels.emplace_back(L("Nozzle changes"));
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<TowerRunInTrigger>(trtInterface));

    def          = this->add("wipe_tower_interface_extra_prime", coBool);
    def->label   = L("Extra prime at tower interfaces");
    def->tooltip = L("At a tower interface tool change, push extra filament through the standing nozzle before the purge to "
                     "rebuild the pressure lost in the tool change: the filament's tower interface extra prime length plus "
                     "2 mm, as Bambu Studio does. With \"Run in from outside the tower\" the prime happens at the run-in start, "
                     "outside the tower; otherwise at the start of the purge, in the wall gap when \"Wall gap\" is on.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Bambu Studio 2.9.1's switch for its tower interface features (Bambu PrintConfig.cpp:3617), read by the Type 1
    // tower and change_filament_gcode. The Bambu Lab H2D, H2C, X2D and H3C process presets turn it on, as in Bambu Studio.
    def          = this->add("enable_tower_interface_features", coBool);
    def->label   = L("Enable tower interface features");
    def->tooltip = L("Bambu Lab prime tower (Bambu Studio's interface features). On a contact layer, where a material "
                     "category starts or stops printing on the tower, a tool change starts its purge the filament's tower "
                     "interface run-in distance outside the tower, through wall gaps cut on that layer and the three below, "
                     "and the printer's change filament G-code runs its interface purge (is_prime_tower_interface: G150.1 and "
                     "M620.13 with the filament's tower interface purge volume and temperature on the H2 series and H3C). A "
                     "contact layer the tool changes do not fill is filled solid at the tower interface temperature, starting "
                     "outside the tower after an extra prime. While this is on, the three tower interface options below are "
                     "not used on this tower. Only the Bambu Lab tower uses it.");
    def->mode    = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("wiping_volumes_extruders", coFloats);
    def->label = L("Purging volumes - load/unload volumes");
    def->tooltip = L("This vector saves required volumes to change from/to each tool used on the "
                     "wipe tower. These values are used to simplify creation of the full purging "
                     "volumes below.");
    def->set_default_value(new ConfigOptionFloats { 70., 70., 70., 70., 70., 70., 70., 70., 70., 70.  });

    def = this->add("flush_into_infill", coBool);
    def->category = L("Flush options");
    def->label = L("Flush into objects' infill");
    def->tooltip = L("Purging after filament change will be done inside objects' infills. "
        "This may lower the amount of waste and decrease the print time. "
        "If the walls are printed with transparent filament, the mixed color infill will be seen outside. "
        "It will not take effect, unless the prime tower is enabled. "
        "The Snapmaker U1 can also use it without a prime tower: after a tool change, the new tool then primes in the infill before it prints walls. "
        "Just turn the prime tower off and this on: the printer option for it is already on there. "
        "With \"Exclude objects\" on, it primes only in the object that it prints next. This does not work when printing by object.");
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer, light wall protection (LightWallProtection.hpp).
    def = this->add("flush_light_wall_protection", coBool);
    def->category = L("Flush options");
    def->label = L("Protect light walls");
    def->tooltip = L("Keeps dark colors that are flushed into the infill from showing through light walls, such as white or yellow ones. "
        "Behind light walls, a solid band is printed in the color of the walls, and nothing is flushed into it. "
        "The infill further inside still takes the flush. "
        "This uses more filament and time, and what no longer fits into the infill goes to the prime tower or the purge chute. "
        "It only works together with \"Flush into objects' infill\", and not in areas with 0% sparse infill.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("flush_light_wall_depth", coFloat);
    def->category = L("Flush options");
    def->label = L("Protection depth");
    def->tooltip = L("How thick the solid band behind light walls is, measured from the inside of the walls. "
        "A thicker band hides more, but leaves less infill to flush into. "
        "Where the inside of a part is narrower than two bands, it is filled completely and takes no flush.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0.2;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.8));

    def = this->add("flush_light_wall_brightness", coPercent);
    def->category = L("Flush options");
    def->label = L("Light from brightness");
    def->tooltip = L("Walls count as light when the brightness of their filament color is at least this value: black is 0%, white is 100%. "
        "Yellow is about 93%, light gray about 80%. Lower the value to protect darker colors as well. "
        "A mixed color counts by the color it mixes to. A filament without a color is never protected.");
    def->sidetext = "%";
    def->min = 0;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(85));

    def = this->add("flush_into_support", coBool);
    def->category = L("Flush options");
    def->label = L("Flush into objects' support");
    def->tooltip = L("Purging after filament change will be done inside objects' support. "
        "This may lower the amount of waste and decrease the print time. "
        "It will not take effect, unless the prime tower is enabled. "
        "Ignored for an object whose Support interface filament source is set to "
        "Nearest wall - its support keeps the color already matched to it instead "
        "of being used for purging. "
        "The Snapmaker U1 can also use it without a prime tower, but only together with \"Flush into objects' infill\": "
        "after a tool change, the new tool then primes in the support too.");
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("flush_into_objects", coBool);
    def->category = L("Flush options");
    def->label = L("Flush into this object");
    def->tooltip = L("This object will be used to purge the nozzle after a filament change to save filament and decrease the print time. "
        "Colors of the objects will be mixed as a result. "
        "It will not take effect unless the prime tower is enabled.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("wipe_tower_bridging", coFloat);
    def->label = L("Maximal bridging distance");
    def->tooltip = L("Maximal distance between supports on sparse infill sections.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10.));

    def = this->add("wipe_tower_extra_spacing", coPercent);
    def->label = L("Wipe tower purge lines spacing");
    def->tooltip = L("Spacing of purge lines on the wipe tower.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 100.;
    def->max = 300.;
    def->set_default_value(new ConfigOptionPercent(100.));

    // Edge (design tests/design_type2_tower_material_blocks.md, D1/D12): WipeTower2 only; the Type 1 tower
    // always separates categories.
    def = this->add("wipe_tower_material_blocks", coBool);
    def->label = L("Separate materials");
    def->tooltip = L("Purges filaments of different material categories (PLA, PETG, TPU, support, ...) into separate bands of "
                     "the prime tower, so materials that do not bond are not purged onto each other. The category comes from "
                     "the filament type, or from the filament's Adhesiveness category when one is set. Makes the tower deeper "
                     "when the plate mixes categories; plates with one category are not changed. Mixed colour sublayer "
                     "tool changes purge into their material's band too, except with \"No sparse layers (beta)\", where the tower "
                     "is planned as without this option. "
                     "The tower's outer wall and brim are still printed by one filament per layer, which can change from "
                     "layer to layer.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Edge (design tests/design_tower_only_flush.md): X1 / X1 Carbon / X1E / P1P / P1S (PR 1) and the H2S, experimental (PR 3).
    def = this->add("flush_into_prime_tower", coBool);
    def->label = L("Flush into prime tower");
    def->tooltip = L("Flushes the old filament into the prime tower instead of the purge chute at each filament change. "
                     "The tower prints the filament's prime volume plus the flush volume (flush volumes x multiplier, less what "
                     "flushing into infill, objects or support takes), so it becomes much larger, and the purge speed is limited by "
                     "\"Maximum wipe tower print speed\" and the filament's max volumetric speed. A small amount still goes to the "
                     "chute (the cut, load and nozzle wipe), and any flush the tower cannot fully print stays at the chute. "
                     "Bambu Lab X1, X1 Carbon, X1E, P1P, P1S, A1, A1 mini and H2S only, with a prime tower and without per-object "
                     "prime towers. Experimental on the A1, A1 mini and H2S: the printer firmware may still purge during load.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    // Edge (tests/spike_shared_tool_pass.md, decision 4): the shared tool pass for objects of different layer heights.
    // S1 plans the groups (ToolOrdering::shared_pass()), S2 prints them (GCode::process_layer), S3 turns it on by default,
    // shows it outside Developer mode and groups plates without a prime tower too (owner D5).
    def = this->add("mixed_layering_shared_pass", coBool);
    def->label = L("Share tool changes between objects");
    def->tooltip = L("On a plate whose objects have different layer heights, prints layers of different objects that lie less "
                     "than the finest layer height apart in one pass per filament, so they share their tool changes: fewer "
                     "filament changes, less purging and a smaller prime tower. The nozzle rises above the higher object "
                     "between the objects. Only for objects at least 2 mm (or 3 nozzle diameters) apart from each other and "
                     "from the prime tower that share a filament, and only when it saves tool changes; plates without a prime "
                     "tower too (tool changers, filament changes between objects). Plates whose objects share one layer "
                     "height print as before.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("wipe_tower_extra_flow", coPercent);
    def->label = L("Extra flow for purging");
    def->tooltip = L("Extra flow used for the purging lines on the wipe tower. This makes the purging lines thicker or narrower "
                     "than they normally would be. The spacing is adjusted automatically.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 100.;
    def->max = 300.;
    def->set_default_value(new ConfigOptionPercent(100.));

    def = this->add("local_z_wipe_tower_purge_lines", coFloat);
    def->label = L("Local-Z mini wipe lines");
    def->tooltip = L("Number of purge lines reserved for each runtime Local-Z wipe tower toolchange. "
                     "Higher values improve cleanup but increase tower depth. "
                     "Only used when Local-Z dithering and the prime tower are enabled.");
    def->sidetext = L("lines");
    def->mode = comAdvanced;
    def->min = 1.0;
    def->set_default_value(new ConfigOptionFloat(3.0));

    def = this->add("idle_temperature", coInts);
    def->label = L("Idle temperature");
    def->tooltip = L("Nozzle temperature when the tool is currently not used in multi-tool setups. "
                     "This is only used when 'Ooze prevention' is active in Print Settings. Set to 0 to disable.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = 0;
    def->max = max_temp;
    def->set_default_value(new ConfigOptionInts{0});

    def = this->add("filament_tower_ironing_area", coFloats);
    def->label = L("Tower ironing area");
    def->tooltip = L("Ironing area for prime tower interface layer (where different materials meet).");
    def->sidetext = L("mm²");
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{4.});

    // Per-filament values of the tower interface options, under Bambu Studio's key names and with its
    // defaults (Bambu PrintConfig.cpp:2956-3000), so they load from and export to Bambu files as they are.
    def = this->add("filament_tower_interface_print_temp", coInts);
    def->label = L("Tower interface temperature");
    def->tooltip = L("Nozzle temperature this filament is purged at on a prime tower interface, used by \"Heat up for tower "
                     "interfaces\" and \"Enable tower interface features\" (process settings). -1 uses the top of the "
                     "recommended nozzle temperature range.");
    def->sidetext = u8"\u2103" /* °C */;	// degrees Celsius, don't need translation
    def->min = -1;
    def->max = max_temp;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInts{-1});

    def = this->add("filament_tower_interface_pre_extrusion_dist", coFloats);
    def->label = L("Tower interface run-in distance");
    def->tooltip = L("How far outside the prime tower this filament's purge starts at a tower interface, used by \"Run in from "
                     "outside the tower\" (process setting), where the prime tower's reserved area grows by this distance, and "
                     "by \"Enable tower interface features\" on contact layers, where it does not (as in Bambu Studio).");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{10.});

    def = this->add("filament_tower_interface_purge_volume", coFloats);
    def->label = L("Tower interface purge length");
    def->tooltip = L("Filament the printer purges at a prime tower contact layer tool change, where different materials meet, "
                     "with \"Enable tower interface features\" (process setting): the L of M620.13 in the change filament "
                     "G-code of the Bambu Lab H2 series and H3C. 0 skips that purge.");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{20.});

    def = this->add("filament_tower_interface_pre_extrusion_length", coFloats);
    def->label = L("Tower interface extra prime length");
    def->tooltip = L("Filament pushed through the nozzle before this filament's purge at a tower interface, used by \"Extra "
                     "prime at tower interfaces\" (process setting). 2 mm are always added, as in Bambu Studio. With "
                     "\"Enable tower interface features\" it is added to the unretract before a contact layer tool change.");
    def->sidetext = L("mm");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats{0.});

    def = this->add("xy_hole_compensation", coFloat);
    def->label = L("X-Y hole compensation");
    def->category = L("Quality");
    def->tooltip = L("Holes in objects will expand or contract in the XY plane by the configured value. "
                     "Positive values make holes bigger, negative values make holes smaller. "
                     "This function is used to adjust sizes slightly when the objects have assembling issues.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("xy_contour_compensation", coFloat);
    def->label = L("X-Y contour compensation");
    def->category = L("Quality");
    def->tooltip = L("Contours of objects will expand or contract in the XY plane by the configured value. "
                     "Positive values make contours bigger, negative values make contours smaller. "
                     "This function is used to adjust sizes slightly when the objects have assembling issues.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    // Bambu Studio 2.9.1 (PrintConfig.cpp:6923-7012): coefficient-based compensation of circular
    // holes and contours. Separate from the fixed X-Y hole / contour compensation above and from
    // the polyhole conversion below; the per-filament coefficients live with the filament.
    def = this->add("enable_circle_compensation", coBool);
    def->label = L("Auto circle contour-hole compensation");
    def->category = L("Quality");
    def->tooltip = L("Bambu Studio's automatic size compensation for circular holes and circular contours. Each circle "
                     "is offset by an amount computed from its diameter and the wall filament's compensation coefficients, "
                     "and circles below the filament's diameter limit (50 mm by default) print their walls at the filament's "
                     "compensation speed. This is separate from the fixed X-Y hole and contour compensation, which are "
                     "switched off while this is on, and from polyhole conversion. Bambu Lab ships coefficients for PLA Basic, "
                     "PLA CF, PET CF, PETG CF and PETG HF; other filaments use the defaults.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("circle_compensation_manual_offset", coFloat);
    def->label = L("Circle compensation offset");
    def->category = L("Quality");
    def->tooltip = L("Extra offset added to the auto circle compensation, half of it on each side of the circle wall: "
                     "positive values make compensated holes larger and contours smaller (a looser fit), "
                     "negative values the opposite. The same arithmetic as Bambu Studio, so its projects print the same sizes.");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("apply_scarf_seam_on_circles", coBool);
    def->label = L("Scarf seam on compensated circles");
    def->category = L("Quality");
    def->tooltip = L("Print the walls of circles compensated by the auto circle compensation with a scarf seam, "
                     "for better dimensional accuracy.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    // Per filament. Offset of a circle of diameter d with the compensation speed v (mm, mm/s):
    // contour: counter_coef_1 * v + counter_coef_2 * d + counter_coef_3, clamped to the contour limits,
    // positive grows the contour; hole: hole_coef_1 * v + hole_coef_2 * d + hole_coef_3, clamped to the
    // hole limits, positive grows the hole (Bambu: "the printed hole shrinks by this much").
    def = this->add("circle_compensation_speed", coFloats);
    def->label = L("Circle compensation speed");
    def->tooltip = L("Wall speed of circles compensated by the auto circle compensation; the compensation "
                     "coefficients were measured at this speed.");
    def->sidetext = L("mm/s");
    def->min = 0;
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{200});

    def = this->add("counter_coef_1", coFloats);
    def->label = L("Contour coefficient 1");
    def->tooltip = L("Auto circle compensation: contour offset per mm/s of the compensation speed.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0});

    def = this->add("counter_coef_2", coFloats);
    def->label = L("Contour coefficient 2");
    def->tooltip = L("Auto circle compensation: contour offset per mm of circle diameter.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0.025});

    def = this->add("counter_coef_3", coFloats);
    def->label = L("Contour coefficient 3");
    def->tooltip = L("Auto circle compensation: constant contour offset.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{-0.11});

    def = this->add("hole_coef_1", coFloats);
    def->label = L("Hole coefficient 1");
    def->tooltip = L("Auto circle compensation: hole offset per mm/s of the compensation speed.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0});

    def = this->add("hole_coef_2", coFloats);
    def->label = L("Hole coefficient 2");
    def->tooltip = L("Auto circle compensation: hole offset per mm of circle diameter.");
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{-0.025});

    def = this->add("hole_coef_3", coFloats);
    def->label = L("Hole coefficient 3");
    def->tooltip = L("Auto circle compensation: constant hole offset.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0.28});

    def = this->add("counter_limit_min", coFloats);
    def->label = L("Contour limit min");
    def->tooltip = L("Auto circle compensation: smallest contour offset.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{-0.04});

    def = this->add("counter_limit_max", coFloats);
    def->label = L("Contour limit max");
    def->tooltip = L("Auto circle compensation: largest contour offset.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0.05});

    def = this->add("hole_limit_min", coFloats);
    def->label = L("Hole limit min");
    def->tooltip = L("Auto circle compensation: smallest hole offset.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0.08});

    def = this->add("hole_limit_max", coFloats);
    def->label = L("Hole limit max");
    def->tooltip = L("Auto circle compensation: largest hole offset.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{0.25});

    def = this->add("diameter_limit", coFloats);
    def->label = L("Diameter limit");
    def->tooltip = L("Auto circle compensation: circles at least this large are still offset, but their walls keep "
                     "the normal speed and seam.");
    def->sidetext = "mm";
    def->mode = comDevelop;
    def->set_default_value(new ConfigOptionFloats{50});

    def = this->add("hole_to_polyhole", coBool);
    def->label = L("Convert holes to polyholes");
    def->category = L("Quality");
    def->tooltip = L("Search for almost-circular holes that span more than one layer and convert the geometry to polyholes."
                     " Use the nozzle size and the (biggest) diameter to compute the polyhole."
                     "\nSee http://hydraraptor.blogspot.com/2011/02/polyholes.html");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("hole_to_polyhole_threshold", coFloatOrPercent);
    def->label = L("Polyhole detection margin");
    def->category = L("Quality");
    // xgettext:no-c-format, no-boost-format
    def->tooltip = L("Maximum defection of a point to the estimated radius of the circle."
                     "\nAs cylinders are often exported as triangles of varying size, points may not be on the circle circumference."
                     " This setting allows you some leeway to broaden the detection."
                     "\nIn mm or in % of the radius.");
    def->sidetext = L("mm or %");
    def->max_literal = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloatOrPercent(0.01, false));

    def = this->add("hole_to_polyhole_twisted", coBool);
    def->label = L("Polyhole twist");
    def->category = L("Quality");
    def->tooltip = L("Rotate the polyhole every layer.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("hole_to_polyhole_max_edges", coInt);
    def->label = L("Maximum Polyhole edge count");
    def->category = L("Quality");
    def->tooltip = L("Maximum number of polyhole edges"
            "\nThis setting limits the amount of edges a polyhole can have");
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->min = 3;
    def->set_default_value(new ConfigOptionInt(50));

    def = this->add("thumbnails", coString);
    def->label = L("G-code thumbnails");
    def->tooltip = L("Picture sizes to be stored into a .gcode and .sl1 / .sl1s files, in the following format: \"XxY, XxY, ...\"");
    def->mode = comAdvanced;
    def->gui_type = ConfigOptionDef::GUIType::one_string;
    def->set_default_value(new ConfigOptionString("48x48/PNG,300x300/PNG"));

    def = this->add("thumbnails_format", coEnum);
    def->label = L("Format of G-code thumbnails");
    def->tooltip = L("Format of G-code thumbnails: PNG for best quality, JPG for smallest size, QOI for low memory firmware.");
    def->mode = comAdvanced;
    def->enum_keys_map = &ConfigOptionEnum<GCodeThumbnailsFormat>::get_enum_values();
    def->enum_values.push_back("PNG");
    def->enum_values.push_back("JPG");
    def->enum_values.push_back("QOI");
    def->enum_values.push_back("BTT_TFT");
    def->enum_values.push_back("COLPIC");
    def->enum_labels.push_back("PNG");
    def->enum_labels.push_back("JPG");
    def->enum_labels.push_back("QOI");
    def->enum_labels.push_back("BTT TT");
    def->enum_labels.push_back("ColPic");
    def->set_default_value(new ConfigOptionEnum<GCodeThumbnailsFormat>(GCodeThumbnailsFormat::PNG));

    def = this->add("use_relative_e_distances", coBool);
    def->label = L("Use relative E distances");
    def->tooltip = L("Relative extrusion is recommended when using \"label_objects\" option. "
                   "Some extruders work better with this option unchecked (absolute extrusion mode). "
                   "Wipe tower is only compatible with relative mode. It is recommended on "
                   "most printers. Default is checked.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("wall_generator", coEnum);
    def->label = L("Wall generator");
    def->category = L("Quality");
    def->tooltip = L("Classic wall generator produces walls with constant extrusion width and for "
        "very thin areas is used gap-fill. "
        "Arachne engine produces walls with variable extrusion width.");
    def->enum_keys_map = &ConfigOptionEnum<PerimeterGeneratorType>::get_enum_values();
    def->enum_values.push_back("classic");
    def->enum_values.push_back("arachne");
    def->enum_labels.push_back(L("Classic"));
    def->enum_labels.push_back(L("Arachne"));
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Arachne));

    // EdgeSlicer (Fine detail P1, D5): the Arachne keys below keep their keys and get labels and tooltips that say
    // what the print looks like. The old labels stay searchable (Search.cpp, search_alias_labels()).
    def = this->add("wall_transition_length", coPercent);
    def->label = L("Wall count change length");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. Where a part gets thinner and loses a wall, the change is spread over this length. "
        "Longer is smoother but leaves the lines off their ideal width for longer. "
        "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionPercent(100));

    def = this->add("wall_transition_filter_deviation", coPercent);
    def->label = L("Allowed width drift before changing wall count");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. How far a line may be squeezed or stretched to avoid adding a wall and dropping it "
        "again a moment later. Higher: fewer starts and stops and less travel, but a less even line width, which can "
        "under- or over-extrude. "
        "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionPercent(25));

    def = this->add("wall_transition_angle", coFloat);
    def->label = L("No centre line in corners sharper than");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. In a wedge or corner that opens faster than this angle no extra centre line is added. "
        "Lower: fewer short centre lines, but small unfilled tips in sharp corners. "
        "Higher: sharper corners are filled, with more short lines.");
    def->sidetext = "°";	// degrees, don't need translation
    def->mode = comAdvanced;
    def->min = 1.;
    def->max = 59.;
    def->set_default_value(new ConfigOptionFloat(10.));

    def = this->add("wall_distribution_count", coInt);
    def->label = L("Walls that absorb width changes");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. When a wall does not fit a whole number of lines, this many lines, counted from the "
        "middle, are made wider or narrower. 1 keeps all the outer lines at their set width.");
    def->mode = comAdvanced;
    def->min = 1;
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("min_feature_size", coPercent);
    def->label = L("Skip features thinner than");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. Parts of the model thinner than this are not printed at all. Anything thicker gets at "
                     "least one line. Lower it to keep hair-thin details; they are printed wider than they are (see "
                     "Thinnest line). The outer wall's inset (more with Precise wall) is taken off a feature before this "
                     "is compared. "
                     "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionPercent(25));

    def = this->add("min_length_factor", coFloat);
    def->label = L("Drop centre lines shorter than");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. Open centre lines shorter than this many times their own width are not printed, which "
    "saves short starts and stops. Higher values remove more and longer lines. "
    "A short wall that is all there is of an island, such as the tip of a spike, is always kept.\n\n"
    "NOTE: Bottom and top surfaces always use 0.5 to prevent visual gaps on the outside of the model. "
    "Adjust 'One wall threshold' in the Advanced settings below to adjust the sensitivity of what is considered a top-surface. "
    "'One wall threshold' is only visible if this setting is set above the default value of 0.5, or if single-wall top surfaces is enabled.");
    // EdgeSlicer: a factor of the line's own width (WallToolPaths::removeSmallLines), not millimetres.
    def->sidetext = "x";
    def->mode = comAdvanced;
    def->min = 0.0;
    def->max = 25.0;
    def->set_default_value(new ConfigOptionFloat(0.5));

    def = this->add("wall_maximum_resolution", coFloat);
    def->label = L("Maximum wall resolution");
    def->category = L("Quality");
    def->tooltip  = L("This value determines the smallest wall line segment length in mm. "
        "The smaller you set this value, the more accurate and precise the walls will be.");
    def->sidetext = L("mm");	// millimeters, CIS languages need translation
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->min = 0.005;
    def->max = 0.5f;
    def->set_default_value(new ConfigOptionFloat(0.5f));

    def = this->add("wall_maximum_deviation", coFloat);
    def->label = L("Maximum wall deviation");
    def->category = L("Quality");
    def->tooltip = L("The maximum deviation allowed when reducing the resolution for the 'Maximum wall resolution' setting. If you increase this, "
        "the print will be less accurate, but the G-Code will be smaller. 'Maximum wall deviation' limits 'Maximum wall resolution', "
        "so if the two conflict, 'Maximum wall deviation' takes precedence.");
    def->sidetext = L("mm");	// millimeters, CIS languages need translation
    def->mode = comAdvanced;   // upstream uses comExpert; this fork has no such tier
    def->min = 0.005f;
    def->max = 0.05f;
    def->set_default_value(new ConfigOptionFloat(0.025f));

    def = this->add("initial_layer_min_bead_width", coPercent);
    def->label = L("Thinnest line, first layer");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. Same as Thinnest line, for the first layer only, where it does all of that setting's "
                     "jobs (Fine detail and the odd / even minimums do not apply on the first layer). Wider lines stick "
                     "to the bed better; the nozzle diameter is a good value. "
                     "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionPercent(85));

    def = this->add("min_bead_width", coPercent);
    def->label = L("Thinnest line");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. The narrowest line the slicer prints. A detail thinner than this is printed this wide, "
        "so very fine text comes out bolder than drawn. Unless the odd / even minimums below are set, it also decides "
        "when a thin wall is printed as one wide line or two narrow ones: at 85% a wall up to about 1.6 line widths is "
        "one line, at 45% it becomes two from about 1.0. For thin text without changing the walls use Fine detail instead. "
        "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionPercent(85));

    def = this->add("min_odd_wall_line_width", coPercent);
    def->label = L("Minimum odd wall line width");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. Decides when a wall printed with one line (or an odd number of lines) becomes two: "
        "the single line splits once two lines would each be at least this wide. Lower splits thinner walls into two "
        "narrow lines; higher keeps one wide line longer. 0 means the same as Thinnest line, as before. "
        "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->max = 100;
    def->set_default_value(new ConfigOptionPercent(0));

    def = this->add("min_even_wall_line_width", coPercent);
    def->label = L("Minimum even wall line width");
    def->category = L("Quality");
    def->tooltip = L("Arachne only. Decides when a centre line is added between two (or an even number of) wall lines: "
        "once the gap between them is at least this wide. Lower adds thin centre lines sooner; higher widens the two "
        "lines instead. 0 means the same as Thinnest line, as before. "
        "Percent of the nozzle diameter.");
    def->sidetext = "%";
    def->mode = comAdvanced;
    def->min = 0;
    def->max = 100;
    def->set_default_value(new ConfigOptionPercent(0));

    // Declare retract values for filament profile, overriding the printer's extruder profile.
    for (const char *opt_key : {
        // floats
        "retraction_length", "z_hop", "z_hop_types", "retract_lift_above", "retract_lift_below", "retract_lift_enforce", "retraction_speed", "deretraction_speed", "retract_restart_extra", "retraction_minimum_travel",
        // BBS: floats
        "wipe_distance",
        // bools
        "retract_when_changing_layer", "wipe",
        // percents
        "retract_before_wipe",
        // Orca
        "retract_after_wipe",
        "long_retractions_when_cut",
        "retraction_distances_when_cut",
        "retract_length_toolchange",
        "retract_restart_extra_toolchange"
        }) {
        auto it_opt = options.find(opt_key);
        assert(it_opt != options.end());
        def = this->add_nullable(std::string("filament_") + opt_key, it_opt->second.type);
        def->label 		= it_opt->second.label;
        def->full_label = it_opt->second.full_label;
        def->tooltip 	= it_opt->second.tooltip;
        def->sidetext   = it_opt->second.sidetext;
        def->enum_keys_map = it_opt->second.enum_keys_map;
        def->enum_labels   = it_opt->second.enum_labels;
        def->enum_values   = it_opt->second.enum_values;
        def->min        = it_opt->second.min;
        def->max        = it_opt->second.max;
        //BBS: shown specific filament retract config because we hide the machine retract into comDevelop mode
        if ((strcmp(opt_key, "retraction_length") == 0) ||
            (strcmp(opt_key, "z_hop") == 0)||
            (strcmp(opt_key, "long_retractions_when_cut") == 0)||
            (strcmp(opt_key, "retraction_distances_when_cut") == 0))
            def->mode       = comSimple;
        else
            def->mode       = comAdvanced;
        switch (def->type) {
        case coFloats   : def->set_default_value(new ConfigOptionFloatsNullable  (static_cast<const ConfigOptionFloats*  >(it_opt->second.default_value.get())->values)); break;
        case coPercents : def->set_default_value(new ConfigOptionPercentsNullable(static_cast<const ConfigOptionPercents*>(it_opt->second.default_value.get())->values)); break;
        case coBools    : def->set_default_value(new ConfigOptionBoolsNullable   (static_cast<const ConfigOptionBools*   >(it_opt->second.default_value.get())->values)); break;
        case coEnums    : def->set_default_value(new ConfigOptionEnumsGenericNullable(static_cast<const ConfigOptionEnumsGeneric*   >(it_opt->second.default_value.get())->values)); break;
        default: assert(false);
        }
    }

    // Object filament overrides PR 1 (tests/design_object_filament_overrides.md): filament travel values for an
    // object (its settings, category "Filament overrides"; no right-click Add settings entry, owner 2026-12-21) or for every object (Process tab, page "Filament"). Design D1 fallback: plain values
    // with a "follow the filament" sentinel (-1 or Follow), the default, so nothing changes until one is set.
    // Precedence: printer < filament preset and its overrides < Process tab < object.
    {
        const char *follow_note = L("-1 follows the filament.");
        auto add_float_override = [this, follow_note](const char *key, const char *base_key, const char *tooltip) {
            const ConfigOptionDef *base = this->get(base_key);
            ConfigOptionDef *d = this->add(key, coFloat);
            d->label    = base->label;
            d->full_label = base->full_label.empty() ? base->label : base->full_label;
            d->category = L("Filament overrides");
            d->tooltip  = std::string(tooltip) + "\n" + follow_note;
            d->sidetext = base->sidetext;
            d->min      = -1.;
            if (base->max < FLT_MAX)
                d->max = base->max;
            d->mode     = comAdvanced;
            d->set_default_value(new ConfigOptionFloat(-1.));
            return d;
        };
        auto add_switch_override = [this](const char *key, const char *base_key, const char *tooltip) {
            const ConfigOptionDef *base = this->get(base_key);
            ConfigOptionDef *d = this->add(key, coEnum);
            d->label    = base->label;
            d->full_label = base->full_label.empty() ? base->label : base->full_label;
            d->category = L("Filament overrides");
            d->tooltip  = tooltip;
            d->enum_keys_map = &ConfigOptionEnum<FilamentOverrideSwitch>::get_enum_values();
            d->enum_values = { "follow", "on", "off" };
            d->enum_labels = { L("Follow filament"), L("On"), L("Off") };
            d->mode     = comAdvanced;
            d->set_default_value(new ConfigOptionEnum<FilamentOverrideSwitch>(FilamentOverrideSwitch::Follow));
            return d;
        };

        def = this->add("obj_override_filament", coInt);
        def->gui_type = ConfigOptionDef::GUIType::i_enum_open;
        def->label    = L("Overrides apply to");
        def->category = L("Filament overrides");
        def->tooltip  = L("The filament the object's filament overrides apply to. \"Default\" means every filament that "
                          "prints the object. On the Process tab the overrides always apply to every filament.");
        def->min      = 0;
        def->mode     = comAdvanced;
        def->set_default_value(new ConfigOptionInt(0));

        add_float_override("obj_z_hop", "z_hop",
            L("Z-hop height for travels of this object, instead of the filament's. 0 turns z-hop off."));

        def = this->add("obj_z_hop_types", coEnum);
        def->label    = L("Z-hop type");
        def->category = L("Filament overrides");
        def->tooltip  = L("Z-hop type for travels of this object, instead of the filament's.");
        def->enum_keys_map = &ConfigOptionEnum<FilamentOverrideZHopType>::get_enum_values();
        def->enum_values = { "follow", "Auto Lift", "Normal Lift", "Slope Lift", "Spiral Lift" };
        def->enum_labels = { L("Follow filament"), L("Auto"), L("Normal"), L("Slope"), L("Spiral") };
        def->mode     = comAdvanced;
        def->set_default_value(new ConfigOptionEnum<FilamentOverrideZHopType>(FilamentOverrideZHopType::Follow));

        add_float_override("obj_retract_lift_above", "retract_lift_above",
            L("Only lift Z above this height for travels of this object, instead of the filament's value."));
        add_float_override("obj_retract_lift_below", "retract_lift_below",
            L("Only lift Z below this height for travels of this object, instead of the filament's value."));
        add_float_override("obj_retraction_length", "retraction_length",
            L("Retraction length for travels of this object, instead of the filament's. "
              "Ignored with firmware retraction (the length is set in the printer)."));
        add_float_override("obj_retraction_speed", "retraction_speed",
            L("Retraction speed for travels of this object, instead of the filament's. "
              "Ignored with firmware retraction."));
        add_float_override("obj_deretraction_speed", "deretraction_speed",
            L("De-retraction speed for travels of this object, instead of the filament's (0 = the retraction speed). "
              "Ignored with firmware retraction."));
        add_float_override("obj_retraction_minimum_travel", "retraction_minimum_travel",
            L("Shorter travels of this object are not retracted, instead of the filament's threshold."));
        add_switch_override("obj_wipe", "wipe",
            L("Wipe while retracting on this object, instead of the filament's setting."));
        add_float_override("obj_wipe_distance", "wipe_distance",
            L("Wipe distance on this object, instead of the filament's."));

        def = this->add("obj_retract_before_wipe", coPercent);
        def->label    = L("Retract amount before wipe");
        def->category = L("Filament overrides");
        def->tooltip  = std::string(L("Retract amount before wipe on this object, instead of the filament's.")) + "\n" + follow_note;
        def->sidetext = "%";
        def->min      = -1;
        def->max      = 100;
        def->mode     = comAdvanced;
        def->set_default_value(new ConfigOptionPercent(-1));

        // PR 2: the flow cap (per move) and a fixed pressure advance (per object visit). Developer mode (design D15).
        def = add_float_override("obj_filament_max_volumetric_speed", "filament_max_volumetric_speed",
            L("Max volumetric speed for this object, instead of the filament's. It may be higher or lower than the "
              "filament's; 0 means no cap. A lower value also slows this object's outer wall, and the layer-time "
              "features never speed this object up past it. The wipe tower, tool changes and the plate skirt keep "
              "the filament's value."));
        def->mode = comDevelop;
        def = add_float_override("obj_pressure_advance", "pressure_advance",
            L("A fixed pressure advance for this object, instead of the filament's. It is set when the object starts "
              "and set back to the filament's value after it; adaptive pressure advance is off while the object prints. "
              "Only used with filaments that have \"Enable pressure advance\" on: a printer or filament that keeps "
              "pressure advance off (Snapmaker U1, most Bambu presets) never gets a pressure advance command from it."));
        def->mode = comDevelop;

        // PR 3: the part cooling fan and the auxiliary fans, per object visit. Advanced mode (design D15). The base keys
        // are all labelled "Fan speed", so each gets its own label.
        const std::string fan_note = L("The fan is set when the object starts and set back to the filament's value after "
                                       "it. The filament's first-layer fan speed still applies, and so do its \"No "
                                       "cooling for the first\" layers unless the object sets its own. The wipe tower, "
                                       "tool changes and the plate skirt keep the filament's value.");
        auto add_fan_override = [&](const char *key, const char *base_key, const char *label, const char *full_label,
                                    const char *tooltip) {
            ConfigOptionDef *d = add_float_override(key, base_key, (std::string(tooltip) + "\n" + fan_note).c_str());
            d->label      = label;
            d->full_label = full_label;
        };
        add_fan_override("obj_fan_min_speed", "fan_min_speed", L("Min part fan speed"), L("Min part cooling fan speed"),
            L("Minimum part cooling fan speed for this object, instead of the filament's. It is used when the layer "
              "takes longer than the fan speed layer time, or as the lowest speed with \"Keep fan always on\"."));
        add_fan_override("obj_fan_max_speed", "fan_max_speed", L("Max part fan speed"), L("Max part cooling fan speed"),
            L("Maximum part cooling fan speed for this object, instead of the filament's. It is used when the layer "
              "takes less than the slow down layer time."));
        add_fan_override("obj_fan_cooling_layer_time", "fan_cooling_layer_time", L("Fan speed layer time"),
            L("Part fan speed layer time"),
            L("Fan speed layer time for this object, instead of the filament's: below it the part fan runs between its "
              "min and max speed according to the layer time (the time of the whole layer)."));
        add_fan_override("obj_additional_cooling_fan_speed", "additional_cooling_fan_speed", L("Auxiliary fan speed"),
            L("Auxiliary part cooling fan speed"),
            L("Auxiliary part cooling fan speed for this object, instead of the filament's; 0 turns it off. Only for "
              "printers with an auxiliary fan. The fan takes a few seconds to change speed and blows over the whole "
              "bed: on a by-layer plate with short object visits it never settles, so it works best by object or on "
              "long visits."));
        add_fan_override("obj_optional_cooling_fan_speed", "optional_cooling_fan_speed", L("Optional auxiliary fan speed"),
            L("Optional auxiliary fan speed"),
            L("Optional auxiliary fan speed for this object, instead of the filament's; 0 turns it off. Only for "
              "printers with an optional auxiliary fan of their own."));

        // PR 4: the role fan speeds and the first layers' fan (Advanced mode), and the layer-time slowdown (Developer
        // mode, design D15), per object visit.
        const std::string role_note = L("Only where the filament writes the role's fan regions (\"Force cooling for "
                                         "overhangs and bridges\" for overhangs and bridges). The wipe tower, tool "
                                         "changes and the plate skirt keep the filament's value.");
        auto add_role_fan_override = [&](const char *key, const char *base_key, const char *tooltip) {
            add_float_override(key, base_key, (std::string(tooltip) + "\n" + role_note).c_str());
        };
        add_role_fan_override("obj_overhang_fan_speed", "overhang_fan_speed",
            L("Part cooling fan speed for this object's overhangs and external bridges, instead of the filament's. "
              "Set it to the object's own fan speed to stop the overhang boost on this object."));
        def = this->add("obj_overhang_fan_threshold", coEnum);
        def->label    = L("Overhang cooling activation threshold");
        def->category = L("Filament overrides");
        // xgettext:no-c-format, no-boost-format
        def->tooltip  = (std::string(L("Overhang share above which this object's walls get the overhang fan speed, "
                                       "instead of the filament's threshold. 0% gives every outer wall the overhang "
                                       "fan speed.")) + "\n" + role_note);
        def->enum_keys_map = &ConfigOptionEnum<FilamentOverrideOverhangThreshold>::get_enum_values();
        def->enum_values = { "follow", "0%", "10%", "25%", "50%", "75%", "95%" };
        def->enum_labels = { L("Follow filament"), "0%", "10%", "25%", "50%", "75%", "95%" };
        def->mode     = comAdvanced;
        def->set_default_value(new ConfigOptionEnum<FilamentOverrideOverhangThreshold>(FilamentOverrideOverhangThreshold::Follow));
        add_role_fan_override("obj_internal_bridge_fan_speed", "internal_bridge_fan_speed",
            L("Part cooling fan speed for this object's internal bridges, instead of the filament's. Unlike the "
              "filament setting, -1 here follows the filament (which may follow the overhang fan speed)."));
        add_role_fan_override("obj_support_material_interface_fan_speed", "support_material_interface_fan_speed",
            L("Part cooling fan speed for this object's support interfaces, instead of the filament's. -1 follows "
              "the filament (which may leave the fan alone)."));
        add_role_fan_override("obj_ironing_fan_speed", "ironing_fan_speed",
            L("Part cooling fan speed while this object is ironed, instead of the filament's. -1 follows the filament "
              "(which may leave the fan alone)."));

        const std::string layers_note = L("Counted in plate layers: an object that starts above the bed still counts "
                                          "from the plate's first layer.");
        def = add_float_override("obj_close_fan_the_first_x_layers", "close_fan_the_first_x_layers",
            (std::string(L("The part cooling fan is off for this many first layers while this object prints, instead "
                           "of the filament's count.")) + "\n" + layers_note).c_str());
        def->full_label = L("No cooling for the first layers");
        def = add_float_override("obj_full_fan_speed_layer", "full_fan_speed_layer",
            (std::string(L("The part cooling fan ramps up to full speed at this layer while this object prints, "
                           "instead of the filament's layer.")) + "\n" + layers_note).c_str());

        // The slowdown values: the object's moves form their own group in the layer-time slowdown, so a longer
        // minimum layer time slows only this object's moves. Ignored while consistent layer time is on.
        const std::string slow_note = L("The layer time is still the time of the whole layer: a longer time here "
                                        "slows only this object's moves further. Ignored while consistent layer "
                                        "time is on.");
        def = add_float_override("obj_slow_down_layer_time", "slow_down_layer_time",
            (std::string(L("Minimum layer time for this object, instead of the filament's: the layer is slowed down "
                           "until it takes this long. It is also the layer time below which the part fan runs at its "
                           "max speed.")) + "\n" + slow_note).c_str());
        def->label      = L("Min layer time");
        def->full_label = L("Slowdown minimum layer time");
        def->mode       = comDevelop;
        def = add_float_override("obj_slow_down_min_speed", "slow_down_min_speed",
            (std::string(L("The slowdown never prints this object slower than this, instead of the filament's "
                           "minimum print speed.")) + "\n" + slow_note).c_str());
        def->mode = comDevelop;
        def = add_switch_override("obj_dont_slow_down_outer_wall", "dont_slow_down_outer_wall",
            (std::string(L("Whether the slowdown may slow this object's outer walls, instead of the filament's "
                           "setting.")) + "\n" + slow_note).c_str());
        def->mode = comDevelop;
        def = add_switch_override("obj_slow_down_for_layer_cooling", "slow_down_for_layer_cooling",
            (std::string(L("Whether this object's moves may be slowed down for layer cooling, instead of the "
                           "filament's setting. Off: this object keeps its speeds, the other objects of the layer "
                           "are slowed to reach the layer time.")) + "\n" + slow_note).c_str());
        def->mode = comDevelop;

        // PR 5: the nozzle temperature delta (design 7.2, D7 / D8). Advanced; the in-layer opt-in is Developer (D15).
        def = this->add("obj_nozzle_temperature_delta", coInt);
        def->label    = L("Nozzle temperature change");
        def->category = L("Filament overrides");
        def->tooltip  = L("Degrees added to the filament's nozzle temperatures (first layer and other layers) while this "
                          "object prints, kept inside the filament's recommended range. 0 = the filament's own temperatures.\n"
                          "It applies when every object that filament prints asks for the same change (the filament's "
                          "temperature is then changed for the whole plate: prime tower, pre-heat and estimate included), "
                          "and in print by object, where the nozzle waits for the object's temperature before the object "
                          "starts. On a by-layer plate where the filament also prints objects with another change it is "
                          "ignored, unless \"Change temperature inside layers\" is on. A support interface temperature "
                          "set for the filament wins over it.");
        def->sidetext = "°C";
        def->min      = -100;
        def->max      = 100;
        def->mode     = comAdvanced;
        def->set_default_value(new ConfigOptionInt(0));

        def = this->add("obj_temperature_change_in_layers", coBool);
        def->label    = L("Change temperature inside layers");
        def->category = L("Filament overrides");
        def->tooltip  = L("Lets this object's nozzle temperature change apply on a by-layer plate where its filament also "
                          "prints other objects: the temperature is set when the object starts printing in a layer and set "
                          "back after it, without waiting for it to be reached, so on short visits the nozzle only gets "
                          "part of the way. Ignored while consistent layer time is on.");
        def->mode     = comDevelop;
        def->set_default_value(new ConfigOptionBool(false));
    }

    def = this->add("detect_narrow_internal_solid_infill", coBool);
    def->label = L("Detect narrow internal solid infill");
    def->category = L("Strength");
    def->tooltip = L("This option will auto-detect narrow internal solid infill areas. "
                     "If enabled, the concentric pattern will be used for the area to speed up printing. "
                     "Otherwise, the rectilinear pattern will be used by default.");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));
}

void PrintConfigDef::init_extruder_option_keys()
{
    // ConfigOptionFloats, ConfigOptionPercents, ConfigOptionBools, ConfigOptionStrings
    m_extruder_option_keys = {
        "nozzle_diameter", "min_layer_height", "max_layer_height", "extruder_offset",
        "retraction_length", "z_hop", "z_hop_types", "z_hop_when_prime", "travel_slope", "retract_lift_above", "retract_lift_below", "retract_lift_enforce", "retraction_speed", "deretraction_speed",
        "retract_before_wipe", "retract_after_wipe", "retract_restart_extra", "retraction_minimum_travel", "wipe", "wipe_distance",
        "retract_when_changing_layer", "retract_length_toolchange", "retract_restart_extra_toolchange", "extruder_colour",
        "default_filament_profile","retraction_distances_when_cut","long_retractions_when_cut",
        // Snapmaker: flow-variant (already defined; resized with nozzle_diameter)
        "nozzle_volume_type",
        // EdgeSlicer: part fan per tool
        "tool_part_fan_name"
    };

    m_extruder_retract_keys = {
        "deretraction_speed",
        "long_retractions_when_cut",
        "retract_after_wipe",
        "retract_before_wipe",
        "retract_lift_above",
        "retract_lift_below",
        "retract_lift_enforce",
        "retract_restart_extra",
        "retract_when_changing_layer",
        "retraction_distances_when_cut",
        "retraction_length",
        "retraction_minimum_travel",
        "retraction_speed",
        "travel_slope",
        "wipe",
        "wipe_distance",
        "z_hop",
        "z_hop_types",
        "z_hop_when_prime",
        "retract_length_toolchange",
        "retract_restart_extra_toolchange"
    };
    assert(std::is_sorted(m_extruder_retract_keys.begin(), m_extruder_retract_keys.end()));
}

void PrintConfigDef::init_filament_option_keys()
{
    m_filament_option_keys = {
        "filament_diameter", "min_layer_height", "max_layer_height",
        "retraction_length", "z_hop", "z_hop_types", "retract_lift_above", "retract_lift_below", "retract_lift_enforce", "retraction_speed", "deretraction_speed",
        "retract_before_wipe", "retract_after_wipe", "retract_restart_extra", "retraction_minimum_travel", "wipe", "wipe_distance",
        "retract_when_changing_layer", "retract_length_toolchange", "retract_restart_extra_toolchange", "filament_colour",
        "filament_multi_colors", "filament_colour_mode",
        "default_filament_profile","retraction_distances_when_cut","long_retractions_when_cut",
        // BBS: per-filament extruder-change long retraction. Listed here so set_num_filaments()
        // resizes the vectors to the filament count (defaults fill any filament that has no value).
        "long_retractions_when_ec","retraction_distances_when_ec",
        // BBS (H2C rack): per-filament hotend-change retraction, sized with the filament count too.
        "filament_retract_length_nc"/*,"filament_seam_gap"*/
    };

    m_filament_retract_keys = {
        "deretraction_speed",
        "long_retractions_when_cut",
        "retract_after_wipe",
        "retract_before_wipe",
        "retract_lift_above",
        "retract_lift_below",
        "retract_lift_enforce",
        "retract_restart_extra",
        "retract_when_changing_layer",
        "retraction_distances_when_cut",
        "retraction_length",
        "retraction_minimum_travel",
        "retraction_speed",
        "wipe",
        "wipe_distance",
        "z_hop",
        "z_hop_types",
        "retract_length_toolchange",
        "retract_restart_extra_toolchange",
    };
    assert(std::is_sorted(m_filament_retract_keys.begin(), m_filament_retract_keys.end()));
}

void PrintConfigDef::init_sla_params()
{
    ConfigOptionDef* def;

    // SLA Printer settings

    def = this->add("display_width", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    def->min = 1;
    def->set_default_value(new ConfigOptionFloat(120.));

    def = this->add("display_height", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    def->min = 1;
    def->set_default_value(new ConfigOptionFloat(68.));

    def = this->add("display_pixels_x", coInt);
    //def->full_label = L("");
    def->label = ("X");
    //def->tooltip = L("");
    def->min = 100;
    def->set_default_value(new ConfigOptionInt(2560));

    def = this->add("display_pixels_y", coInt);
    //def->full_label = L("");
    def->label = ("Y");
    //def->tooltip = L("");
    def->min = 100;
    def->set_default_value(new ConfigOptionInt(1440));

    def = this->add("display_mirror_x", coBool);
    //def->full_label = L("");
    //def->label = L("");
    //def->tooltip = L("");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("display_mirror_y", coBool);
    //def->full_label = L("");
    //def->label = L("");
    //def->tooltip = L("");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("display_orientation", coEnum);
    //def->label = L("");
    //def->tooltip = L("");
    def->enum_keys_map = &ConfigOptionEnum<SLADisplayOrientation>::get_enum_values();
    def->enum_values.push_back("landscape");
    def->enum_values.push_back("portrait");
    def->enum_labels.push_back(" ");
    def->enum_labels.push_back(" ");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SLADisplayOrientation>(sladoPortrait));

    def = this->add("fast_tilt_time", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5.));

    def = this->add("slow_tilt_time", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(8.));

    def = this->add("area_fill", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(50.));

    def = this->add("relative_correction", coFloats);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats( { 1., 1.} ));

    def = this->add("relative_correction_x", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("relative_correction_y", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("relative_correction_z", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("absolute_correction", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("elefant_foot_min_width", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("gamma_correction", coFloat);
    //def->label = L("");
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.0));


    // SLA Material settings.

    def = this->add("material_colour", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->gui_type = ConfigOptionDef::GUIType::color;
    def->set_default_value(new ConfigOptionString("#29B2B2"));

    def = this->add("material_type", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->gui_type = ConfigOptionDef::GUIType::f_enum_open;   // TODO: ???
    def->gui_flags = "show_value";
    def->enum_values.push_back("Tough");
    def->enum_values.push_back("Flexible");
    def->enum_values.push_back("Casting");
    def->enum_values.push_back("Dental");
    def->enum_values.push_back("Heat-resistant");
    def->set_default_value(new ConfigOptionString("Tough"));

    def = this->add("initial_layer_height", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.3));

    def = this->add("bottle_volume", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 50;
    def->set_default_value(new ConfigOptionFloat(1000.0));

    def = this->add("bottle_weight", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def = this->add("material_density", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def = this->add("bottle_cost", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("faded_layers", coInt);
    //def->label = L("");
    //def->tooltip = L("");
    def->min = 3;
    def->max = 20;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(10));

    def = this->add("min_exposure_time", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("max_exposure_time", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(100));

    def = this->add("exposure_time", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(10));

    def = this->add("min_initial_exposure_time", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("max_initial_exposure_time", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(150));

    def = this->add("initial_exposure_time", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(15));

    def = this->add("material_correction", coFloats);
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloats( { 1., 1., 1. } ));

    def = this->add("material_correction_x", coFloat);
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("material_correction_y", coFloat);
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("material_correction_z", coFloat);
    //def->full_label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("material_vendor", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("default_sla_material_profile", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("sla_material_settings_id", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("default_sla_print_profile", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("sla_print_settings_id", coString);
    //def->label = L("");
    //def->tooltip = L("");
    def->set_default_value(new ConfigOptionString());
    def->cli = ConfigOptionDef::nocli;

    def = this->add("supports_enable", coBool);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("support_head_front_diameter", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.4));

    def = this->add("support_head_penetration", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->mode = comAdvanced;
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(0.2));

    def = this->add("support_head_width", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 20;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def = this->add("support_pillar_diameter", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 15;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def = this->add("support_small_pillar_diameter_percent", coPercent);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 1;
    def->max = 100;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionPercent(50));

    def = this->add("support_max_bridges_on_pillar", coInt);
    //def->label = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->max = 50;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionInt(3));

    def = this->add("support_pillar_connection_mode", coEnum);
    //def->label = L("");
    //def->tooltip = L("");
    def->enum_keys_map = &ConfigOptionEnum<SLAPillarConnectionMode>::get_enum_values();
    def->enum_values.push_back("zigzag");
    def->enum_values.push_back("cross");
    def->enum_values.push_back("dynamic");
    def->enum_labels.push_back(" ");
    def->enum_labels.push_back(" ");
    def->enum_labels.push_back(" ");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SLAPillarConnectionMode>(slapcmDynamic));

    def = this->add("support_buildplate_only", coBool);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("support_pillar_widening_factor", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.0));

    def = this->add("support_base_diameter", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 30;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(4.0));

    def = this->add("support_base_height", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.0));

    def = this->add("support_base_safety_distance", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("support_critical_angle", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 90;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(45));

    def = this->add("support_max_bridge_length", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(15.0));

    def = this->add("support_max_pillar_link_distance", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;   // 0 means no linking
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10.0));

    def = this->add("support_object_elevation", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 150; // This is the max height of print on SL1
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(5.0));

    def = this->add("support_points_density_relative", coInt);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->set_default_value(new ConfigOptionInt(100));

    def = this->add("support_points_minimal_distance", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->set_default_value(new ConfigOptionFloat(1.));

    def = this->add("pad_enable", coBool);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("pad_wall_thickness", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 30;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(2.0));

    def = this->add("pad_wall_height", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->category = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 30;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.));

    def = this->add("pad_brim_size", coFloat);
    //def->label = L("");
    //def->tooltip = L("");
    //def->category = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 30;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1.6));

    def = this->add("pad_max_merge_distance", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(50.0));

    def = this->add("pad_wall_slope", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 45;
    def->max = 90;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(90.0));

    def = this->add("pad_around_object", coBool);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("pad_around_object_everywhere", coBool);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("pad_object_gap", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(1));

    def = this->add("pad_object_connector_stride", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(10));

    def = this->add("pad_object_connector_width", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.5));

    def = this->add("pad_object_connector_penetration", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 0;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.3));

    def = this->add("hollowing_enable", coBool);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("hollowing_min_thickness", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    //def->sidetext = "";
    def->min = 1;
    def->max = 10;
    def->mode = comSimple;
    def->set_default_value(new ConfigOptionFloat(3.));

    def = this->add("hollowing_quality", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->min = 0;
    def->max = 1;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(0.5));

    def = this->add("hollowing_closing_distance", coFloat);
    //def->label = L("");
    //def->category = L("");
    //def->tooltip = L("");
    def->sidetext = "mm";	// milimeters, don't need translation
    def->min = 0;
    def->max = 10;
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionFloat(2.0));

    def = this->add("material_print_speed", coEnum);
    //def->label = L("");
    //def->tooltip = L("");
    def->enum_keys_map = &ConfigOptionEnum<SLAMaterialSpeed>::get_enum_values();
    def->enum_values.push_back("slow");
    def->enum_values.push_back("fast");
    def->enum_labels.push_back(" ");
    def->enum_labels.push_back(" ");
    def->mode = comAdvanced;
    def->set_default_value(new ConfigOptionEnum<SLAMaterialSpeed>(slamsFast));
}


// ==== Snapmaker: flow-variant support ============================================================

namespace {

const ConfigOptionStrings* strings_option(const ConfigBase& config, const char* key)
{
    const ConfigOption* opt = config.option(key);
    if (opt == nullptr || opt->type() != coStrings)
        return nullptr;
    return static_cast<const ConfigOptionStrings*>(opt);
}

const ConfigOptionInts* ints_option(const ConfigBase& config, const char* key)
{
    const ConfigOption* opt = config.option(key);
    if (opt == nullptr || opt->type() != coInts)
        return nullptr;
    return static_cast<const ConfigOptionInts*>(opt);
}

const ConfigOptionEnumsGeneric* enums_option(const ConfigBase& config, const char* key)
{
    const ConfigOption* opt = config.option(key);
    if (opt == nullptr || opt->type() != coEnums)
        return nullptr;
    return static_cast<const ConfigOptionEnumsGeneric*>(opt);
}

} // namespace

const char* to_string(FilamentVolumeType type)
{
    const t_config_enum_names &names = ConfigOptionEnum<FilamentVolumeType>::get_enum_names();
    if (int(type) < 0 || int(type) >= int(names.size()))
        return FLOW_MODE_STANDARD;
    return names[int(type)].c_str();
}

FilamentVolumeType filament_volume_type_from_string(const std::string &str)
{
    FilamentVolumeType type = fvtStandard;
    ConfigOptionEnum<FilamentVolumeType>::from_string(str, type);
    return type;
}

size_t flow_variant_index(const std::vector<std::string> &flow_support, const std::string &mode)
{
    if (mode.empty())
        return 0;

    auto it = std::find(flow_support.begin(), flow_support.end(), mode);
    return it == flow_support.end() ? 0 : size_t(it - flow_support.begin());
}

const char* flow_support_key(ConfigFlowDomain domain)
{
    switch (domain) {
    case ConfigFlowDomain::Filament:
        return "filament_flow_support";
    case ConfigFlowDomain::Process:
        return "process_flow_support";
    default:
        return "printer_flow_support";
    }
}

const std::vector<std::string>& filament_flow_variant_options()
{
    static const std::vector<std::string> options {
        "filament_flow_ratio",
        "enable_pressure_advance",
        "pressure_advance",
        "nozzle_temperature_initial_layer",
        "nozzle_temperature",
        "filament_max_volumetric_speed",
        "filament_max_print_speed", // Edge
        "filament_adaptive_flow_table",
        // Orca #12688 / BBS: the fitted flow cap is stored per variant slot too.
        "filament_adaptive_volumetric_speed",
        "volumetric_speed_coefficients",
        "fan_min_speed",
        "fan_max_speed",
        "additional_cooling_fan_speed",
        "filament_retraction_length",
        "filament_retraction_speed",
        "filament_deretraction_speed",
        "filament_z_hop_types",
        "filament_wipe_distance",
        "filament_retract_length_toolchange",
        "filament_multitool_ramming",
        "filament_multitool_ramming_volume",
        "filament_multitool_ramming_flow",
        "filament_minimal_purge_on_wipe_tower",
        // BBS: Bambu Studio stores these per extruder variant (filament_options_with_variant,
        // PrintConfig.cpp 7663); its Standard / High Flow slots are ours (BambuFlowSupport).
        "filament_flush_volumetric_speed",
        "filament_flush_temp",
        "filament_flush_temp_fast",
        "filament_cooling_before_tower",
        // BBS 2.9.1: the nozzle-change ramming speed and reverse travel are per extruder variant too.
        "filament_ramming_travel_time",
        "filament_ramming_travel_time_nc",
        "filament_ramming_volumetric_speed",
        "filament_ramming_volumetric_speed_nc",
        // Bambu Studio 02.09.01.70 filament overhang overrides (filament_options_with_variant, PrintConfig.cpp:8578-8585).
        "override_process_overhang_speed",
        "filament_enable_overhang_speed",
        "filament_overhang_1_4_speed",
        "filament_overhang_2_4_speed",
        "filament_overhang_3_4_speed",
        "filament_overhang_4_4_speed",
        "filament_overhang_totally_speed",
        "filament_bridge_speed",
    };
    return options;
}

bool is_filament_flow_variant_option(const std::string &key)
{
    const auto &options = filament_flow_variant_options();
    return std::find(options.begin(), options.end(), key) != options.end();
}

const std::vector<std::string>& process_flow_variant_options()
{
    static const std::vector<std::string> options {
        "outer_wall_speed",
        "inner_wall_speed",
        "sparse_infill_speed",
        "internal_solid_infill_speed",
        "top_surface_speed",
        "gap_infill_speed",
        "bridge_speed",
        "internal_bridge_speed",
        "wave_bridge_speed",
        "ironing_speed",
        "small_perimeter_speed",
        "small_perimeter_threshold",
        "support_speed",
        "small_support_perimeter_speed",
        "small_support_perimeter_threshold",
        "support_interface_speed",
        "initial_layer_speed",
        "initial_layer_infill_speed",
        "initial_layer_travel_speed",
        "travel_speed",
        "slow_down_layers",
        "overhang_1_4_speed",
        "overhang_2_4_speed",
        "overhang_3_4_speed",
        "overhang_4_4_speed",
        "overhang_totally_speed",
        "enable_overhang_speed",
        // Bambu Studio 02.09.01.70 height slowdown: NOZZLE_CONFIG (per variant) in GCode::slowDownByHeight.
        "enable_height_slowdown",
        "slowdown_start_height",
        "slowdown_start_speed",
        "slowdown_start_acc",
        "slowdown_end_height",
        "slowdown_end_speed",
        "slowdown_end_acc",
        "slowdown_for_curled_perimeters",
        "default_acceleration",
        "outer_wall_acceleration",
        "inner_wall_acceleration",
        "top_surface_acceleration",
        "initial_layer_acceleration",
        "bridge_acceleration",
        "overhang_ramp_acceleration",
        "travel_acceleration",
        "initial_layer_travel_acceleration",
        "sparse_infill_acceleration",
        "internal_solid_infill_acceleration",
        "accel_to_decel_enable",
        "accel_to_decel_factor",
        "default_jerk",
        "outer_wall_jerk",
        "inner_wall_jerk",
        "infill_jerk",
        "top_surface_jerk",
        "initial_layer_jerk",
        "travel_jerk",
        "default_junction_deviation",
        "max_volumetric_extrusion_rate_slope",
        "max_volumetric_extrusion_rate_slope_segment_length",
        "extrusion_rate_smoothing_external_perimeter_only",
    };
    return options;
}

bool is_process_flow_variant_option(const std::string &key)
{
    const auto &options = process_flow_variant_options();
    return std::find(options.begin(), options.end(), key) != options.end();
}

const std::vector<std::string>& machine_flow_variant_options()
{
    static const std::vector<std::string> options {};
    return options;
}

bool is_machine_flow_variant_option(const std::string &key)
{
    const auto &options = machine_flow_variant_options();
    return std::find(options.begin(), options.end(), key) != options.end();
}

bool is_printer_extruder_variant_option(const std::string &key)
{
    // The extruder_option_keys() that upstream Orca stores per variant (printer_options_with_variant_1).
    static const std::set<std::string> options {
        "retraction_length", "z_hop", "travel_slope", "retract_lift_above", "retract_lift_below", "retract_lift_enforce",
        "z_hop_types", "retraction_speed", "deretraction_speed", "retraction_minimum_travel", "retract_when_changing_layer",
        "wipe", "wipe_distance", "retract_before_wipe", "retract_after_wipe", "retract_length_toolchange", "retract_restart_extra",
        "retract_restart_extra_toolchange", "long_retractions_when_cut", "retraction_distances_when_cut",
    };
    return options.count(key) > 0;
}

std::vector<std::vector<size_t>> printer_extruder_variant_slots(const ConfigBase &config)
{
    const auto *ids      = config.option<ConfigOptionInts>("printer_extruder_id");
    const auto *variants = config.option<ConfigOptionStrings>("printer_extruder_variant");
    if (ids == nullptr || variants == nullptr || ids->values.empty() || ids->values.size() != variants->values.size())
        return {};
    std::vector<std::vector<size_t>> slots;
    for (size_t i = 0; i < ids->values.size(); ++i) {
        const int id = ids->values[i];
        if (id == int(slots.size()) + 1)
            slots.emplace_back();
        else if (slots.empty() || id != int(slots.size()))
            return {};
        slots.back().push_back(i);
    }
    if (slots.size() == ids->values.size())
        return {};
    return slots;
}

int printer_extruder_variant_slot(const ConfigBase &config, size_t extruder_idx)
{
    const auto *ids      = config.option<ConfigOptionInts>("printer_extruder_id");
    const auto *variants = config.option<ConfigOptionStrings>("printer_extruder_variant");
    if (ids == nullptr || variants == nullptr || ids->values.size() != variants->values.size())
        return -1;
    const auto *volumes = config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type");
    // Flow variants PR 1 (D3): the drive as resolved_extruder_types derives it. extruder_type itself is dropped on
    // load, so the X2D's right extruder used to look for "Direct Drive Standard" and fall back to its first slot.
    const int   type    = resolved_extruder_types(config, extruder_idx + 1)[extruder_idx];
    NozzleVolumeType volume = volumes != nullptr && extruder_idx < volumes->values.size() ? NozzleVolumeType(volumes->values[extruder_idx]) :
                                                                                            nvtStandard;
    if (volume == nvtHybrid)
        volume = nvtStandard; // Bambu: hybrid is not a preset variant
    const std::string wanted = std::string(type == int(etBowden) ? "Bowden" : "Direct Drive") + " " + get_nozzle_volume_type_string(volume);
    int first = -1;
    for (size_t i = 0; i < ids->values.size(); ++i) {
        if (ids->values[i] != int(extruder_idx + 1))
            continue;
        if (first < 0)
            first = int(i);
        if (variants->values[i] == wanted)
            return int(i);
    }
    return first;
}

std::vector<int> resolved_extruder_types(const ConfigBase &config, size_t extruder_count)
{
    const auto      *types    = config.option<ConfigOptionEnumsGeneric>("extruder_type");
    const auto      *variants = config.option<ConfigOptionStrings>("extruder_variant_list");
    std::vector<int> out(extruder_count, int(etDirectDrive));
    for (size_t e = 0; e < extruder_count; ++e) {
        const bool listed_bowden = variants != nullptr && e < variants->values.size() && boost::starts_with(variants->values[e], "Bowden");
        const bool named_bowden  = types != nullptr && e < types->values.size() && types->values[e] == int(etBowden);
        if (listed_bowden || named_bowden)
            out[e] = int(etBowden);
    }
    return out;
}

std::vector<int> resolved_extruder_types(const ConfigBase &config)
{
    const auto *nozzle_diameter = dynamic_cast<const ConfigOptionVectorBase *>(config.option("nozzle_diameter"));
    return resolved_extruder_types(config, nozzle_diameter != nullptr ? std::max<size_t>(1, nozzle_diameter->size()) : 1);
}

bool has_mixed_extruder_types(const ConfigBase &config)
{
    const std::vector<int> types = resolved_extruder_types(config);
    return std::adjacent_find(types.begin(), types.end(), std::not_equal_to<>()) != types.end();
}

double toolchange_deretract_speed(const ConfigBase &config, int new_filament_id)
{
    if (new_filament_id < 0 || !has_mixed_extruder_types(config))
        return 0.;
    const auto *deretract = config.option<ConfigOptionFloats>("deretraction_speed");
    const auto *retract   = config.option<ConfigOptionFloats>("retraction_speed");
    // Extruder::deretract_speed: rounded to whole mm/s, the retraction speed when 0.
    double speed = deretract != nullptr && !deretract->values.empty() ? std::floor(deretract->get_at(size_t(new_filament_id)) + 0.5) : 0.;
    if (!(speed > 0.) && retract != nullptr && !retract->values.empty())
        speed = std::floor(retract->get_at(size_t(new_filament_id)) + 0.5);
    return speed > 0. ? speed : 0.;
}

std::vector<int> slice_info_extruder_types(const ConfigBase &config, size_t extruder_count)
{
    if (extruder_count == 0) {
        const auto *opt = config.option<ConfigOptionEnumsGeneric>("extruder_type");
        return opt != nullptr ? opt->values : std::vector<int>();
    }
    return resolved_extruder_types(config, extruder_count);
}

std::vector<size_t> printer_extruder_variant_sources(const DynamicPrintConfig &config)
{
    const auto *semm = config.option<ConfigOptionBool>("single_extruder_multi_material");
    if (semm == nullptr || semm->value)
        return {};
    const std::vector<std::vector<size_t>> slots = printer_extruder_variant_slots(config);
    const auto *nozzle_diameter = dynamic_cast<const ConfigOptionVectorBase *>(config.option("nozzle_diameter"));
    if (slots.empty() || nozzle_diameter == nullptr || nozzle_diameter->size() != slots.size())
        return {};

    // Which slot each extruder reads. Bambu's grouping machines (H2D, H2C) index these vectors by filament, not
    // by extruder, so they keep the values Preset::normalize used to cut them down to. A grouping machine whose
    // extruders have different drives (the X2D: left Direct Drive, right Bowden) reads each extruder's own slot,
    // which printer_extruder_variant_filament_sources then hands to that extruder's filaments (flow variants PR 1).
    int        extruder_count = 0;
    const bool grouping       = config.support_different_extruders(extruder_count) && !has_mixed_extruder_types(config);
    std::vector<size_t> sources(slots.size());
    for (size_t e = 0; e < slots.size(); ++e)
        sources[e] = grouping ? e : size_t(std::max(0, printer_extruder_variant_slot(config, e)));
    return sources;
}

std::vector<size_t> printer_extruder_variant_filament_sources(const DynamicPrintConfig &config)
{
    int extruder_count = 0;
    if (!config.support_different_extruders(extruder_count) || !has_mixed_extruder_types(config))
        return {};
    const std::vector<size_t> sources   = printer_extruder_variant_sources(config);
    const size_t              filaments = flow_variant_filament_count(config);
    if (sources.empty() || filaments == 0)
        return {};
    std::vector<size_t> out(filaments);
    for (size_t f = 0; f < filaments; ++f)
        out[f] = sources[std::min(sources.size() - 1, process_extruder_for_filament(config, (unsigned int) f, sources.size()))];
    return out;
}

size_t printer_extruder_variant_value_index(const ConfigBase &config, const std::vector<size_t> &sources, const std::string &key,
                                            size_t extruder_idx)
{
    if (extruder_idx >= sources.size() || !is_printer_extruder_variant_option(key))
        return extruder_idx;
    const auto *ids = config.option<ConfigOptionInts>("printer_extruder_id");
    const auto *opt = dynamic_cast<const ConfigOptionVectorBase *>(config.option(key));
    if (ids == nullptr || opt == nullptr || opt->size() != ids->values.size())
        return extruder_idx;
    return sources[extruder_idx];
}

bool upgrade_missing_power_loss_recovery(DynamicPrintConfig &config)
{
    if (config.has("enable_power_loss_recovery"))
        return false;
    const auto *model = config.option<ConfigOptionString>("printer_model");
    if (model == nullptr || !boost::starts_with(model->value, "Bambu Lab"))
        return false;
    config.set_key_value("enable_power_loss_recovery", new ConfigOptionEnum<PowerLossRecoveryMode>(PowerLossRecoveryMode::Enable));
    return true;
}

void resolve_printer_extruder_variants(DynamicPrintConfig &config)
{
    std::vector<size_t> sources = printer_extruder_variant_sources(config);
    if (sources.empty())
        return;
    // A mixed-drive grouping machine (X2D) reads these vectors by filament: one value per filament, from the slot
    // of the extruder filament_map puts it on (flow variants PR 1). Every other machine keeps one value per extruder.
    if (std::vector<size_t> per_filament = printer_extruder_variant_filament_sources(config); !per_filament.empty())
        sources = std::move(per_filament);
    const size_t slot_count = config.option<ConfigOptionInts>("printer_extruder_id")->values.size();
    for (const std::string &key : print_config_def.extruder_option_keys()) {
        if (!is_printer_extruder_variant_option(key))
            continue;
        auto *opt = dynamic_cast<ConfigOptionVectorBase *>(config.option(key));
        if (opt == nullptr || opt->size() != slot_count)
            continue;
        std::unique_ptr<ConfigOption> all(opt->clone());
        opt->resize(sources.size());
        for (size_t e = 0; e < sources.size(); ++e)
            opt->set_at(all.get(), e, sources[e]);
    }
}

size_t get_config_idx(const ConfigBase &config, ConfigFlowDomain domain, unsigned int filament_id)
{
    // An id of -1 (unsigned wrap) used to run the Filament segment loop ~4e9 times.
    if (filament_id == (unsigned int) -1)
        return 0;

    const ConfigOptionEnumsGeneric* volume_types = enums_option(config, "filament_volume_type");
    const ConfigOptionStrings*      flow_support = strings_option(config, flow_support_key(domain));

    switch (domain) {
    case ConfigFlowDomain::Process:
    case ConfigFlowDomain::Printer: {
        if (volume_types == nullptr || volume_types->values.empty() || flow_support == nullptr)
            return 0;

        const FilamentVolumeType volume_type = filament_id < volume_types->values.size()
            ? FilamentVolumeType(volume_types->values[filament_id])
            : fvtStandard;
        const std::string flow_type = to_string(volume_type);
        return flow_variant_index(flow_support->values, flow_type);
    }
    case ConfigFlowDomain::Filament: {
        const ConfigOptionInts* step_sizes = ints_option(config, "filament_flow_step_size");
        if (step_sizes == nullptr || step_sizes->values.empty())
            return filament_id;

        auto step_size_of = [step_sizes](size_t filament_idx) -> size_t {
            if (filament_idx >= step_sizes->values.size())
                return 1;
            return size_t(std::max(1, step_sizes->values[filament_idx]));
        };

        size_t segment_start = 0;
        for (size_t i = 0; i < filament_id; ++i)
            segment_start += step_size_of(i);

        if (volume_types == nullptr || volume_types->values.empty() || flow_support == nullptr)
            return segment_start;

        const FilamentVolumeType volume_type = filament_id < volume_types->values.size()
            ? FilamentVolumeType(volume_types->values[filament_id])
            : fvtStandard;
        const std::string flow_type    = to_string(volume_type);
        const size_t      segment_size = step_size_of(filament_id);
        const auto&       declarations = flow_support->values;
        for (size_t pos = 0; pos < segment_size && segment_start + pos < declarations.size(); ++pos) {
            if (declarations[segment_start + pos] == flow_type)
                return segment_start + pos;
        }

        return segment_start;
    }
    }

    return 0;
}

// ---- Filament overhang overrides (Bambu Studio 02.09.01.70, D6) ------------------------------------

namespace {
// The value at `idx` of a Floats / Bools option, nullable or not, or `fallback` when the key is missing, the vector
// is empty or the slot is nil. An index past the vector reads the first slot (ConfigOptionVector::get_at).
template<class TNullable, class TPlain, class T>
T overhang_override_value(const ConfigBase &config, const char *key, size_t idx, T fallback)
{
    const ConfigOption *opt = config.option(key);
    if (const auto *nullable = dynamic_cast<const TNullable *>(opt); nullable != nullptr) {
        if (nullable->values.empty())
            return fallback;
        const size_t i = idx < nullable->values.size() ? idx : 0;
        if (nullable->is_nil(i))
            return fallback;
        return T(nullable->values[i]);
    }
    if (const auto *plain = dynamic_cast<const TPlain *>(opt); plain != nullptr && !plain->values.empty())
        return T(plain->values[idx < plain->values.size() ? idx : 0]);
    return fallback;
}

double overhang_override_speed(const ConfigBase &config, const char *key, size_t idx)
{
    const double fallback = static_cast<const ConfigOptionFloatsNullable *>(print_config_def.get(key)->default_value.get())->values.front();
    const double value    = overhang_override_value<ConfigOptionFloatsNullable, ConfigOptionFloats>(config, key, idx, fallback);
    return std::isfinite(value) && value > 0. ? value : 0.;
}
} // namespace

FilamentOverhangOverride filament_overhang_override(const ConfigBase &config, unsigned int filament_id)
{
    FilamentOverhangOverride ovr;
    const size_t idx = get_config_idx(config, ConfigFlowDomain::Filament, filament_id);
    ovr.on = overhang_override_value<ConfigOptionBoolsNullable, ConfigOptionBools>(config, "override_process_overhang_speed", idx, false);
    if (!ovr.on)
        return ovr;
    ovr.enable   = overhang_override_value<ConfigOptionBoolsNullable, ConfigOptionBools>(config, "filament_enable_overhang_speed", idx, true);
    ovr.speed[0] = overhang_override_speed(config, "filament_overhang_1_4_speed", idx);
    ovr.speed[1] = overhang_override_speed(config, "filament_overhang_2_4_speed", idx);
    ovr.speed[2] = overhang_override_speed(config, "filament_overhang_3_4_speed", idx);
    ovr.speed[3] = overhang_override_speed(config, "filament_overhang_4_4_speed", idx);
    ovr.totally  = overhang_override_speed(config, "filament_overhang_totally_speed", idx);
    ovr.bridge   = overhang_override_speed(config, "filament_bridge_speed", idx);
    return ovr;
}

bool any_filament_overhang_override_enabled(const ConfigBase &config)
{
    const auto *on = dynamic_cast<const ConfigOptionVectorBase *>(config.option("override_process_overhang_speed"));
    if (on == nullptr)
        return false;
    for (size_t i = 0; i < on->size(); ++i)
        if (overhang_override_value<ConfigOptionBoolsNullable, ConfigOptionBools>(config, "override_process_overhang_speed", i, false) &&
            overhang_override_value<ConfigOptionBoolsNullable, ConfigOptionBools>(config, "filament_enable_overhang_speed", i, true))
            return true;
    return false;
}

bool overhang_slowdown_enabled(const FilamentOverhangOverride &ovr, bool process_enable)
{
    return ovr.on ? ovr.enable : process_enable;
}

double overhang_bridge_speed(const FilamentOverhangOverride &ovr, double process_bridge_speed)
{
    return ovr.on && ovr.bridge >= 0.5 ? ovr.bridge : process_bridge_speed;
}

double overhang_bucket_speed(const FilamentOverhangOverride &ovr, int bucket, double process_abs)
{
    return ovr.on && bucket >= 0 && bucket < 4 ? ovr.speed[bucket] : process_abs;
}

double overhang_curve_speed(const FilamentOverhangOverride &ovr, double process_abs, double ref_speed, bool slowdown_curled, double oh4_abs)
{
    if (!(process_abs > 0.) || (ovr.on && ovr.totally >= 0.5))
        return 0.;
    const double speed = std::min(process_abs, ref_speed);
    // A 4/4 speed of 0 is the wall speed.
    return slowdown_curled ? std::min(speed, oh4_abs < 0.5 ? ref_speed : oh4_abs) : speed;
}

double overhang_fully_unsupported_speed(const FilamentOverhangOverride &ovr, bool bridge_infill, bool slowdown_curled,
                                        double oh4_abs, double bridge_speed)
{
    if (ovr.on && !bridge_infill && ovr.totally >= 0.5)
        return ovr.totally;
    // Orca #17144: the bridge speed for bridge infill; with the curled slowdown every other role keeps the 4/4 speed.
    return slowdown_curled && !bridge_infill ? oh4_abs : bridge_speed;
}

// ---- Per-nozzle process values (per-nozzle process P1) -------------------------------------------

const std::vector<std::string>& per_nozzle_process_options()
{
    static const std::vector<std::string> options = [] {
        // Read once for the whole print at values.front() (GCode.cpp slow-down, PressureEqualizer,
        // LayerTimeSpeedSmoothingFilter): a per-extruder value could never take effect.
        static const std::set<std::string> print_wide { "slow_down_layers", "max_volumetric_extrusion_rate_slope",
                                                        "max_volumetric_extrusion_rate_slope_segment_length",
                                                        "extrusion_rate_smoothing_external_perimeter_only" };
        std::vector<std::string> out;
        for (const std::string &key : process_flow_variant_options())
            if (print_wide.count(key) == 0)
                out.push_back(key);
        return out;
    }();
    return options;
}

bool is_per_nozzle_process_option(const std::string &key)
{
    const auto &options = per_nozzle_process_options();
    return std::find(options.begin(), options.end(), key) != options.end();
}

// "Standard" / "High Flow" / "TPU High Flow" ... after the extruder-type prefix, or empty.
static std::string_view process_variant_nozzle_part(const std::string &variant)
{
    const std::string_view v(variant);
    for (const std::string_view prefix : { std::string_view("Direct Drive "), std::string_view("Bowden ") })
        if (v.size() > prefix.size() && v.substr(0, prefix.size()) == prefix)
            return v.substr(prefix.size());
    return {};
}

int process_variant_flow_mode(const std::string &variant)
{
    const std::string_view nozzle = process_variant_nozzle_part(variant);
    if (nozzle == "Standard")
        return int(fvtStandard);
    if (nozzle == "High Flow")
        return int(fvtHighFlow);
    return -1;
}

FilamentVolumeType process_variant_fill_mode(const std::string &variant)
{
    const int mode = process_variant_flow_mode(variant);
    if (mode >= 0)
        return FilamentVolumeType(mode);
    const std::string_view nozzle = process_variant_nozzle_part(variant);
    if (nozzle.find("TPU") != std::string_view::npos)
        return fvtStandard;
    return nozzle.find("High Flow") != std::string_view::npos ? fvtHighFlow : fvtStandard;
}

std::vector<std::vector<size_t>> process_extruder_variant_slots(const ConfigBase &config)
{
    const ConfigOptionInts    *ids      = ints_option(config, "print_extruder_id");
    const ConfigOptionStrings *variants = strings_option(config, "print_extruder_variant");
    if (ids == nullptr || variants == nullptr || ids->values.empty() || ids->values.size() != variants->values.size())
        return {};
    std::vector<std::vector<size_t>> slots;
    for (size_t i = 0; i < ids->values.size(); ++i) {
        const int id = ids->values[i];
        if (id == int(slots.size()) + 1)
            slots.emplace_back();
        else if (slots.empty() || id != int(slots.size()))
            return {};
        slots.back().push_back(i);
    }
    if (slots.size() < 2)
        return {};
    return slots;
}

// DynamicPrintConfig::support_different_extruders() on any ConfigBase, without allocating: at most two
// extruders whose extruder_variant_list entries name more than one variant between them.
bool is_bambu_grouping_machine(const ConfigBase &config, size_t extruder_count)
{
    if (extruder_count > 2)
        return false;
    const ConfigOptionStrings *list = strings_option(config, "extruder_variant_list");
    if (list == nullptr)
        return false;
    std::string_view first;
    bool             have_first = false;
    for (size_t e = 0; e < std::min(extruder_count, list->values.size()); ++e) {
        const std::string_view entry(list->values[e]);
        size_t start = 0;
        while (start <= entry.size()) {
            size_t comma = entry.find(',', start);
            if (comma == std::string_view::npos)
                comma = entry.size();
            const std::string_view token = entry.substr(start, comma - start);
            if (!token.empty()) {
                if (!have_first) {
                    first      = token;
                    have_first = true;
                } else if (token != first)
                    return true;
            }
            start = comma + 1;
        }
    }
    return false;
}

size_t process_extruder_for_filament(const ConfigBase &config, unsigned int filament_idx, size_t extruder_count)
{
    if (extruder_count < 2)
        return 0;
    // Per-nozzle process P2: a filament assigned to a tool reads that tool's slots.
    if (const ConfigOptionInts *assignment = ints_option(config, "filament_nozzle_assignment"))
        if (const int assigned = assigned_nozzle_for_filament(assignment->values, extruder_count, filament_idx + 1); assigned >= 0)
            return size_t(assigned);
    const size_t filaments = flow_variant_filament_count(config);
    if (filaments > extruder_count || is_bambu_grouping_machine(config, extruder_count)) {
        const ConfigOptionInts *fmap = ints_option(config, "filament_map");
        if (fmap != nullptr && filament_idx < fmap->values.size()) {
            const int e = fmap->values[filament_idx];
            if (e >= 1 && size_t(e) <= extruder_count)
                return size_t(e - 1);
        }
    }
    return filament_idx < extruder_count ? filament_idx : 0;
}

size_t process_config_idx(const ConfigBase &config, size_t opt_size, unsigned int filament_idx)
{
    const size_t legacy = get_config_idx(config, ConfigFlowDomain::Process, filament_idx);
    if (opt_size < 2 || filament_idx == (unsigned int) -1)
        return legacy;
    // Per-nozzle process P9: a filament on a rack slot with a process of its own reads that slot's layout slot
    // (fill_nozzle_process_slots appends them), for an option of the layout's length.
    if (const ConfigOptionInts *own = ints_option(config, "nozzle_filament_process_slot");
        own != nullptr && filament_idx < own->values.size() && own->values[filament_idx] >= 0 && size_t(own->values[filament_idx]) < opt_size)
        if (const ConfigOptionInts *ids = ints_option(config, "print_extruder_id"); ids != nullptr && ids->values.size() == opt_size)
            return size_t(own->values[filament_idx]);
    // Per-nozzle process P4: a process with diameter slots, or a layout on a printer that opted into the per-tool
    // slot model, is read by (tool, flow, diameter) (ToolSlots.hpp).
    if (const int slot = tool_slot_for_filament(config, opt_size, filament_idx); slot >= 0)
        return size_t(slot);
    const ConfigOption *flag = config.option("process_extruder_values");
    if (flag == nullptr || flag->type() != coBool || !static_cast<const ConfigOptionBool *>(flag)->value)
        return legacy;
    const ConfigOptionInts    *ids      = ints_option(config, "print_extruder_id");
    const ConfigOptionStrings *variants = strings_option(config, "print_extruder_variant");
    if (ids == nullptr || variants == nullptr || ids->values.size() != opt_size || variants->values.size() != opt_size)
        return legacy;
    // process_extruder_variant_slots() without the allocation: the ids must run 1, 1, .., 2, .., n.
    size_t extruders = 0;
    for (size_t i = 0; i < opt_size; ++i) {
        const int id = ids->values[i];
        if (id == int(extruders) + 1)
            ++extruders;
        else if (extruders == 0 || id != int(extruders))
            return legacy;
    }
    if (extruders < 2)
        return legacy;
    const size_t extruder = process_extruder_for_filament(config, filament_idx, extruders);
    // Extruder 1 keeps the slot it always read.
    if (legacy < opt_size && size_t(ids->values[legacy]) == extruder + 1)
        return legacy;
    // Another extruder: its slot of the flow mode the legacy slot stands for (Standard / High Flow; the
    // X2D's second extruder names them "Bowden ..."), else its slot of the same variant name, else its
    // first slot.
    const int mode  = legacy < opt_size ? process_variant_flow_mode(variants->values[legacy]) : int(fvtStandard);
    int       first = -1, named = -1;
    for (size_t i = 0; i < opt_size; ++i) {
        if (size_t(ids->values[i]) != extruder + 1)
            continue;
        if (first < 0)
            first = int(i);
        if (mode >= 0 && process_variant_flow_mode(variants->values[i]) == mode)
            return i;
        if (named < 0 && legacy < opt_size && variants->values[i] == variants->values[legacy])
            named = int(i);
    }
    return named >= 0 ? size_t(named) : first >= 0 ? size_t(first) : legacy;
}

bool process_extruder_slots_differ(const ConfigBase &config)
{
    const std::vector<std::vector<size_t>> slots = process_extruder_variant_slots(config);
    if (slots.empty())
        return false;
    const auto  &variants = strings_option(config, "print_extruder_variant")->values;
    const size_t layout   = variants.size();
    // Pairs (slot of extruder e, slot of extruder 1) of the same Standard / High Flow mode.
    std::vector<std::pair<size_t, size_t>> pairs;
    for (size_t e = 1; e < slots.size(); ++e)
        for (size_t s : slots[e]) {
            const int mode = process_variant_flow_mode(variants[s]);
            if (mode < 0)
                continue;
            for (size_t r : slots.front())
                if (process_variant_flow_mode(variants[r]) == mode) {
                    pairs.emplace_back(s, r);
                    break;
                }
        }
    if (pairs.empty())
        return false;
    for (const std::string &key : per_nozzle_process_options()) {
        const auto *opt = dynamic_cast<const ConfigOptionVectorBase *>(config.option(key));
        if (opt == nullptr || opt->size() != layout)
            continue;
        const std::vector<std::string> values = opt->vserialize();
        for (const auto &[s, r] : pairs)
            if (values[s] != values[r])
                return true;
    }
    return false;
}

double filament_cooling_before_tower_at(const ConfigBase &config, unsigned int filament_id, bool with_switcher_extra)
{
    double      cooling = 0.;
    const auto *opt     = dynamic_cast<const ConfigOptionFloatsNullable *>(config.option("filament_cooling_before_tower"));
    if (opt != nullptr && !opt->values.empty()) {
        size_t idx = get_config_idx(config, ConfigFlowDomain::Filament, filament_id);
        if (idx >= opt->values.size())
            idx = 0; // ConfigOptionVector::get_at's fallback
        if (!opt->is_nil(idx) && !std::isnan(opt->values[idx]))
            cooling = opt->values[idx];
    }
    if (with_switcher_extra) {
        // Flow variants PR 1 (owner decision D4): extruders of different types as resolved_extruder_types derives
        // them; extruder_type itself is dropped on load, so the X2D never got the extra 10.
        const auto *switcher = dynamic_cast<const ConfigOptionBool *>(config.option("has_filament_switcher"));
        if (switcher != nullptr && switcher->value && has_mixed_extruder_types(config))
            cooling += 10.;
    }
    return cooling;
}

double min_temperature_when_ec_at(const ConfigBase &config, unsigned int filament_id)
{
    const auto *opt = dynamic_cast<const ConfigOptionFloats *>(config.option("min_temperature_when_ec"));
    if (opt == nullptr || opt->values.empty())
        return 0.;
    // Not a flow-variant key: PresetBundle stores one value per filament. Packed get_config_idx
    // would skip slots on a P3C Std+HF filament (step_size 2) and read filament 0's floor for 1+.
    // Past the end is no floor (BambuStudio indexes by filament id), not get_at's fallback to slot 0.
    if (filament_id >= opt->values.size())
        return 0.;
    const double v = opt->values[filament_id];
    return v >= 0. ? v : 0.;
}

double ResolvedFilamentFlow::uncached_flow_ratio(const ConfigBase &config, unsigned int filament_id)
{
    const auto *opt = config.option<ConfigOptionFloats>("filament_flow_ratio");
    if (opt == nullptr || opt->values.empty())
        return 1.;
    return filament_flow_variants_active(config) ? get_value_at(config, *opt, ConfigFlowDomain::Filament, filament_id) :
                                                   opt->get_at(0);
}

double ResolvedFilamentFlow::uncached_max_volumetric_speed(const ConfigBase &config, unsigned int filament_id)
{
    const auto *opt = config.option<ConfigOptionFloats>("filament_max_volumetric_speed");
    if (opt == nullptr || opt->values.empty())
        return 0.;
    return get_value_at(config, *opt, ConfigFlowDomain::Filament, filament_id);
}

bool ResolvedFilamentFlow::uncached_enable_pressure_advance(const ConfigBase &config, unsigned int filament_id)
{
    const auto *opt = config.option<ConfigOptionBools>("enable_pressure_advance");
    if (opt == nullptr || opt->values.empty())
        return false;
    return get_value_at(config, *opt, ConfigFlowDomain::Filament, filament_id);
}

double ResolvedFilamentFlow::uncached_max_print_speed(const ConfigBase &config, unsigned int filament_id)
{
    const auto *opt = config.option<ConfigOptionFloats>("filament_max_print_speed");
    if (opt == nullptr || opt->values.empty())
        return 0.;
    const double speed = get_value_at(config, *opt, ConfigFlowDomain::Filament, filament_id);
    return speed > 0. && std::isfinite(speed) ? speed : 0.;
}

AdaptiveFlowTable ResolvedFilamentFlow::uncached_adaptive_table(const ConfigBase &config, unsigned int filament_id)
{
    const auto *adaptive = config.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed");
    const auto *tables   = config.option<ConfigOptionStrings>("filament_adaptive_flow_table");
    if (adaptive == nullptr || tables == nullptr || adaptive->values.empty() || tables->values.empty())
        return {};
    const size_t idx = get_config_idx(config, ConfigFlowDomain::Filament, filament_id);
    if (adaptive->is_nil(idx) || !adaptive->get_at(idx))
        return {};
    return AdaptiveFlowTable::parse(tables->get_at(idx));
}

double VolumetricSpeedFit::max_volumetric_speed(double layer_height, double line_width) const
{
    if (!valid)
        return std::numeric_limits<double>::max();
    const double x = layer_height;
    const double y = line_width;
    return c[0] * x * x + c[1] * y * y + c[2] * x * y + c[3] * x + c[4] * y + c[5];
}

VolumetricSpeedFit parse_volumetric_speed_coefficients(const std::string &coefficients)
{
    VolumetricSpeedFit fit;
    std::istringstream ss(coefficients);
    std::string        token;
    size_t             count = 0;
    while (ss >> token) {
        if (count == 6)
            return {}; // seven or more numbers: not a fit
        try {
            size_t used = 0;
            const double v = std::stod(token, &used);
            if (used != token.size() || !std::isfinite(v))
                return {};
            fit.c[count++] = v;
        } catch (...) {
            return {};
        }
    }
    if (count != 6 || std::all_of(std::begin(fit.c), std::end(fit.c), [](double v) { return v == 0.; }))
        return {};
    fit.valid = true;
    return fit;
}

ResolvedFilamentFlow ResolvedFilamentFlow::resolve(const ConfigBase &config)
{
    ResolvedFilamentFlow out;
    out.variants_active = filament_flow_variants_active(config);
    {
        const size_t count = flow_variant_filament_count(config);
        out.process_config_idx.reserve(count);
        for (size_t i = 0; i < count; ++i)
            out.process_config_idx.push_back(get_config_idx(config, ConfigFlowDomain::Process, static_cast<unsigned int>(i)));
        // Per-nozzle process P1: the extruder slots, when the process carries different values per extruder.
        const ConfigOption *flag = config.option("process_extruder_values");
        if ((flag != nullptr && flag->type() == coBool && static_cast<const ConfigOptionBool *>(flag)->value &&
             !process_extruder_variant_slots(config).empty()) ||
            // Per-nozzle process P4: the per-tool slot model.
            tool_slot_model_active(config) ||
            // Per-nozzle process P9: rack slots with processes of their own.
            [&config]() {
                const ConfigOptionInts *own = ints_option(config, "nozzle_filament_process_slot");
                const ConfigOptionInts *ids = ints_option(config, "print_extruder_id");
                return own != nullptr && ids != nullptr && !ids->values.empty() &&
                       std::any_of(own->values.begin(), own->values.end(), [](int s) { return s >= 0; });
            }()) {
            out.process_layout_size = config.option<ConfigOptionInts>("print_extruder_id")->values.size();
            out.process_extruder_idx.reserve(count);
            for (size_t i = 0; i < count; ++i)
                out.process_extruder_idx.push_back(Slic3r::process_config_idx(config, out.process_layout_size, static_cast<unsigned int>(i)));
        }
    }
    // Orca #12688: adaptive volumetric speed. Nil (inherit) reads as off; only a filament that turned it on and
    // has a usable fit gets an entry.
    {
        const auto *adaptive = config.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed");
        const auto *coeffs   = config.option<ConfigOptionStrings>("volumetric_speed_coefficients");
        if (adaptive != nullptr && coeffs != nullptr && !adaptive->values.empty() && !coeffs->values.empty()) {
            const size_t                    n = flow_variant_filament_count(config);
            std::vector<VolumetricSpeedFit> fits(n);
            bool                            any = false;
            for (size_t i = 0; i < n; ++i) {
                const size_t idx = get_config_idx(config, ConfigFlowDomain::Filament, static_cast<unsigned int>(i));
                if (adaptive->is_nil(idx) || !adaptive->get_at(idx))
                    continue;
                fits[i] = parse_volumetric_speed_coefficients(coeffs->get_at(idx));
                any |= fits[i].valid;
            }
            if (any)
                out.adaptive_fit = std::move(fits);
        }
    }
    // Edge: each filament's adaptive flow table; left empty when no filament has one.
    {
        const size_t                   n = flow_variant_filament_count(config);
        std::vector<AdaptiveFlowTable> tables(n);
        bool                           any = false;
        for (size_t i = 0; i < n; ++i) {
            tables[i] = uncached_adaptive_table(config, static_cast<unsigned int>(i));
            any |= !tables[i].empty();
        }
        if (any)
            out.adaptive_table = std::move(tables);
    }
    // Edge: each filament's own speed limit (0 = none).
    {
        const size_t n = flow_variant_filament_count(config);
        out.max_print_speed.reserve(n);
        for (size_t i = 0; i < n; ++i)
            out.max_print_speed.push_back(uncached_max_print_speed(config, static_cast<unsigned int>(i)));
    }
    const auto *ratio   = config.option<ConfigOptionFloats>("filament_flow_ratio");
    const auto *mvs     = config.option<ConfigOptionFloats>("filament_max_volumetric_speed");
    const auto *pa      = config.option<ConfigOptionBools>("enable_pressure_advance");
    // Left empty when an option is missing: the *_for accessors then fall back to
    // the uncached expression for every id.
    if (ratio == nullptr || ratio->values.empty() || mvs == nullptr || mvs->values.empty() || pa == nullptr ||
        pa->values.empty())
        return out;
    const size_t n = flow_variant_filament_count(config);
    out.flow_ratio.reserve(n);
    out.max_volumetric_speed.reserve(n);
    out.enable_pressure_advance.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const unsigned int id  = static_cast<unsigned int>(i);
        const size_t       idx = get_config_idx(config, ConfigFlowDomain::Filament, id);
        out.flow_ratio.push_back(out.variants_active ? ratio->get_at(idx) : ratio->get_at(0));
        out.max_volumetric_speed.push_back(mvs->get_at(idx));
        out.enable_pressure_advance.push_back(pa->get_at(idx) ? 1 : 0);
    }
    return out;
}

// ==== end Snapmaker: flow-variant support ========================================================

// Bambu Studio 02.09.01.70 (PrintConfig.cpp:8284-8303).
std::vector<AuxFanSlot> collect_aux_fan_slots(const ConfigBase &config)
{
    // No auxiliary fan on this machine: neither the standard (P2) nor the optional (P10) slot exists.
    const ConfigOptionBool *auxiliary_fan = config.option<ConfigOptionBool>("auxiliary_fan");
    if (auxiliary_fan == nullptr || ! auxiliary_fan->value)
        return {};
    // The standard fan (P2) always exists; P10 is added only when the machine has an independent or a synced optional fan.
    std::vector<AuxFanSlot> slots{ AuxFanSlot{ false, AUX_FAN_STANDARD_GCODE_INDEX, true } };
    const ConfigOptionBool *independent = config.option<ConfigOptionBool>("aux_fan_independent_control");
    const ConfigOptionBool *synced      = config.option<ConfigOptionBool>("sync_auxiliary_fan_to_second_fan");
    const bool has_independent = independent != nullptr && independent->value;
    const bool has_synced      = synced != nullptr && synced->value;
    if (has_independent || has_synced)
        slots.push_back(AuxFanSlot{ true, AUX_FAN_OPTIONAL_GCODE_INDEX, has_independent });
    return slots;
}

void PrintConfigDef::handle_legacy(t_config_option_key &opt_key, std::string &value)
{
    // Bambu Studio's names for settings we spell differently (prime_tower_rib_wall ->
    // wipe_tower_wall_type, ...), with the inverse of the value conversion "Export Bambu 3MF"
    // applies. One table for both directions: Format/BambuKeyAliases.cpp.
    if (BambuKeyAliases::import_key(opt_key, value))
        return;

    //BBS: handle legacy options
    if (opt_key == "enable_wipe_tower") {
        opt_key = "enable_prime_tower";
    } else if (opt_key == "wipe_tower_width") {
        opt_key = "prime_tower_width";
    } else if (opt_key == "wiping_volume") {
        opt_key = "prime_volume";
    } else if (opt_key == "wipe_tower_brim_width") {
        opt_key = "prime_tower_brim_width";
    } else if (opt_key == "tool_change_gcode") {
        opt_key = "change_filament_gcode";
    } else if (opt_key == "bridge_fan_speed") {
        opt_key = "overhang_fan_speed";
    } else if (opt_key == "tpms_adaptive") {
        opt_key = "adaptive_infill_mode";
    } else if (opt_key == "tpms_interior_density") {
        opt_key = "adaptive_infill_interior_density";
    } else if (opt_key == "tpms_adaptive_gradient") {
        opt_key = "adaptive_infill_gradient";
    } else if (opt_key == "infill_extruder") {
        opt_key = "sparse_infill_filament";
    }else if (opt_key == "solid_infill_extruder") {
        opt_key = "solid_infill_filament";
    }else if (opt_key == "perimeter_extruder") {
        opt_key = "wall_filament";
    }else if(opt_key == "wipe_tower_extruder") {
        opt_key = "wipe_tower_filament";
    }else if (opt_key == "support_material_extruder") {
        opt_key = "support_filament";
    } else if (opt_key == "support_material_interface_extruder") {
        opt_key = "support_interface_filament";
    } else if (opt_key == "support_material_angle") {
        opt_key = "support_angle";
    } else if (opt_key == "support_material_enforce_layers") {
        opt_key = "enforce_support_layers";
    } else if ((opt_key == "initial_layer_print_height"   ||
                opt_key == "initial_layer_speed"          ||
                opt_key == "internal_solid_infill_speed"  ||
                opt_key == "top_surface_speed"            ||
                opt_key == "support_interface_speed"      ||
                opt_key == "outer_wall_speed"             ||
                opt_key == "support_object_xy_distance")     && value.find("%") != std::string::npos) {
        //BBS: this is old profile in which value is expressed as percentage.
        //But now these key-value must be absolute value.
        //Reset to default value by erasing these key to avoid parsing error.
        opt_key = "";
    } else if (opt_key == "inherits_cummulative") {
        opt_key = "inherits_group";
    } else if (opt_key == "compatible_printers_condition_cummulative") {
        opt_key = "compatible_machine_expression_group";
    } else if (opt_key == "compatible_prints_condition_cummulative") {
        opt_key = "compatible_process_expression_group";
    } else if (opt_key == "cooling") {
        opt_key = "slow_down_for_layer_cooling";
    } else if (opt_key == "timelapse_no_toolhead") {
        opt_key = "timelapse_type";
    } else if (opt_key == "timelapse_type" && value == "2") {
        // old file "0" is None, "2" is Traditional
        // new file "0" is Traditional, erase "2"
        value = "0";
    } else if (opt_key == "support_type" && value == "normal") {
        value = "normal(manual)";
    } else if (opt_key == "support_type" && value == "tree") {
        value = "tree(manual)";
    } else if (opt_key == "support_type" && value == "hybrid(auto)") {
        value = "tree(auto)";
    } else if (opt_key == "support_base_pattern" && value == "none") {
        value = "hollow";
    } else if (opt_key == "ironing_angle" && boost::starts_with(value, "-")) {
        // Orca #10841: ironing_angle is now an offset from the top surface direction (0..359);
        // the old "-1 = default method" is offset 0.
        value = "0";
    } else if (opt_key == "different_settings_to_system") {
        std::string copy_value = value;
        copy_value.erase(std::remove(copy_value.begin(), copy_value.end(), '\"'), copy_value.end()); // remove '"' in string
        std::set<std::string> split_keys = SplitStringAndRemoveDuplicateElement(copy_value, ";");
        // Last first, so a key that another one starts with (min_layer_time_pause, min_layer_time_pause_park) is not
        // replaced inside the longer one.
        for (auto it = split_keys.rbegin(); it != split_keys.rend(); ++it) {
            const std::string &split_key = *it;
            std::string copy_key = split_key, copy_value = "";
            handle_legacy(copy_key, copy_value);
            if (copy_key != split_key) {
                ReplaceString(value, split_key, copy_key);
            }
        }
    } else if (opt_key == "overhang_fan_threshold" && value == "5%") {
        value = "10%";
    } else if ((opt_key == "top_surface_pattern" || opt_key == "bottom_surface_pattern" || opt_key == "internal_solid_infill_pattern") &&
               value == "globalmonotonicline") { // Bambu Studio
        value = "monotonicline";
    }else if( opt_key == "wall_infill_order" ) {
        if (value == "inner wall/outer wall/infill" || value == "infill/inner wall/outer wall") {
            opt_key = "wall_sequence";
            value = "inner wall/outer wall";
        } else if (value == "outer wall/inner wall/infill" || value == "infill/outer wall/inner wall") {
            opt_key = "wall_sequence";
            value = "outer wall/inner wall";
        } else if (value == "inner-outer-inner wall/infill") {
            opt_key = "wall_sequence";
            value = "inner-outer-inner wall";
        } else {
            opt_key = "wall_sequence";
        }
    }
    else if (opt_key == "enable_power_loss_recovery") {
        // Orca #11616: the first form of the option (#11582) was a bool.
        if (value == "1" || boost::iequals(value, "true"))
            value = "enable";
        else if (value == "0" || boost::iequals(value, "false"))
            value = "disable";
    }
    else if(opt_key == "ensure_vertical_shell_thickness") {
        if(value == "1") {
            value = "ensure_all";
        }
        else if (value == "0"){
            value = "ensure_moderate";
        }
        // Bambu Studio's three levels (enabled / partial / disabled) are translated below from
        // BambuKeyAliases::enum_aliases(), the table "Export Bambu 3MF" writes them from.
    } else if (opt_key == "rotate_solid_infill_direction") {
        opt_key = "solid_infill_rotate_template";
        if (value == "1") {
            value = "0,90";
        } else if (value == "0") {
            value = "0";
        }
    } else if (opt_key == "thumbnail_size") {
        opt_key = "thumbnails";
    } else if (opt_key == "counterbole_hole_bridging") {
        opt_key = "counterbore_hole_bridging";
    } else if (opt_key == "stabilizer_supports") {
        // Side stabilizers were an on/off checkbox before the Off / Auto / Manual choice (projects
        // saved with the first version of the feature): on was the automatic rings.
        if (value == "1" || value == "true")
            value = "auto";
        else if (value == "0" || value == "false")
            value = "off";
    } else if (opt_key == "reduce_infill_retraction") {
        // Bambu parity PR 2 (owner D3, 2026-11-25): the bool became Bambu Studio's three-way
        // reduce_infill_retraction_mode (02.09.01.70 PrintConfig.cpp:5272-5289). On stays "always skip"
        // (Enabled), so old projects, presets and other vendors' profiles slice as before; Bambu itself
        // reads an old 1 as Auto (Config.cpp:999-1005). An empty value (key-only pass) only renames.
        opt_key = "reduce_infill_retraction_mode";
        if (value == "1" || boost::iequals(value, "true"))
            value = "Enabled";
        else if (value == "0" || boost::iequals(value, "false"))
            value = "Disabled";
    } else if (opt_key == "draft_shield" && value == "limited") {
        value = "disabled";
    } else if (opt_key == "support_interface_filament_source") {
        // v2.6: support_interface_filament_source (coEnum manual|nearest_wall) was
        // replaced by support_filament_matching (coBool) - a plain on/off checkbox now
        // that nearest_wall was the only non-manual value left. Key-rename precedent:
        // sparse_infill_anchor -> infill_anchor / top_one_wall_type -> only_one_wall_top
        // above (rename opt_key, remap value in the same branch).
        //
        // This also folds in the v2.4 (spec A) "nearest_surface" alias that used to be
        // its own branch here: nearest_surface was removed from the enum first (USER:
        // GUI A/B round 2 verdict), remapped to "nearest_wall" so old projects didn't
        // silently fall back to Config.cpp set_deserialize_raw's DEFAULT substitution
        // (manual) - that value-remap-only branch is superseded by this one, since both
        // "nearest_wall" and "nearest_surface" now mean the same thing: matching ON.
        opt_key = "support_filament_matching";
        value = (value == "nearest_wall" || value == "nearest_surface") ? "1" : "0";
    } else if ((opt_key == "sparse_infill_pattern"            ||
                opt_key == "top_surface_pattern"              ||
                opt_key == "undertop_surface_pattern"         ||
                opt_key == "bottom_surface_pattern"           ||
                opt_key == "internal_solid_infill_pattern"    ||
                opt_key == "ironing_pattern"                  ||
                // Bambu spells ipRectilinear "zig-zag" in its own InfillPattern key map
                // (PrintConfig.cpp s_keys_map_InfillPattern) and uses that spelling in the
                // locked_sk*_infill_pattern enum value lists; this tree spells it "rectilinear",
                // so a Bambu preset/3MF carrying these keys needs the same remap the other
                // pattern keys already get.
                opt_key == "locked_skin_infill_pattern"       ||
                opt_key == "locked_skeleton_infill_pattern"   ||
                opt_key == "support_ironing_pattern") && value == "zig-zag") {
        value = "rectilinear";
    }

    // Enum values Bambu Studio spells differently for a key we share ("2dlattice" is our
    // "lateral-lattice", "tree_organic" our "organic", ...): the manual and generated tables
    // "Export Bambu 3MF" translates with, read backwards.
    if (! value.empty() && ! opt_key.empty())
        if (std::string ours = BambuKeyAliases::import_enum_value(opt_key, value); ! ours.empty())
            value = std::move(ours);

    // Ignore the following obsolete configuration keys:
    static std::set<std::string> ignore = {
        // Orca #11682 option, superseded by top_surface_fill_order / bottom_surface_fill_order (#14179).
        "anisotropic_surfaces",
        "acceleration", "scale", "rotate", "duplicate", "duplicate_grid",
        "bed_size",
        "print_center", "g0", "wipe_tower_per_color_wipe", 
        "support_sharp_tails","support_remove_small_overhangs", "support_with_sheath",
        "tree_support_collision_resolution", "tree_support_with_infill",
        "max_volumetric_speed", "max_print_speed",
        "support_closing_radius",
        "remove_freq_sweep", "remove_bed_leveling", "remove_extrusion_calibration",
        "support_transition_line_width", "support_transition_speed", "bed_temperature", "bed_temperature_initial_layer",
        "can_switch_nozzle_type", "can_add_auxiliary_fan", "extra_flush_volume", "spaghetti_detector", "adaptive_layer_height",
        "z_hop_type", "z_lift_type", "bed_temperature_difference","long_retraction_when_cut",
        "retraction_distance_when_cut",
        "extruder_type",
        "internal_bridge_support_thickness", "top_area_threshold", "reduce_wall_solid_infill","filament_load_time","filament_unload_time",
        "smooth_coefficient", "silent_mode",
        // EdgeSlicer: the minimum layer time pause, removed for consistent layer time (its wait). Not converted; an opened
        // project that used it gets a notice (ConfigSubstitutionContext::had_min_layer_time_pause).
        "min_layer_time_pause", "min_layer_time_pause_park", "min_layer_time_pause_park_x", "min_layer_time_pause_park_y",
    };

    if (ignore.find(opt_key) != ignore.end()) {
        opt_key = "";
        return;
    }

    if (! print_config_def.has(opt_key)) {
        opt_key = "";
        return;
    }
}

// Keys that preset files carry but presets deliberately do not hold. Kept next to the obsolete-key
// ignore set in handle_legacy() above, but unlike that set these keys stay defined in
// print_config_def (the G-code placeholders read their defaults), so they are not erased while a
// config is parsed; Preset::remove_invalid_keys() recognises them and drops them quietly.
bool PrintConfigDef::unsupported_foreign_key(const std::string &opt_key, ForeignKeyOrigin *origin)
{
    static const std::map<std::string, ForeignKeyOrigin> foreign = {
        // (Bambu Studio's filament_flush_temp, filament_flush_temp_fast, filament_flush_volumetric_speed
        // and filament_cooling_before_tower used to be listed here; filament presets hold them now.)
        // Project-wide mixed-filament rows (PresetBundle::project_config). The edited process preset
        // picks a copy up when mixed filaments change, and saving the preset writes it to disk.
        { "mixed_filament_definitions",      ForeignKeyOrigin::ProjectScoped },
    };
    const auto it = foreign.find(opt_key);
    if (it == foreign.end())
        return false;
    if (origin != nullptr)
        *origin = it->second;
    return true;
}

const char *PrintConfigDef::foreign_key_origin_label(ForeignKeyOrigin origin)
{
    switch (origin) {
    case ForeignKeyOrigin::BambuStudio:   return "unsupported Bambu Studio keys";
    case ForeignKeyOrigin::ProjectScoped: return "project-level keys saved into presets";
    }
    return "unsupported keys";
}

// Called after a config is loaded as a whole.
// Perform composite conversions, for example merging multiple keys into one key.
// Don't convert single options here, implement such conversion in PrintConfigDef::handle_legacy() instead.
void PrintConfigDef::handle_legacy_composite(DynamicPrintConfig &config)
{
    if (config.has("thumbnails")) {
        std::string extention;
        if (config.has("thumbnails_format")) {
            if (const ConfigOptionDef* opt = config.def()->get("thumbnails_format")) {
                extention = opt->enum_values.at(config.option("thumbnails_format")->getInt());
            }
        }

        std::string thumbnails_str = config.opt_string("thumbnails");
        auto [thumbnails_list, errors] = GCodeThumbnails::make_and_check_thumbnail_list(thumbnails_str, extention);

        if (errors != enum_bitmask<ThumbnailError>()) {
            std::string error_str = "\n" + Slic3r::format("Invalid value provided for parameter %1%: %2%", "thumbnails", thumbnails_str);
            error_str += GCodeThumbnails::get_error_string(errors);
            throw BadOptionValueException(error_str);
        }

        if (!thumbnails_list.empty()) {
            const auto& extentions = ConfigOptionEnum<GCodeThumbnailsFormat>::get_enum_names();
            thumbnails_str.clear();
            for (const auto& [ext, size] : thumbnails_list)
                thumbnails_str += Slic3r::format("%1%x%2%/%3%, ", size.x(), size.y(), extentions[int(ext)]);
            thumbnails_str.resize(thumbnails_str.length() - 2);

            config.set_key_value("thumbnails", new ConfigOptionString(thumbnails_str));
        }
    }

    if (config.has("wiping_volumes_matrix") && !config.has("wiping_volumes_use_custom_matrix")) {
        // This is apparently some pre-2.7.3 config, where the wiping_volumes_matrix was always used.
        // The 2.7.3 introduced an option to use defaults derived from config. In case the matrix
        // contains only default values, switch it to default behaviour. The default values
        // were zeros on the diagonal and 140 otherwise.
        std::vector<double> matrix = config.opt<ConfigOptionFloats>("wiping_volumes_matrix")->values;
        int num_of_extruders = int(std::sqrt(matrix.size()) + 0.5);
        int i = -1;
        bool custom = false;
        for (int j = 0; j < int(matrix.size()); ++j) {
            if (j % num_of_extruders == 0)
                ++i;
            if (i != j % num_of_extruders && !is_approx(matrix[j], 140.)) {
                custom = true;
                break;
            }
        }
        config.set_key_value("wiping_volumes_use_custom_matrix", new ConfigOptionBool(custom));
    }

    // Paint Depth Stage 1 (spec decision 1/2, plan Task 1 item 2): migrate a stored
    // legacy mmu_segmented_region_max_width into the new paint_depth_* options, once,
    // for any project/preset saved before this feature existed. Guarded on
    // !config.has("paint_depth_mode") so a config that already carries the new key
    // (saved by a build that has this feature) is never overwritten - same guard shape
    // as the wiping_volumes_use_custom_matrix migration above.
    //
    // A NONZERO stored value carries forward as an explicit millimeters-mode depth
    // (the value the user actually configured under the old single-float option) -
    // {paint_depth_mode=millimeters, paint_depth_mm=<value>}.
    //
    // A ZERO (or absent) stored value is left alone and falls through to
    // paint_depth_mode's own default, which is unlimited (since 2026-11-03), matching the
    // legacy "0 = disabled" meaning and a config that never had the key at all. (Between
    // Paint Depth Stage 1 and 2026-11-03 the default was walls, so a legacy zero used to
    // become walls; that is no longer the case.)
    if (config.has("mmu_segmented_region_max_width") && !config.has("paint_depth_mode")) {
        double legacy_max_width = config.opt_float("mmu_segmented_region_max_width");
        if (legacy_max_width > 0.) {
            config.set_key_value("paint_depth_mode", new ConfigOptionEnum<PaintDepthMode>(pdmMillimeters));
            config.set_key_value("paint_depth_mm", new ConfigOptionFloat(legacy_max_width));
            // Neutralize the old key once migrated: a diff-serialized preset save only
            // writes keys that differ from default, so if the user later switches back
            // to paint_depth_mode=unlimited (the default) and saves, paint_depth_mode drops
            // out of the diff but this stale nonzero legacy key would not - re-arming
            // the !config.has("paint_depth_mode") guard on every future load and
            // silently reverting the user's explicit unlimited choice back to millimeters
            // forever. Zeroing it here (its own "disabled" convention) means a re-save
            // never re-triggers this migration.
            config.set_key_value("mmu_segmented_region_max_width", new ConfigOptionFloat(0.));
        }
    }

    // Bambu Studio's enable_tower_interface_features is read as it is (PR-B, decision D3): the Type 1 tower and
    // change_filament_gcode implement it as Bambu Studio 2.9.1 does. A config that an earlier build fanned out
    // into the wipe_tower_interface_* options (and saved with the Bambu key off) keeps those options.
}

const PrintConfigDef print_config_def;

const std::vector<std::string>& part_support_keys()
{
    static const std::vector<std::string> s_keys = {
        // Tier A - per-group interface geometry and filament.
        "support_interface_top_layers",
        "support_interface_bottom_layers",
        "support_interface_spacing",
        "support_bottom_interface_spacing",
        "support_interface_pattern",
        "support_interface_loop_pattern",
        "support_interface_filament",
        "support_ironing",
        "support_ironing_pattern",
        "support_ironing_flow",
        "support_ironing_spacing",
        // Ultra (over-support surfaces): eligible for a support set / group, object-wide in
        // behaviour until Stage 5 of the support-sets plan wires the per-part path.
        // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
        "over_support_surfaces",
        "over_support_flow",
        "over_support_speed",
        // Tier B - stored and resolved, object-wide in behaviour for now.
        "support_top_z_distance",
        "support_style",
        "support_threshold_angle",
    };
    return s_keys;
}

const std::set<std::string>& visual_only_option_keys()
{
    // Multi-colour filaments P1, glow (G1), gradient dwell and transition lengths (P6).
    // filament_glow_intensity is one value for the project; the others are one per filament slot.
    static const std::set<std::string> s_keys {
        "filament_colour_split",
        "filament_colour_angle",
        "filament_colour_twist",
        "filament_glow",
        "filament_glow_colour",
        "filament_glow_intensity",
        "filament_gradient_dwell",
        "filament_gradient_transition",
    };
    return s_keys;
}

const std::vector<std::string>& printer_identity_keys()
{
    static const std::vector<std::string> s_keys{
        "print_host",
        "print_host_webui",
        "printhost_apikey",
        "printhost_user",
        "printhost_password",
        "printhost_cafile",
        "printhost_port",
        "flashforge_serial_number",
    };
    return s_keys;
}

bool is_printer_identity_key(const std::string &key)
{
    const std::vector<std::string> &keys = printer_identity_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

void erase_printer_identity(DynamicPrintConfig &config)
{
    for (const std::string &key : printer_identity_keys())
        config.erase(key);
}

bool is_secret_config_key(const std::string &key)
{
    if (is_printer_identity_key(key))
        return true;
    for (const char *part : {"password", "apikey", "api_key", "token", "secret", "access_code"})
        if (key.find(part) != std::string::npos)
            return true;
    return false;
}

const std::vector<std::string>& shared_copy_excluded_keys()
{
    static const std::vector<std::string> s_keys{
        // commands and files of this computer
        "post_process",
        "bed_custom_texture",
        "bed_custom_model",
        // plugins, and the values typed into their settings
        "plugins",
        "print_plugin_config_overrides",
        "printer_plugin_config_overrides",
        "filament_plugin_config_overrides",
    };
    return s_keys;
}

bool is_shared_copy_excluded_key(const std::string &key)
{
    const std::vector<std::string> &keys = shared_copy_excluded_keys();
    if (is_secret_config_key(key) || std::find(keys.begin(), keys.end(), key) != keys.end())
        return true;
    const ConfigOptionDef *def = print_config_def.get(key);
    return def != nullptr && def->is_plugin_backed();
}

const std::set<std::string_view>& gcode_full_config_banned_keys()
{
    // OrcaSlicer #13507: filament_colour_type crashes the Anycubic Kobra 3 config parser. This fork
    // has no such option yet; the ban keeps the block safe once a profile sync or port brings it in.
    static const std::set<std::string_view> s_keys = [] {
        std::set<std::string_view> keys{
            "compatible_printers",
            "compatible_prints",
            "filament_colour_type",
            "profile_vendor_versions",
        };
        for (const std::string &key : printer_identity_keys()) // static strings: the views stay valid
            keys.insert(key);
        return keys;
    }();
    return s_keys;
}

namespace {

// One visual-only vector option, whatever its element type, through its typed values vector.
template<typename Fn>
bool visit_visual_only_vector(ConfigOption *opt, Fn &&fn)
{
    if (opt == nullptr || !opt->is_vector())
        return false;
    if (auto *v = dynamic_cast<ConfigOptionStrings*>(opt)) { fn(v->values); return true; }
    if (auto *v = dynamic_cast<ConfigOptionFloats*>(opt))  { fn(v->values); return true; }
    if (auto *v = dynamic_cast<ConfigOptionPercents*>(opt)){ fn(v->values); return true; }
    if (auto *v = dynamic_cast<ConfigOptionInts*>(opt))    { fn(v->values); return true; }
    if (auto *v = dynamic_cast<ConfigOptionBools*>(opt))   { fn(v->values); return true; }
    assert(false); // a new visual-only vector type: add it above
    return false;
}

} // namespace

void visual_only_resize_slots(DynamicPrintConfig &config, size_t n)
{
    for (const std::string &key : visual_only_option_keys()) {
        const ConfigOptionDef *def = print_config_def.get(key);
        // A key for the whole project (filament_glow_intensity) is not per slot.
        if (def == nullptr || def->default_value.get() == nullptr || !def->default_value->is_vector())
            continue;
        auto *opt = dynamic_cast<ConfigOptionVectorBase*>(config.option(key, true));
        if (opt == nullptr)
            continue;
        // New slots take the definition's default (the first element of the default vector), not a
        // copy of slot 1 as ConfigOptionVector::resize() would give them.
        const size_t old_size = opt->size();
        opt->resize(n, def->default_value.get());
        for (size_t i = old_size; i < n; ++i)
            opt->set_at(def->default_value.get(), i, 0);
    }
}

void visual_only_erase_slot(DynamicPrintConfig &config, size_t index)
{
    for (const std::string &key : visual_only_option_keys())
        visit_visual_only_vector(config.option(key), [index](auto &values) {
            if (index < values.size())
                values.erase(values.begin() + index);
        });
}

void visual_only_move_slot(DynamicPrintConfig &config, size_t from, size_t to)
{
    if (from == to)
        return;
    for (const std::string &key : visual_only_option_keys())
        visit_visual_only_vector(config.option(key), [from, to](auto &values) {
            if (from >= values.size() || to >= values.size())
                return;
            auto value = values[from];
            values.erase(values.begin() + from);
            values.insert(values.begin() + to, value);
        });
}

void strip_visual_only_options(DynamicPrintConfig &config)
{
    for (const std::string &key : visual_only_option_keys())
        config.erase(key);
}

DynamicPrintConfig visual_only_snapshot(const DynamicPrintConfig &config)
{
    DynamicPrintConfig snapshot;
    for (const std::string &key : visual_only_option_keys())
        if (const ConfigOption *opt = config.option(key))
            snapshot.set_key_value(key, opt->clone());
    return snapshot;
}

void visual_only_restore(DynamicPrintConfig &config, const DynamicPrintConfig &snapshot, size_t n)
{
    for (const std::string &key : visual_only_option_keys()) {
        if (const ConfigOption *opt = snapshot.option(key))
            config.set_key_value(key, opt->clone());
        else
            config.erase(key);
    }
    visual_only_resize_slots(config, n);
}

void reset_colour_split_where_colours_changed(DynamicPrintConfig &config, const std::vector<std::string> &old_multi_colors)
{
    const auto *multi = config.option<ConfigOptionStrings>("filament_multi_colors");
    auto       *split = config.option<ConfigOptionStrings>("filament_colour_split");
    if (multi == nullptr || split == nullptr)
        return;
    for (size_t i = 0; i < split->values.size() && i < multi->values.size(); ++i)
        if (i >= old_multi_colors.size() || old_multi_colors[i] != multi->values[i])
            split->values[i].clear();
}

DynamicPrintConfig DynamicPrintConfig::full_print_config()
{
	return DynamicPrintConfig((const PrintRegionConfig&)FullPrintConfig::defaults());
}

DynamicPrintConfig::DynamicPrintConfig(const StaticPrintConfig& rhs) : DynamicConfig(rhs, rhs.keys_ref())
{
}

DynamicPrintConfig* DynamicPrintConfig::new_from_defaults_keys(const std::vector<std::string> &keys)
{
    auto *out = new DynamicPrintConfig();
    out->apply_only(FullPrintConfig::defaults(), keys);
    return out;
}

double sequential_clearance_radius(const ConfigBase &cfg)
{
    const auto *radius     = cfg.option<ConfigOptionFloat>("extruder_clearance_radius");
    const auto *max_radius = cfg.option<ConfigOptionFloat>("extruder_clearance_max_radius");
    const auto *model      = cfg.option<ConfigOptionString>("printer_model");
    if (model != nullptr && model->value.compare(0, 9, "Bambu Lab") == 0 && max_radius != nullptr && max_radius->value > 0.)
        return max_radius->value;
    return radius != nullptr ? radius->value : 0.;
}

double min_object_distance(const ConfigBase &cfg)
{
    // Read through the base option + virtual getInt(): a DynamicConfig stores enums as
    // ConfigOptionEnumGeneric, where a typed downcast would be UB.
    const ConfigOption *opt_printer_technology = cfg.option("printer_technology");
    auto printer_technology = (opt_printer_technology != nullptr && opt_printer_technology->type() == coEnum) ?
        static_cast<PrinterTechnology>(opt_printer_technology->getInt()) : ptUnknown;

    double ret = 0.;

    if (printer_technology == ptSLA)
        ret = 6.;
    else {
        //BBS: duplicate_distance seam to be useless
        constexpr double duplicate_distance = 6.;
        auto ecr_opt = cfg.option<ConfigOptionFloat>("extruder_clearance_radius");
        const ConfigOption *co_opt = cfg.option("print_sequence");

        if (!ecr_opt || !co_opt || co_opt->type() != coEnum)
            ret = 0.;
        else {
            // min object distance is max(duplicate_distance, clearance_radius)
            const double clearance = sequential_clearance_radius(cfg);
            ret = ((static_cast<PrintSequence>(co_opt->getInt()) == PrintSequence::ByObject) && clearance > duplicate_distance) ?
                      clearance : duplicate_distance;
        }
    }

    return ret;
}

// What vase mode needs of every region. Its values are also taken out of what each nozzle's own process sets
// (nozzle_region_values), which would put normal walls and infill back on the parts printed with another nozzle size.
static void apply_vase_mode_region_values(DynamicPrintConfig &config)
{
    config.opt<ConfigOptionInt>("wall_loops", true)->value                = 1;
    config.opt<ConfigOptionBool>("alternate_extra_wall", true)->value     = false;
    config.opt<ConfigOptionInt>("top_shell_layers", true)->value          = 0;
    config.opt<ConfigOptionPercent>("sparse_infill_density", true)->value = 0;

    auto *per_nozzle = config.option<ConfigOptionStrings>("nozzle_region_values");
    if (per_nozzle == nullptr)
        return;
    for (std::string &entry : per_nozzle->values) { // lines of "key = value"
        std::istringstream lines(entry);
        std::string        kept;
        for (std::string line; std::getline(lines, line);) {
            const std::string key = line.substr(0, line.find(" = "));
            if (key == "wall_loops" || key == "alternate_extra_wall" || key == "top_shell_layers" || key == "sparse_infill_density")
                continue;
            kept += (kept.empty() ? "" : "\n") + line;
        }
        entry = std::move(kept);
    }
}

void DynamicPrintConfig::normalize_fdm(int used_filaments)
{
    if (this->has("extruder")) {
        int extruder = this->option("extruder")->getInt();
        this->erase("extruder");
        if (extruder != 0) {
            if (!this->has("sparse_infill_filament"))
                this->option("sparse_infill_filament", true)->setInt(extruder);
            if (!this->has("wall_filament"))
                this->option("wall_filament", true)->setInt(extruder);
            // Ultra: outer walls follow the assigned extruder unless specifically overridden
            if (!this->has("outer_wall_filament"))
                this->option("outer_wall_filament", true)->setInt(0);
            // Don't propagate the current extruder to support.
            // For non-soluble supports, the default "0" extruder means to use the active extruder,
            // for soluble supports one certainly does not want to set the extruder to non-soluble.
            // if (!this->has("support_filament"))
            //     this->option("support_filament", true)->setInt(extruder);
            // if (!this->has("support_interface_filament"))
            //     this->option("support_interface_filament", true)->setInt(extruder);
        }
    }

    // A process-only config (e.g. a flattened process preset loaded on its own) carries
    // wipe_tower_filament but no nozzle_diameter; only validate when both are present.
    if (this->has("wipe_tower_filament") && this->has("nozzle_diameter")) {
        // If invalid, replace with 0.
        int extruder      = this->opt<ConfigOptionInt>("wipe_tower_filament")->value;
        int num_extruders = this->opt<ConfigOptionFloats>("nozzle_diameter")->size();
        if (extruder < 0 || extruder > num_extruders)
            this->option("wipe_tower_filament")->setInt(0);
    }

    if (!this->has("solid_infill_filament") && this->has("sparse_infill_filament"))
        this->option("solid_infill_filament", true)->setInt(this->option("sparse_infill_filament")->getInt());

    if (this->has("spiral_mode") && this->opt<ConfigOptionBool>("spiral_mode", true)->value) {
        {
            // this should be actually done only on the spiral layers instead of all
            auto* opt = this->opt<ConfigOptionBools>("retract_when_changing_layer", true);
            opt->values.assign(opt->values.size(), false);  // set all values to false
            // Disable retract on layer change also for filament overrides.
            auto* opt_n = this->opt<ConfigOptionBoolsNullable>("filament_retract_when_changing_layer", true);
            opt_n->values.assign(opt_n->values.size(), false);  // Set all values to false.
        }
        apply_vase_mode_region_values(*this);
    }

    if (auto *opt_gcode_resolution = this->opt<ConfigOptionFloat>("resolution", false); opt_gcode_resolution)
        // Resolution will be above 1um.
        opt_gcode_resolution->value = std::max(opt_gcode_resolution->value, 0.001);

    // BBS
    ConfigOptionBool* ept_opt = this->option<ConfigOptionBool>("enable_prime_tower");
    if (used_filaments > 0 && ept_opt != nullptr) {
        ConfigOptionBool* islh_opt = this->option<ConfigOptionBool>("independent_support_layer_height", true);
        //ConfigOptionBool* alh_opt = this->option<ConfigOptionBool>("adaptive_layer_height");
        // Read enums via opt_enum() (virtual getInt()): this DynamicConfig may store them
        // as ConfigOptionEnumGeneric, where a typed downcast would be UB.
        const bool by_object = this->has("print_sequence") && this->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject;
        const bool is_smooth_timelapse = this->has("timelapse_type") && this->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlSmooth;
        if (!is_smooth_timelapse && (used_filaments == 1 || by_object)) {
            ept_opt->value = false;
        }

        if (ept_opt->value) {
            if (islh_opt)
                islh_opt->value = false;
            //if (alh_opt)
            //    alh_opt->value = false;
        }
        /* BBS: MusangKing - not sure if this is still valid, just comment it out cause "Independent support layer height" is re-opened.
        else {
            if (islh_opt)
                islh_opt->value = true;
        }
        */
    }
}

//BBS:divide normalize_fdm to 2 steps and call them one by one in Print::Apply
void DynamicPrintConfig::normalize_fdm_1()
{
    if (this->has("extruder")) {
        int extruder = this->option("extruder")->getInt();
        this->erase("extruder");
        if (extruder != 0) {
            if (!this->has("sparse_infill_filament"))
                this->option("sparse_infill_filament", true)->setInt(extruder);
            if (!this->has("wall_filament"))
                this->option("wall_filament", true)->setInt(extruder);
            // Ultra: outer walls follow the assigned extruder unless specifically overridden
            if (!this->has("outer_wall_filament"))
                this->option("outer_wall_filament", true)->setInt(0);
            // Don't propagate the current extruder to support.
            // For non-soluble supports, the default "0" extruder means to use the active extruder,
            // for soluble supports one certainly does not want to set the extruder to non-soluble.
            // if (!this->has("support_filament"))
            //     this->option("support_filament", true)->setInt(extruder);
            // if (!this->has("support_interface_filament"))
            //     this->option("support_interface_filament", true)->setInt(extruder);
        }
    }

    if (!this->has("solid_infill_filament") && this->has("sparse_infill_filament"))
        this->option("solid_infill_filament", true)->setInt(this->option("sparse_infill_filament")->getInt());

    if (this->has("spiral_mode") && this->opt<ConfigOptionBool>("spiral_mode", true)->value) {
        {
            // this should be actually done only on the spiral layers instead of all
            auto* opt = this->opt<ConfigOptionBools>("retract_when_changing_layer", true);
            opt->values.assign(opt->values.size(), false);  // set all values to false
            // Disable retract on layer change also for filament overrides.
            auto* opt_n = this->opt<ConfigOptionBoolsNullable>("filament_retract_when_changing_layer", true);
            opt_n->values.assign(opt_n->values.size(), false);  // Set all values to false.
        }
        apply_vase_mode_region_values(*this);
    }

    if (auto *opt_gcode_resolution = this->opt<ConfigOptionFloat>("resolution", false); opt_gcode_resolution)
        // Resolution will be above 1um.
        opt_gcode_resolution->value = std::max(opt_gcode_resolution->value, 0.001);

    return;
}

bool DynamicPrintConfig::keeps_object_prime_towers(const ConfigBase &config, int num_copies, int used_filaments)
{
    if (num_copies < 2 || used_filaments < 2)
        return false;
    const ConfigOption *per_object = config.option("prime_tower_per_object");
    if (per_object == nullptr || !per_object->getBool())
        return false;
    const ConfigOption *sequence = config.option("print_sequence");
    if (sequence == nullptr || PrintSequence(sequence->getInt()) != PrintSequence::ByObject)
        return false;
    // Both tower types build per-object towers: Type 1 (Bambu Lab) and, since PR 4, Type 2 (U1, Voron, Prusa MMU).
    const ConfigOption *spiral = config.option("spiral_mode");
    return spiral == nullptr || !spiral->getBool();
}

t_config_option_keys DynamicPrintConfig::normalize_fdm_2(int num_objects, int used_filaments)
{
    t_config_option_keys changed_keys;
    ConfigOptionBool* ept_opt = this->option<ConfigOptionBool>("enable_prime_tower");
    if (used_filaments > 0 && ept_opt != nullptr) {
        ConfigOptionBool* islh_opt = this->option<ConfigOptionBool>("independent_support_layer_height", true);
        //ConfigOptionBool* alh_opt = this->option<ConfigOptionBool>("adaptive_layer_height");
        // Read enums via opt_enum() (virtual getInt()): this DynamicConfig may store them
        // as ConfigOptionEnumGeneric, where a typed downcast would be UB.
        const bool by_object = this->has("print_sequence") && this->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject;
        const bool is_smooth_timelapse = this->has("timelapse_type") && this->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlSmooth;
        // Edge (consistent layer time PR 4): the single-filament time tower keeps the prime tower on, as smooth
        // timelapse does. Never switched on here (design D8): off stays off.
        // The same rule as Print::consistent_layer_time_tower() (review #1528 (c)): one filament, every tower layer (either tower type).
        const bool keeps_time_tower = consistent_layer_time_tower_possible(*this, size_t(std::max(0, used_filaments)));
        if (!is_smooth_timelapse && !keeps_time_tower && (used_filaments == 1 || (by_object && num_objects > 1 &&
                                                              !keeps_object_prime_towers(*this, num_objects, used_filaments)))) {
            if (ept_opt->value) {
                ept_opt->value = false;
                changed_keys.push_back("enable_prime_tower");
            }
            //ept_opt->value = false;
        }

        if (ept_opt->value) {
            if (islh_opt) {
                if (islh_opt->value) {
                    islh_opt->value = false;
                    changed_keys.push_back("independent_support_layer_height");
                }
                //islh_opt->value = false;
            }
            //if (alh_opt) {
            //    if (alh_opt->value) {
            //        alh_opt->value = false;
            //        changed_keys.push_back("adaptive_layer_height");
            //    }
            //    //alh_opt->value = false;
            //}
        }
        /* BBS：MusangKing - use "global->support->Independent support layer height" widget to replace previous assignment
        else {
            if (islh_opt) {
                if (!islh_opt->value) {
                    islh_opt->value = true;
                    changed_keys.push_back("independent_support_layer_height");
                }
                //islh_opt->value = true;
            }
        }
        */
    }

    return changed_keys;
}

void  handle_legacy_sla(DynamicPrintConfig &config)
{
    for (std::string corr : {"relative_correction", "material_correction"}) {
        if (config.has(corr)) {
            if (std::string corr_x = corr + "_x"; !config.has(corr_x)) {
                auto* opt = config.opt<ConfigOptionFloat>(corr_x, true);
                opt->value = config.opt<ConfigOptionFloats>(corr)->values[0];
            }

            if (std::string corr_y = corr + "_y"; !config.has(corr_y)) {
                auto* opt = config.opt<ConfigOptionFloat>(corr_y, true);
                opt->value = config.opt<ConfigOptionFloats>(corr)->values[0];
            }

            if (std::string corr_z = corr + "_z"; !config.has(corr_z)) {
                auto* opt = config.opt<ConfigOptionFloat>(corr_z, true);
                opt->value = config.opt<ConfigOptionFloats>(corr)->values[1];
            }
        }
    }
}

void DynamicPrintConfig::set_num_extruders(unsigned int num_extruders)
{
    const auto &defaults = FullPrintConfig::defaults();
    // A printer in the per-extruder-variant layout stores its retraction settings per (extruder, variant)
    // slot. Cutting those vectors to the extruder count kept extruder 1's variants and the first variants
    // of extruder 2 and lost the rest, so they are resized per extruder, all of its slots together.
    const std::vector<std::vector<size_t>> slots      = printer_extruder_variant_slots(*this);
    const size_t                           slot_count = slots.empty() ? 0 : this->option<ConfigOptionInts>("printer_extruder_id")->values.size();
    // Extruder e keeps its own slots; an added extruder takes extruder 1's, as resize() gives it
    // extruder 1's value.
    std::vector<size_t> kept;
    for (size_t e = 0; e < num_extruders && !slots.empty(); ++e)
        for (size_t slot : slots[e < slots.size() ? e : 0])
            kept.push_back(slot);
    auto keep_slots = [&kept](ConfigOptionVectorBase &opt) {
        std::unique_ptr<ConfigOption> all(opt.clone());
        opt.resize(kept.size());
        for (size_t i = 0; i < kept.size(); ++i)
            opt.set_at(all.get(), i, kept[i]);
    };

    for (const std::string &key : print_config_def.extruder_option_keys()) {
        if (key == "default_filament_profile")
            // Don't resize this field, as it is presented to the user at the "Dependencies" page of the Printer profile and we don't want to present
            // empty fields there, if not defined by the system profile.
            continue;
        auto *opt = this->option(key, false);
        assert(opt != nullptr);
        assert(opt->is_vector());
        if (opt == nullptr || !opt->is_vector())
            continue;
        auto *vec = static_cast<ConfigOptionVectorBase*>(opt);
        if (slot_count > 0 && is_printer_extruder_variant_option(key) && vec->size() == slot_count) {
            if (slots.size() != num_extruders)
                keep_slots(*vec);
            continue;
        }
        vec->resize(num_extruders, defaults.option(key));
    }

    if (slot_count > 0 && slots.size() != num_extruders) {
        // The layout follows the new extruder count.
        keep_slots(*this->option<ConfigOptionStrings>("printer_extruder_variant"));
        auto  *ids = this->option<ConfigOptionInts>("printer_extruder_id");
        ids->values.clear();
        for (size_t e = 0; e < num_extruders; ++e)
            ids->values.insert(ids->values.end(), slots[e < slots.size() ? e : 0].size(), int(e + 1));
        if (auto *list = this->option<ConfigOptionStrings>("extruder_variant_list"); list != nullptr && list->values.size() == slots.size())
            list->resize(num_extruders);
    }
}

// BBS
void DynamicPrintConfig::set_num_filaments(unsigned int num_filaments)
{
    const auto& defaults = FullPrintConfig::defaults();
    for (const std::string& key : print_config_def.filament_option_keys()) {
        if (key == "default_filament_profile")
            // Don't resize this field, as it is presented to the user at the "Dependencies" page of the Printer profile and we don't want to present
            // empty fields there, if not defined by the system profile.
            continue;
        auto* opt = this->option(key, false);
        assert(opt != nullptr);
        assert(opt->is_vector());
        if (opt != nullptr && opt->is_vector())
            static_cast<ConfigOptionVectorBase*>(opt)->resize(num_filaments, defaults.option(key));
    }
}

//BBS: pass map to recording all invalid valies
std::map<std::string, std::string> DynamicPrintConfig::validate(bool under_cli)
{
    // Full print config is initialized from the defaults.
    const ConfigOption *opt = this->option("printer_technology", false);
    auto printer_technology = (opt == nullptr) ? ptFFF : static_cast<PrinterTechnology>(dynamic_cast<const ConfigOptionEnumGeneric*>(opt)->value);
    switch (printer_technology) {
    case ptFFF:
    {
        FullPrintConfig fpc;
        fpc.apply(*this, true);
        // Verify this print options through the FullPrintConfig.
        return Slic3r::validate(fpc, under_cli);
    }
    default:
        //FIXME no validation on SLA data?
        return std::map<std::string, std::string>();
    }
}

std::string DynamicPrintConfig::filament_string_at(const std::string &opt_key, int id, const std::string &fallback) const
{
    const auto *opt = dynamic_cast<const ConfigOptionStrings *>(this->option(opt_key));
    if (opt == nullptr || opt->values.empty())
        return fallback;
    return opt->get_at(id < 0 ? 0 : size_t(id));
}

std::string DynamicPrintConfig::get_filament_type(std::string &displayed_filament_type, int id)
{
    auto* filament_id = dynamic_cast<const ConfigOptionStrings*>(this->option("filament_ids"));
    // A project that leaves filament_ids out (get_at() would read past the empty list).
    if (filament_id && filament_id->values.empty())
        filament_id = nullptr;
    auto* filament_type = dynamic_cast<const ConfigOptionStrings*>(this->option("filament_type"));
    auto* filament_is_support = dynamic_cast<const ConfigOptionBools*>(this->option("filament_is_support"));

    if (!filament_type)
        return "";

    if (!filament_is_support) {
        if (filament_type) {
            displayed_filament_type = filament_type->get_at(id);
            return filament_type->get_at(id);
        }
        else {
            displayed_filament_type = "";
            return "";
        }
    }
    else {
        bool is_support = filament_is_support ? filament_is_support->get_at(id) : false;
        if (is_support) {
            if (filament_id) {
                if (filament_id->get_at(id) == "GFS00") {
                    displayed_filament_type = "Sup.PLA";
                    return "PLA-S";
                }
                else if (filament_id->get_at(id) == "GFS01") {
                    displayed_filament_type = "Sup.PA";
                    return "PA-S";
                }
                else {
                    if (filament_type->get_at(id) == "PLA") {
                        displayed_filament_type = "Sup.PLA";
                        return "PLA-S";
                    }
                    else if (filament_type->get_at(id) == "PA") {
                        displayed_filament_type = "Sup.PA";
                        return "PA-S";
                    }
                    else {
                        displayed_filament_type = filament_type->get_at(id);
                        return filament_type->get_at(id);
                    }
                }
            }
            else {
                if (filament_type->get_at(id) == "PLA") {
                    displayed_filament_type = "Sup.PLA";
                    return "PLA-S";
                } else if (filament_type->get_at(id) == "PA") {
                    displayed_filament_type = "Sup.PA";
                    return "PA-S";
                } else {
                    displayed_filament_type = filament_type->get_at(id);
                    return filament_type->get_at(id);
                }
            }
        }
        else {
            displayed_filament_type = filament_type->get_at(id);
            return filament_type->get_at(id);
        }
    }
    return "PLA";
}

bool DynamicPrintConfig::is_custom_defined()
{
    auto* is_custom_defined = dynamic_cast<const ConfigOptionStrings*>(this->option("is_custom_defined"));
    if (!is_custom_defined || is_custom_defined->empty())
        return false;
    if (is_custom_defined->get_at(0) == "1")
        return true;
    return false;
}

//BBS: pass map to recording all invalid valies
//FIXME localize this function.
std::map<std::string, std::string> validate(const FullPrintConfig &cfg, bool under_cli)
{
    std::map<std::string, std::string> error_message;
    // --layer-height
    if (cfg.get_abs_value("layer_height") <= 0) {
        error_message.emplace("layer_height", L("invalid value ") + std::to_string(cfg.get_abs_value("layer_height")));
    }
    else if (fabs(fmod(cfg.get_abs_value("layer_height"), SCALING_FACTOR)) > 1e-4) {
        error_message.emplace("layer_height", L("invalid value ") + std::to_string(cfg.get_abs_value("layer_height")));
    }

    // --first-layer-height
    if (cfg.initial_layer_print_height.value <= 0) {
        error_message.emplace("initial_layer_print_height", L("invalid value ") + std::to_string(cfg.initial_layer_print_height.value));
    }

    // --filament-diameter
    for (double fd : cfg.filament_diameter.values)
        if (fd < 1) {
            error_message.emplace("filament_diameter", L("invalid value ") + cfg.filament_diameter.serialize());
            break;
        }

    // --nozzle-diameter
    for (double nd : cfg.nozzle_diameter.values)
        if (nd < 0.005) {
            error_message.emplace("nozzle_diameter", L("invalid value ") + cfg.nozzle_diameter.serialize());
            break;
        }

    // --perimeters
    if (cfg.wall_loops.value < 0) {
        error_message.emplace("wall_loops", L("invalid value ") + std::to_string(cfg.wall_loops.value));
    }

    // --solid-layers
    if (cfg.top_shell_layers < 0) {
        error_message.emplace("top_shell_layers", L("invalid value ") + std::to_string(cfg.top_shell_layers));
    }
    if (cfg.bottom_shell_layers < 0) {
        error_message.emplace("bottom_shell_layers", L("invalid value ") + std::to_string(cfg.bottom_shell_layers));
    }

    if (cfg.use_firmware_retraction.value &&
        cfg.gcode_flavor.value != gcfKlipper &&
        cfg.gcode_flavor.value != gcfSmoothie &&
        cfg.gcode_flavor.value != gcfRepRapSprinter &&
        cfg.gcode_flavor.value != gcfRepRapFirmware &&
        cfg.gcode_flavor.value != gcfMarlinLegacy &&
        cfg.gcode_flavor.value != gcfMarlinFirmware &&
        cfg.gcode_flavor.value != gcfMachinekit &&
        cfg.gcode_flavor.value != gcfRepetier)
        error_message.emplace("use_firmware_retraction","--use-firmware-retraction is only supported by Klipper, Marlin, Smoothie, RepRapFirmware, Repetier and Machinekit firmware");

    // Orca #17302: firmware retraction plus wipe is safe. The whole retraction is a single G10
    // before the wipe, and the wipe moves no filament, so G11 restores what G10 retracted.
    // The old check (and the #13812 100%-before-wipe exception) made the CLI refuse to slice
    // and 3MF loading report invalid values for a combination the printer tab now keeps.

    // --gcode-flavor
    if (! print_config_def.get("gcode_flavor")->has_enum_value(cfg.gcode_flavor.serialize())) {
        error_message.emplace("gcode_flavor", L("invalid value ") + cfg.gcode_flavor.serialize());
    }

    // --fill-pattern
    if (! print_config_def.get("sparse_infill_pattern")->has_enum_value(cfg.sparse_infill_pattern.serialize())) {
        error_message.emplace("sparse_infill_pattern", L("invalid value ") + cfg.sparse_infill_pattern.serialize());
    }

    // --top-fill-pattern
    if (! print_config_def.get("top_surface_pattern")->has_enum_value(cfg.top_surface_pattern.serialize())) {
        error_message.emplace("top_surface_pattern", L("invalid value ") + cfg.top_surface_pattern.serialize());
    }

    // --undertop-fill-pattern
    if (!print_config_def.get("undertop_surface_pattern")->has_enum_value(cfg.undertop_surface_pattern.serialize())) {
        error_message.emplace("undertop_surface_pattern", L("invalid value ") + cfg.undertop_surface_pattern.serialize());
    }

    // --bottom-fill-pattern
    if (! print_config_def.get("bottom_surface_pattern")->has_enum_value(cfg.bottom_surface_pattern.serialize())) {
        error_message.emplace("bottom_surface_pattern", L("invalid value ") + cfg.bottom_surface_pattern.serialize());
    }

    if (! print_config_def.get("bridge_pattern")->has_enum_value(cfg.bridge_pattern.serialize())) {
        error_message.emplace("bridge_pattern", L("invalid value ") + cfg.bridge_pattern.serialize());
    }
    if (! print_config_def.get("cantilever_bridge_pattern")->has_enum_value(cfg.cantilever_bridge_pattern.serialize())) {
        error_message.emplace("cantilever_bridge_pattern", L("invalid value ") + cfg.cantilever_bridge_pattern.serialize());
    }

    // --soild-fill-pattern
    if (!print_config_def.get("internal_solid_infill_pattern")->has_enum_value(cfg.internal_solid_infill_pattern.serialize())) {
        error_message.emplace("internal_solid_infill_pattern", L("invalid value ") + cfg.internal_solid_infill_pattern.serialize());
    }

    if (! print_config_def.get("ironing_pattern")->has_enum_value(cfg.ironing_pattern.serialize())) {
        error_message.emplace("ironing_pattern", L("invalid value ") + cfg.ironing_pattern.serialize());
    }
    if (! print_config_def.get("support_ironing_pattern")->has_enum_value(cfg.support_ironing_pattern.serialize())) {
        error_message.emplace("support_ironing_pattern", L("invalid value ") + cfg.support_ironing_pattern.serialize());
    }
    if (! print_config_def.get("stabilizer_infill_pattern")->has_enum_value(cfg.stabilizer_infill_pattern.serialize())) {
        error_message.emplace("stabilizer_infill_pattern", L("invalid value ") + cfg.stabilizer_infill_pattern.serialize());
    }

    // --skirt-height
    if (cfg.skirt_height < 0) {
        error_message.emplace("skirt_height", L("invalid value ") + std::to_string(cfg.skirt_height));
    }

    // --bridge-flow-ratio
    if (cfg.bridge_flow <= 0) {
        error_message.emplace("bridge_flow", L("invalid value ") + std::to_string(cfg.bridge_flow));
    }
    
    // --internal-bridge-flow-ratio
    if (cfg.internal_bridge_flow <= 0) {
        error_message.emplace("internal_bridge_flow", L("invalid value ") + std::to_string(cfg.internal_bridge_flow));
    }

    // extruder clearance
    if (cfg.extruder_clearance_radius <= 0) {
        error_message.emplace("extruder_clearance_radius", L("invalid value ") + std::to_string(cfg.extruder_clearance_radius));
    }
    // Bambu Studio's check of its (only) clearance radius.
    if (cfg.extruder_clearance_max_radius <= 0) {
        error_message.emplace("extruder_clearance_max_radius", L("invalid value ") + std::to_string(cfg.extruder_clearance_max_radius));
    }
    if (cfg.extruder_clearance_height_to_rod <= 0) {
        error_message.emplace("extruder_clearance_height_to_rod", L("invalid value ") + std::to_string(cfg.extruder_clearance_height_to_rod));
    }
    if (cfg.extruder_clearance_height_to_lid <= 0) {
        error_message.emplace("extruder_clearance_height_to_lid", L("invalid value ") + std::to_string(cfg.extruder_clearance_height_to_lid));
    }
    if (cfg.nozzle_height <= 0)
        error_message.emplace("nozzle_height", L("invalid value ") + std::to_string(cfg.nozzle_height));

    // --extrusion-multiplier
    for (double em : cfg.filament_flow_ratio.values)
        if (em <= 0) {
            error_message.emplace("filament_flow_ratio", L("invalid value ") + cfg.filament_flow_ratio.serialize());
            break;
        }

    // --spiral-vase
    //for non-cli case, we will popup dialog for spiral mode correction
    if (cfg.spiral_mode && under_cli) {
        // Note that we might want to have more than one perimeter on the bottom
        // solid layers.
        if (cfg.wall_loops != 1) {
            error_message.emplace("wall_loops", L("Invalid value when spiral vase mode is enabled: ") + std::to_string(cfg.wall_loops));
            //return "Can't make more than one perimeter when spiral vase mode is enabled";
            //return "Can't make less than one perimeter when spiral vase mode is enabled";
        }

        if (cfg.sparse_infill_density > 0) {
            error_message.emplace("sparse_infill_density", L("Invalid value when spiral vase mode is enabled: ") + std::to_string(cfg.sparse_infill_density));
            //return "Spiral vase mode can only print hollow objects, so you need to set Fill density to 0";
        }

        if (cfg.top_shell_layers > 0) {
            error_message.emplace("top_shell_layers", L("Invalid value when spiral vase mode is enabled: ") + std::to_string(cfg.top_shell_layers));
            //return "Spiral vase mode is not compatible with top solid layers";
        }

        if (cfg.enable_support ) {
            error_message.emplace("enable_support", L("Invalid value when spiral vase mode is enabled: ") + std::to_string(cfg.enable_support));
            //return "Spiral vase mode is not compatible with support";
        }
        if (cfg.enforce_support_layers > 0) {
            error_message.emplace("enforce_support_layers", L("Invalid value when spiral vase mode is enabled: ") + std::to_string(cfg.enforce_support_layers));
            //return "Spiral vase mode is not compatible with support";
        }
    }

    // extrusion widths
    {
        double max_nozzle_diameter = 0.;
        double min_nozzle_diameter = std::numeric_limits<double>::max();
        for (double dmr : cfg.nozzle_diameter.values)
        {
            max_nozzle_diameter = std::max(max_nozzle_diameter, dmr);
            min_nozzle_diameter = std::min(min_nozzle_diameter, dmr);
        }
        const char *widths[] = {
            "outer_wall_line_width",
            "inner_wall_line_width",
            "sparse_infill_line_width",
            "internal_solid_infill_line_width",
            "bridge_line_width",
            "top_surface_line_width",
            "support_line_width",
            "initial_layer_line_width",
            "skin_infill_line_width",
            "skeleton_infill_line_width"};
        for (size_t i = 0; i < sizeof(widths) / sizeof(widths[i]); ++ i) {
            std::string key(widths[i]);
            // Edge: a percentage bridge width is a share of the nozzle that prints it, so measure it
            // against the smallest nozzle it is compared with (upstream used the largest, which
            // refuses 100% on a machine with mixed nozzle sizes).
            double abs_width = cfg.get_abs_value(key, key == "bridge_line_width" ? min_nozzle_diameter : max_nozzle_diameter);
            double allowed_max = (key == "bridge_line_width") ? min_nozzle_diameter : MAX_LINE_WIDTH_MULTIPLIER * max_nozzle_diameter;
            if (abs_width > allowed_max) {
                if (key == "bridge_line_width")
                    error_message.emplace(key, L("Bridge line width must not exceed nozzle diameter: ") + std::to_string(abs_width));
                else
                    error_message.emplace(key, L("too large line width ") + std::to_string(abs_width));
                //return std::string("Too Large line width: ") + key;
            }
        }
    }

    // Out of range validation of numeric values.
    for (const std::string &opt_key : cfg.keys()) {
        const ConfigOption      *opt    = cfg.optptr(opt_key);
        assert(opt != nullptr);
        const ConfigOptionDef   *optdef = print_config_def.get(opt_key);
        assert(optdef != nullptr);
        bool out_of_range = false;
        switch (opt->type()) {
        case coFloat:
        case coPercent:
        case coFloatOrPercent:
        {
            auto *fopt = static_cast<const ConfigOptionFloat*>(opt);
            out_of_range = !optdef->is_value_valid(fopt->value);
            break;
        }
        case coFloats:
        case coPercents:
            for (double v : static_cast<const ConfigOptionVector<double>*>(opt)->values)
                if (!optdef->is_value_valid(v)) {
                    out_of_range = true;
                    break;
                }
            break;
        case coInt:
        {
            auto *iopt = static_cast<const ConfigOptionInt*>(opt);
            out_of_range = !optdef->is_value_valid(iopt->value);
            break;
        }
        case coInts:
            for (int v : static_cast<const ConfigOptionVector<int>*>(opt)->values)
                if (!optdef->is_value_valid(v)) {
                    out_of_range = true;
                    break;
                }
            break;
        default:;
        }
        if (out_of_range) {
            if (error_message.find(opt_key) == error_message.end())
                error_message.emplace(opt_key, opt->serialize() + L(" not in range ") +"[" + std::to_string(optdef->min) + "," + std::to_string(optdef->max) + "]");
            //return std::string("Value out of range: " + opt_key);
        }
    }

    // The configuration is valid.
    return error_message;
}

// Declare and initialize static caches of StaticPrintConfig derived classes.
#define PRINT_CONFIG_CACHE_ELEMENT_DEFINITION(r, data, CLASS_NAME) StaticPrintConfig::StaticCache<class Slic3r::CLASS_NAME> BOOST_PP_CAT(CLASS_NAME::s_cache_, CLASS_NAME);
#define PRINT_CONFIG_CACHE_ELEMENT_INITIALIZATION(r, data, CLASS_NAME) Slic3r::CLASS_NAME::initialize_cache();
#define PRINT_CONFIG_CACHE_INITIALIZE(CLASSES_SEQ) \
    BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CACHE_ELEMENT_DEFINITION, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_SEQ)) \
    int print_config_static_initializer() { \
        /* A volatile store here keeps the compiler from optimizing out this function. It used to be a */ \
        /* BOOST_LOG_TRIVIAL(trace) line, which runs before any log level is set and so printed to    */ \
        /* standard output on every start, ahead of --info / --export-settings - output.               */ \
        static volatile int print_config_static_touched = 0; \
        print_config_static_touched = 1; \
        BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_CACHE_ELEMENT_INITIALIZATION, _, BOOST_PP_TUPLE_TO_SEQ(CLASSES_SEQ)) \
        return 1; \
    }
PRINT_CONFIG_CACHE_INITIALIZE((
    PrintObjectOverflowConfig, PrintObjectConfig, PrintRegionOverflowConfig, PrintRegionConfig, MachineEnvelopeConfig, GCodeConfig, PrintTowerConfig, PrintIdleFloorConfig, PrintAuxFanConfig, PrintConfig, FullPrintConfig,
    SLAMaterialConfig, SLAPrintConfig, SLAPrintObjectConfig, SLAPrinterConfig, SLAFullPrintConfig))
static int print_config_static_initialized = print_config_static_initializer();

// The same set() calls ConfigBase::apply_only() makes, without looking every key up by name. Out of line so the
// option list is expanded for this once, not in every file that includes PrintConfig.hpp.
#define PRINT_CONFIG_APPLY_TO_DEFINITION(r, data, CLASS_NAME) \
    bool CLASS_NAME::apply_to(ConfigBase &target) const \
    { \
        auto *dst = dynamic_cast<CLASS_NAME*>(&target); \
        if (dst == nullptr) \
            return false; \
        this->apply_members_to(*dst); \
        return true; \
    } \
    void CLASS_NAME::apply_members_to(CLASS_NAME &dst) const \
    { \
        visit_option_pairs(dst, *this, [](const char*, ConfigOption &a, const ConfigOption &b) { a.set(&b); return true; }); \
    }
BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_APPLY_TO_DEFINITION, _, (PrintObjectOverflowConfig)(PrintRegionOverflowConfig)(MachineEnvelopeConfig)(GCodeConfig)(PrintTowerConfig)(PrintIdleFloorConfig)(PrintAuxFanConfig)
    (SLAMaterialConfig)(SLAPrintConfig)(SLAPrintObjectConfig)(SLAPrinterConfig))
#undef PRINT_CONFIG_APPLY_TO_DEFINITION

// The own options of the derived configs: the rest of their apply_members_to() and operator<.
#define PRINT_CONFIG_DERIVED_OWN_DEFINITION(r, data, CLASS_NAME) \
    void CLASS_NAME::apply_own_members_to(CLASS_NAME &dst) const \
    { \
        dst.for_each_option_pair(*this, [](const char*, const ConfigOption &a, const ConfigOption &b) { \
            const_cast<ConfigOption&>(a).set(&b); return true; }); \
    } \
    bool CLASS_NAME::own_options_less(const CLASS_NAME &rhs) const \
    { \
        int c = 0; \
        this->for_each_option_pair(rhs, [&c](const char*, const auto &a, const auto &b) { if (a < b) c = -1; else if (! (a == b)) c = 1; return c == 0; }); \
        return c < 0; \
    }
BOOST_PP_SEQ_FOR_EACH(PRINT_CONFIG_DERIVED_OWN_DEFINITION, _, (PrintObjectConfig)(PrintRegionConfig)(PrintConfig)(FullPrintConfig)(SLAFullPrintConfig))
#undef PRINT_CONFIG_DERIVED_OWN_DEFINITION

//BBS: remove unused command currently
CLIActionsConfigDef::CLIActionsConfigDef()
{
    ConfigOptionDef* def;

    // Actions:
    /*def = this->add("export_obj", coBool);
    def->label = L("Export OBJ");
    def->tooltip = L("Export the model(s) as OBJ.");
    def->set_default_value(new ConfigOptionBool(false));*/

/*
    def = this->add("export_svg", coBool);
    def->label = L("Export SVG");
    def->tooltip = L("Slice the model and export solid slices as SVG.");
    def->set_default_value(new ConfigOptionBool(false));
*/

    /*def = this->add("export_sla", coBool);
    def->label = L("Export SLA");
    def->tooltip = L("Slice the model and export SLA printing layers as PNG.");
    def->cli = "export-sla|sla";
    def->set_default_value(new ConfigOptionBool(false));*/

    def = this->add("export_3mf", coString);
    def->label = L("Export 3MF");
    def->tooltip = L("Export project as 3MF.");
    def->cli_params = "filename.3mf";
    def->set_default_value(new ConfigOptionString("output.3mf"));

    def = this->add("export_slicedata", coString);
    def->label = L("Export slicing data");
    def->tooltip = L("Export slicing data to a folder.");
    def->cli_params = "slicing_data_directory";
    def->set_default_value(new ConfigOptionString("cached_data"));

    def = this->add("load_slicedata", coStrings);
    def->label = L("Load slicing data");
    def->tooltip = L("Load cached slicing data from directory.");
    def->cli_params = "slicing_data_directory";
    def->set_default_value(new ConfigOptionString("cached_data"));

    /*def = this->add("export_amf", coBool);
    def->label = L("Export AMF");
    def->tooltip = L("Export the model(s) as AMF.");
    def->set_default_value(new ConfigOptionBool(false));*/

    def = this->add("export_stl", coBool);
    def->label = L("Export STL");
    def->tooltip = L("Export the objects as single STL.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("export_stls", coString);
    def->label = L("Export multiple STLs");
    def->tooltip = L("Export the objects as multiple STLs to directory.");
    def->set_default_value(new ConfigOptionString("stl_path"));

    def = this->add("export_step", coString);
    def->label = L("Export STEP");
    def->tooltip = L("Export all objects as one STEP file of solids (parts imported from STEP keep their exact geometry).");
    def->cli_params = "filename.step";
    def->set_default_value(new ConfigOptionString("output.step"));

    /*def = this->add("export_gcode", coBool);
    def->label = L("Export G-code");
    def->tooltip = L("Slice the model and export toolpaths as G-code.");
    def->cli = "export-gcode|gcode|g";
    def->set_default_value(new ConfigOptionBool(false));*/

    /*def = this->add("gcodeviewer", coBool);
    // BBS: remove _L()
    def->label = L("G-code viewer");
    def->tooltip = L("Visualize an already sliced and saved G-code.");
    def->cli = "gcodeviewer";
    def->set_default_value(new ConfigOptionBool(false));*/

    def = this->add("slice", coInt);
    def->label = L("Slice");
    def->tooltip = L("Slice the plates: 0-all plates, i-plate i, others-invalid");
    def->cli = "slice";
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("help", coBool);
    def->label = L("Help");
    def->tooltip = L("Show command help.");
    def->cli = "help|h";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("uptodate", coBool);
    def->label = L("UpToDate");
    def->tooltip = L("Update the configs values of 3mf to latest.");
    def->cli = "uptodate";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("load_defaultfila", coBool);
    def->label = L("Load default filaments");
    def->tooltip = L("Load first filament as default for those not loaded.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("min_save", coBool);
    def->label = L("Minimum save");
    def->tooltip = L("export 3mf with minimum size.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("export_bambu_3mf", coBool);
    def->label = L("Export Bambu 3MF");
    def->tooltip = L("Write the project given to --export-3mf in Bambu Studio's format (like File > Export > Export Bambu 3MF): "
                     "settings Bambu Studio does not have are left out, the others are converted to Bambu Studio's names and types.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("mtcpp", coInt);
    def->label = L("mtcpp");
    def->tooltip = L("max triangle count per plate for slicing.");
    def->cli = "mtcpp";
    def->cli_params = "count";
    def->set_default_value(new ConfigOptionInt(1000000));

    def = this->add("mstpp", coInt);
    def->label = L("mstpp");
    def->tooltip = L("max slicing time per plate in seconds.");
    def->cli = "mstpp";
    def->cli_params = "time";
    def->set_default_value(new ConfigOptionInt(300));

    // must define new params here, otherwise comamnd param check will fail
    def = this->add("no_check", coBool);
    def->label = L("No check");
    def->tooltip = L("Do not run any validity checks, such as G-code path conflicts check.");
    def->set_default_value(new ConfigOptionBool(false));

    // --strict turns the non-critical slicing warnings the CLI otherwise only logs into a
    // failed run, and records strict_mode in result.json so consumers can tell the modes apart.
    def = this->add("strict", coBool);
    def->label = L("Strict mode");
    def->tooltip = L("Exit non-zero when slicing raises a non-critical warning that is "
                     "otherwise only logged, such as a model that needs support while "
                     "support is disabled. Use this in CI or scripted pipelines that should "
                     "never ship a subtly broken slice. Each such warning is also listed "
                     "with a stable class in the `warnings` array of result.json, and in the "
                     "--progress-json result echo. Cannot be combined with --no-check, which "
                     "skips the support check.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("normative_check", coBool);
    def->label = L("Normative check");
    def->tooltip = L("Check the normative items.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(true));

    /*def = this->add("help_fff", coBool);
    def->label = L("Help (FFF options)");
    def->tooltip = L("Show the full list of print/G-code configuration options.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("help_sla", coBool);
    def->label = L("Help (SLA options)");
    def->tooltip = L("Show the full list of SLA print configuration options.");
    def->set_default_value(new ConfigOptionBool(false));*/

    def = this->add("info", coBool);
    def->label = L("Output Model Info");
    def->tooltip = L("Output the model's information.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("inspect_mesh", coBool);
    def->label = L("Inspect mesh (JSON to stdout)");
    def->tooltip = L("Print a JSON summary of each loaded object to stdout, then exit: its bounding boxes and the "
                     "convex hull faces it can be laid on, with their normals, areas and centers. These are the faces "
                     "the --ground-* options choose from. Machine-readable alternative to --info.");
    def->set_default_value(new ConfigOptionBool(false));

    // --inspect-paint dumps the per-facet enforcer/blocker/extruder/fuzzy
    // paint state stored on the loaded model (supports, seam, MMU color,
    // fuzzy-skin) as JSON. Read-only; lets CI / scripted / AI tooling
    // reason about existing paint on a .3mf without loading the GUI.
    def = this->add("inspect_paint", coBool);
    def->label = L("Inspect paint (JSON to stdout)");
    def->tooltip = L("Print a structured JSON summary of every painted layer "
                     "(supports, seam, MMU color, fuzzy-skin) already stored on "
                     "the loaded model — per-state facet count, surface area, "
                     "and mesh-local bounding box — then exit. Machine-readable "
                     "alternative to opening the paint gizmos in the GUI.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("export_settings", coString);
    def->label = L("Export Settings");
    def->tooltip = L("This exports settings to a file. Use - to write them to stdout.");
    def->cli_params = "settings.json";
    def->set_default_value(new ConfigOptionString("output.json"));

    def = this->add("export_gcode", coString);
    def->label = L("Export G-code");
    def->tooltip = L("Name of the G-code file to write for each sliced plate (use with --slice). With --outputdir "
                     "a relative name is placed in that directory; an absolute name is used as given. "
                     "The token {plate} stands for the plate number; without it, slicing several plates adds _<plate> "
                     "before the extension. The default is plate_<N>.gcode in --outputdir.");
    def->cli_params = "filename.gcode";
    def->set_default_value(new ConfigOptionString());

    def = this->add("validate", coBool);
    def->label = L("Validate only");
    def->tooltip = L("Load the input, check that the presets are compatible and run the same checks as before slicing "
                     "(objects inside the volume, filaments and bed, collisions, spiral vase and so on), then exit "
                     "without slicing. The exit codes are the ones slicing would have returned (-5, -16, -17, -50 to -65 "
                     "and so on); 0 means the plates would have been sliced. --slice N picks one plate. "
                     "Cannot be combined with actions that write files.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("list_presets", coBool);
    def->label = L("List presets (JSON to stdout)");
    def->tooltip = L("Print the system presets and the user presets of --datadir as JSON, grouped into machine, process and "
                     "filament, each with its vendor, source, inherited preset and compatibility, then exit. "
                     "With --printer-preset <name> only that printer and the process and filament presets compatible with it "
                     "are listed (those of the printer's vendor and of the shared filament library).");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("list_exit_codes", coBool);
    def->label = L("List exit codes");
    def->tooltip = L("Print every exit code the command line can return, with its name and meaning, then exit. "
                     "A table, or JSON with --quiet.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("pipe", coString);
    def->label = L("Send progress to pipe");
    def->tooltip = L("Send progress to pipe.");
    def->cli_params = "pipename";
    def->set_default_value(new ConfigOptionString());
}

//BBS: remove unused command currently
CLITransformConfigDef::CLITransformConfigDef()
{
    ConfigOptionDef* def;

    // Transform options:
    /*def = this->add("align_xy", coPoint);
    def->label = L("Align XY");
    def->tooltip = L("Align the model to the given point.");
    def->set_default_value(new ConfigOptionPoint(Vec2d(100,100)));

    def = this->add("cut", coFloat);
    def->label = L("Cut");
    def->tooltip = L("Cut model at the given Z.");
    def->set_default_value(new ConfigOptionFloat(0));*/

/*
    def = this->add("cut_grid", coFloat);
    def->label = L("Cut");
    def->tooltip = L("Cut model in the XY plane into tiles of the specified max size.");
    def->set_default_value(new ConfigOptionPoint());

    def = this->add("cut_x", coFloat);
    def->label = L("Cut");
    def->tooltip = L("Cut model at the given X.");
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("cut_y", coFloat);
    def->label = L("Cut");
    def->tooltip = L("Cut model at the given Y.");
    def->set_default_value(new ConfigOptionFloat(0));
*/

    /*def = this->add("center", coPoint);
    def->label = L("Center");
    def->tooltip = L("Center the print around the given center.");
    def->set_default_value(new ConfigOptionPoint(Vec2d(100,100)));*/

    def = this->add("arrange", coInt);
    def->label = L("Arrange Options");
    def->tooltip = L("Arrange options: 0-disable, 1-enable, others-auto");
    def->cli_params = "option";
    //def->cli = "arrange|a";
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("repetitions", coInt);
    def->label = L("Repetition count");
    def->tooltip = L("Repetition count of the whole model.");
    def->cli_params = "count";
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("ensure_on_bed", coBool);
    def->label = L("Ensure on bed");
    def->tooltip = L("Lift the object above the bed when it is partially below. Disabled by default.");
    def->set_default_value(new ConfigOptionBool(false));

    /*def = this->add("copy", coInt);
    def->label = L("Copy");
    def->tooltip =L("Duplicate copies of model.");
    def->min = 1;
    def->set_default_value(new ConfigOptionInt(1));*/

    /*def = this->add("duplicate_grid", coPoint);
    def->label = L("Duplicate by grid");
    def->tooltip = L("Multiply copies by creating a grid.");*/

    def = this->add("assemble", coBool);
    def->label = L("Assemble");
    def->tooltip = L("Arrange the supplied models in a plate and merge them in a single model in order to perform actions once.");
    //def->cli = "merge|m";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("convert_unit", coBool);
    def->label = L("Convert Unit");
    def->tooltip = L("Convert the units of model.");
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer: the GUI's "Bake fins..." from the command line (tests/design_brim_upgrades.md BF-3).
    def = this->add("bake_fins", coString);
    def->label = "Bake fins";
    def->tooltip = "Bake the support fins, fin walls and brim fins of every object that has them on into the model, as a part "
                   "of the object (wide tines and webs), and switch the live settings off. Only `part` is supported.";
    def->cli_params = "part";
    def->set_default_value(new ConfigOptionString("part"));

    // EdgeSlicer: "Apply Inset" of the Inset tool (tests/design_painted_inset.md, section 8).
    def = this->add("apply_insets", coBool);
    def->label = "Apply insets";
    def->tooltip = "Cut the painted insets of every object into its mesh, so an export has them too.";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("orient", coInt);
    def->label = L("Orient Options");
    def->tooltip = L("Orient options: 0-disable, 1-enable, others-auto");
    //def->cli = "orient|o";
    def->set_default_value(new ConfigOptionInt(0));

    /*def = this->add("repair", coBool);
    def->label = L("Repair");
    def->tooltip = L("Repair the model's meshes if it is non-manifold mesh.");
    def->set_default_value(new ConfigOptionBool(false));*/

    def = this->add("rotate", coFloat);
    def->label = L("Rotate");
    def->tooltip = L("Rotation angle around the Z axis in degrees.");
    def->sidetext = "°";	// degrees, don't need translation
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("rotate_x", coFloat);
    def->label = L("Rotate around X");
    def->tooltip = L("Rotation angle around the X axis in degrees.");
    def->sidetext = "°";	// degrees, don't need translation
    def->set_default_value(new ConfigOptionFloat(0));

    def = this->add("rotate_y", coFloat);
    def->label = L("Rotate around Y");
    def->tooltip = L("Rotation angle around the Y axis in degrees.");
    def->sidetext = "°";	// degrees, don't need translation
    def->set_default_value(new ConfigOptionFloat(0));

    // The --ground-* options choose from the faces the "Lay on Face" gizmo offers. Like the other
    // transforms they run in command-line order, so they see the rotations given before them.
    def = this->add("ground_largest_face", coBool);
    def->label = L("Ground largest face");
    def->tooltip = L("Lay each object on the largest face of its convex hull and drop it onto the bed. Of equally large "
                     "faces, the one already facing down is kept. Objects without a face large enough to rest on are left "
                     "as they are. Transforms run in command-line order, so rotations given before this option are respected. "
                     "--orient 1 runs after all transforms and replaces the orientation.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("ground_face_normal", coString);
    def->label = L("Ground face by normal");
    def->tooltip = L("Lay each object on the convex hull face whose outward normal is closest to the direction NX,NY,NZ "
                     "and drop it onto the bed. The direction is in object coordinates, which include the rotations given "
                     "before this option and match the plate axes unless the input file rotates the object. For example, "
                     "1,0,0 stands the object on its +X side. --orient 1 runs after all transforms and replaces the orientation.");
    def->cli_params = "NX,NY,NZ";
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("ground_face_point", coString);
    def->label = L("Ground face at point");
    def->tooltip = L("Lay each object on the convex hull face that contains the point X,Y,Z and drop it onto the bed. "
                     "The point is in object coordinates, which include the rotations given before this option; "
                     "--inspect-mesh reports face centers in them. Objects without such a face are left as they are, and "
                     "the run fails if no object has one. --orient 1 runs after all transforms and replaces the orientation.");
    def->cli_params = "X,Y,Z";
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("scale", coFloat);
    def->label = L("Scale");
    def->tooltip = L("Scale the model by a float factor.");
    def->cli_params = "factor";
    def->set_default_value(new ConfigOptionFloat(1.f));

    /*def = this->add("split", coBool);
    def->label = L("Split");
    def->tooltip = L("Detect unconnected parts in the given model(s) and split them into separate objects.");

    def = this->add("scale_to_fit", coPoint3);
    def->label = L("Scale to Fit");
    def->tooltip = L("Scale to fit the given volume.");
    def->set_default_value(new ConfigOptionPoint3(Vec3d(0,0,0)));*/
}

CLIMiscConfigDef::CLIMiscConfigDef()
{
    ConfigOptionDef* def;

    /*def = this->add("ignore_nonexistent_config", coBool);
    def->label = L("Ignore non-existent config files");
    def->tooltip = L("Do not fail if a file supplied to --load does not exist.");

    def = this->add("config_compatibility", coEnum);
    def->label = L("Forward-compatibility rule when loading configurations from config files and project files (3MF, AMF).");
    def->tooltip = L("This version of EdgeSlicer may not understand configurations produced by the newest OrcaSlicer versions. "
                     "For example, newer  may extend the list of supported firmware flavors. One may decide to "
                     "bail out or to substitute an unknown value with a default silently or verbosely.");
    def->enum_keys_map = &ConfigOptionEnum<ForwardCompatibilitySubstitutionRule>::get_enum_values();
    def->enum_values.push_back("disable");
    def->enum_values.push_back("enable");
    def->enum_values.push_back("enable_silent");
    def->enum_labels.push_back(L("Bail out on unknown configuration values"));
    def->enum_labels.push_back(L("Enable reading unknown configuration values by verbosely substituting them with defaults."));
    def->enum_labels.push_back(L("Enable reading unknown configuration values by silently substituting them with defaults."));
    def->set_default_value(new ConfigOptionEnum<ForwardCompatibilitySubstitutionRule>(ForwardCompatibilitySubstitutionRule::Enable));*/

    /*def = this->add("load", coStrings);
    def->label = L("Load config file");
    def->tooltip = L("Load configuration from the specified file. It can be used more than once to load options from multiple files.");*/

    def = this->add("load_settings", coStrings);
    def->label = L("Load General Settings");
    def->tooltip = L("Load process/machine settings from the specified file.");
    def->cli_params = "\"setting1.json;setting2.json\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("load_filaments", coStrings);
    def->label = L("Load Filament Settings");
    def->tooltip = L("Load filament settings from the specified file list.");
    def->cli_params = "\"filament1.json;filament2.json;...\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("skip_objects", coInts);
    def->label = L("Skip Objects");
    def->tooltip = L("Skip some objects in this print.");
    def->cli_params = "\"3,5,10,77\"";
    def->set_default_value(new ConfigOptionInts());

    def = this->add("clone_objects", coInts);
    def->label = L("Clone Objects");
    def->tooltip = L("Clone objects in the load list.");
    def->cli_params = "\"1,3,1,10\"";
    def->set_default_value(new ConfigOptionInts());

    def = this->add("uptodate_settings", coStrings);
    def->label = L("Load uptodate process/machine settings when using uptodate");
    def->tooltip = L("Load uptodate process/machine settings from the specified file when using uptodate.");
    def->cli_params = "\"setting1.json;setting2.json\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("uptodate_filaments", coStrings);
    def->label = L("Load uptodate filament settings when using uptodate");
    def->tooltip = L("Load uptodate filament settings from the specified file when using uptodate.");
    def->cli_params = "\"filament1.json;filament2.json;...\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("downward_check", coBool);
    def->label = L("Downward machines check");
    def->tooltip = L("If enabled, check whether current machine downward compatible with the machines in the list.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("downward_settings", coStrings);
    def->label = L("downward machines settings");
    def->tooltip = L("The machine settings list needs to do downward checking.");
    def->cli_params = "\"machine1.json;machine2.json;...\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("load_assemble_list", coString);
    def->label = L("Load assemble list");
    def->tooltip = L("Load assemble object list from config file.");
    def->cli_params = "assemble_list.json";
    def->set_default_value(new ConfigOptionString());

    /*def = this->add("output", coString);
    def->label = L("Output File");
    def->tooltip = L("The file where the output will be written (if not specified, it will be based on the input file).");
    def->cli = "output|o";*/

    // Re-enabled: InstanceCheck reads --single-instance / --no-single-instance, and the Blender bridge
    // (and anything else handing files to a running EdgeSlicer) passes it. With it commented out the
    // CLI parser rejected the flag as an invalid option and the process exited before the hand-off.
    def = this->add("single_instance", coBool);
    def->label = L("Single instance mode");
    def->tooltip = L("If enabled, the command line arguments are sent to an existing instance of GUI OrcaSlicer, "
                     "or an existing EdgeSlicer window is activated. "
                     "Overrides the \"single_instance\" configuration value from application preferences.");
    def->set_default_value(new ConfigOptionBool(false));

/*
    def = this->add("autosave", coString);
    def->label = L("Autosave");
    def->tooltip = L("Automatically export current configuration to the specified file.");
*/

    def = this->add("datadir", coString);
    def->label = L("Data directory");
    def->tooltip = L("Load and store settings at the given directory. This is useful for maintaining different profiles or including configurations from a network storage.");


    def = this->add("outputdir", coString);
    def->label = L("Output directory");
    def->tooltip = L("Output directory for the exported files. It is created when it does not exist.");
    def->cli_params = "dir";
    def->set_default_value(new ConfigOptionString());

    def = this->add("quiet", coBool);
    def->label = L("Quiet");
    def->cli = "quiet|q";
    def->tooltip = L("Keep standard output clean for machine-readable output: log lines and the 'found error' line go to "
                     "standard error instead, so --info, --inspect-mesh, --inspect-paint, --export-settings -, --list-presets "
                     "and --list-exit-codes print only their payload on standard output. result.json and --progress-json are not affected.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("debug", coInt);
    def->label = L("Debug level");
    def->tooltip = L("Sets debug logging level. 0:fatal, 1:error, 2:warning, 3:info, 4:debug, 5:trace\n");
    def->min = 0;
    def->cli_params = "level";
    def->set_default_value(new ConfigOptionInt(1));

    def = this->add("enable_timelapse", coBool);
    def->label = L("Enable timelapse for print");
    def->tooltip = L("If enabled, this slicing will be considered using timelapse.");
    def->set_default_value(new ConfigOptionBool(false));

#if (defined(_MSC_VER) || defined(__MINGW32__)) && defined(SLIC3R_GUI)
    /*def = this->add("sw_renderer", coBool);
    def->label = L("Render with a software renderer");
    def->tooltip = L("Render with a software renderer. The bundled MESA software renderer is loaded instead of the default OpenGL driver.");
    def->min = 0;*/
#endif /* _MSC_VER */

    def = this->add("load_custom_gcodes", coString);
    def->label = L("Load custom G-code");
    def->tooltip = L("Load custom G-code from json.");
    def->cli_params = "custom_gcode_toolchange.json";
    def->set_default_value(new ConfigOptionString());

    def = this->add("load_filament_ids", coInts);
    def->label = L("Load filament IDs");
    def->tooltip = L("Load filament IDs for each object.");
    def->cli_params = "\"1,2,3,1\"";
    def->set_default_value(new ConfigOptionInts());

    def = this->add("bed_type", coString);
    def->label = L("Bed type");
    def->tooltip = L("Plate (bed) type for every plate that is sliced, for preset slices and for --load projects. "
                     "Short keys: cool, engineering, high_temp, textured_pei, textured_cool, supertack, graphic_effect. "
                     "The full names (\"Textured PEI Plate\") are accepted too. Without it the plate keeps its own bed type "
                     "(project) or the printer default.");
    def->cli_params = "textured_pei";
    def->set_default_value(new ConfigOptionString(""));

    def = this->add("memory_mode", coString);
    def->label = L("Memory mode");
    def->tooltip = L("Memory use while slicing: auto, normal or low. Low RAM keeps less in memory and slices with fewer "
                     "threads at once; the G-code is the same. Auto is Low RAM on PCs with 8 GB of RAM or less. Default: auto.");
    def->cli_params = "low";
    def->set_default_value(new ConfigOptionString("auto"));

    def = this->add("max_slicing_threads", coInt);
    def->label = L("Maximum slicing threads");
    def->tooltip = L("Cap the number of threads that slice at once, whatever the memory mode (0: no cap). "
                     "For testing that the thread count leaves the G-code alone.");
    def->cli_params = "2";
    def->min = 0;
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("allow_multicolor_oneplate", coBool);
    def->label = L("Allow multiple colors on one plate");
    def->tooltip = L("If enabled, Arrange will allow multiple colors on one plate.");
    def->set_default_value(new ConfigOptionBool(true));

    def = this->add("allow_rotations", coBool);
    def->label = L("Allow rotation when arranging");
    def->tooltip = L("If enabled, Arrange will allow rotation when placing objects.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("align_to_y_axis", coBool);
    def->label = L("Align to Y axis when arranging");
    def->tooltip = L("If enabled, Arrange will turn each long object so its long side runs along the Y axis, if it fits that way. "
                     "When not given, i3 printers printing by layer turn an object only where that packs better, "
                     "and nothing is turned otherwise, as in the GUI. It has no effect with --allow-rotations.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("avoid_extrusion_cali_region", coBool);
    def->label = L("Avoid extrusion calibrate region when arranging");
    def->tooltip = L("If enabled, Arrange will avoid extrusion calibrate region when placing objects.");
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("skip_modified_gcodes", coBool);
    def->label = L("Skip modified G-code in 3mf");
    def->tooltip = L("Skip the modified G-code in 3mf from Printer or filament Presets.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("makerlab_name", coString);
    def->label = L("MakerLab name");
    def->tooltip = L("MakerLab name to generate this 3mf.");
    def->cli_params = "name";
    def->set_default_value(new ConfigOptionString());

    def = this->add("makerlab_version", coString);
    def->label = L("MakerLab version");
    def->tooltip = L("MakerLab version to generate this 3mf.");
    def->cli_params = "version";
    def->set_default_value(new ConfigOptionString());

    def = this->add("metadata_name", coStrings);
    def->label = L("metadata name list");
    def->tooltip = L("metadata name list added into 3mf.");
    def->cli_params = "\"name1;name2;...\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("metadata_value", coStrings);
    def->label = L("metadata value list");
    def->tooltip = L("metadata value list added into 3mf.");
    def->cli_params = "\"value1;value2;...\"";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("allow_newer_file", coBool);
    def->label = L("Allow 3mf with newer version to be sliced");
    def->tooltip = L("Allow 3mf with newer version to be sliced.");
    def->cli_params = "option";
    def->set_default_value(new  ConfigOptionBool(false));

    // EdgeSlicer, curved tops P3: the CLI's stand-in for the GUI's Developer mode.
    def = this->add("curved_tops_dev_overrides", coBool);
    def->label = L("Curved tops developer overrides");
    def->tooltip = L("Let the curved_tops_dev_* settings act, as Developer mode does in the app. Off by default: the "
                     "overrides a project or preset carries are then ignored.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer, curved tops on any printer: the CLI's stand-in for the app's one-time "I understand the risk".
    def = this->add("curved_tops_accept_unverified", coBool);
    def->label = L("Curved tops: accept unverified head values");
    def->tooltip = L("Let curved tops run on a printer whose print head values no curved print has checked (an EdgeSlicer "
                     "estimate, or the nozzle protrusion entered in the printer settings), as accepting the risk once does in "
                     "the app. Off by default: such a printer then prints flat tops and says why. The head contact check still "
                     "runs and still stops the export on a contact.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    // Ultra: headless / agent-friendly CLI additions
    def = this->add("progress_json", coBool);
    def->label = L("JSON progress on stdout");
    def->tooltip = L("Write slicing progress and the final result as JSON lines on stdout (one object per line).");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("no_filament_prices", coBool);
    def->label = L("Leave costs out of the G-code");
    def->tooltip = L("Do not write the filament prices and the machine rate into the G-code (\"; filament cost\", "
                     "\"; total filament cost\", and filament_cost and time_cost in the config block) or into the "
                     "settings of an exported 3MF with G-code, like the GUI preference \"Include costs in exported "
                     "G-code\" switched off. Without it the CLI writes them, as it always has.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    // EdgeSlicer: the CLI never ran post-processing. These run only the scripts given on this command line
    // (--post-process), never ones from a project, preset or settings file, and no plugins.
    def = this->add("post_process_after_slicing", coBool);
    def->label = L("Run post-processing after slicing");
    def->tooltip = L("Run the post-processing scripts given with --post-process on this command line in place on each "
                     "plate's G-code right after it is exported, as the GUI does with \"Run post-processing after "
                     "slicing\" on (host File, SLIC3R_PP_OUTPUT_NAME = the output file). Scripts from a project, preset or "
                     "settings file never run, and neither do plugins. A rename the script asks for is ignored.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("post_process_at_export", coBool);
    def->label = L("Run post-processing as at export");
    def->tooltip = L("Like --post-process-after-slicing, but the way the GUI exports with that preference off: the scripts "
                     "edit a copy of the G-code, which then replaces the output file. For comparing the two paths in tests.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("no_thumbnails", coBool);
    def->label = L("Skip thumbnails");
    def->tooltip = L("Do not render plate thumbnails when exporting 3mf (no OpenGL context needed).");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("printer_preset", coString);
    def->label = L("Printer preset name");
    def->tooltip = L("Use the named printer preset (system preset from resources/profiles, or a user preset from the data directory) instead of a --load-settings file.");
    def->cli_params = "name";
    def->set_default_value(new ConfigOptionString());

    def = this->add("process_preset", coString);
    def->label = L("Process preset name");
    def->tooltip = L("Use the named process preset instead of a --load-settings file.");
    def->cli_params = "name";
    def->set_default_value(new ConfigOptionString());

    def = this->add("filament_presets", coStrings);
    def->label = L("Filament preset names");
    def->tooltip = L("Use the named filament presets, in extruder order, instead of --load-filaments files.");
    def->cli_params = "\"name1;name2;...\"";
    def->set_default_value(new ConfigOptionStrings());

    // Ultra: the hub process (phone access, camera relays, instance list) — see RemoteHub.hpp
    def = this->add("hub", coBool);
    def->label = L("Run as the hub");
    def->tooltip = L("Run the phone-access / camera-relay hub for this data directory instead of the slicer. Started automatically by the slicer when needed.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("hub_token", coString);
    def->label = L("Hub phone-access token");
    def->tooltip = L("With --hub: the token for the phone link, used only if this data folder has no link yet. A link it already remembers is kept.");
    def->cli_params = "token";
    def->set_default_value(new ConfigOptionString());

    // Ultra rebrand: exercise the first-start data-dir copy against a scratch root, so the
    // gate can prove the VAPID pair and the token survive without going anywhere near the
    // user's real %APPDATA%. Runs the migration and exits; starts no GUI.
    def = this->add("migrate_datadir_test", coString);
    def->label = L("Run the data directory migration against a test root");
    def->tooltip = L("Development and test only: treat the given directory as the parent of both the old and the new data directories, run the first-start migration there, and exit.");
    def->cli_params = "dir";
    def->set_default_value(new ConfigOptionString());

    // The per-device HMS lookup, without a printer: resolve one error code against the tables
    // in <resources>/hms and <datadir>/hms and exit. --hms-lookup 31BA0123456789:05004046[:en]
    def = this->add("hms_lookup", coString);
    def->label = L("Look up an HMS error code");
    def->tooltip = L("Development and test only: <serial>:<code>[:<language>] - print the printer's own text for that error code and exit.");
    def->cli_params = "serial:code[:lang]";
    def->set_default_value(new ConfigOptionString());

    // Showcase S4: the video encoders without the GUI - a 2 s orbit of a test cube at 720p30 through
    // the same frame queue, encoder thread and ffmpeg pipe (or PNG sequence) as a video export.
    def = this->add("showcase_video_test", coString);
    def->label = L("Test the Showcase video encoder");
    def->tooltip = L("Development and test only: write a short test video to the given file (.mp4, .webm, .gif, .webp; anything else is a folder of PNG frames) and exit.");
    def->cli_params = "file";
    def->set_default_value(new ConfigOptionString());

    // Record our own description for an error code, for the codes Bambu publishes with an empty
    // one. Written to <datadir>/hms/overrides.json; see docs/hms-overrides.md.
    // --hms-add 0C00010000020015 "Nozzle Camera is malfunctioning." [--hms-add-lang en] [--hms-add-model 31B]
    def = this->add("hms_add", coStrings);
    def->label = L("Record an HMS error description");
    def->tooltip = L("<code> <description> - record your own text for an error code and exit. Use it for codes the printer reports but Bambu publishes no description for.");
    def->cli_params = "code description";
    def->set_default_value(new ConfigOptionStrings());

    def = this->add("hms_add_lang", coString);
    def->label = L("Language of the recorded description");
    def->tooltip = L("With --hms-add: the language the description is written in (default en).");
    def->cli_params = "lang";
    def->set_default_value(new ConfigOptionString());

    def = this->add("hms_add_model", coString);
    def->label = L("Printer series the description applies to");
    def->tooltip = L("With --hms-add: the first three characters of the serial (31B is the H2C, 094 the H2D). Default * for every printer.");
    def->cli_params = "series";
    def->set_default_value(new ConfigOptionString());

    def = this->add("hms_add_force", coBool);
    def->label = L("Replace an existing recorded description");
    def->tooltip = L("With --hms-add: replace the description already recorded for this code instead of refusing.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("hub_phone", coBool);
    def->label = L("Hub phone access on");
    def->tooltip = L("With --hub: start with phone access (the LAN listener) enabled.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    // Test copies: leave the phone hub to the copy that already serves it (see HubHandover.hpp).
    def = this->add("no_hub", coBool);
    def->label = L("Never start or take over the hub");
    def->tooltip = L("Use a hub that is already running as a client, but never start, restart or take over the hub or its camera relay, and never ask a running hub to quit. Also set by EDGESLICER_NO_HUB=1 or by a file named edgeslicer_no_hub next to the executable.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    // MCP port (OrcaSlicer #17819). Both are read from the raw command line before anything else
    // (common::mcp_launch_refusal()); they are defined here so the parser accepts them.
    def = this->add("mcp", coBool);
    def->label = L("Serve the MCP endpoint (agent test mode)");
    def->tooltip = L("For automated tests only. Starts the MCP endpoint on 127.0.0.1 and puts this copy in agent test mode: nothing is sent to a printer, no other computer is contacted and no browser or other program is opened. Needs --datadir with a scratch folder; refused on the default data folder.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("mcp_port", coInt);
    def->label = L("MCP endpoint port");
    def->tooltip = L("The loopback port of the MCP endpoint; 0 or left out lets the system pick one, which <datadir>/mcp/server.json then names. Implies --mcp.");
    def->cli_params = "port";
    def->set_default_value(new ConfigOptionInt(0));

    def = this->add("mcp_instance", coString);
    def->label = L("MCP instance name");
    def->tooltip = L("For automated tests only, with --mcp: a name for this copy when several run on one data folder. Its server.json is then <datadir>/mcp/instance-<name>/server.json. Letters, digits, '-' and '_', at most 32.");
    def->cli_params = "name";
    def->set_default_value(new ConfigOptionString());

    def = this->add("private_hub", coBool);
    def->label = L("Private phone hub (agent test mode)");
    def->tooltip = L("For automated tests only, with --mcp: this copy runs a phone hub of its own, reachable from this computer only, on ports the system picks and with its files in the scratch data folder. It never touches the hub that is already running. Needs a data folder made by edge_mcp.py start --private-hub.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    def = this->add("take_hub", coBool);
    def->label = L("Start or take over the hub");
    def->tooltip = L("Normal hub behaviour even when EDGESLICER_NO_HUB or an edgeslicer_no_hub marker file asks for none. Also set by EDGESLICER_TAKE_HUB=1.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));

    // Ultra: start without a window; the hub's tray menu shows it on demand (RemoteHub.hpp).
    def = this->add("hidden", coBool);
    def->label = L("Start hidden");
    def->tooltip = L("Start the slicer without a window and without a taskbar button; the hub's tray menu can show it later.");
    def->cli_params = "option";
    def->set_default_value(new ConfigOptionBool(false));
}

const CLIActionsConfigDef    cli_actions_config_def;
const CLITransformConfigDef  cli_transform_config_def;
const CLIMiscConfigDef       cli_misc_config_def;

DynamicPrintAndCLIConfig::PrintAndCLIConfigDef DynamicPrintAndCLIConfig::s_def;

void DynamicPrintAndCLIConfig::handle_legacy(t_config_option_key &opt_key, std::string &value) const
{
    if (cli_actions_config_def  .options.find(opt_key) == cli_actions_config_def  .options.end() &&
        cli_transform_config_def.options.find(opt_key) == cli_transform_config_def.options.end() &&
        cli_misc_config_def     .options.find(opt_key) == cli_misc_config_def     .options.end()) {
        PrintConfigDef::handle_legacy(opt_key, value);
    }
}

// SlicingStatesConfigDefs

// Create a new config definition with a label and tooltip
// Note: the L() macro is already used for LABEL and TOOLTIP
#define new_def(OPT_KEY, TYPE, LABEL, TOOLTIP) \
        def = this->add(OPT_KEY, TYPE); \
        def->label = L(LABEL); \
        def->tooltip = L(TOOLTIP);

ReadOnlySlicingStatesConfigDef::ReadOnlySlicingStatesConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("zhop", coFloat);
    def->label = L("Current Z-hop");
    def->tooltip = L("Contains Z-hop present at the beginning of the custom G-code block.");
}

ReadWriteSlicingStatesConfigDef::ReadWriteSlicingStatesConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("position", coFloats);
    def->label = L("Position");
    def->tooltip = L("Position of the extruder at the beginning of the custom G-code block. If the custom G-code travels somewhere else, "
                     "it should write to this variable so EdgeSlicer knows where it travels from when it gets control back.");

    def = this->add("e_retracted", coFloats);
    def->label = L("Retraction");
    def->tooltip = L("Retraction state at the beginning of the custom G-code block. If the custom G-code moves the extruder axis, "
                     "it should write to this variable so EdgeSlicer de-retracts correctly when it gets control back.");

    def = this->add("e_restart_extra", coFloats);
    def->label = L("Extra de-retraction");
    def->tooltip = L("Currently planned extra extruder priming after de-retraction.");

   def = this->add("e_position", coFloats);
   def->label = L("Absolute E position");
   def->tooltip = L("Current position of the extruder axis. Only used with absolute extruder addressing.");
}

OtherSlicingStatesConfigDef::OtherSlicingStatesConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("current_extruder", coInt);
    def->label = L("Current extruder");
    def->tooltip = L("Zero-based index of currently used extruder.");

    def = this->add("current_object_idx", coInt);
    def->label = L("Current object index");
    def->tooltip = L("Specific for sequential printing. Zero-based index of currently printed object.");

    def = this->add("has_wipe_tower", coBool);
    def->label = L("Has wipe tower");
    def->tooltip = L("Whether or not wipe tower is being generated in the print.");

    def = this->add("initial_extruder", coInt);
    def->label = L("Initial extruder");
    def->tooltip = L("Zero-based index of the first extruder used in the print. Same as initial_tool.");

    def = this->add("initial_tool", coInt);
    def->label = L("Initial tool");
    def->tooltip = L("Zero-based index of the first extruder used in the print. Same as initial_extruder.");

    def = this->add("is_extruder_used", coBools);
    def->label = L("Is extruder used?");
    def->tooltip = L("Vector of booleans stating whether a given extruder is used in the print.");

    // Options from PS not used in Orca
    //    def = this->add("initial_filament_type", coString);
    //    def->label = L("Initial filament type");
    //    def->tooltip = L("String containing filament type of the first used extruder.");

    def          = this->add("has_single_extruder_multi_material_priming", coBool);
    def->label   = L("Has single extruder MM priming");
    def->tooltip = L("Are the extra multi-material priming regions used in this print?");

    new_def("initial_no_support_extruder", coInt, "Initial no support extruder", "Zero-based index of the first extruder used for printing without support. Same as initial_no_support_tool.");
    new_def("in_head_wrap_detect_zone", coBool, "In head wrap detect zone", "Indicates if the first layer overlaps with the head wrap zone.");
    new_def("curr_bed_type", coString, "Current bed type",
            "Bed type of the current plate, e.g. \"Textured PEI Plate\", \"High Temp Plate\", \"Cool Plate\".");
}

PrintStatisticsConfigDef::PrintStatisticsConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("extruded_volume", coFloats);
    def->label = L("Volume per extruder");
    def->tooltip = L("Total filament volume extruded per extruder during the entire print.");

    def = this->add("total_toolchanges", coInt);
    def->label = L("Total tool changes");
    def->tooltip = L("Number of tool changes during the print.");

    def = this->add("extruded_volume_total", coFloat);
    def->label = L("Total volume");
    def->tooltip = L("Total volume of filament used during the entire print.");

    def = this->add("extruded_weight", coFloats);
    def->label = L("Weight per extruder");
    def->tooltip = L("Weight per extruder extruded during the entire print. Calculated from filament_density value in Filament Settings.");

    def = this->add("extruded_weight_total", coFloat);
    def->label = L("Total weight");
    def->tooltip = L("Total weight of the print. Calculated from filament_density value in Filament Settings.");

    def = this->add("total_layer_count", coInt);
    def->label = L("Total layer count");
    def->tooltip = L("Number of layers in the entire print.");

    // Options from PS not used in Orca
    /*    def = this->add("normal_print_time", coString);
    def->label = L("Print time (normal mode)");
    def->tooltip = L("Estimated print time when printed in normal mode (i.e. not in silent mode). Same as print_time.");

    def = this->add("num_printing_extruders", coInt);
    def->label = L("Number of printing extruders");
    def->tooltip = L("Number of extruders used during the print.");

    def = this->add("print_time", coString);
    def->label = L("Print time (normal mode)");
    def->tooltip = L("Estimated print time when printed in normal mode (i.e. not in silent mode). Same as normal_print_time.");

    def = this->add("printing_filament_types", coString);
    def->label = L("Used filament types");
    def->tooltip = L("Comma-separated list of all filament types used during the print.");

    def = this->add("silent_print_time", coString);
    def->label = L("Print time (silent mode)");
    def->tooltip = L("Estimated print time when printed in silent mode.");

    def = this->add("total_cost", coFloat);
    def->label = L("Total cost");
    def->tooltip = L("Total cost of all material used in the print. Calculated from filament_cost value in Filament Settings.");

    def = this->add("total_weight", coFloat);
    def->label = L("Total weight");
    def->tooltip = L("Total weight of the print. Calculated from filament_density value in Filament Settings.");

    def = this->add("total_wipe_tower_cost", coFloat);
    def->label = L("Total wipe tower cost");
    def->tooltip = L("Total cost of the material wasted on the wipe tower. Calculated from filament_cost value in Filament Settings.");

    def = this->add("total_wipe_tower_filament", coFloat);
    def->label = L("Total wipe tower filament");
    def->tooltip = L("Total length of filament used on the wipe tower, in mm.");

    def = this->add("used_filament", coFloat);
    def->label = L("Used filament");
    def->tooltip = L("Total length of filament used in the print.");*/

    def = this->add("print_time_total_sec", coString);
    def->label = L("Print time (total seconds)");
    def->tooltip = L("Total estimated print time in seconds. Replaced with actual value during post-processing.");

    def = this->add("print_time_day", coString);
    def->label = L("Print time (days component)");
    def->tooltip = L("Estimated print time day component (normal mode). Replaced with actual value during post-processing.");

    def = this->add("print_time_hour", coString);
    def->label = L("Print time (hours component)");
    def->tooltip = L("Estimated print time hour component (normal mode). Replaced with actual value during post-processing.");

    def = this->add("print_time_minute", coString);
    def->label = L("Print time (minutes component)");
    def->tooltip = L("Estimated print time minute component (normal mode). Replaced with actual value during post-processing.");

    def = this->add("print_time_sec", coString);
    def->label = L("Print time (seconds component)");
    def->tooltip = L("Estimated print time second component (normal mode). Replaced with actual value during post-processing.");

    def = this->add("used_filament_length", coString);
    def->label = L("Filament length (meters)");
    def->tooltip = L("Total filament length used in meters. Replaced with actual value during post-processing.");
}

ObjectsInfoConfigDef::ObjectsInfoConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("num_objects", coInt);
    def->label = L("Number of objects");
    def->tooltip = L("Total number of objects in the print.");

    def = this->add("num_instances", coInt);
    def->label = L("Number of instances");
    def->tooltip = L("Total number of object instances in the print, summed over all objects.");

    def = this->add("scale", coStrings);
    def->label = L("Scale per object");
    def->tooltip = L("Contains a string with the information about what scaling was applied to the individual objects. "
                     "Indexing of the objects is zero-based (first object has index 0).\n"
                     "Example: 'x:100% y:50% z:100'.");

    def = this->add("input_filename_base", coString);
    def->label = L("Input filename without extension");
    def->tooltip = L("Source filename of the first object, without extension.");

    new_def("input_filename", coString, "Full input filename", "Source filename of the first object.");
    new_def("plate_name", coString, "Plate name", "Name of the plate sliced.");
}

DimensionsConfigDef::DimensionsConfigDef()
{
    ConfigOptionDef* def;

    const std::string point_tooltip   = L("The vector has two elements: x and y coordinate of the point. Values in mm.");
    const std::string bb_size_tooltip = L("The vector has two elements: x and y dimension of the bounding box. Values in mm.");

    def = this->add("first_layer_print_convex_hull", coPoints);
    def->label = L("First layer convex hull");
    def->tooltip = L("Vector of points of the first layer convex hull. Each element has the following format:"
                     "'[x, y]' (x and y are floating-point numbers in mm).");

    def = this->add("first_layer_print_min", coFloats);
    def->label = L("Bottom-left corner of first layer bounding box");
    def->tooltip = point_tooltip;

    def = this->add("first_layer_print_max", coFloats);
    def->label = L("Top-right corner of first layer bounding box");
    def->tooltip = point_tooltip;

    def = this->add("first_layer_print_size", coFloats);
    def->label = L("Size of the first layer bounding box");
    def->tooltip = bb_size_tooltip;

    def = this->add("print_bed_min", coFloats);
    def->label = L("Bottom-left corner of print bed bounding box");
    def->tooltip = point_tooltip;

    def = this->add("print_bed_max", coFloats);
    def->label = L("Top-right corner of print bed bounding box");
    def->tooltip = point_tooltip;

    def = this->add("print_bed_size", coFloats);
    def->label = L("Size of the print bed bounding box");
    def->tooltip = bb_size_tooltip;

    new_def("first_layer_center_no_wipe_tower", coFloats, "First layer center without wipe tower", point_tooltip);
    new_def("first_layer_height", coFloat, "First layer height", "Height of the first layer.");
}

TemperaturesConfigDef::TemperaturesConfigDef()
{
    ConfigOptionDef* def;

    new_def("bed_temperature", coInts, "Bed temperature", "Vector of bed temperatures for each extruder/filament.")
    new_def("bed_temperature_initial_layer", coInts, "Initial layer bed temperature", "Vector of initial layer bed temperatures for each extruder/filament. Provides the same value as first_layer_bed_temperature.")
    new_def("bed_temperature_initial_layer_single", coInt, "Initial layer bed temperature (max of first-layer filaments)", "Initial layer bed temperature for a mixed print. This value is the maximum initial layer bed temperature over the filaments printed on the first layer.")
    new_def("chamber_temperature", coInts, "Chamber temperature", "Vector of chamber temperatures for each extruder/filament.")
    new_def("overall_chamber_temperature", coInt, "Overall chamber temperature", "Overall chamber temperature. This value is the maximum chamber temperature of any extruder/filament used.")
    new_def("first_layer_bed_temperature", coInts, "First layer bed temperature", "Vector of first layer bed temperatures for each extruder/filament. Provides the same value as bed_temperature_initial_layer.")
    new_def("first_layer_temperature", coInts, "First layer temperature", "Vector of first layer temperatures for each extruder/filament.")
}


TimestampsConfigDef::TimestampsConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("timestamp", coString);
    def->label = L("Timestamp");
    def->tooltip = L("String containing current time in yyyyMMdd-hhmmss format.");

    def = this->add("year", coInt);
    def->label = L("Year");

    def = this->add("month", coInt);
    def->label = L("Month");

    def = this->add("day", coInt);
    def->label = L("Day");

    def = this->add("hour", coInt);
    def->label = L("Hour");

    def = this->add("minute", coInt);
    def->label = L("Minute");

    def = this->add("second", coInt);
    def->label = L("Second");
}

OtherPresetsConfigDef::OtherPresetsConfigDef()
{
    ConfigOptionDef* def;

    def = this->add("print_preset", coString);
    def->label = L("Print preset name");
    def->tooltip = L("Name of the print preset used for slicing.");

    def = this->add("filament_preset", coString);
    def->label = L("Filament preset name");
    def->tooltip = L("Names of the filament presets used for slicing. The variable is a vector "
                     "containing one name for each extruder.");

    def = this->add("printer_preset", coString);
    def->label = L("Printer preset name");
    def->tooltip = L("Name of the printer preset used for slicing.");

    def = this->add("physical_printer_preset", coString);
    def->label = L("Physical printer name");
    def->tooltip = L("Name of the physical printer used for slicing.");

    def          = this->add("num_extruders", coInt);
    def->label   = L("Number of extruders");
    def->tooltip = L("Total number of extruders, regardless of whether they are used in the current print.");
}


static std::map<t_custom_gcode_key, t_config_option_keys> s_CustomGcodeSpecificPlaceholders{
    // Machine G-code
    {"file_start_gcode",            {}},
    {"machine_start_gcode",         {"bed_leveling_extruder", "bed_leveling_nozzle_temperature"}},
    {"machine_end_gcode",           {"layer_num", "layer_z", "max_layer_z", "filament_extruder_id",
                                      "current_filament_id", "current_nozzle_id",
                                      "nozzle_diameter_at_nozzle_id", "nozzle_volume_types"}},
    {"before_layer_change_gcode",   {"layer_num", "layer_z", "max_layer_z"}},
    {"layer_change_gcode",          {"layer_num", "layer_z", "max_layer_z", "most_used_physical_extruder_id",
                                      "current_filament_id", "current_nozzle_id", "curr_y_acceleration_limit",
                                      "curr_accumulated_mass", "curr_layer_mass"}},
    {"time_lapse_gcode",            {"layer_num", "layer_z", "max_layer_z", "most_used_physical_extruder_id",
                                      "curr_physical_extruder_id", "timelapse_pos_x", "timelapse_pos_y",
                                      "has_timelapse_safe_pos", "timelapse_inline_photo",
                                      "farthest_point_timelapse_enabled", "clear_to_x0"}},
    {"change_filament_gcode",       {"layer_num", "layer_z", "max_layer_z", "next_extruder", "previous_extruder",
                               "current_hotend", "next_hotend", "current_nozzle_id", "next_nozzle_id",
                               "current_filament_id", "next_filament_id",
                               "nozzle_diameter_at_nozzle_id", "nozzle_volume_types", "filament_retract_length_nc",
                               "new_extruder_retracted_length", "outer_wall_volumetric_speed", "fan_speed",
                               "first_flush_volume", "flush_length_1", "flush_length_2", "flush_length_3", "flush_length_4",
                               "flush_length", "flush_volumetric_speeds", "flush_temperatures", "filament_cooling_before_tower",
                               "wipe_avoid_perimeter", "wipe_avoid_pos_x", "is_prime_tower_interface",
                               "filament_tower_interface_purge_volume", "filament_tower_interface_print_temp",
                               "wipe_tower_center_pos_x", "wipe_tower_center_pos_y", "wipe_tower_center_pos_valid",
                               "temperature", "nozzle_temperature", "first_layer_temperature", "nozzle_temperature_initial_layer",
                               "new_filament_e_feedrate", "new_filament_temp", "new_retract_length",
                               "new_retract_length_toolchange", "old_filament_e_feedrate", "old_filament_temp", "old_retract_length",
                               "old_retract_length_toolchange", "relative_e_axis", "second_flush_volume", "toolchange_count", "toolchange_z",
                               "travel_point_1_x", "travel_point_1_y", "travel_point_2_x", "travel_point_2_y", "travel_point_3_x",
                               "travel_point_3_y", "x_after_toolchange", "y_after_toolchange", "z_after_toolchange", "next_wipe_x", "next_wipe_y"}},
    {"change_extrusion_role_gcode", {"layer_num", "layer_z", "extrusion_role", "last_extrusion_role"}},
    {"filament_change_extrusion_role_gcode", {"layer_num", "layer_z", "extrusion_role", "last_extrusion_role"}},
    {"process_change_extrusion_role_gcode", {"layer_num", "layer_z", "extrusion_role", "last_extrusion_role"}},
    {"printing_by_object_gcode",    {}},
    {"machine_pause_gcode",         {}},
    {"template_custom_gcode",       {}},
    // Filament G-code
    {"filament_start_gcode",        {"layer_num", "layer_z", "max_layer_z", "filament_extruder_id",
                                      "current_filament_id", "current_nozzle_id",
                                      "nozzle_diameter_at_nozzle_id", "nozzle_volume_types",
                                      "retraction_distance_when_cut", "long_retraction_when_cut",
                                      "temperature", "nozzle_temperature", "first_layer_temperature",
                                      "nozzle_temperature_initial_layer"}},
    {"filament_end_gcode",          {"layer_num", "layer_z", "max_layer_z", "filament_extruder_id",
                                      "current_filament_id", "current_nozzle_id",
                                      "nozzle_diameter_at_nozzle_id", "nozzle_volume_types",
                                      "retraction_distance_when_cut", "long_retraction_when_cut",
                                      "temperature", "nozzle_temperature", "first_layer_temperature",
                                      "nozzle_temperature_initial_layer"}},
};

const std::map<t_custom_gcode_key, t_config_option_keys>& custom_gcode_specific_placeholders()
{
    return s_CustomGcodeSpecificPlaceholders;
}

CustomGcodeSpecificConfigDef::CustomGcodeSpecificConfigDef()
{
    ConfigOptionDef* def;

// Common Defs
    def = this->add("layer_num", coInt);
    def->label = L("Layer number");
    def->tooltip = L("Index of the current layer. The index is zero-based (first layer has index 0). Before the first "
                     "layer starts, it is -1. In extrusion role change G-code, the index is one-based (first layer has index 1).");

    def = this->add("layer_z", coFloat);
    def->label = L("Layer Z");
    def->tooltip = L("Height of the current layer above the print bed, measured to the top of the layer.");

    def = this->add("max_layer_z", coFloat);
    def->label = L("Maximal layer Z");
    def->tooltip = L("Height of the last layer above the print bed.");

    def = this->add("filament_extruder_id", coInt);
    def->label = L("Filament extruder ID");
    def->tooltip = L("In filament start G-code, the index of the filament that is being loaded. In filament end G-code, "
                     "the index of the filament that is being unloaded. The index is zero-based (first filament has "
                     "index 0). Machine end G-code gets the value from the last filament end G-code at the end of the print.");

    // EdgeSlicer: Bed leveling tool (printer setting bed_leveling_tool), start G-code only.
    new_def("bed_leveling_extruder", coInt, "Bed leveling extruder",
            "Zero-based index of the tool the start G-code should home Z and probe the bed with: the printer's Bed leveling "
            "tool setting, or initial_extruder when it is Auto (or names a tool the printer does not have).");
    new_def("bed_leveling_nozzle_temperature", coInt, "Bed leveling nozzle temperature",
            "Nozzle temperature of the filament on the bed leveling tool. When the project has no filament for that tool, "
            "the first tool's (initial_extruder's) nozzle temperature.");
    new_def("current_filament_id", coInt, "Current filament ID", "Index of the currently active filament. The index is zero-based (first filament has index 0).");
    new_def("current_nozzle_id", coInt, "Current nozzle ID", "Index of the currently active nozzle. The index is zero-based (first nozzle has index 0).");
    new_def("nozzle_diameter_at_nozzle_id", coFloats, "Nozzle diameters", "Nozzle diameters indexed by nozzle ID.");
    new_def("nozzle_volume_types", coStrings, "Nozzle volume types", "Nozzle volume variants indexed by nozzle ID.");
    new_def("retraction_distance_when_cut", coFloat, "Retraction distance when cut", "Retraction distance used when cutting filament.");
    new_def("long_retraction_when_cut", coBool, "Long retraction when cut", "Whether long retraction is used when cutting filament.");

// layer_change_gcode
    new_def("most_used_physical_extruder_id", coInt, "Most-used physical extruder ID", "Index of the physical extruder used most often on the current layer. The index is zero-based (first extruder has index 0).");

// layer_change_gcode: Bambu Studio's bed-slinger mass model (GCode::process_layer)
    new_def("curr_y_acceleration_limit", coFloat, "Current Y acceleration limit", "The Y acceleration (mm/s^2) the printed mass so far allows: machine_max_force_Y / (machine_bed_mass_Y + printed mass), at most the machine's Y acceleration limit. The machine's Y acceleration limit when those two are not set.");
    new_def("curr_accumulated_mass", coFloat, "Accumulated mass", "Filament mass (g) printed before this layer change.");
    new_def("curr_layer_mass", coFloat, "Layer mass", "Filament mass (g) printed since the previous layer change.");

// time_lapse_gcode
    new_def("curr_physical_extruder_id", coInt, "Current physical extruder ID", "Index of the physical extruder active for the current layer. The index is zero-based (first extruder has index 0).");
    new_def("timelapse_pos_x", coInt, "Timelapse position X", "Selected X position for timelapse capture.");
    new_def("timelapse_pos_y", coInt, "Timelapse position Y", "Selected Y position for timelapse capture.");
    new_def("has_timelapse_safe_pos", coBool, "Has timelapse safe position", "Whether a safe timelapse position was found.");
    new_def("timelapse_inline_photo", coBool, "Timelapse inline photo", "Whether the timelapse photo is captured at the inline position.");
    new_def("farthest_point_timelapse_enabled", coBool, "Farthest-point timelapse enabled", "Whether farthest-point timelapse positioning is active.");
    new_def("clear_to_x0", coBool, "Clear to X0", "Whether the timelapse move is clear to X0.");

// change_filament_gcode
    new_def("previous_extruder", coInt, "Previous extruder", "Index of the filament that is being unloaded. The index is zero-based (first filament has index 0). At the start of the print, when no filament is loaded yet, it is -1.");
    new_def("next_extruder", coInt, "Next extruder", "Index of the filament that is being loaded. The index is zero-based (first filament has index 0).");
    new_def("current_hotend", coInt, "Current hotend", "Zero-based extruder index of the outgoing filament. On Bambu printers it is -1, or the nozzle ID when a filament moves between nozzles across layers.");
    new_def("next_hotend", coInt, "Next hotend", "Zero-based extruder index of the incoming filament. On Bambu printers it is -1, or the nozzle ID when a filament moves between nozzles across layers.");
    new_def("next_nozzle_id", coInt, "Next nozzle ID", "Index of the nozzle associated with the incoming filament. The index is zero-based (first nozzle has index 0).");
    new_def("next_filament_id", coInt, "Next filament ID", "Index of the incoming filament. The index is zero-based (first filament has index 0).");
    new_def("filament_retract_length_nc", coFloat, "Filament nozzle-change retract length", "Nozzle-change retraction length of the outgoing filament.");
    new_def("new_extruder_retracted_length", coFloat, "New extruder retracted length", "Currently parked retraction length of the incoming extruder.");
    new_def("outer_wall_volumetric_speed", coFloat, "Outer wall volumetric speed", "Volumetric speed used for the outer wall.");
    new_def("relative_e_axis", coBool, "Relative e-axis", "Indicates if relative positioning is being used.");
    new_def("toolchange_count", coInt, "Toolchange count", "The number of toolchanges throught the print.");
    new_def("toolchange_z", coFloat, "Toolchange Z", "The Z position during the toolchange.");
    new_def("fan_speed", coNone, "", ""); //Option is no longer used and is zeroed by placeholder parser for compatability
    new_def("old_retract_length", coFloat, "Old retract length", "The retraction length of the previous filament");
    new_def("new_retract_length", coFloat, "New retract length", "The retraction lenght of the new filament");
    new_def("old_retract_length_toolchange", coFloat, "Old retract length toolchange", "The toolchange retraction length of the previous filament");
    new_def("new_retract_length_toolchange", coFloat, "New retract length toolchange", "The toolchange retraction length of the new filament");
    new_def("old_filament_temp", coInt, "Old filament temp", "The old filament temp");
    new_def("new_filament_temp", coInt, "New filament temp", "The new filament temp");
    new_def("x_after_toolchange", coFloat, "X after toolchange", "The x pos after toolchange");
    new_def("y_after_toolchange", coFloat, "Y after toolchange", "The y pos after toolchange");
    new_def("z_after_toolchange", coFloat, "Z after toolchange", "The z pos after toolchange");
    new_def("first_flush_volume", coFloat, "First flush volume", "The first flush volume");
    new_def("second_flush_volume", coFloat, "Second flush volume", "The second flush volume");
    new_def("old_filament_e_feedrate", coInt, "Old filament e feedrate", "The old filament extruder feedrate");
    new_def("new_filament_e_feedrate", coInt, "New filament e feedrate", "The new filament extruder feedrate");
    new_def("travel_point_1_x", coFloat, "Travel point 1 x", "The travel point 1 x");
    new_def("travel_point_1_y", coFloat, "Travel point 1 y", "The travel point 1 y");
    new_def("travel_point_2_x", coFloat, "Travel point 2 x", "The travel point 2 x");
    new_def("travel_point_2_y", coFloat, "Travel point 2 y", "The travel point 2 y");
    new_def("travel_point_3_x", coFloat, "Travel point 3 x", "The travel point 3 x");
    new_def("travel_point_3_y", coFloat, "Travel point 3 y", "The travel point 3 y");
    new_def("flush_length_1", coFloat, "Flush Length 1", "The first flush length");
    new_def("flush_length_2", coFloat, "Flush Length 2", "The second flush length");
    new_def("flush_length_3", coFloat, "Flush Length 3", "The third flush length");
    new_def("flush_length_4", coFloat, "Flush Length 4", "The fourth flush length");
    new_def("flush_length", coFloat, "Flush length", "Total flush length.");
    new_def("flush_volumetric_speeds", coFloats, "Flush volumetric speeds", "Flush volumetric speeds for each filament.");
    new_def("flush_temperatures", coInts, "Flush temperatures", "Flush temperatures for each filament.");
    new_def("filament_cooling_before_tower", coFloats, "Filament cooling before tower", "Temperature drop before entering filament tower");
    new_def("wipe_avoid_perimeter", coBool, "Avoid wipe perimeter", "Whether travel should avoid the wipe perimeter.");
    new_def("wipe_avoid_pos_x", coFloat, "Wipe avoidance X", "X position used to avoid the wipe area.");
    new_def("is_prime_tower_interface", coBool, "Prime tower interface", "Whether the current purge is for a prime-tower interface.");
    new_def("filament_tower_interface_purge_volume", coFloat, "Interface layer purge length", "Purge length for prime tower interface layer (where different materials meet).");
    new_def("filament_tower_interface_print_temp", coInt, "Filament tower interface print temperature", "Print temperature used for the filament tower interface.");
    new_def("wipe_tower_center_pos_x", coFloat, "Wipe tower center X", "X coordinate of the nozzle's wipe-tower wait position, 2 mm outside the tower edge.");
    new_def("wipe_tower_center_pos_y", coFloat, "Wipe tower center Y", "Y coordinate of the nozzle's wipe-tower wait position.");
    new_def("wipe_tower_center_pos_valid", coBool, "Wipe tower center position valid", "Whether the print has a wipe tower.");
    new_def("temperature", coInts, "Temperature", "Nozzle temperatures indexed by filament.");
    new_def("nozzle_temperature", coInts, "Nozzle temperature", "Nozzle temperatures indexed by filament.");
    new_def("first_layer_temperature", coInts, "First layer temperature", "First-layer nozzle temperatures indexed by filament.");
    new_def("nozzle_temperature_initial_layer", coInts, "Nozzle temperature initial layer", "First-layer nozzle temperatures indexed by filament.");
    new_def("next_wipe_x", coFloat, "Next Wipe X", "For Snapmaker Artision, next x after toolchange");
    new_def("next_wipe_y", coFloat, "Next Wipe Y", "For Snapmaker Artision, next y after toolchange");

// change_extrusion_role_gcode
    std::string extrusion_role_types = "Possible Values:\n[\"Perimeter\", \"ExternalPerimeter\", "
                                                     "\"OverhangPerimeter\", \"InternalInfill\", \"SolidInfill\", \"TopSolidInfill\", \"BottomSurface\", \"BridgeInfill\", \"GapFill\", \"Ironing\", "
                                                     "\"Skirt\", \"Brim\", \"SupportMaterial\", \"SupportMaterialInterface\", \"SupportTransition\", \"WipeTower\", \"Mixed\"]";

    new_def("extrusion_role", coString, "Extrusion role", "The new extrusion role/type that is going to be used\n" + extrusion_role_types);
    new_def("last_extrusion_role", coString, "Last extrusion role", "The previously used extrusion role/type\nPossible Values:\n" + extrusion_role_types);
}

const CustomGcodeSpecificConfigDef custom_gcode_specific_config_def;

#undef new_def

uint64_t ModelConfig::s_last_timestamp = 1;

bool ModelConfig::bambu_alias_shadowed(const t_config_option_key &opt_key) const
{
    return BambuKeyAliases::shadowed_by_our_key(opt_key, [this](const std::string &ours) { return m_data.has(ours); });
}

static Points to_points(const std::vector<Vec2d> &dpts)
{
    Points pts; pts.reserve(dpts.size());
    for (auto &v : dpts)
        pts.emplace_back( coord_t(scale_(v.x())), coord_t(scale_(v.y())) );
    return pts;
}

Points get_bed_shape(const DynamicPrintConfig &config)
{
    const auto *bed_shape_opt = config.opt<ConfigOptionPoints>("printable_area");
    if (!bed_shape_opt) {

        // Here, it is certain that the bed shape is missing, so an infinite one
        // has to be used, but still, the center of bed can be queried
        if (auto center_opt = config.opt<ConfigOptionPoint>("center"))
            return { scaled(center_opt->value) };

        return {};
    }

    return to_points(make_counter_clockwise(bed_shape_opt->values));
}

Points get_bed_shape(const PrintConfig &cfg)
{
    return to_points(make_counter_clockwise(cfg.printable_area.values));
}

Points get_bed_shape(const SLAPrinterConfig &cfg) { return to_points(make_counter_clockwise(cfg.printable_area.values)); }

// bed_exclude_area: one list of "XxY" points, historically read two different ways.
//
//  * As consecutive groups of 4 points, one rectangle each: Bambu's original model. PartPlate's
//    exclusion boxes (the "object fully inside" check and arrange's fixed items), Model.cpp's
//    speed table and Bambu Studio's clearance / brim checks all read it so, and Bambu Studio
//    still does everywhere.
//  * As one polygon: the option's tooltip, upstream Orca's get_bed_excluded_area (#9633, print
//    validation and arrange's bed outline), the timelapse picker and the plate rendering.
//
// Vendor profiles are written for one or the other. A single 4-point rectangle (Bambu, Elegoo,
// Snapmaker, FlyingBear, Qidi Q2 / X-Plus 5) reads the same both ways. Qidi Q1 Pro / X-Max 4 /
// X-Plus 4 and Anycubic Kobra 3 Max list several rectangles and pad the list with repeated points
// so that the groups of 4 stay aligned (the padding makes zero-width connectors when the list is
// read as a polygon). Upstream Orca's Kobra 3 (#10914) is a 10-point ring - the bed outline, then
// the inner outline the other way round - that only makes sense as one polygon: read as
// rectangles its first 4 points are the whole bed, which excluded everything.
//
// The rule: when every complete group of 4 points is an axis-aligned rectangle, or a zero-area
// group (all points on one vertical or horizontal line, the padding), the list is rectangles and
// a trailing partial group is ignored, exactly as the box readers always did. Otherwise it is one
// polygon, filled with the non-zero rule, so an outline plus a reversed inner outline is a ring.
// A list of fewer than 3 points (the default is a single 0x0) excludes nothing.

static bool exclude_group_is_rectangle(const Vec2d *p)
{
    constexpr double eps = EPSILON;
    BoundingBoxf bb;
    for (int i = 0; i < 4; ++i)
        bb.merge(p[i]);
    if (bb.max.x() - bb.min.x() < eps || bb.max.y() - bb.min.y() < eps)
        return true; // zero-area padding
    bool corner_used[4] = { false, false, false, false };
    for (int i = 0; i < 4; ++i) {
        const bool lo_x = std::abs(p[i].x() - bb.min.x()) < eps, hi_x = std::abs(p[i].x() - bb.max.x()) < eps;
        const bool lo_y = std::abs(p[i].y() - bb.min.y()) < eps, hi_y = std::abs(p[i].y() - bb.max.y()) < eps;
        if (!(lo_x || hi_x) || !(lo_y || hi_y))
            return false;
        corner_used[(hi_x ? 1 : 0) + (hi_y ? 2 : 0)] = true;
    }
    return corner_used[0] && corner_used[1] && corner_used[2] && corner_used[3];
}

bool bed_exclude_area_is_rectangles(const Pointfs &points)
{
    if (points.size() < 4)
        return false;
    for (size_t i = 0; i + 4 <= points.size(); i += 4)
        if (!exclude_group_is_rectangle(&points[i]))
            return false;
    return true;
}

// OrcaSlicer #17209 rejects a bed exclusion polygon that is not simple (crossing edges, duplicate
// points, zero area): a crossing outline such as "0x0,6x0,1x220,6x220" (a strip typed in the wrong
// order) excluded the wrong region and cut supports. Upstream's test is "no two edges meet", which
// would also reject the lists Edge reads on purpose: vendor rectangle lists with repeated padding
// points (Bambu's cutter + rail, Qidi, Anycubic) and the Kobra 3 ring, whose connector runs there
// and back. So: a rectangle list (bed_exclude_area_is_rectangles) is valid as it stands, and one
// polygon is valid when its signed area equals the area it fills under the non-zero rule. Any
// crossing of two edges leaves regions of three different winding numbers around the crossing
// point, so the two areas differ; edges that only touch or run back along each other (the ring's
// connector) leave every filled region at the same winding and keep them equal.
bool is_valid_bed_exclude_area(const Pointfs &points)
{
    if (points.size() < 3)
        return false;
    for (const Vec2d &pt : points)
        if (!std::isfinite(pt.x()) || !std::isfinite(pt.y()))
            return false;
    if (bed_exclude_area_is_rectangles(points))
        return true;

    Polygon poly;
    poly.points.reserve(points.size());
    for (const Vec2d &pt : points)
        poly.points.emplace_back(scale_(pt.x()), scale_(pt.y()));
    const double signed_area = std::abs(poly.area());
    if (signed_area <= 0.)
        return false;
    double filled_area = 0.;
    for (const ExPolygon &ex : union_ex(Polygons{ poly }, pftNonZero))
        filled_area += ex.area();
    return std::abs(signed_area - filled_area) <= 1e-7 * filled_area;
}

static BoundingBoxf exclude_group_box(const Pointfs &points, size_t first)
{
    BoundingBoxf bb;
    for (size_t i = first; i < first + 4; ++i)
        bb.merge(points[i]);
    return bb;
}

Polygons bed_exclude_area_polygons(const Pointfs &points)
{
    Polygons out;
    if (points.size() < 3)
        return out;
    // OrcaSlicer #17209: an invalid list excludes nothing rather than the wrong region.
    if (!is_valid_bed_exclude_area(points)) {
        BOOST_LOG_TRIVIAL(warning) << "bed_exclude_area is not a valid polygon, ignored";
        return out;
    }

    if (bed_exclude_area_is_rectangles(points)) {
        for (size_t i = 0; i + 4 <= points.size(); i += 4) {
            const BoundingBoxf bb = exclude_group_box(points, i);
            if (bb.max.x() - bb.min.x() < EPSILON || bb.max.y() - bb.min.y() < EPSILON)
                continue;
            const Point lo(scale_(bb.min.x()), scale_(bb.min.y())), hi(scale_(bb.max.x()), scale_(bb.max.y()));
            out.emplace_back(Points{ lo, Point(hi.x(), lo.y()), hi, Point(lo.x(), hi.y()) });
        }
        return out;
    }

    Polygon poly;
    poly.points.reserve(points.size());
    for (const Vec2d &pt : points)
        poly.points.emplace_back(scale_(pt.x()), scale_(pt.y()));
    // Non-zero fill: the orientation of the whole outline does not matter, a reversed inner
    // outline is a hole, and zero-width connectors vanish.
    for (ExPolygon &ex : union_ex(Polygons{ poly }, pftNonZero)) {
        if (ex.holes.empty()) {
            out.emplace_back(std::move(ex.contour));
            continue;
        }
        // Arrange's fixed items and the GUI's boxes cannot carry holes: cut a holed piece into
        // horizontal slabs between consecutive vertex heights. No vertex lies strictly inside a
        // slab, so the boundary edges crossing a slab are straight across it and, sorted along
        // the slab's middle line, pair up into hole-free trapezoids (rectangles for an
        // axis-aligned ring: the Kobra 3 ring becomes 4 strips). Computed directly rather than
        // by clipping against the slab, which keeps the two sides of a hole joined by a
        // zero-width bridge along the slab edge.
        std::vector<coord_t> ys;
        std::vector<Line>    edges;
        std::vector<const Polygon *> rings{ &ex.contour };
        for (const Polygon &hole : ex.holes)
            rings.emplace_back(&hole);
        for (const Polygon *ring : rings) {
            for (size_t i = 0; i < ring->points.size(); ++i) {
                const Point &a = ring->points[i], &b = ring->points[(i + 1) % ring->points.size()];
                ys.emplace_back(a.y());
                if (a.y() != b.y())
                    edges.emplace_back(a, b);
            }
        }
        sort_remove_duplicates(ys);
        auto x_at = [](const Line &e, double y) {
            return double(e.a.x()) + double(e.b.x() - e.a.x()) * (y - double(e.a.y())) / double(e.b.y() - e.a.y());
        };
        for (size_t k = 0; k + 1 < ys.size(); ++k) {
            const double y0 = double(ys[k]), y1 = double(ys[k + 1]), ym = 0.5 * (y0 + y1);
            std::vector<std::pair<double, const Line *>> crossings;
            for (const Line &e : edges)
                if (std::min(e.a.y(), e.b.y()) <= ys[k] && std::max(e.a.y(), e.b.y()) >= ys[k + 1])
                    crossings.emplace_back(x_at(e, ym), &e);
            std::sort(crossings.begin(), crossings.end(),
                      [](const auto &l, const auto &r) { return l.first < r.first; });
            for (size_t c = 0; c + 1 < crossings.size(); c += 2) {
                const Line &l = *crossings[c].second, &r = *crossings[c + 1].second;
                Polygon trapezoid(Points{ Point(coord_t(std::round(x_at(l, y0))), ys[k]), Point(coord_t(std::round(x_at(r, y0))), ys[k]),
                                          Point(coord_t(std::round(x_at(r, y1))), ys[k + 1]), Point(coord_t(std::round(x_at(l, y1))), ys[k + 1]) });
                trapezoid.remove_duplicate_points();
                if (trapezoid.size() >= 3 && std::abs(trapezoid.area()) > 0.)
                    out.emplace_back(std::move(trapezoid));
            }
        }
    }
    return out;
}

std::vector<BoundingBoxf> bed_exclude_area_boxes(const Pointfs &points)
{
    std::vector<BoundingBoxf> out;
    if (points.size() < 3 || !is_valid_bed_exclude_area(points))
        return out;
    if (bed_exclude_area_is_rectangles(points)) {
        // Unscaled and unfiltered, so a rectangle list gives exactly the boxes PartPlate always
        // built (zero-area padding boxes included: arrange inflates them).
        for (size_t i = 0; i + 4 <= points.size(); i += 4)
            out.emplace_back(exclude_group_box(points, i));
        return out;
    }
    for (const Polygon &piece : bed_exclude_area_polygons(points)) {
        BoundingBoxf bb;
        for (const Point &pt : piece.points)
            bb.merge(Vec2d(unscale_(pt.x()), unscale_(pt.y())));
        out.emplace_back(bb);
    }
    return out;
}

Polygons get_bed_excluded_area(const PrintConfig& cfg)
{
    return bed_exclude_area_polygons(cfg.bed_exclude_area.values);
}

Polygon get_bed_shape_with_excluded_area(const PrintConfig& cfg)
{
    Polygon bed_poly;
    bed_poly.points = get_bed_shape(cfg);

    Polygons exclude_polys = get_bed_excluded_area(cfg);
    auto tmp = diff({ bed_poly }, exclude_polys);
    if (!tmp.empty()) bed_poly = tmp[0];
    return bed_poly;
}
bool has_skirt(const DynamicPrintConfig& cfg)
{
    auto opt_skirt_height = cfg.option("skirt_height");
    auto opt_skirt_loops = cfg.option("skirt_loops");
    auto opt_draft_shield = cfg.option("draft_shield");
    return (opt_skirt_height && opt_skirt_height->getInt() > 0 && opt_skirt_loops && opt_skirt_loops->getInt() > 0)
        || (opt_draft_shield && opt_draft_shield->getInt() != dsDisabled);
}
float get_real_skirt_dist(const DynamicPrintConfig& cfg) {
    if (!has_skirt(cfg)) return 0.f;

    float dist = cfg.opt_float("skirt_distance");

    int loops = cfg.opt_int("skirt_loops");
    auto opt_draft_shield = cfg.option("draft_shield");
    if (opt_draft_shield && opt_draft_shield->getInt() != dsDisabled && loops == 0) {
        loops = 1;
    }

    float nozzle = 0.4f;
    auto* nd = cfg.opt<ConfigOptionFloats>("nozzle_diameter");
    if (nd && !nd->values.empty())
        nozzle = *std::max_element(nd->values.begin(), nd->values.end());

    // Orca #17416: a line width can be a percent of the nozzle diameter ("120%" is not 120 mm).
    auto line_width = [&](const char *key) -> float {
        const ConfigOption *opt = cfg.option(key);
        if (const auto *width = dynamic_cast<const ConfigOptionFloatOrPercent *>(opt))
            return float(width->get_abs_value(nozzle));
        return opt ? float(opt->getFloat()) : 0.f;
    };
    float width = line_width("initial_layer_line_width");
    if (width <= 0.f) {
        width = line_width("line_width");
    }
    if (width <= 0.f) {
        width = nozzle;
    }

    return dist + loops * width;
}

static bool is_XL_printer(const std::string& printer_notes)
{
    return boost::algorithm::contains(printer_notes, "PRINTER_VENDOR_PRUSA3D")
        && boost::algorithm::contains(printer_notes, "PRINTER_MODEL_XL");
}

bool is_XL_printer(const DynamicPrintConfig &cfg)
{
    auto *printer_notes = cfg.opt<ConfigOptionString>("printer_notes");
    return printer_notes && is_XL_printer(printer_notes->value);
}

bool is_XL_printer(const PrintConfig &cfg)
{
    return is_XL_printer(cfg.printer_notes.value);
}

bool is_snapmaker_toolchanger(const ConfigBase &cfg)
{
    const ConfigOptionString *model = cfg.option<ConfigOptionString>("printer_model");
    if (model == nullptr || !boost::algorithm::icontains(model->value, "Snapmaker"))
        return false;
    const ConfigOptionFloats *nozzles = cfg.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzles == nullptr || nozzles->values.size() < 2)
        return false;
    // An AMS / single-nozzle multi-material machine has one physical toolhead, so there is nothing
    // per-toolhead to unload.
    const ConfigOptionBool *semm = cfg.option<ConfigOptionBool>("single_extruder_multi_material");
    return semm == nullptr || !semm->value;
}

bool is_identical_multi_extruder_printer(const ConfigBase &cfg)
{
    // More than one physical toolhead...
    const auto *nozzles = dynamic_cast<const ConfigOptionVectorBase *>(cfg.option("nozzle_diameter"));
    if (nozzles == nullptr || nozzles->size() < 2)
        return false;

    // ...each holding its own filament (an AMS machine has one head and many spools)...
    const ConfigOptionBool *semm = cfg.option<ConfigOptionBool>("single_extruder_multi_material");
    if (semm != nullptr && semm->value)
        return false;

    // ...and all of the same kind. A machine with two different extruder variants is a grouping
    // machine (H2D/H2C/X2D): its filament->nozzle assignment is computed by ToolOrdering, and
    // this identity map must not pre-empt it. Mirrors
    // DynamicPrintConfig::support_different_extruders(), which is that path's own gate - including
    // its two-extruder limit: a larger toolchanger is never grouped, whatever variants it lists.
    if (const auto *variants = cfg.option<ConfigOptionStrings>("extruder_variant_list"); variants != nullptr && nozzles->size() <= 2) {
        std::set<std::string> variant_set;
        const int             n = std::min<int>((int) nozzles->size(), (int) variants->values.size());
        for (int i = 0; i < n; ++i) {
            std::vector<std::string> list;
            boost::split(list, variants->get_at(i), boost::is_any_of(","), boost::token_compress_on);
            variant_set.insert(list.begin(), list.end());
        }
        if (variant_set.size() > 1)
            return false;
    }

    return true;
}

std::vector<int> identity_filament_map(const ConfigBase &cfg, size_t filament_count)
{
    std::vector<int> map;
    if (filament_count == 0 || !is_identical_multi_extruder_printer(cfg))
        return map;

    const auto *nozzles = dynamic_cast<const ConfigOptionVectorBase *>(cfg.option("nozzle_diameter"));
    const size_t extruders = nozzles != nullptr ? nozzles->size() : 0;
    if (extruders < 2)
        return map;

    map.reserve(filament_count);
    for (size_t i = 0; i < filament_count; ++i)
        map.push_back(int(i % extruders) + 1); // 1-based, wrapping past the last toolhead
    return map;
}

int identity_filament_group(const ConfigBase &cfg, int filament_id)
{
    if (filament_id < 0)
        return 0;
    const auto  *colours = dynamic_cast<const ConfigOptionVectorBase *>(cfg.option("filament_colour"));
    const size_t filament_count = colours != nullptr ? colours->size() : 0;
    const std::vector<int> map = identity_filament_map(cfg, filament_count);
    return size_t(filament_id) < map.size() ? map[size_t(filament_id)] - 1 : 0; // the map is 1-based
}
} // namespace Slic3r

#include <cereal/types/polymorphic.hpp>
CEREAL_REGISTER_TYPE(Slic3r::DynamicPrintConfig)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Slic3r::DynamicConfig, Slic3r::DynamicPrintConfig)
