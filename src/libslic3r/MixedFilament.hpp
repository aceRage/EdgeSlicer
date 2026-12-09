#pragma once
#ifndef slic3r_MixedFilament_hpp_
#define slic3r_MixedFilament_hpp_

#include <array>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>

namespace Slic3r {

class PrintObject;

std::vector<int> fill_continuous_layer_range(const std::vector<int> &sorted_layers);

// ---------------------------------------------------------------------------
// Custom Z-gradient curve (Bambu Studio style "Material Ratio vs Model Height").
//
// A curve is a list of control points (x, y), both in [0, 1]:
//   x = normalized height inside the gradient run (0 = bottom, 1 = top)
//   y = share of component A at that height (1 = pure A, 0 = pure B)
// Points are kept sorted by x with x = 0 and x = 1 always present. An empty
// curve means "linear from gradient_start to gradient_end" (legacy behavior).
// Evaluation uses monotone cubic (Fritsch-Carlson) interpolation, so the curve
// is smooth through every point but never overshoots between two of them.
struct MixedGradientCurvePoint
{
    float x = 0.f;
    float y = 0.f;
    bool operator==(const MixedGradientCurvePoint &rhs) const { return x == rhs.x && y == rhs.y; }
    bool operator!=(const MixedGradientCurvePoint &rhs) const { return !(*this == rhs); }
};
using MixedGradientCurve = std::vector<MixedGradientCurvePoint>;

inline constexpr size_t kMixedGradientCurveMaxPoints = 16;
// Two control points closer than this in x are merged into one.
inline constexpr float  kMixedGradientCurveMinDx     = 0.01f;

// Clamp every point into [0,1]x[0,1], sort by x, merge points closer than
// kMixedGradientCurveMinDx, add flat end points at x = 0 / x = 1 when missing,
// and cap the point count. Returns an empty curve for empty input.
MixedGradientCurve normalize_mixed_gradient_curve(const MixedGradientCurve &curve);

// Share of component A at normalized height t (clamped to [0,1]).
// `curve` must be normalized; an empty curve returns 0.5.
float evaluate_mixed_gradient_curve(const MixedGradientCurve &curve, float t);

// True when the curve is just a straight line between its two end points
// (so the legacy start/end pair represents it exactly).
bool mixed_gradient_curve_is_linear(const MixedGradientCurve &curve);

// Edge project format: "x:y_x:y_..." (4 decimals, no ',', ';' or '/' so it
// fits inside a mixed_filament_definitions row token).
std::string        encode_mixed_gradient_curve(const MixedGradientCurve &curve);
MixedGradientCurve decode_mixed_gradient_curve(const std::string &encoded);

// Bambu Studio 3MF format (filament_mixed_gradient_curve): "x,y|x,y|...".
std::string        encode_bambu_gradient_curve(const MixedGradientCurve &curve);
MixedGradientCurve decode_bambu_gradient_curve(const std::string &encoded);

// ---------------------------------------------------------------------------
// Multi-colour Z gradient ("colour stops").
//
// An ordered list of physical filaments along the gradient run. Stop i holds
// its filament at 100 % over [hold_lo, hold_hi] (normalized height, 0..1);
// between stop i's hold_hi and stop i+1's hold_lo the two blend along a
// transition curve (y = share of stop i, x = position inside the transition;
// empty = linear 1 -> 0). Each layer therefore mixes at most two filaments.
// The first stop's hold starts at 0 and the last stop's ends at 1.
//
// A row with 3+ stops stores them in MixedFilament::gradient_stops. Two-colour
// gradients keep the legacy component_a/component_b + gradient_curve form;
// mixed_gradient_stops_to_curve() / mixed_gradient_curve_to_stops() convert.
struct MixedGradientStop
{
    unsigned int filament = 0; // 1-based physical filament id
    float        hold_lo  = 0.f;
    float        hold_hi  = 0.f;
    bool operator==(const MixedGradientStop &rhs) const
    {
        return filament == rhs.filament && hold_lo == rhs.hold_lo && hold_hi == rhs.hold_hi;
    }
    bool operator!=(const MixedGradientStop &rhs) const { return !(*this == rhs); }
};
using MixedGradientStops = std::vector<MixedGradientStop>;

inline constexpr size_t kMixedGradientMaxStops = 8;

// Clamp holds into [0,1], keep them ordered (lo <= hi <= next lo), pin the
// first stop's hold_lo to 0 and the last stop's hold_hi to 1, drop stops with
// filament 0 and cap the count. `curves` (one per transition) is resized to
// stops - 1 and each curve normalized.
void normalize_mixed_gradient_stops(MixedGradientStops &stops, std::vector<MixedGradientCurve> &curves);

// Share of each stop's filament at normalized height t, as (filament, share)
// pairs aligned with `stops` (shares sum to 1; at most two are non-zero).
std::vector<std::pair<unsigned int, float>> evaluate_mixed_gradient_stops(const MixedGradientStops              &stops,
                                                                          const std::vector<MixedGradientCurve> &curves,
                                                                          float                                  t);

// Two stops <-> the legacy single curve (share of the first stop over the whole run).
MixedGradientCurve mixed_gradient_stops_to_curve(const MixedGradientStops &stops, const std::vector<MixedGradientCurve> &curves);
void mixed_gradient_curve_to_stops(unsigned int a, unsigned int b, const MixedGradientCurve &curve,
                                   MixedGradientStops &stops, std::vector<MixedGradientCurve> &curves);

// Row token bodies: stops "f:lo:hi_f:lo:hi..." (token "rs"), transition curve "<i>~x:y_x:y" (token "rk").
std::string        encode_mixed_gradient_stops(const MixedGradientStops &stops);
MixedGradientStops decode_mixed_gradient_stops(const std::string &encoded);

enum class MixedFilamentAutoGradientAction : uint8_t { Disable, Generate, Confirm };
enum class MixedFilamentAutoGradientChoice : int8_t { Ask = -1, DoNotGenerate = 0, Generate = 1 };

constexpr MixedFilamentAutoGradientAction mixed_filament_auto_gradient_action(bool   auto_generate_enabled,
                                                                              MixedFilamentAutoGradientChoice remembered_choice,
                                                                              size_t remembered_physical_count,
                                                                              size_t num_physical)
{
    if (!auto_generate_enabled)
        return MixedFilamentAutoGradientAction::Disable;
    if (num_physical <= 4)
        return MixedFilamentAutoGradientAction::Generate;
    if (remembered_physical_count == num_physical) {
        if (remembered_choice == MixedFilamentAutoGradientChoice::Generate)
            return MixedFilamentAutoGradientAction::Generate;
        if (remembered_choice == MixedFilamentAutoGradientChoice::DoNotGenerate)
            return MixedFilamentAutoGradientAction::Disable;
    }
    return MixedFilamentAutoGradientAction::Confirm;
}

// Snap #1008 (final): automatic mixed-color match keeps every participating
// component at least 15%. With a 100% total the structural caps are 85% (two
// colors) and 70% (three colors). Automatic search uses the two-color cap so
// the triple bound falls out of the remaining weight. Manual search keeps the
// legacy 0%–100% range; the same recommended bounds are the post-match
// advisory so a valid 85% two-color recipe is not flagged, while 10% or an
// 85% three-color recipe is. Zero weight is an excluded color, not below 15%.
// Recipes land in MixedFilamentManager (never filament_is_mixed).
inline constexpr int    kMixedColorMatchMinComponentPercent       = 15;
inline constexpr int    kMixedColorMatchMaxPairComponentPercent   = 85;
inline constexpr int    kMixedColorMatchMaxMultiComponentPercent  = 70;
inline constexpr int    kMixedColorMatchManualMinComponentPercent = 0;
inline constexpr int    kMixedColorMatchManualMaxComponentPercent = 100;
inline constexpr size_t kMixedColorMatchMultiColorComponentCount  = 3;

inline constexpr int mixed_color_match_search_min_percent(bool manual)
{
    return manual ? kMixedColorMatchManualMinComponentPercent : kMixedColorMatchMinComponentPercent;
}

inline constexpr int mixed_color_match_search_max_percent(bool manual)
{
    return manual ? kMixedColorMatchManualMaxComponentPercent : kMixedColorMatchMaxPairComponentPercent;
}

inline constexpr int mixed_color_match_max_component_percent(size_t active_components)
{
    if (active_components >= kMixedColorMatchMultiColorComponentCount)
        return kMixedColorMatchMaxMultiComponentPercent;
    return kMixedColorMatchMaxPairComponentPercent;
}

// Manual post-match advisory. Zero means this physical filament is not part of
// the recipe after project-wide ID remapping; it is not a participating color
// below 15%.
inline bool mixed_color_match_weight_outside_recommended(int weight, size_t active_components)
{
    if (weight == 0)
        return false;
    return weight < kMixedColorMatchMinComponentPercent || weight > mixed_color_match_max_component_percent(active_components);
}

inline bool mixed_color_match_weights_outside_recommended(const std::vector<int> &weights)
{
    size_t active_components = 0;
    for (int weight : weights)
        if (weight > 0)
            ++active_components;
    for (int weight : weights)
        if (mixed_color_match_weight_outside_recommended(weight, active_components))
            return true;
    return false;
}

// Manual matching may remap recipe component IDs to project-wide filament IDs
// that exceed the current physical-slot count. Size the advisory weight vector
// by the largest referenced ID so remapped participants are not truncated.
inline size_t mixed_color_match_advisory_weight_count(size_t                           num_physical,
                                                      unsigned int                     component_a,
                                                      unsigned int                     component_b,
                                                      const std::vector<unsigned int> &gradient_ids = {})
{
    size_t weight_count = num_physical;
    weight_count        = std::max(weight_count, static_cast<size_t>(component_a));
    weight_count        = std::max(weight_count, static_cast<size_t>(component_b));
    for (unsigned int id : gradient_ids)
        weight_count = std::max(weight_count, static_cast<size_t>(id));
    return weight_count;
}

// Represents a virtual "mixed" filament created from physical filaments
// (layer cadence and/or same-layer interleaved stripe distribution). Display
// colour blending uses FilamentMixer  so pair previews better
//  match expected print mixing 
// (for example Blue+Yellow -> Green, Red+Yellow -> Orange, Red+Blue -> Purple). 
// Legacy RYB code is retained in source for reference only.
struct MixedFilament
{
    enum DistributionMode : uint8_t {
        LayerCycle = 0,
        SameLayerPointillisme = 1,
        Simple = 2,
        // Phase 3 (sub-triangle resolution): the row's mix weights vary in XY across a fill
        // segment, sampled from `image_fill_ref` at extrusion-width resolution and dithered
        // between the nearest reachable mixes, the way SameLayerPointillisme already splits a
        // painted mask - except the split boundary comes from the image, not from painted
        // triangles. See docs/superpowers/specs/2026-09-07-imagemap-phase3-imagerow.md.
        ImageWeighted = 3
    };

    // 1-based physical filament IDs that are combined.
    unsigned int component_a = 1;
    unsigned int component_b = 2;

    // Persistent row identity used to keep painted virtual-tool assignments
    // stable even when the visible mixed-filament list is rebuilt.
    uint64_t stable_id = 0;

    // Layer-alternation ratio.  With ratio_a = 2, ratio_b = 1 the cycle is
    // A, A, B, A, A, B, ...
    int ratio_a = 1;
    int ratio_b = 1;

    // Blend percentage of component B in [0..100].
    int mix_b_percent = 50;

    // Optional manual pattern for this mixed filament.
    // Legacy format (no '/'): each '1'-'9' char is a token.
    //   '1'=>component_a, '2'=>component_b, '3'-'9'=>direct physical IDs.
    // Modern format (with '/'): '/' separates tokens, multi-digit IDs supported.
    //   e.g. "1/10/2/11/12". Comma separates per-perimeter groups.
    std::string manual_pattern;

    // Optional explicit gradient multi-color component list, encoded as
    // compact physical filament IDs (for example "123" -> filaments 1,2,3).
    // Interleaved stripe mode is active for gradient rows only when this list has 3+ IDs.
    std::string gradient_component_ids;
    // Optional explicit multi-color weights aligned with gradient_component_ids.
    // Compact integer list joined by '/': for example "50/25/25".
    std::string gradient_component_weights;

    // Legacy compatibility flag from earlier prototype serialization.
    bool pointillism_all_filaments = false;

    // How this mixed row is distributed:
    // - LayerCycle: one filament per layer based on cadence.
    // - SameLayerPointillisme: split painted masks in XY on each layer.
    // - ImageWeighted: split fill segments in XY on each layer by sampling `image_fill_ref`.
    int distribution_mode = int(Simple);

    // ImageWeighted only: a hex-encoded ImageFillParams::to_string() (ImageFill.hpp) - the
    // phase 2 asset hash plus the projection that samples it. Hex, not the raw string, because
    // ImageFillParams::to_string() uses ';' and ',' as field separators, both of which are
    // already the row/field separators MixedFilamentManager::serialize_custom_entries uses for
    // the project-config string this struct rides on. Empty for every other mode. Decode with
    // MixedFilamentManager::decode_image_fill_ref(), then ImageFillParams::from_string().
    std::string image_fill_ref;

    // Optional Local-Z cap for this mixed row. 0 disables the cap.
    int local_z_max_sublayers = 0;

    // Mixed color sublayer (design_mixed_color_sublayer.md 3a, D1): how this row splits a layer.
    // 0 = Auto (the process keys enable_mixed_color_sublayer / dithering_local_z_mode decide),
    // 1 = Cadence (whole-layer alternation), 2 = Subdivide (Edge Local-Z), 3 = Ratio (Bambu Studio's
    // mixed color sublayer: one pass per component, height = ratio x layer height). See
    // MixedSublayer.hpp. Serialized as "sm<n>" only when not Auto, so older rows stay byte-identical.
    int sublayer_method = 0;
    // D4: false = alternate the start component every layer (fewer tool changes), true = Bambu Studio's
    // fixed ascending physical-id order. Serialized as "so1" only when set.
    bool sublayer_bs_order = false;

    static constexpr float k_default_gradient_dominant = 0.8f;  // Dominant component ratio
    static constexpr float k_default_gradient_minority = 0.2f;  // Minority component ratio
    static constexpr float k_min_gradient_difference   = 0.05f; // Minimum difference for valid gradient
    
    bool  gradient_enabled = false;
    float gradient_start = k_default_gradient_dominant;
    float gradient_end   = k_default_gradient_minority;
    // Optional custom curve (see MixedGradientCurve). Empty = linear
    // gradient_start -> gradient_end. When set, gradient_start/gradient_end
    // mirror the curve's end points (clamped to 0.01..0.99) so code that only
    // reads the pair (badges, Bambu export range) still sees the direction.
    // Serialized as "rc<x:y_x:y...>" only when non-linear.
    MixedGradientCurve gradient_curve;
    // Restart the gradient for each part (model volume) by that part's own
    // height instead of running it once across the object. Serialized "rp1".
    bool  gradient_per_part = false;
    // Multi-colour gradient (see MixedGradientStop): 3+ stops, or empty for a
    // two-colour row. When set, component_a/component_b mirror the first two
    // distinct stop filaments (older builds print that pair), gradient_enabled
    // is on and the row prints with the Ratio sub-layer method.
    // Serialized as "rs<stops>" plus "rk<i>~<curve>" per non-linear transition.
    MixedGradientStops              gradient_stops;
    std::vector<MixedGradientCurve> gradient_stop_curves;

    bool has_gradient_stops() const { return gradient_stops.size() >= 3; }

    // Share of component A at normalized height t of the gradient run, from
    // the curve when set, otherwise linear start -> end.
    float gradient_ratio_a_at(float t) const;

    // Additional XY surface offsets, in mm, applied when this mixed row
    // resolves to component A or B for an entire layer. Positive values
    // contract inward; negative values expand outward.
    float component_a_surface_offset = 0.f;
    float component_b_surface_offset = 0.f;

    // Whether this mixed filament is enabled (available for assignment).
    bool enabled = true;

    // True when this mixed filament row was deleted from UI and should stay hidden.
    bool deleted = false;

    // True when this row was user-created (custom) instead of auto-generated.
    bool custom = false;

    // True when this row originated from an auto-generated pair. This remains
    // true even after editing so delete logic can keep the base auto pair
    // tombstoned instead of letting regeneration resurrect it.
    bool origin_auto = false;

    // UI mode that created this row (-1=unknown/legacy, 0=RATIO, 1=CYCLE, 2=MATCH, 3=GRADIENT).
    int ui_mode = -1;

    // Computed display colour as "#RRGGBB".
    std::string display_color;

    bool operator==(const MixedFilament &rhs) const
    {
        constexpr float k_surface_offset_epsilon = 1e-6f;
        constexpr float k_gradient_epsilon       = 1e-4f;
        return component_a == rhs.component_a &&
               component_b == rhs.component_b &&
               stable_id   == rhs.stable_id   &&
               ratio_a     == rhs.ratio_a     &&
               ratio_b     == rhs.ratio_b     &&
               mix_b_percent == rhs.mix_b_percent &&
               manual_pattern == rhs.manual_pattern &&
               gradient_component_ids == rhs.gradient_component_ids &&
               gradient_component_weights == rhs.gradient_component_weights &&
               pointillism_all_filaments == rhs.pointillism_all_filaments &&
               distribution_mode == rhs.distribution_mode &&
               image_fill_ref == rhs.image_fill_ref &&
               local_z_max_sublayers == rhs.local_z_max_sublayers &&
               sublayer_method == rhs.sublayer_method &&
               sublayer_bs_order == rhs.sublayer_bs_order &&
               gradient_enabled == rhs.gradient_enabled &&
               std::abs(gradient_start - rhs.gradient_start) <= k_gradient_epsilon &&
               std::abs(gradient_end   - rhs.gradient_end)   <= k_gradient_epsilon &&
               gradient_curve == rhs.gradient_curve &&
               gradient_per_part == rhs.gradient_per_part &&
               gradient_stops == rhs.gradient_stops &&
               gradient_stop_curves == rhs.gradient_stop_curves &&
               std::abs(component_a_surface_offset - rhs.component_a_surface_offset) <= k_surface_offset_epsilon &&
               std::abs(component_b_surface_offset - rhs.component_b_surface_offset) <= k_surface_offset_epsilon &&
               enabled      == rhs.enabled &&
               deleted      == rhs.deleted &&
               custom       == rhs.custom &&
               origin_auto  == rhs.origin_auto &&
               ui_mode      == rhs.ui_mode;
    }
    bool operator!=(const MixedFilament &rhs) const { return !(*this == rhs); }
};

struct MixedFilamentPreviewSettings
{
    double nominal_layer_height { 0.2 };
    double mixed_lower_bound { 0.04 };
    double mixed_upper_bound { 0.16 };
    double preferred_a_height { 0.0 };
    double preferred_b_height { 0.0 };
    bool   local_z_mode { false };
    bool   local_z_direct_multicolor { false };
    size_t wall_loops { 1 };
};

struct MixedFilamentDisplayContext
{
    size_t                       num_physical { 0 };
    std::vector<std::string>     physical_colors;
    std::vector<double>          nozzle_diameters;
    MixedFilamentPreviewSettings preview_settings;
    bool                         component_bias_enabled { false };
};

int mixed_filament_effective_local_z_preview_mix_b_percent(const MixedFilament               &mf,
                                                           const MixedFilamentPreviewSettings &preview_settings);
bool mixed_filament_supports_bias_apparent_color(const MixedFilament               &mf,
                                                 const MixedFilamentPreviewSettings &preview_settings,
                                                 bool                                bias_mode_enabled);
std::pair<int, int> mixed_filament_apparent_pair_percentages(const MixedFilament               &mf,
                                                             const MixedFilamentPreviewSettings &preview_settings,
                                                             const std::vector<double>          &nozzle_diameters,
                                                             bool                                bias_mode_enabled);
std::string compute_mixed_filament_display_color(const MixedFilament &entry, const MixedFilamentDisplayContext &context);

// ---------------------------------------------------------------------------
// MixedFilamentManager
//
// Owns the list of mixed filaments and provides helpers used by the slicing
// pipeline to resolve virtual IDs back to physical extruders.
//
// Virtual filament IDs are numbered starting at (num_physical + 1).  For a
// 4-extruder printer the first mixed filament has ID 5, the second 6, etc.
// ---- Batch Match Mapping ----

/// Lightweight wx-free entry for batch-inserting matched filaments.
/// The GUI layer populates this from ColorMappingEntry, then passes
/// to MixedFilamentManager::add_batch_custom_filaments().
struct MixedFilamentBatchEntry
{
    unsigned int component_a     = 1;
    unsigned int component_b     = 2;
    int          mix_b_percent   = 50;
    std::string  manual_pattern;
    std::string  gradient_component_ids;
    std::string  gradient_component_weights;
    int          distribution_mode = int(MixedFilament::Simple);
    bool         gradient_enabled  = false;
    float        gradient_start    = MixedFilament::k_default_gradient_dominant;
    float        gradient_end      = MixedFilament::k_default_gradient_minority;
    std::string  display_color;   // pre-computed "#RRGGBB" hex
};

// ---------------------------------------------------------------------------
class MixedFilamentManager
{
public:
    MixedFilamentManager() = default;

    static void set_auto_generate_enabled(bool enabled);
    static bool auto_generate_enabled();

    // ---- Auto-generation ------------------------------------------------

    // Rebuild the mixed-filament list from the current set of physical
    // filament colours.  Generates all C(N,2) pairwise combinations.
    // Previous ratio/enabled state is preserved when a combination still
    // exists.
    void auto_generate(const std::vector<std::string> &filament_colours);

    // Remove a physical filament (1-based ID) from the mixed list.
    // Any mixed filament that contains the removed component is deleted.
    // Remaining component IDs are shifted down to stay aligned with physical IDs.
    void remove_physical_filament(unsigned int deleted_filament_id);

    // Add a custom mixed filament.
    void add_custom_filament(unsigned int component_a, unsigned int component_b, int mix_b_percent, const std::vector<std::string> &filament_colours);

    // Batch-insert custom mixed filaments from a match-mapping operation.
    // Each entry is fully specified except `stable_id`, which is allocated internally.
    // Entries exceeding `MAXIMUM_FILAMENT_NUMBER` are silently dropped.
    // All entries receive `ui_mode = 2` (MATCH), `custom = true`.
    // Calls `refresh_display_colors()` exactly once after all inserts.
    // If `out_assigned_ids` is non-null it is filled with one entry per input
    // `entries[i]`: the 1-based virtual filament id actually created, or 0 when
    // the entry was dropped (cap reached, or invalid components).
    void add_batch_custom_filaments(
        const std::vector<MixedFilamentBatchEntry>& entries,
        const std::vector<std::string>&             filament_colours,
        std::vector<unsigned int>*                  out_assigned_ids = nullptr);

    // Remove all custom rows, keep auto-generated ones.
    void clear_custom_entries();

    // Clean up deleted mixed filaments from memory.
    // This should be called after serializing to remove deleted entries that are no longer needed.
    void cleanup_deleted_entries();

    // Recompute cadence ratios from gradient settings.
    // gradient_mode: 0 = Layer cycle weighted, 1 = Height weighted.
    void apply_gradient_settings(int   gradient_mode,
                                 float lower_bound,
                                 float upper_bound,
                                 bool  advanced_dithering = false);

    // Persist mixed rows, including auto/deleted state, into the compact
    // project-settings string.
    std::string serialize_custom_entries();
    void load_custom_entries(const std::string &serialized, const std::vector<std::string> &filament_colours);

    // Drop serialized mixed rows whose components (or gradient/pattern tokens)
    // reference physical IDs beyond num_physical. Valid custom rows that still
    // fit are kept verbatim. Empty input, or fewer than two physical slots,
    // yields an empty string — mixed pairs cannot exist in that state.
    // Edge analog of Orca #15728 resize_mixed_filament_metadata (truncate stale
    // tails before grow); this project does not use filament_is_mixed arrays.
    static std::string clamp_serialized_entries_to_physical_count(const std::string &serialized, size_t num_physical);

    // ---- Pattern string functions -------------------------------------------
    // Normalize a manual mixed-pattern string into canonical form.
    // Format: digits 1-9 for IDs 1-9, [N] for IDs >= 10, comma for group separator.
    // Returns empty string if invalid.
    static std::string normalize_manual_pattern(const std::string &pattern);
    static int         mix_percent_from_manual_pattern(const std::string &pattern);

    // Tokenize a single pattern group (no commas) into token strings.
    // Handles single-digit and bracket ([N]) tokens.
    static std::vector<std::string> split_pattern_group_to_tokens(const std::string &group, size_t num_physical);

    // Map a string token to a physical extruder ID.
    // "1" => component_a, "2" => component_b, "3"+ => direct physical ID.
    static unsigned int physical_filament_from_token(const std::string &token, const MixedFilament &mf, size_t num_physical);

    // Split a normalized pattern string by comma into group strings.
    static std::vector<std::string> split_pattern_groups(const std::string &pattern);

    // ---- Gradient component ID encoding / decoding ------------------------

    // Maximum number of physical filaments supported by the encoding.
    static constexpr size_t kMaxPhysicalFilaments = 64;

    // Encode filament IDs (1-based) to a compact string.
    // Legacy format (all IDs ≤ 9):  concatenated single chars, e.g. "132".
    // Extended format (any ID > 9): '/' separated decimals, e.g. "1/12/3".
    // Single-ID extended uses leading '/' to disambiguate, e.g. "/12".
    static std::string encode_gradient_component_ids(const std::vector<unsigned int> &ids);

    // Decode a gradient_component_ids string to a vector of filament IDs (1-based).
    // Handles both legacy and extended formats.  When num_physical > 0 each ID is
    // validated to be ≤ num_physical.
    static std::vector<unsigned int> decode_gradient_component_ids(const std::string &components,
                                                                   size_t             num_physical = 0);

    // Expand virtual mixed-filament IDs into the physical IDs MixedFilamentManager::resolve
    // can actually pick: pattern tokens (and component_a if any token is unmapped, or if none
    // map) when a pattern is set; gradient ids when there are 3+ of them and the mode is not
    // Simple; otherwise component_a/component_b. IDs ≤ num_physical are left unchanged. The
    // caller is responsible for re-sorting and re-deduplicating after the call.
    void expand_virtual_extruder_ids(std::vector<int> &ids, size_t num_physical) const;

    // 0-based counterpart used by Print::extruders() / GCodeWriter::set_extruders.
    // Converts to 1-based, expands mixed virtual IDs, drops anything that is
    // still outside the physical range, then sorts and unique's in place.
    void expand_0based_extruder_ids(std::vector<unsigned int> &ids, size_t num_physical) const;

    // Normalize a gradient_component_ids string to canonical form.
    // Canonical form uses legacy encoding when all IDs ≤ 9, extended otherwise.
    static std::string normalize_gradient_component_ids(const std::string &components);

    // ---- Queries --------------------------------------------------------

    // True when `filament_id` (1-based) refers to a mixed filament.
    bool is_mixed(unsigned int filament_id, size_t num_physical) const
    {
        return mixed_index_from_filament_id(filament_id, num_physical) >= 0;
    }

    // Z gradient on whole layers: the component (1-based) that `object`'s layer at `layer_print_z` prints with
    // when the row is a two-component gradient (is_simple_gradient) and the object's Local-Z sub-layer plan, if it
    // has one, leaves this layer whole (a plan carries gradients itself; a Ratio plan never splits the first
    // layer). Component A's share ramps from gradient_start at the bottom of the
    // object to gradient_end at its top (mixed_z_gradient_layer_picks). A colour-stop row on a layer where no region
    // prints both its walls and its solid infill on the row (walls / outer wall only, "Filament for Features") takes
    // its stops' pick instead (mixed_z_gradient_stop_layer_picks), plan or not. 0 when none of this applies, so the
    // caller keeps its ordinary resolution.
    unsigned int resolve_z_gradient(unsigned int       filament_id,
                                    size_t             num_physical,
                                    const PrintObject *object,
                                    float              layer_print_z) const;

    // Resolve a mixed filament ID to a physical extruder (1-based) for the
    // given layer context. Returns `filament_id` unchanged when it is not a
    // mixed filament.
    unsigned int resolve(unsigned int filament_id,
                         size_t       num_physical,
                         int          layer_index,
                         float        layer_print_z = 0.f,
                         float        layer_height  = 0.f,
                         bool         force_height_weighted = false,
                         const PrintObject* current_object = nullptr) const;
    unsigned int resolve_perimeter(unsigned int filament_id,
                                   size_t       num_physical,
                                   int          layer_index,
                                   int          perimeter_index,
                                   float        layer_print_z = 0.f,
                                   float        layer_height  = 0.f,
                                   bool         force_height_weighted = false,
                                   const PrintObject* current_object = nullptr) const;
    // Resolve the filament ID that should own painted regions on this layer.
    // Modes that require virtual identity later in G-code generation keep the
    // original mixed ID; ordinary mixed rows collapse to the current physical
    // extruder so adjacent same-tool regions can merge.
    unsigned int effective_painted_region_filament_id(unsigned int filament_id,
                                                      size_t       num_physical,
                                                      int          layer_index,
                                                      float        layer_print_z = 0.f,
                                                      float        layer_height  = 0.f,
                                                      float        layer_height_a = 0.f,
                                                      float        layer_height_b = 0.f,
                                                      float        base_layer_height = 0.2f) const;
    float component_surface_offset(unsigned int filament_id,
                                   size_t       num_physical,
                                   int          layer_index,
                                   float        layer_print_z = 0.f,
                                   float        layer_height  = 0.f,
                                   bool         force_height_weighted = false) const;
    std::vector<unsigned int> ordered_perimeter_extruders(unsigned int filament_id,
                                                          size_t       num_physical,
                                                          int          layer_index,
                                                          float        layer_print_z = 0.f,
                                                          float        layer_height  = 0.f,
                                                          bool         force_height_weighted = false) const;

    // Map virtual filament ID (1-based, after physical IDs) to index into
    // m_mixed. Virtual IDs enumerate enabled mixed rows only.
    int mixed_index_from_filament_id(unsigned int filament_id, size_t num_physical) const;

    // The inverse of mixed_index_from_filament_id(): the virtual filament id an ENABLED,
    // non-deleted row at m_mixed[index] would be addressed by right now (0 if index is out of
    // range, or the row at it is disabled/deleted, since a disabled row has no virtual id at
    // all - see mixed_index_from_filament_id's own "enabled rows only" comment). Callers that
    // just pushed a new row (e.g. GUI code binding a freshly created row to a part's own
    // solid_infill_filament) know its index (mixed_filaments().size() - 1) but not, without
    // walking every row before it, which virtual id that resolves to today.
    unsigned int filament_id_from_mixed_index(size_t index, size_t num_physical) const;

    // Blend N colours using weighted FilamentMixer blending.
    // color_percents: vector of (hex_color, percent) where percents sum to 100.
    static std::string blend_color_multi(
        const std::vector<std::pair<std::string, int>> &color_percents);

    const MixedFilament *mixed_filament_from_id(unsigned int filament_id, size_t num_physical) const;

    // Get all mixed filament indices that depend on a specific physical filament (1-based ID).
    // Returns a vector of indices into m_mixed for mixed filaments that use the physical filament
    // as a component (either component_a, component_b, or in gradient_component_ids).
    std::vector<size_t> mixed_filaments_using_physical(unsigned int physical_filament_1based) const;

    // Compute a display colour by blending two colours with FilamentMixer.
    static std::string blend_color(const std::string &color_a,
                                   const std::string &color_b,
                                   int ratio_a, int ratio_b);
    static float max_component_surface_offset_mm(float reference_width_mm = 0.4f);
    static float max_pair_bias_mm(float reference_width_mm = 0.4f);
    static std::pair<float, float> surface_offset_pair_from_signed_bias(float bias_mm,
                                                                        float reference_width_mm = 0.4f);
    static float bias_ui_value_from_surface_offsets(float component_a_surface_offset,
                                                    float component_b_surface_offset,
                                                    float reference_width_mm = 0.4f);
    static int apparent_mix_b_percent(int   mix_b_percent,
                                      float component_a_surface_offset,
                                      float component_b_surface_offset,
                                      float reference_width_mm = 0.4f);

    // Exposed for unit testing — pure logic helpers.
    static int         safe_mod(int x, int m);
    static void        normalize_ratio_pair(int &a, int &b);
    static float       canonical_signed_bias_value(float component_a_surface_offset, float component_b_surface_offset);
    static std::string format_surface_offset_token(float value);
    static double      mixed_filament_reference_nozzle_mm(unsigned int component_a, unsigned int component_b, const std::vector<double> &nozzle_diameters);

    // Hex-encode/decode a row's `image_fill_ref` payload (an ImageFillParams::to_string()) so it
    // survives the ';'/',' - delimited project-config string. Pure, reversible, and exposed here
    // (rather than only inside MixedFilament.cpp) so the round trip is unit-testable without
    // pulling in ImageFill.hpp. decode_image_fill_ref returns "" for malformed hex.
    static std::string encode_image_fill_ref(const std::string &image_fill_params_string);
    static std::string decode_image_fill_ref(const std::string &encoded);

    // Phase 3, step 4: a physical filament's configured hex colour ("#RRGGBB" or "#RRGGBBAA"),
    // as sRGB 0..1 - the format image_fill_dither_segment()'s candidate_colors expects. Reuses
    // the same hex parser blend_color()/blend_color_multi() already trust (MixedFilament.cpp's
    // file-local parse_hex_color); malformed input decodes as black, exactly like that parser.
    static std::array<float, 3> hex_to_srgb01(const std::string &hex);

    // Build the T2(pre-delete) -> T3(post-delete) painting remap for the batch-
    // match cleanup path that marks redundant mixed rows deleted. Virtual IDs
    // are enumerated over *enabled* rows, so deleting a row renumbers every
    // higher survivor down by one; the model's painted facets still hold the
    // pre-deletion IDs and must be remapped or they resolve to the wrong row.
    //
    // Rule (per old_vid in T2 space):
    //   old_vid in deleted_t2_vids        -> 0          (NONE; the deleted row)
    //   old_vid <= num_physical           -> old_vid    (physical slots: identity)
    //   else                              -> old_vid - count(deleted vids < old_vid)
    //
    // num_physical:        physical filament count (unchanged by mixed-only deletion).
    // t2_total_filaments:  total filament count BEFORE deletion (physical + enabled mixed).
    // deleted_t2_vids:     1-based virtual IDs of the rows being deleted (any order).
    // Returns:             vector of size t2_total_filaments + 1; remap[0] is unused (0).
    //
    // Pure function: no stable_id lookup, no (a,b) pair fallback, no dependence on the
    // MixedFilament payload. The offset math is the whole computation, which is why it
    // is unit-testable without the GUI cleanup harness.
    static std::vector<unsigned int> build_mixed_deletion_painting_remap(
        size_t                            num_physical,
        size_t                            t2_total_filaments,
        const std::vector<unsigned int>&  deleted_t2_vids);

    // ---- Accessors ------------------------------------------------------

    const std::vector<MixedFilament> &mixed_filaments() const { return m_mixed; }
    std::vector<MixedFilament>       &mixed_filaments()       { return m_mixed; }

    size_t enabled_count() const;

    // Total filament count = num_physical + number of *enabled* mixed filaments.
    size_t total_filaments(size_t num_physical) const { return num_physical + enabled_count(); }

    // Return the display colours of all enabled mixed filaments (in order).
    std::vector<std::string> display_colors() const;
    void set_display_context(const MixedFilamentDisplayContext &context);
    // Recompute every mixed filament's display_color from its recipe against the
    // given physical colours (also refreshes the internal display context).
    void refresh_display_colors(const std::vector<std::string> &filament_colours);

private:
    // Convert a 1-based virtual ID to a 0-based index into m_mixed.
    size_t index_of(unsigned int filament_id, size_t num_physical) const
    {
        return static_cast<size_t>(filament_id - num_physical - 1);
    }

    uint64_t allocate_stable_id();
    uint64_t normalize_stable_id(uint64_t stable_id);

    std::vector<MixedFilament> m_mixed;
    int                        m_gradient_mode       = 0;
    float                      m_height_lower_bound  = 0.04f;
    float                      m_height_upper_bound  = 0.16f;
    bool                       m_advanced_dithering  = false;
    uint64_t                   m_next_stable_id      = 1;
    MixedFilamentDisplayContext m_display_context;
};

/// Result of computing which filaments are redundant after a batch colour match.
struct RedundantFilamentSet
{
    /// 1-based physical filament IDs that are not in the kept set, sorted descending.
    std::vector<unsigned int> redundant_physical;
    /// 1-based virtual filament IDs that are not in the kept set or whose
    /// physical components were deleted (cascade), sorted ascending (enumerated
    /// order of the mixed-filament list).
    std::vector<unsigned int> redundant_mixed;
    /// Number of physical filaments after removing all redundants.
    size_t new_num_physical = 1;
    /// Redundant mixed rows deleted because a physical component was dropped
    /// rather than because the row itself was not in the kept-mixed set.
    size_t cascade_mixed_count = 0;
};

/// Compute which physical and mixed filaments are redundant after a batch colour
/// match, given the sets the match decided to keep.
///
/// @param num_physical        Current number of physical filament presets.
/// @param kept_physical_ids   1-based physical IDs the match selected.
/// @param kept_mixed_ids      1-based virtual IDs of mixed filaments the match
///                            just created (non-pure mapping targets).
/// @param mixed_filaments     The current mixed-filament list (const ref).
///
/// @return  A RedundantFilamentSet.  redundant_mixed is in ascending
///          (enumerated) order; redundant_physical is descending.
///          The survivor floor guarantees at least one physical filament is
///          kept (filament 1 when kept_physical_ids is empty).
///
/// KNOWN DIVERGENCE: cascade detection bounds literal pattern/gradient tokens
/// by `num_physical` here, while remove_physical_filament bounds them by
/// kMaxPhysicalFilaments (64) and uses an ==deleted criterion.  The two disagree
/// only for a literal token > num_physical, which cannot exist in the live
/// mixed list: the validation perimeter is enforced at EVERY write path —
/// load_custom_entries AND add_batch_custom_filaments both call
/// references_exceed_physical to reject such rows, and add_custom_filament /
/// auto_generate never set a manual_pattern/gradient at all.  This is
/// intentional and guarded by the [!shouldfail] test tagged "m1"; weakening
/// the validation perimeter (removing the add_batch guard) makes that state
/// reachable.
RedundantFilamentSet compute_redundant_filaments(
    size_t                            num_physical,
    const std::vector<unsigned int>  &kept_physical_ids,
    const std::vector<unsigned int>  &kept_mixed_ids,
    const std::vector<MixedFilament> &mixed_filaments);

// Z gradient on whole layers: for each layer of an object, bottom to top, 1 when it prints component A and 0
// when it prints B. The target A share at the i-th of N layers is start_share_a + (end_share_a - start_share_a) *
// (2i + 1) / (2N) (the ramp of Snapmaker Orca and Bambu Studio). Each layer goes to the component furthest behind
// its target height so far, so the share of every band follows the ramp.
std::vector<uint8_t> mixed_z_gradient_layer_picks(double start_share_a, double end_share_a, const std::vector<double> &layer_heights);
// The same with A's target share read from `share_a_at(t)`, t = (2i + 1) / (2N): a custom gradient curve
// (MixedFilament::gradient_ratio_a_at). Shares are clamped to [0, 1].
std::vector<uint8_t> mixed_z_gradient_layer_picks(const std::function<double(double)> &share_a_at, const std::vector<double> &layer_heights);

// Returns true when the mixed filament represents a simple two-color gradient
// that can be rendered as a vertical color ramp (no manual pattern, exactly 2 components).
inline bool is_simple_gradient(const MixedFilament& mf)
{
    // Lightweight ID count without heap allocation.
    // Canonical form: legacy "12" = two IDs, extended "1/12/3" = three IDs.
    auto count_ids = [](const std::string& s) -> size_t {
        if (s.empty()) return 0;
        if (s.find('/') != std::string::npos) {
            size_t n = 0;
            bool in_token = false;
            for (char c : s) {
                if (c == '/') {
                    if (in_token) ++n;
                    in_token = false;
                } else {
                    in_token = true;
                }
            }
            if (in_token) ++n;
            return n;
        }
        return s.size();
    };
    return mf.gradient_enabled
        && mf.component_a != mf.component_b
        && MixedFilamentManager::normalize_manual_pattern(mf.manual_pattern).empty()
        && count_ids(mf.gradient_component_ids) < 3;
}

// Mixed filaments in "Filament for Features" (phase 1: Walls / Outer wall). A row offered there prints one physical
// filament per whole layer (ratio / cycle / pattern rows alternate as on a part, a two-colour Z gradient follows its
// ramp by height, a colour-stop gradient follows its stops by height: MixedFilamentManager::resolve_z_gradient), so
// it can print the walls of a region whose infill stays on another filament. Left out: rows that split a layer in
// XY (pointillism, image rows; they need a painted mask) and deleted or disabled rows.
inline bool mixed_row_is_wall_feature_filament(const MixedFilament &mf)
{
    return mf.enabled && !mf.deleted &&
           mf.distribution_mode != int(MixedFilament::SameLayerPointillisme) &&
           mf.distribution_mode != int(MixedFilament::ImageWeighted);
}

} // namespace Slic3r

#endif /* slic3r_MixedFilament_hpp_ */
