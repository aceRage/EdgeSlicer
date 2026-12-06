// PR-C: the tower side of AdaptiveLayerMerge (Bambu Studio 2.9.1 WipeTower.cpp 5222-7600). A Type 1 tower planned directly
// on a mixed-diameter plate: every nozzle's purge lies on its own slab ladder, layers a coarse nozzle merges over are left
// out, and nothing is extruded outside a nozzle's printable window. A tower that is never told about mixed diameters (a
// single-diameter plate) is planned exactly as before.

#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/GCode/WipeTowerInterface.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <cmath>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

double r3(double v) { return std::round(v * 1000.) / 1000.; }

// One extrusion move of a tower result: which filament laid it, at which Z, how thick.
struct TowerExtrusion
{
    int    tool;
    double z;
    double height;
    bool   purge;  // inside the purge of a tool change ("; CP TOOLCHANGE WIPE" .. "; CP TOOLCHANGE END")
    bool   bridge; // a switch to 0.2 mm from a thinner block height: Bambu's bridge flow (need_thick_bridge_flow()) over a sparse band
};

// The extruding moves of one tower result. The G-code before "[change_filament_gcode]" runs with the outgoing filament, the
// rest with the incoming one; the nozzle change (ramming) is the outgoing filament's. Heights come from the HEIGHT tags.
void collect_extrusions(const std::string &gcode, int tool_before, int tool_after, double z, double height, std::vector<TowerExtrusion> &out)
{
    static const std::regex height_re(R"(HEIGHT:\s*([0-9.]+))");
    static const std::regex e_re(R"(\bE([0-9.]+))");
    std::vector<std::string> lines;
    {
        std::istringstream in(gcode);
        for (std::string l; std::getline(in, l);) {
            if (!l.empty() && l.back() == '\r')
                l.pop_back();
            lines.push_back(l);
        }
    }
    int    tool          = tool_before;
    bool   purge         = false;
    bool   bridge        = false;
    double header_height = height; // the height a writer declares when it starts its block (its tag before the role tag)
    for (size_t idx = 0; idx < lines.size(); ++idx) {
        const std::string &line = lines[idx];
        std::smatch m;
        if (line.find("[change_filament_gcode]") != std::string::npos) {
            tool = tool_after;
            continue;
        }
        if (line.find("; CP TOOLCHANGE WIPE") != std::string::npos)
            purge = true;
        else if (line.find("; CP TOOLCHANGE END") != std::string::npos)
            purge = false;
        if (!line.empty() && line[0] == ';' && std::regex_search(line, m, height_re)) {
            height = std::stod(m[1].str());
            const bool header = idx + 1 < lines.size() &&
                                (lines[idx + 1].find("FEATURE:") != std::string::npos || lines[idx + 1].rfind(";TYPE:", 0) == 0);
            if (header)
                header_height = height;
            bridge = !header && std::abs(height - 0.2) < 1e-6 && header_height < 0.2 - 1e-6;
            continue;
        }
        if (line.rfind("G1 ", 0) == 0 && (line.find(" X") != std::string::npos || line.find(" Y") != std::string::npos) &&
            std::regex_search(line, m, e_re) && std::stod(m[1].str()) > 0.)
            out.push_back({ tool, z, r3(height), purge, bridge });
    }
}

std::vector<TowerExtrusion> tower_extrusions(const std::vector<std::vector<WipeTower::ToolChangeResult>> &layers)
{
    std::vector<TowerExtrusion> out;
    for (const auto &layer : layers)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            if (tcr.combined_away)
                continue;
            collect_extrusions(tcr.nozzle_change_result.gcode, tcr.initial_tool, tcr.initial_tool, tcr.print_z, tcr.layer_height, out);
            collect_extrusions(tcr.gcode, tcr.initial_tool, tcr.new_tool, tcr.print_z, tcr.layer_height, out);
        }
    return out;
}

// A Bambu Lab-like two-nozzle printer, one filament per nozzle.
PrintConfig two_nozzle_config(const char *diameters, const std::vector<std::pair<std::string, std::string>> &extra = {})
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_extruders(2);
    cfg.set_num_filaments(2);
    cfg.set_deserialize_strict({
        { "nozzle_diameter", diameters },
        { "filament_diameter", "1.75,1.75" },
        { "filament_map", "1,2" },
        { "single_extruder_multi_material", "0" },
        { "enable_prime_tower", "1" },
        { "prime_tower_width", "35" },
        { "wipe_tower_rotation_angle", "0" },
        { "filament_max_volumetric_speed", "20,20" },
    });
    for (const auto &kv : extra)
        cfg.set_deserialize_strict(kv.first, kv.second);
    PrintConfig config;
    config.apply(cfg, true);
    return config;
}

struct PlannedTower
{
    PrintConfig                                           config;
    std::unique_ptr<WipeTower>                            tower;
    std::vector<std::vector<WipeTower::ToolChangeResult>> result;
};

// `layers` layers of `base`. The fine filament 0 prints every layer, the coarse filament 1 every `band`-th one (layer 0, then
// the band tops), as ToolOrdering lists a coarse nozzle on a mixed-diameter plate: a change to 1 on its layers, back to 0 on
// the next one, no change in between.
std::unique_ptr<PlannedTower> plan_with(const PrintConfig &config, double base, int layers, int band,
                                        const std::vector<WipeTower::NozzleLadder> *ladders)
{
    auto t    = std::make_unique<PlannedTower>();
    t->config = config;
    t->tower  = std::make_unique<WipeTower>(t->config, 0, Vec3d::Zero(), 15.f, 0, float(base * layers));
    if (ladders != nullptr)
        t->tower->set_multi_diameter_print(float(base), *ladders);
    t->tower->set_extruder(0, t->config);
    t->tower->set_extruder(1, t->config);
    int loaded = 0;
    for (int layer = 0; layer < layers; ++layer) {
        const float z = float(base * (layer + 1));
        t->tower->plan_toolchange(z, float(base), unsigned(loaded), unsigned(loaded));
        if (layer % band == 0) {
            if (loaded != 0) {
                t->tower->plan_toolchange(z, float(base), unsigned(loaded), 0u, 30.f, 0.f);
                loaded = 0;
            }
            t->tower->plan_toolchange(z, float(base), 0u, 1u, 30.f, 0.f);
            loaded = 1;
        } else if (loaded == 1) {
            t->tower->plan_toolchange(z, float(base), 1u, 0u, 30.f, 0.f);
            loaded = 0;
        }
    }
    t->tower->generate(t->result);
    return t;
}

std::unique_ptr<PlannedTower> plan(const char *diameters, double base, int layers, int band, const std::vector<WipeTower::NozzleLadder> *ladders,
                                   const std::vector<std::pair<std::string, std::string>> &extra = {})
{
    return plan_with(two_nozzle_config(diameters, extra), base, layers, band, ladders);
}

// The coarse filament's purge on a layer: the result that changes to it.
const WipeTower::ToolChangeResult *change_to(const std::vector<WipeTower::ToolChangeResult> &layer, int tool)
{
    for (const WipeTower::ToolChangeResult &tcr : layer)
        if (tcr.new_tool == tool && tcr.initial_tool != tool && !tcr.combined_away)
            return &tcr;
    return nullptr;
}

// The heights the purge of `tool` is laid at on the layer at z. A visit merges the wall and the band fills into the tool
// change (merge_tcr), so the result's layer_height is that of its first part; the purge's own HEIGHT tags are what count.
std::set<double> purge_heights(const std::vector<TowerExtrusion> &extrusions, int tool, double z)
{
    std::set<double> out;
    for (const TowerExtrusion &e : extrusions)
        if (e.purge && e.tool == tool && std::abs(e.z - z) < 1e-4)
            out.insert(e.height);
    return out;
}

void check_windows(const std::vector<TowerExtrusion> &extrusions, const std::vector<WipeTower::NozzleLadder> &ladders)
{
    for (const TowerExtrusion &e : extrusions) {
        CAPTURE(e.tool, e.z, e.height);
        REQUIRE(e.tool >= 0);
        REQUIRE(size_t(e.tool) < ladders.size());
        const WipeTower::NozzleLadder &w = ladders[e.tool];
        // Bambu Studio's bridge flow (need_thick_bridge_flow()): purge rows over a sparse band below are tagged 0.2 mm, laid
        // by a nozzle whose window ends below that. Only purge rows, and only that one height.
        if (e.bridge && w.max_height < 0.2f)
            continue;
        CHECK(e.height + 1e-3 >= w.min_height);
        CHECK(e.height <= w.max_height + 1e-3);
    }
}

} // namespace

TEST_CASE("ALM tower, direct: 0.4 + 0.8 at 0.2 mm - the 0.8 purges on its 0.4 mm slabs", "[ALMTower]")
{
    const std::vector<WipeTower::NozzleLadder> ladders{ { 0.08f, 0.28f, 1 }, { 0.16f, 0.56f, 2 } };
    const auto                                 t = plan("0.4,0.8", 0.2, 12, 2, &ladders);
    REQUIRE(t->tower->multi_diameter_print());
    CHECK(t->tower->merged_slabs_active());
    REQUIRE(t->result.size() == 12);

    // One band per nozzle (Bambu Studio's (category, diameter, lane) block key), the same category.
    CHECK(t->tower->blocks().size() >= 2);

    const std::vector<TowerExtrusion> extrusions = tower_extrusions(t->result);
    for (size_t layer = 0; layer < 12; layer += 2) {
        CAPTURE(layer);
        REQUIRE(change_to(t->result[layer], 1) != nullptr);
        // Layer 0 rests on the bed at the first layer's height; every band top above it lays one 0.4 mm slab, the object's.
        CHECK(purge_heights(extrusions, 1, 0.2 * (layer + 1)) == std::set<double>{ layer == 0 ? 0.2 : 0.4 });
    }
    // The 0.4 nozzle purges at the base height.
    for (size_t layer = 1; layer < 12; layer += 2) {
        CAPTURE(layer);
        REQUIRE(change_to(t->result[layer], 0) != nullptr);
        CHECK(purge_heights(extrusions, 0, 0.2 * (layer + 1)) == std::set<double>{ 0.2 });
    }
    check_windows(extrusions, ladders);
}

TEST_CASE("ALM tower, direct: 0.2 + 0.8 at 0.1 mm - layers the 0.8 merges over are left out", "[ALMTower]")
{
    const std::vector<WipeTower::NozzleLadder> ladders{ { 0.04f, 0.14f, 1 }, { 0.16f, 0.56f, 4 } };
    // 13 layers, ending on a band top: above the last tool change a tower has nothing to lay down and generate() leaves
    // those layers out, as before.
    const auto                                 t = plan("0.2,0.8", 0.1, 13, 4, &ladders);
    REQUIRE(t->result.size() == 13);
    CHECK(t->tower->merged_slabs_active());
    const std::vector<TowerExtrusion> extrusions = tower_extrusions(t->result);

    for (size_t layer = 0; layer < 13; ++layer) {
        CAPTURE(layer);
        // The two layers without a tool change before each band top hold one material that the change above takes over:
        // the tower prints nothing there (Bambu Studio absorb_run_into_next_layer()), and the emitter leaves them out.
        const bool skipped = layer % 4 == 2 || layer % 4 == 3;
        CHECK(t->tower->test_layer_skipped(layer) == skipped);
        REQUIRE(!t->result[layer].empty());
        CHECK(t->result[layer].front().combined_away == skipped);
        if (layer % 4 == 0) {
            REQUIRE(change_to(t->result[layer], 1) != nullptr);
            // Layer 0 is the first layer, laid at its sliced height as the object's is (Edge never merges layer 0).
            CHECK(purge_heights(extrusions, 1, 0.1 * (layer + 1)) == std::set<double>{ layer == 0 ? 0.1 : 0.4 });
        }
    }
    // The tower reaches the top of the plan.
    CHECK_THAT(t->result.back().front().print_z, WithinAbs(1.3, 1e-4));
    // The first layer is every nozzle's sliced first layer (the object's too); above it nothing leaves its window.
    std::vector<TowerExtrusion> above_first;
    for (const TowerExtrusion &e : extrusions)
        if (e.z > 0.1 + 1e-4)
            above_first.push_back(e);
    check_windows(above_first, ladders);
}

TEST_CASE("ALM tower, direct: a tower never told about mixed diameters is planned as before", "[ALMTower]")
{
    // Print calls set_multi_diameter_print() only on a mixed-diameter plate; without it nothing merges, every extrusion is
    // at the layer height and the purges sit in one category block.
    const auto t = plan("0.4,0.4", 0.2, 8, 2, nullptr);
    CHECK_FALSE(t->tower->multi_diameter_print());
    CHECK_FALSE(t->tower->merged_slabs_active());
    REQUIRE(t->result.size() == 8);
    CHECK(t->tower->blocks().size() == 1);
    for (size_t layer = 0; layer < t->result.size(); ++layer) {
        CHECK_FALSE(t->tower->test_layer_skipped(layer));
        for (const WipeTower::ToolChangeResult &tcr : t->result[layer]) {
            CHECK_FALSE(tcr.combined_away);
            CHECK_THAT(tcr.layer_height, WithinAbs(0.2, 1e-4));
        }
    }
    for (const TowerExtrusion &e : tower_extrusions(t->result)) {
        CAPTURE(e.tool, e.z);
        CHECK((std::abs(e.height - 0.2) < 1e-6));
    }

    // And the same plan on mixed diameters without the call: no merge either (the gate is Print's, not the nozzle sizes).
    const auto mixed = plan("0.4,0.8", 0.2, 8, 2, nullptr);
    CHECK_FALSE(mixed->tower->merged_slabs_active());
    for (const auto &layer : mixed->result)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            CHECK_FALSE(tcr.combined_away);
}

TEST_CASE("ALM tower: the footprint estimate keeps one band per nozzle at its slab", "[ALMTower]")
{
    // Two filaments in two bands, 0.2 + 0.8 at 0.1 mm: the 0.8's purge is laid on 0.4 mm slabs, a fraction of the depth the
    // same volume needs at 0.1 mm.
    std::vector<WipeTower::PurgeEstimate> plain{ { 30.f, 100 }, { 30.f, 200 } };
    std::vector<WipeTower::PurgeEstimate> mixed = plain;
    mixed[0].nozzle_diameter = 0.2f;
    mixed[0].line_width      = 0.4f;
    mixed[0].slab_height     = 0.1f;
    mixed[1].nozzle_diameter = 0.8f;
    mixed[1].line_width      = 0.8f;
    mixed[1].slab_height     = 0.4f;
    const float plain_depth = WipeTower::estimate_tower_blocks_depth(plain, 35.f, 0.1f, 0.2f, 1.f, 0.4f);
    const float mixed_depth = WipeTower::estimate_tower_blocks_depth(mixed, 35.f, 0.1f, 0.2f, 1.f, 0.4f);
    CHECK(mixed_depth > 0.f);
    // The coarse purge takes far less depth on its thick slabs than at the base height.
    CHECK(mixed_depth < plain_depth);
    // Without the per-nozzle fields the estimate is the one it always was.
    CHECK_THAT(WipeTower::estimate_tower_blocks_depth(plain, 35.f, 0.1f, 0.2f, 1.f, 0.4f), WithinAbs(plain_depth, 1e-6));
}

// ---- Review #1072 (h): geometry, not only tags ----------------------------------------------------------------------------

namespace {

// One extruding move of a tower result, in the tower frame.
struct TowerSegment
{
    int   layer;
    int   tool;
    Vec2f a, b;
    float width, height, e;
    bool  purge;
    bool  has_xy; // the move names X or Y (an extruding move without either lays its filament in one spot)
};

void collect_segments(const std::string &gcode, int layer, int tool_before, int tool_after, const Vec2f &start, const Vec2f &after_change,
                      float width, float height, std::vector<TowerSegment> &out)
{
    static const std::regex height_re(R"(HEIGHT:\s*([0-9.]+))");
    static const std::regex width_re(R"(WIDTH:\s*([0-9.]+))");
    static const std::regex word_re(R"(\b([XYE])(-?[0-9.]+))");
    std::istringstream      in(gcode);
    std::string             line;
    int                     tool  = tool_before;
    bool                    purge = false;
    Vec2f                   pos   = start;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::smatch m;
        if (line.find("[change_filament_gcode]") != std::string::npos) {
            tool = tool_after;
            pos  = after_change;
            continue;
        }
        if (line.find("; CP TOOLCHANGE WIPE") != std::string::npos)
            purge = true;
        else if (line.find("; CP TOOLCHANGE END") != std::string::npos)
            purge = false;
        if (!line.empty() && line[0] == ';') {
            if (std::regex_search(line, m, height_re))
                height = std::stof(m[1].str());
            else if (std::regex_search(line, m, width_re))
                width = std::stof(m[1].str());
            continue;
        }
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G2 ", 0) != 0 && line.rfind("G3 ", 0) != 0)
            continue;
        Vec2f next = pos;
        float e    = 0.f;
        bool  xy   = false;
        for (auto it = std::sregex_iterator(line.begin(), line.end(), word_re); it != std::sregex_iterator(); ++it) {
            const char  c = (*it)[1].str()[0];
            const float v = std::stof((*it)[2].str());
            if (c == 'X') { next.x() = v; xy = true; }
            else if (c == 'Y') { next.y() = v; xy = true; }
            else e = v;
        }
        if (e > 0.f)
            out.push_back({ layer, tool, pos, next, width, height, e, purge, xy });
        pos = next;
    }
}

std::vector<TowerSegment> tower_segments(const std::vector<std::vector<WipeTower::ToolChangeResult>> &layers, float base_width)
{
    std::vector<TowerSegment> out;
    for (size_t layer = 0; layer < layers.size(); ++layer)
        for (const WipeTower::ToolChangeResult &tcr : layers[layer]) {
            if (tcr.combined_away)
                continue;
            collect_segments(tcr.nozzle_change_result.gcode, int(layer), tcr.initial_tool, tcr.initial_tool, tcr.nozzle_change_result.start_pos,
                             tcr.nozzle_change_result.start_pos, base_width, tcr.layer_height, out);
            collect_segments(tcr.gcode, int(layer), tcr.initial_tool, tcr.new_tool, tcr.start_pos,
                             tcr.is_tool_change ? tcr.tool_change_start_pos : tcr.start_pos, base_width, tcr.layer_height, out);
        }
    return out;
}

Polygons segment_area(const TowerSegment &s)
{
    if ((s.b - s.a).norm() < 1e-4f)
        return {};
    Polyline pl;
    pl.points = { Point::new_scale(s.a.x(), s.a.y()), Point::new_scale(s.b.x(), s.b.y()) };
    return offset(pl, float(scale_(0.5 * s.width)));
}

// Every extrusion of the first `layers` printed tower layers that reaches below the top of the material laid on an earlier
// layer must not lie over it: the area where it does, in mm2.
double area_over_filled(const PlannedTower &t, const std::vector<TowerSegment> &segments, int layers)
{
    std::vector<int> printed;
    for (size_t l = 0; l < t.result.size() && int(printed.size()) < layers; ++l)
        if (!t.result[l].empty() && !t.result[l].front().combined_away)
            printed.push_back(int(l));
    double   over = 0.;
    Polygons below;
    float    below_top = 0.f;
    for (int layer : printed) {
        const float z = t.tower->test_plan_z(size_t(layer));
        Polygons    here;
        for (const TowerSegment &s : segments) {
            if (s.layer != layer || s.e <= 0.f)
                continue;
            const Polygons a = segment_area(s);
            if (!below.empty() && z - s.height < below_top - 1e-3f)
                over += area(intersection(a, below)) * SCALING_FACTOR * SCALING_FACTOR;
            append(here, a);
        }
        if (!here.empty()) {
            below     = union_(below, here);
            below_top = z;
        }
    }
    return over;
}

// The volume of filament laid into each band on each layer above the first, against what the band holds at the tallest
// height laid into it there (its interior width x its depth on that layer x that height). Largest ratio.
double worst_band_fill(const PlannedTower &t, const std::vector<TowerSegment> &segments, float filament_area, float tower_width)
{
    double worst = 0.;
    for (const WipeTower::WipeTowerBlock &block : t.tower->blocks()) {
        for (size_t layer = 1; layer < t.result.size(); ++layer) {
            if (layer >= block.layer_depths.size() || block.layer_depths[layer] <= 1.f)
                continue;
            const float y0 = block.start_depth, y1 = block.start_depth + block.layer_depths[layer];
            double      volume = 0., height = 0.;
            for (const TowerSegment &s : segments) {
                if (s.layer != int(layer) || s.e <= 0.f)
                    continue;
                const Vec2f mid = 0.5f * (s.a + s.b);
                // Interior rows only: the outer wall runs along x = 0 / width and the tower's front / back.
                if (mid.y() <= y0 || mid.y() >= y1 || mid.x() <= 1.f || mid.x() >= tower_width - 1.f)
                    continue;
                volume += double(s.e) * filament_area;
                height = std::max(height, double(s.height));
            }
            if (height <= 0.)
                continue;
            worst = std::max(worst, volume / (double(tower_width) * double(y1 - y0) * height));
        }
    }
    return worst;
}

} // namespace

TEST_CASE("ALM tower, direct: geometry - no row in one spot, nothing over the first layers, bands not over-filled", "[ALMTower]")
{
    const std::vector<WipeTower::NozzleLadder> ladders_48{ { 0.08f, 0.28f, 1 }, { 0.16f, 0.56f, 2 } };
    const std::vector<WipeTower::NozzleLadder> ladders_28{ { 0.04f, 0.14f, 1 }, { 0.16f, 0.56f, 4 } };
    for (int which = 0; which < 2; ++which) {
        CAPTURE(which);
        const auto t = which == 0 ? plan("0.4,0.8", 0.2, 12, 2, &ladders_48) : plan("0.2,0.8", 0.1, 13, 4, &ladders_28);
        const std::vector<TowerSegment> segments = tower_segments(t->result, 0.5f);
        REQUIRE(!segments.empty());
        // Every purge row names where it goes (a short E-only move is an unretract, not a row).
        for (const TowerSegment &s : segments) {
            CAPTURE(s.layer, s.tool, s.e);
            CHECK((!s.purge || s.has_xy || s.e < 3.f));
        }
        // Layers 1-2 of the tower: nothing is laid over the material already there.
        CHECK(area_over_filled(*t, segments, 2) < 0.5);
        // No band takes more than about what fits into it (lines overlap their neighbours a little).
        const float area = float(M_PI * 1.75 * 1.75 / 4.);
        CHECK(worst_band_fill(*t, segments, area, float(t->config.prime_tower_width.value)) < 1.3);
    }
}

// R2-1 (design_h2d_ooze_cooldown.md Rev 2): on merged slabs the coarse nozzle returns every 4 base layers, so layer % 4 put
// every return on one corner and one wall-gap notch, and the restarts piled up. Each block's slab visits now take the four
// corners in the order 0, 2, 3, 1 (the wall changes at every visit); the notch, the purge start and the row direction stay
// in step.
namespace {

void check_entry_rotation(const PlannedTower &t)
{
    REQUIRE(t.tower->merged_slabs_active());
    const float width = t.tower->width();
    const Vec2f rib   = t.tower->test_rib_offset();
    static const int order[4] = { 0, 2, 3, 1 };

    for (int tool = 0; tool < 2; ++tool) {
        CAPTURE(tool);
        std::vector<int>   phases;
        std::vector<Vec2f> notches;
        std::vector<Vec2f> starts;
        std::vector<float> line_widths;
        std::set<int>      layer_mod4;
        for (size_t layer = 0; layer < t.result.size(); ++layer) {
            for (const WipeTower::TestPlannedEntry &e : t.tower->test_planned_entries(layer)) {
                if (e.new_tool != tool)
                    continue;
                const WipeTower::ToolChangeResult *tcr = change_to(t.result[layer], tool);
                REQUIRE(tcr != nullptr);
                REQUIRE(tcr->is_tool_change);
                phases.push_back(e.entry_phase);
                // The notch in the writer frame of its layer.
                notches.push_back(e.start_point + Vec2f(0.f, t.tower->test_layer_y_shift(layer)) + rib);
                starts.push_back(tcr->tool_change_start_pos);
                line_widths.push_back(float(t.config.nozzle_diameter.get_at(size_t(tool))) * 1.25f);
                layer_mod4.insert(int(layer % 4));
            }
        }
        REQUIRE(phases.size() >= 6);
        // The old rule: every return of this nozzle on one layer % 4, so one corner.
        CHECK(layer_mod4.size() == 1);
        for (size_t i = 0; i < phases.size(); ++i) {
            CAPTURE(i);
            CHECK(phases[i] == order[i % 4]);
        }
        for (size_t i = 0; i < phases.size(); ++i) {
            CAPTURE(i, phases[i], notches[i].x(), notches[i].y(), starts[i].x(), starts[i].y());
            // The notch is cut on the wall the purge starts at (phases 0 and 3 left, 1 and 2 right) ...
            const bool  left       = phases[i] == 0 || phases[i] == 3;
            const float notch_wall = left ? rib.x() : rib.x() + width;
            CHECK(std::abs(notches[i].x() - notch_wall) < 1e-3f);
            CHECK(std::abs(starts[i].x() - notch_wall) < 0.25f * width);
            // ... and at the start's height along the wall, within a line.
            CHECK(std::abs(starts[i].y() - notches[i].y()) <= line_widths[i]);
        }
        for (size_t i = 0; i + 1 < phases.size(); ++i) {
            CAPTURE(i);
            // Consecutive returns change wall, so the next slab's wall runs over this notch.
            const bool left_now  = phases[i] == 0 || phases[i] == 3;
            const bool left_next = phases[i + 1] == 0 || phases[i + 1] == 3;
            CHECK(left_now != left_next);
        }
        // Four different entry points within any four consecutive returns.
        std::set<std::pair<long, long>> distinct;
        for (size_t i = 0; i < 4; ++i)
            distinct.insert({ std::lround(starts[i].x() * 100.f), std::lround(starts[i].y() * 100.f) });
        CHECK(distinct.size() == 4);
    }
}

} // namespace

TEST_CASE("ALM tower, direct: merged slabs - a block's purge start and notch turn per slab visit", "[ALMTower]")
{
    const std::vector<WipeTower::NozzleLadder> ladders{ { 0.04f, 0.14f, 1 }, { 0.16f, 0.56f, 4 } };
    SECTION("rectangle wall")
    {
        const auto t = plan("0.2,0.8", 0.1, 25, 4, &ladders);
        REQUIRE(t->result.size() == 25);
        check_entry_rotation(*t);
    }
    SECTION("rib wall")
    {
        const auto t = plan("0.2,0.8", 0.1, 25, 4, &ladders, { { "wipe_tower_wall_type", "rib" } });
        REQUIRE(t->result.size() == 25);
        CHECK((t->tower->test_rib_offset() != Vec2f::Zero()));
        check_entry_rotation(*t);
    }
}

TEST_CASE("ALM tower, direct: mixed diameters without merged slabs keep layer % 4", "[ALMTower]")
{
    // Mixed nozzles, but Print never called set_multi_diameter_print() (e.g. no slab merging on this plate): no phase.
    const auto t = plan("0.4,0.8", 0.2, 8, 2, nullptr);
    REQUIRE_FALSE(t->tower->merged_slabs_active());
    for (size_t layer = 0; layer < t->tower->test_plan_size(); ++layer)
        for (const WipeTower::TestPlannedEntry &e : t->tower->test_planned_entries(layer)) {
            CAPTURE(layer, e.new_tool);
            CHECK(e.entry_phase == -1);
            const bool left = layer % 4 == 0 || layer % 4 == 3;
            if (left)
                CHECK(e.start_point.x() < 1e-3f);
            else
                CHECK(std::abs(e.start_point.x() - t->tower->width()) < 1e-3f);
        }
}

TEST_CASE("ALM tower, direct: without merged slabs the purge start keeps layer % 4", "[ALMTower]")
{
    // A single-diameter plate (no set_multi_diameter_print()): no planned phase, the notch on the old layer % 4 table.
    const auto t = plan("0.4,0.4", 0.2, 8, 2, nullptr);
    REQUIRE_FALSE(t->tower->merged_slabs_active());
    const float width = t->tower->width();
    size_t      seen  = 0;
    for (size_t layer = 0; layer < t->tower->test_plan_size(); ++layer)
        for (const WipeTower::TestPlannedEntry &e : t->tower->test_planned_entries(layer)) {
            CAPTURE(layer, e.new_tool);
            CHECK(e.entry_phase == -1);
            const bool left = layer % 4 == 0 || layer % 4 == 3;
            CHECK((left ? e.start_point.x() < 1e-3f : std::abs(e.start_point.x() - width) < 1e-3f));
            ++seen;
        }
    CHECK(seen >= 4);
}

TEST_CASE("ALM tower, direct: merged slabs - the left/right side scrape takes the wall the purge starts at", "[ALMTower]")
{
    // With the start turning per slab visit, the scrape's slot parity no longer matches the start's wall; a scrape on the
    // other wall would send the nozzle across the tower top to the purge start.
    const std::vector<WipeTower::NozzleLadder> ladders{ { 0.04f, 0.14f, 1 }, { 0.16f, 0.56f, 4 } };
    const auto t = plan("0.2,0.8", 0.1, 41, 4, &ladders,
                        { { "prime_tower_side_scrape", "1" }, { "prime_tower_side_scrape_face", "left_right" } });
    REQUIRE(t->tower->merged_slabs_active());
    const float width   = t->tower->width();
    int         scrapes = 0;
    std::set<bool> start_sides;
    for (const auto &layer : t->result)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            if (tcr.combined_away || !tcr.side_scrape)
                continue;
            std::istringstream in(tcr.gcode);
            double x = 0., scrape_x = 0.;
            bool   in_scrape = false, have_scrape_x = false;
            for (std::string l; std::getline(in, l);) {
                if (l.find("; CP TOOLCHANGE SIDE SCRAPE") != std::string::npos) {
                    in_scrape     = true;
                    have_scrape_x = false;
                }
                if (l.rfind("G1 ", 0) == 0) {
                    const size_t px = l.find(" X");
                    if (px != std::string::npos) {
                        x = std::stod(l.substr(px + 2));
                        if (in_scrape && !have_scrape_x) {
                            scrape_x      = x;
                            have_scrape_x = true;
                        }
                    }
                }
                if (in_scrape && l.find("; CP TOOLCHANGE WIPE") != std::string::npos) {
                    CAPTURE(tcr.print_z, tcr.new_tool, scrape_x, x);
                    REQUIRE(have_scrape_x);
                    CHECK(std::abs(scrape_x - x) < 0.5 * width);
                    start_sides.insert(x > 0.5 * width);
                    ++scrapes;
                    in_scrape = false;
                }
            }
        }
    CHECK(scrapes >= 6);
    // The starts still use both walls.
    CHECK(start_sides.size() == 2);
}
// "Run in from outside the tower" with "Run in type" = Nozzle changes (wipe_tower_interface_run_in +
// wipe_tower_run_in_trigger): after a change to another nozzle the head comes down outside the side wall the purge starts
// at and runs in to the purge start extruding a thin line (GCode::append_tcr writes it from these fields).
namespace {

// set_num_extruders() widens physical_extruder_map to 0,0, which would put both filaments on one physical nozzle; the
// H2D presets map 1,0. Here 0,1: filament 1 on nozzle 0, filament 2 on nozzle 1. The run-in start is kept on the bed,
// so the tower has to stand on it.
const std::vector<std::pair<std::string, std::string>> NOZZLE_RUN_IN{ { "wipe_tower_interface_run_in", "1" },
                                                                       { "wipe_tower_run_in_trigger", "nozzle_change" },
                                                                       { "physical_extruder_map", "0,1" },
                                                                       // on the default 200 mm bed (the default 220 is off it)
                                                                       { "wipe_tower_y", "20" } };

std::vector<std::pair<std::string, std::string>> with_run_in(std::vector<std::pair<std::string, std::string>> extra)
{
    extra.insert(extra.begin(), NOZZLE_RUN_IN.begin(), NOZZLE_RUN_IN.end());
    return extra;
}

struct RunInStats
{
    int changes = 0; // tool changes above the first layer
    int run_ins = 0;
};

RunInStats check_run_ins(const PlannedTower &t)
{
    RunInStats  stats;
    const float width = t.tower->width();
    const Vec2f rib   = t.tower->test_rib_offset();
    for (const auto &layer : t.result)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            if (tcr.combined_away || !tcr.is_tool_change || tcr.initial_tool == tcr.new_tool || tcr.print_z < 0.25f)
                continue;
            ++stats.changes;
            if (!tcr.entry_run_in)
                continue;
            ++stats.run_ins;
            CAPTURE(tcr.print_z, tcr.new_tool, tcr.run_in_start.x(), tcr.run_in_start.y(), tcr.run_in_end.x(), tcr.run_in_end.y());
            // Without the scrape the head travels to the run-in start; the purge still starts where it did.
            CHECK((tcr.run_in_end - tcr.tool_change_start_pos).norm() < 1e-4f);
            // Straight out across the side wall the purge starts at: at least 0.3 mm, at most the filament's run-in
            // distance (10 mm by default), and never past the room the tower keeps free beyond its outer wall.
            CHECK(std::abs(tcr.run_in_start.y() - tcr.run_in_end.y()) < 1e-4f);
            const float dist = (tcr.run_in_start - tcr.run_in_end).norm();
            CHECK(dist >= 0.3f - 1e-4f);
            CHECK(dist <= 10.f + 1e-4f);
            const bool left = tcr.run_in_end.x() < rib.x() + 0.5f * width;
            if (left)
                CHECK(tcr.run_in_start.x() < tcr.run_in_end.x());
            else
                CHECK(tcr.run_in_start.x() > tcr.run_in_end.x());
            // A thin line: under half a millimetre of filament per millimetre of run-in.
            CHECK(tcr.run_in_e > 0.f);
            CHECK(tcr.run_in_e < 0.5f * dist);
        }
    return stats;
}

// One nozzle, two filaments (an AMS plate): every change stays in the nozzle.
PrintConfig one_nozzle_config(const std::vector<std::pair<std::string, std::string>> &extra = {})
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_extruders(1);
    cfg.set_num_filaments(2);
    cfg.set_deserialize_strict({
        { "nozzle_diameter", "0.4" },
        { "filament_diameter", "1.75,1.75" },
        { "filament_map", "1,1" },
        { "single_extruder_multi_material", "1" },
        { "enable_prime_tower", "1" },
        { "prime_tower_width", "35" },
        { "wipe_tower_rotation_angle", "0" },
        { "filament_max_volumetric_speed", "20,20" },
    });
    for (const auto &kv : extra)
        cfg.set_deserialize_strict(kv.first, kv.second);
    PrintConfig config;
    config.apply(cfg, true);
    return config;
}

} // namespace

TEST_CASE("Tower entry run-in: after a nozzle change, on and off", "[ALMTower]")
{
    SECTION("same-diameter two-nozzle plate, run-in on nozzle changes")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr, NOZZLE_RUN_IN);
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        // Every change above the first layer whose start has room on the bed gets one.
        CHECK(s.run_ins >= s.changes / 2);
    }
    SECTION("with Bambu's tower interface features on")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr, with_run_in({ { "enable_tower_interface_features", "1" } }));
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins >= s.changes / 2);
    }
    SECTION("rib wall")
    {
        // A start in a corner runs in from outside the corner rib, along the line its wall gap is cut on.
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr, with_run_in({ { "wipe_tower_wall_type", "rib" } }));
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins >= s.changes / 2);
    }
    SECTION("rib wall, merged slabs")
    {
        const std::vector<WipeTower::NozzleLadder> ladders{ { 0.04f, 0.14f, 1 }, { 0.16f, 0.56f, 4 } };
        const auto t = plan("0.2,0.8", 0.1, 25, 4, &ladders, with_run_in({ { "wipe_tower_wall_type", "rib" } }));
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins >= 6);
    }
    SECTION("merged slabs")
    {
        const std::vector<WipeTower::NozzleLadder> ladders{ { 0.04f, 0.14f, 1 }, { 0.16f, 0.56f, 4 } };
        const auto t = plan("0.2,0.8", 0.1, 25, 4, &ladders, NOZZLE_RUN_IN);
        const RunInStats s = check_run_ins(*t);
        CHECK(s.run_ins >= 6);
    }
    SECTION("run-in off (the default)")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr);
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins == 0);
    }
    SECTION("run-in on tower interfaces: no nozzle-change run-in")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr, { { "wipe_tower_interface_run_in", "1" }, { "physical_extruder_map", "0,1" }, { "wipe_tower_y", "20" } });
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins == 0);
    }
    SECTION("wall gaps off: no run-in")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr, with_run_in({ { "wipe_tower_wall_gap", "0" } }));
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins == 0);
    }
    SECTION("one nozzle, two filaments: no nozzle change, no run-in")
    {
        const auto t = plan_with(one_nozzle_config(NOZZLE_RUN_IN), 0.2, 12, 2, nullptr);
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.changes >= 8);
        CHECK(s.run_ins == 0);
    }
}

// Owner (arm G print, 2026-12-05): the ~2 mm run-in beside the wall is shorter than the blob; the nozzle-change run-in
// now runs the incoming filament's full run-in distance, and the tower keeps that much room free around it.
namespace {

struct RunInLengths
{
    int   run_ins = 0;
    int   full[2] = { 0, 0 };     // run-ins of the full setting, per incoming filament
    float min_bed_x = 1e9f, max_bed_x = -1e9f, min_bed_y = 1e9f, max_bed_y = -1e9f;
};

RunInLengths run_in_lengths(const PlannedTower &t, const float setting[2])
{
    RunInLengths out;
    const Vec2f  pos(float(t.config.wipe_tower_x.get_at(0)), float(t.config.wipe_tower_y.get_at(0)));
    for (const auto &layer : t.result)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            if (tcr.combined_away || !tcr.entry_run_in)
                continue;
            ++out.run_ins;
            const float dist = (tcr.run_in_start - tcr.run_in_end).norm();
            CAPTURE(tcr.print_z, tcr.new_tool, dist, tcr.run_in_start.x(), tcr.run_in_end.x());
            REQUIRE(tcr.new_tool < 2);
            // Never longer than the incoming filament's setting.
            CHECK(dist <= setting[tcr.new_tool] + 1e-3f);
            if (std::abs(dist - setting[tcr.new_tool]) < 1e-3f)
                ++out.full[tcr.new_tool];
            // Rectangle wall, no rotation: the bed position is the tower position plus the result's point.
            const Vec2f bed = tcr.run_in_start + pos;
            out.min_bed_x   = std::min(out.min_bed_x, bed.x());
            out.max_bed_x   = std::max(out.max_bed_x, bed.x());
            out.min_bed_y   = std::min(out.min_bed_y, bed.y());
            out.max_bed_y   = std::max(out.max_bed_y, bed.y());
        }
    return out;
}

} // namespace

TEST_CASE("Tower entry run-in: the incoming filament's full run-in distance", "[ALMTower]")
{
    const float setting[2] = { 6.f, 9.f };
    SECTION("room on both sides: every run-in is the full setting of the filament switched to")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr,
                            with_run_in({ { "filament_tower_interface_pre_extrusion_dist", "6,9" }, { "wipe_tower_x", "60" } }));
        const RunInStats s = check_run_ins(*t);
        REQUIRE(s.run_ins >= 4);
        const RunInLengths l = run_in_lengths(*t, setting);
        CHECK(l.run_ins == s.run_ins);
        CHECK(l.full[0] + l.full[1] == l.run_ins);
        CHECK(l.full[0] > 0);
        CHECK(l.full[1] > 0);
        // The tower reports the room through its brim width: the longest setting plus half a line.
        CHECK(t->tower->get_brim_width() >= 9.f);
        // The estimate made before slicing reserves at least as much.
        const WipeTowerFootprint fp = estimate_wipe_tower_footprint(t->config, WipeTowerType::Type1, { 0, 1 }, 0.2, 2.4);
        // (up to the half line, whose width the estimate takes from the tower line width setting)
        CHECK(fp.brim_width >= double(t->tower->get_brim_width()) - 0.05);
        CHECK(TowerInterface::entry_run_in_reserve(t->config, { 0, 1 }, 0.5) == Approx(9.25));
    }
    SECTION("tower close to the bed's left edge: the left run-ins are cut at the bed")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr,
                            with_run_in({ { "filament_tower_interface_pre_extrusion_dist", "6,9" }, { "wipe_tower_x", "3" } }));
        const RunInLengths l = run_in_lengths(*t, setting);
        REQUIRE(l.run_ins >= 2);
        const BoundingBoxf bed = TowerInterface::shared_printable_box(t->config);
        CHECK(l.min_bed_x >= float(bed.min.x()) - 1e-3f);
        CHECK(l.max_bed_x <= float(bed.max.x()) + 1e-3f);
        CHECK(l.min_bed_y >= float(bed.min.y()) - 1e-3f);
        CHECK(l.max_bed_y <= float(bed.max.y()) + 1e-3f);
        // A left run-in was shortened to reach the edge, not dropped.
        CHECK(l.min_bed_x < 3.f);
    }
    SECTION("Default run-in type and run-in off: nothing reserved, no run-in")
    {
        const auto off = plan("0.4,0.4", 0.2, 12, 2, nullptr, { { "physical_extruder_map", "0,1" }, { "wipe_tower_y", "20" } });
        const auto def = plan("0.4,0.4", 0.2, 12, 2, nullptr,
                              { { "wipe_tower_interface_run_in", "1" }, { "physical_extruder_map", "0,1" }, { "wipe_tower_y", "20" } });
        CHECK(check_run_ins(*off).run_ins == 0);
        CHECK(check_run_ins(*def).run_ins == 0);
        // Same-material plate: the interface trigger never fires, so the Default type reserves nothing either.
        CHECK(def->tower->get_brim_width() == Approx(off->tower->get_brim_width()));
        CHECK(TowerInterface::entry_run_in_reserve(def->config, { 0, 1 }, 0.5) == 0.);
        const WipeTowerFootprint fo = estimate_wipe_tower_footprint(off->config, WipeTowerType::Type1, { 0, 1 }, 0.2, 2.4);
        const WipeTowerFootprint fd = estimate_wipe_tower_footprint(def->config, WipeTowerType::Type1, { 0, 1 }, 0.2, 2.4);
        CHECK(fd.brim_width == Approx(fo.brim_width));
    }
    SECTION("one nozzle: no nozzle change, nothing reserved")
    {
        const auto t = plan_with(one_nozzle_config(with_run_in({ { "filament_tower_interface_pre_extrusion_dist", "6,9" } })), 0.2, 12, 2, nullptr);
        CHECK(check_run_ins(*t).run_ins == 0);
        CHECK(t->tower->get_brim_width() < 6.f);
        CHECK(TowerInterface::entry_run_in_reserve(t->config, { 0, 1 }, 0.5) == 0.);
    }
}

TEST_CASE("Tower interface settings: the run-in is an interface option only with the interface trigger", "[ALMTower]")
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_deserialize_strict({ { "wipe_tower_interface_run_in", "1" }, { "wipe_tower_wall_gap", "1" } });
    // Existing projects: no wipe_tower_run_in_trigger, so the interface trigger, as before.
    CHECK(TowerInterface::Settings::from_config(cfg).run_in);
    CHECK(TowerInterface::Settings::from_config(cfg, true).run_in);
    cfg.set_deserialize_strict("wipe_tower_run_in_trigger", "nozzle_change");
    CHECK_FALSE(TowerInterface::Settings::from_config(cfg).run_in);
    // WipeTower2 has no nozzle-change run-in: it reads the option as an interface option, as before.
    CHECK(TowerInterface::Settings::from_config(cfg, true).run_in);
    cfg.set_deserialize_strict("wipe_tower_wall_gap", "0");
    CHECK_FALSE(TowerInterface::Settings::from_config(cfg, true).run_in);
}

// wipe_tower_stagger_toolchange_start on the Bambu Lab tower: the entry corner turns per block visit on any plate, the
// wall-gap notch and the purge start with it. Off (the default) every change keeps layer % 4, as on main.
namespace {

void check_stagger(const PlannedTower &t)
{
    REQUIRE_FALSE(t.tower->merged_slabs_active());
    const float width = t.tower->width();
    const Vec2f rib   = t.tower->test_rib_offset();
    std::set<int> all_phases;
    for (int tool = 0; tool < 2; ++tool) {
        CAPTURE(tool);
        std::vector<int> phases;
        for (size_t layer = 0; layer < t.result.size(); ++layer)
            for (const WipeTower::TestPlannedEntry &e : t.tower->test_planned_entries(layer)) {
                if (e.new_tool != tool)
                    continue;
                CAPTURE(layer, e.entry_phase);
                REQUIRE(e.entry_phase >= 0);
                REQUIRE(e.entry_phase < 4);
                phases.push_back(e.entry_phase);
                all_phases.insert(e.entry_phase);
                const WipeTower::ToolChangeResult *tcr = change_to(t.result[layer], tool);
                REQUIRE(tcr != nullptr);
                // The notch is cut on the wall the purge starts at, at the start's height within a line.
                const Vec2f notch      = e.start_point + Vec2f(0.f, t.tower->test_layer_y_shift(layer)) + rib;
                const bool  left       = e.entry_phase == 0 || e.entry_phase == 3;
                const float notch_wall = left ? rib.x() : rib.x() + width;
                CHECK(std::abs(notch.x() - notch_wall) < 1e-3f);
                CHECK(std::abs(tcr->tool_change_start_pos.x() - notch_wall) < 0.25f * width);
                CHECK(std::abs(tcr->tool_change_start_pos.y() - notch.y()) <= 1.25f * float(t.config.nozzle_diameter.get_at(0)));
            }
        REQUIRE(phases.size() >= 4);
        // A filament's next change never starts on the corner its last one did.
        for (size_t i = 0; i + 1 < phases.size(); ++i) {
            CAPTURE(i);
            CHECK(phases[i] != phases[i + 1]);
        }
    }
    // All four corners in use.
    CHECK(all_phases.size() == 4);
}

void check_layer_mod4(const PlannedTower &t)
{
    size_t seen = 0;
    for (size_t layer = 0; layer < t.tower->test_plan_size(); ++layer)
        for (const WipeTower::TestPlannedEntry &e : t.tower->test_planned_entries(layer)) {
            CAPTURE(layer, e.new_tool);
            CHECK(e.entry_phase == -1);
            const bool left = layer % 4 == 0 || layer % 4 == 3;
            CHECK((left ? e.start_point.x() < 1e-3f : std::abs(e.start_point.x() - t.tower->width()) < 1e-3f));
            ++seen;
        }
    CHECK(seen >= 4);
}

} // namespace

TEST_CASE("Tower entry rotation: wipe_tower_stagger_toolchange_start on the Bambu Lab tower", "[ALMTower]")
{
    SECTION("same-diameter two-nozzle plate, on")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr, { { "wipe_tower_stagger_toolchange_start", "1" } });
        check_stagger(*t);
    }
    SECTION("same-diameter two-nozzle plate, off")
    {
        const auto t = plan("0.4,0.4", 0.2, 12, 2, nullptr);
        check_layer_mod4(*t);
    }
    SECTION("one nozzle, two filaments (AMS), on")
    {
        const auto t = plan_with(one_nozzle_config({ { "wipe_tower_stagger_toolchange_start", "1" } }), 0.2, 12, 2, nullptr);
        check_stagger(*t);
    }
    SECTION("one nozzle, two filaments (AMS), off")
    {
        const auto t = plan_with(one_nozzle_config(), 0.2, 12, 2, nullptr);
        check_layer_mod4(*t);
    }
}
