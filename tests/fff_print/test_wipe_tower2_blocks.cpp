// Edge: Type 2 prime tower material-category bands (wipe_tower_material_blocks), PR 1, PR 2, D8 and D6 (Local-Z).
// Design: tests/design_type2_tower_material_blocks.md. The tower is built directly (WipeTower2 with a planned
// tool change sequence) so every layer and tool change is known; the slice cases at the end go through Print.

#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/GCode/WipeTower2.hpp"
#include "libslic3r/GCode/WipeTowerBands.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"
#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

// A U1-like toolchanger: one nozzle per tool, no SEMM, each filament rams a little when it leaves (the U1's
// filament_multitool_ramming), the printer's own ramming flag off (so no final purge), 0.4 nozzles.
DynamicPrintConfig toolchanger_config(const std::vector<std::string> &types, bool blocks, const char *wall = "rectangle")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const unsigned int n      = (unsigned int) types.size();
    config.set_num_extruders(n);
    config.set_num_filaments(n);
    config.option<ConfigOptionStrings>("filament_type")->values = types;
    std::vector<std::string> colours;
    for (unsigned int i = 0; i < n; ++i)
        colours.push_back(i % 2 ? "#0000FF" : "#FF0000");
    config.option<ConfigOptionStrings>("filament_colour")->values = colours;
    std::string ones, ram_volume, ram_flow;
    for (unsigned int i = 0; i < n; ++i) {
        ones += (i ? "," : "") + std::string("1");
        ram_volume += (i ? "," : "") + std::string("0.5");
        ram_flow += (i ? "," : "") + std::string("10");
    }
    config.set_deserialize_strict({
        { "single_extruder_multi_material", "0" },
        { "enable_filament_ramming", "0" },
        { "filament_multitool_ramming", ones },
        { "filament_multitool_ramming_volume", ram_volume },
        { "filament_multitool_ramming_flow", ram_flow },
        { "enable_prime_tower", "1" },
        { "prime_volume", "45" },
        { "prime_tower_width", "35" },
        { "prime_tower_brim_width", "3" },
        { "wipe_tower_wall_type", wall },
        { "wipe_tower_wall_gap", "1" },
        { "wipe_tower_material_blocks", blocks ? "1" : "0" },
        { "wipe_tower_extra_flow", "100%" },
        { "enable_arc_fitting", "0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
    });
    return config;
}

struct Tower
{
    std::unique_ptr<WipeTower2>                           wt;
    std::vector<std::vector<WipeTower::ToolChangeResult>> layers;
    std::vector<std::vector<WipeTower::ToolChangeResult>> local_z; // per layer, the Local-Z changes' results (D6)
    float                                                 height = 0.f;
};

// orders[layer]: the filaments of the layer in print order, the first one being the one loaded at its start
// (LayerTools::nominal_extruder_order). local_z_layer >= 0 plans a Local-Z change on that layer.
Tower build(const DynamicPrintConfig &dyn, const std::vector<std::vector<unsigned int>> &orders, int local_z_layer = -1,
            float purge = 45.f, const std::vector<std::vector<float>> *purge_matrix = nullptr, bool shrink = true,
            bool one_wall = true)
{
    PrintConfig config;
    config.apply(dyn, true);
    PrintRegionConfig region;
    region.apply(dyn, true);
    Tower t;
    t.wt = std::make_unique<WipeTower2>(config, region, 0, Vec3d::Zero(), WipeTower2::extract_wipe_volumes(config), orders.front().front());
    t.wt->set_material_blocks_shrink(shrink);
    t.wt->set_material_blocks_one_wall(one_wall);
    for (size_t i = 0; i < config.filament_type.values.size(); ++i)
        t.wt->set_extruder(i, config);
    unsigned int current = orders.front().front();
    for (size_t li = 0; li < orders.size(); ++li) {
        const float z = 0.2f * float(li + 1);
        if (int(li) == local_z_layer) {
            const unsigned int other = current == 0 ? 1 : 0;
            t.wt->plan_local_z_toolchange(z, 0.2f, current, other, 20.f);
            t.wt->plan_local_z_toolchange(z, 0.2f, other, current, 20.f);
        }
        t.wt->plan_toolchange(z, 0.2f, current, current);
        for (unsigned int tool : orders[li])
            if (tool != current) {
                t.wt->plan_toolchange(z, 0.2f, current, tool, purge_matrix != nullptr ? (*purge_matrix)[current][tool] : purge);
                current = tool;
            }
        t.height = z;
    }
    t.wt->generate(t.layers, t.local_z);
    return t;
}

// D6: a mixed colour sublayer plan. lz[layer]: the filaments the layer's Local-Z passes load, in order (each one that is
// not loaded yet is a Local-Z change of lz_purge), then orders[layer] as build() plans it.
Tower build_with_local_z(const DynamicPrintConfig &dyn, const std::vector<std::vector<unsigned int>> &lz,
                         const std::vector<std::vector<unsigned int>> &orders, float lz_purge = 45.f, float purge = 45.f)
{
    PrintConfig config;
    config.apply(dyn, true);
    PrintRegionConfig region;
    region.apply(dyn, true);
    const unsigned int start = !lz.front().empty() ? lz.front().front() : orders.front().front();
    Tower t;
    t.wt = std::make_unique<WipeTower2>(config, region, 0, Vec3d::Zero(), WipeTower2::extract_wipe_volumes(config), start);
    for (size_t i = 0; i < config.filament_type.values.size(); ++i)
        t.wt->set_extruder(i, config);
    unsigned int current = start;
    for (size_t li = 0; li < orders.size(); ++li) {
        const float z = 0.2f * float(li + 1);
        for (unsigned int tool : lz[li])
            if (tool != current) {
                t.wt->plan_local_z_toolchange(z, 0.2f, current, tool, lz_purge);
                current = tool;
            }
        t.wt->plan_toolchange(z, 0.2f, current, current);
        for (unsigned int tool : orders[li])
            if (tool != current) {
                t.wt->plan_toolchange(z, 0.2f, current, tool, purge);
                current = tool;
            }
        t.height = z;
    }
    t.wt->generate(t.layers, t.local_z);
    return t;
}

// Two filaments alternating, every layer A..B then B..A (the loaded one first).
std::vector<std::vector<unsigned int>> alternating(size_t layers)
{
    std::vector<std::vector<unsigned int>> out;
    for (size_t li = 0; li < layers; ++li)
        out.push_back(li % 2 == 0 ? std::vector<unsigned int>{ 0, 1 } : std::vector<unsigned int>{ 1, 0 });
    return out;
}

// Every layer's Local-Z results (D6), then its nominal ones.
std::string all_gcode(const Tower &t)
{
    std::string out;
    for (size_t li = 0; li < t.layers.size(); ++li) {
        if (li < t.local_z.size())
            for (const WipeTower::ToolChangeResult &tcr : t.local_z[li])
                out += tcr.gcode;
        for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
            out += tcr.gcode;
    }
    return out;
}

// A layer's results in print order: the Local-Z ones, then the nominal ones.
std::vector<const WipeTower::ToolChangeResult *> layer_tcrs(const Tower &t, size_t li)
{
    std::vector<const WipeTower::ToolChangeResult *> out;
    if (li < t.local_z.size())
        for (const WipeTower::ToolChangeResult &tcr : t.local_z[li])
            out.push_back(&tcr);
    for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
        out.push_back(&tcr);
    return out;
}

// An extrusion of a tool change result, in the tcr's frame (tower-local, turned, plus the rib offset).
struct Seg
{
    Vec2f       a, b;
    size_t      tool;
    std::string section; // ram, wipe, grid (sparse or solid fill), other (wall, brim, inner fill perimeter)
    size_t      change;  // index of the tool change in the tcr this extrusion belongs to (0 before any change)
    float       width;   // the bead width (;WIDTH)
    float       feedrate;
};

std::vector<Seg> extrusions(const WipeTower::ToolChangeResult &tcr)
{
    std::vector<Seg>   out;
    std::istringstream in(tcr.gcode);
    std::string        line;
    Vec2f              pos     = tcr.start_pos;
    size_t             tool    = tcr.initial_tool;
    std::string        section = "other";
    size_t             change  = 0;
    float              width   = 0.f, feedrate = 0.f;
    while (std::getline(in, line)) {
        if (line.rfind(";WIDTH:", 0) == 0)
            width = std::stof(line.substr(7));
        if (line.rfind("; CP TOOLCHANGE UNLOAD", 0) == 0)
            section = "ram";
        // SEMM: the cooling moves turn the filament in the cooling tube (nothing leaves the nozzle); the load moves
        // push the new filament down to the nozzle on the new filament's row.
        else if (line.rfind("; Cooling park", 0) == 0)
            section = "ram";
        else if (line.rfind("; Cooling", 0) == 0)
            section = "cooling";
        else if (line.rfind("; CP TOOLCHANGE LOAD", 0) == 0)
            section = "load";
        else if (line.rfind("; CP TOOLCHANGE WIPE", 0) == 0)
            section = "wipe";
        else if (line.rfind("; CP TOOLCHANGE END", 0) == 0 || line.rfind("; CP EMPTY GRID END", 0) == 0)
            section = "other";
        else if (line.rfind("; CP EMPTY GRID START", 0) == 0)
            section = "grid";
        else if (line.rfind("[change_filament_gcode]", 0) == 0) {
            tool = tcr.new_tool;
            ++change;
        }
        if (line.rfind("G1 ", 0) != 0)
            continue;
        Vec2f              next = pos;
        float              e    = 0.f;
        std::istringstream words(line.substr(3));
        std::string        w;
        while (words >> w) {
            if (w.empty() || w[0] == ';')
                break;
            if (w[0] == 'X')
                next.x() = std::stof(w.substr(1));
            else if (w[0] == 'Y')
                next.y() = std::stof(w.substr(1));
            else if (w[0] == 'E')
                e = std::stof(w.substr(1));
            else if (w[0] == 'F')
                feedrate = std::stof(w.substr(1));
        }
        if (e > 0.f && (next - pos).norm() > 1e-4f)
            out.push_back({ pos, next, tool, section, change, width, feedrate });
        pos = next;
    }
    return out;
}

const WipeTower2::MaterialBand &band_of(const std::vector<WipeTower2::MaterialBand> &bands, int category)
{
    for (const WipeTower2::MaterialBand &b : bands)
        if (b.category == category)
            return b;
    FAIL("no band for category " << category);
    return bands.front();
}

constexpr float TOL = 0.01f; // G-code coordinates are written to 3 decimals

constexpr float BEAD_TOL = 0.02f; // coordinates and widths are written to 3 decimals

// Every ram and wipe extrusion lies in its tool's band (the ram in the old filament's, the wipe in the new one's),
// bead edges included: a row along X covers its centre +- width / 2 in Y, and adjacent bands only touch. Every other
// row along X inside the bands (the band fills and their inner perimeters) keeps its beads inside the one band it is
// in. The wall and the brim lie outside the band spans.
void require_purges_in_bands(const Tower &t, const std::vector<int> &category_of_tool)
{
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const Vec2f                                 offset = t.wt->get_rib_offset();
    size_t                                      checked = 0, fills = 0;
    for (size_t li = 0; li < t.layers.size(); ++li)
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
            for (const Seg &s : extrusions(*tcr)) {
                const float ya = s.a.y() - offset.y(), yb = s.b.y() - offset.y();
                if (s.section == "cooling") {
                    // SEMM cooling moves (nothing leaves the nozzle) run one ram step past the ram: they may cross into the
                    // next band, but never past the outer wall's bead (#1271 review (d)).
                    const float pw = 2.f * bands.front().y_min, depth = t.wt->get_depth();
                    CAPTURE(li, ya, yb, pw, depth);
                    REQUIRE(std::min(ya, yb) >= -0.5f * pw - TOL);
                    REQUIRE(std::max(ya, yb) <= depth + 0.5f * pw + TOL);
                    continue;
                }
                if (s.section == "ram" || s.section == "wipe" || s.section == "load") {
                    const WipeTower2::MaterialBand &band = band_of(bands, category_of_tool[s.tool]);
                    CAPTURE(li, s.section, s.tool, ya, yb, s.width, band.y_min, band.y_max);
                    REQUIRE(std::min(ya, yb) >= band.y_min - TOL);
                    REQUIRE(std::max(ya, yb) <= band.y_max + TOL);
                    if (std::abs(ya - yb) < 1e-3f) {
                        REQUIRE(ya - 0.5f * s.width >= band.y_min - BEAD_TOL);
                        REQUIRE(ya + 0.5f * s.width <= band.y_max + BEAD_TOL);
                    }
                    ++checked;
                } else if (std::abs(ya - yb) < 1e-3f) {
                    for (const WipeTower2::MaterialBand &band : bands)
                        if (ya > band.y_min + 1e-3f && ya < band.y_max - 1e-3f) {
                            CAPTURE(li, s.section, s.tool, ya, s.width, band.y_min, band.y_max);
                            REQUIRE(ya - 0.5f * s.width >= band.y_min - BEAD_TOL);
                            REQUIRE(ya + 0.5f * s.width <= band.y_max + BEAD_TOL);
                            ++fills;
                        }
                }
            }
    REQUIRE(checked > 0);
    REQUIRE(fills > 0);
}

} // namespace

TEST_CASE("Material blocks: band planner", "[WipeTower2][Blocks]")
{
    using WipeTowerBands::Plan;
    using WipeTowerBands::plan;
    // PLA (100) -> PETG (300) on one layer, PETG -> PLA on the next; each change rams 1.0 and wipes 4.5 on fresh rows.
    std::vector<WipeTowerBands::Layer> layers(2);
    layers[0].changes.push_back({ 100, 300, 5.f, 1.f, 4.5f });
    layers[1].changes.push_back({ 300, 100, 5.f, 1.f, 4.5f });
    const Plan p = plan(layers, [](size_t li) { return li % 2 == 0; });

    REQUIRE(p.categories == std::vector<int>{ 100, 300 });
    REQUIRE(layers[0].changes[0].split());
    // Each band is as deep as its largest layer: the purge (the ram of the other layer is smaller).
    REQUIRE_THAT(p.depth[0], WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.depth[1], WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.total, WithinAbs(9.f, 1e-6f));
    // Layer 0 is turned: the bands are laid mirrored. The ram goes into PLA's band, the wipe into PETG's.
    REQUIRE(p.layers[0].turned);
    REQUIRE_THAT(p.layers[0].local_start[0], WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.layers[0].local_start[1], WithinAbs(0.f, 1e-6f));
    REQUIRE_THAT(p.layers[0].placements[0].ram_cursor, WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.layers[0].placements[0].wipe_cursor, WithinAbs(0.f, 1e-6f));
    REQUIRE_THAT(p.layers[1].placements[0].ram_cursor, WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.layers[1].placements[0].wipe_cursor, WithinAbs(0.f, 1e-6f));
    REQUIRE_THAT(p.layers[1].used[0], WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.layers[1].used[1], WithinAbs(1.f, 1e-6f));

    // Same category, or no ram: one box (required depth) in the new filament's band.
    std::vector<WipeTowerBands::Layer> joined(1);
    joined[0].changes.push_back({ 100, 100, 5.f, 1.f, 4.5f });
    joined[0].changes.push_back({ 100, 600, 3.f, 0.f, 3.f });
    REQUIRE_FALSE(joined[0].changes[0].split());
    REQUIRE_FALSE(joined[0].changes[1].split());
    const Plan pj = plan(joined, [](size_t) { return false; });
    REQUIRE_THAT(pj.depth[0], WithinAbs(5.f, 1e-6f));
    REQUIRE_THAT(pj.depth[1], WithinAbs(3.f, 1e-6f));
    REQUIRE_THAT(pj.layers[0].placements[1].ram_cursor, WithinAbs(5.f, 1e-6f));
}

TEST_CASE("Material blocks: one category, or the key off, is today's tower", "[WipeTower2][Blocks]")
{
    const auto orders = alternating(12);
    SECTION("PLA + PLA with the key on")
    {
        const Tower off = build(toolchanger_config({ "PLA", "PLA" }, false), orders);
        const Tower on  = build(toolchanger_config({ "PLA", "PLA" }, true), orders);
        REQUIRE_FALSE(on.wt->material_blocks_active());
        REQUIRE(all_gcode(on) == all_gcode(off));
        REQUIRE_THAT(on.wt->get_depth(), WithinAbs(off.wt->get_depth(), 1e-6f));
    }
    SECTION("PLA + PETG with the key off")
    {
        const Tower off = build(toolchanger_config({ "PLA", "PETG" }, false), orders);
        REQUIRE_FALSE(off.wt->material_blocks_active());
        REQUIRE(all_gcode(off).find("MATERIAL BAND") == std::string::npos);
    }
    SECTION("Local-Z tool changes are banded (D6 follow-up); one category with them is today's tower")
    {
        const Tower off = build(toolchanger_config({ "PLA", "PETG" }, false), orders, 5);
        const Tower on  = build(toolchanger_config({ "PLA", "PETG" }, true), orders, 5);
        REQUIRE_FALSE(off.wt->material_blocks_active());
        REQUIRE(all_gcode(off).find("MATERIAL BAND") == std::string::npos);
        REQUIRE(on.wt->material_blocks_active());
        REQUIRE(on.local_z[5].size() == 2);
        require_purges_in_bands(on, { 100, 300 });
        const Tower one_off = build(toolchanger_config({ "PLA", "PLA" }, false), orders, 5);
        const Tower one_on  = build(toolchanger_config({ "PLA", "PLA" }, true), orders, 5);
        REQUIRE_FALSE(one_on.wt->material_blocks_active());
        REQUIRE(all_gcode(one_on) == all_gcode(one_off));
    }
    SECTION("Local-Z tool changes with no sparse layers keep today's tower")
    {
        DynamicPrintConfig on  = toolchanger_config({ "PLA", "PETG" }, true);
        DynamicPrintConfig off = toolchanger_config({ "PLA", "PETG" }, false);
        on.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(true));
        off.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(true));
        const Tower t_on  = build(on, orders, 5);
        const Tower t_off = build(off, orders, 5);
        REQUIRE_FALSE(t_on.wt->material_blocks_active());
        REQUIRE(all_gcode(t_on) == all_gcode(t_off));
    }
    // PR 2: the modes PR 1 left on today's plan (D11) are banded now; with the key off they are today's tower, and with
    // one category the key changes nothing in them either.
    auto check_mode = [&orders](const char *key, ConfigOption *value) {
        DynamicPrintConfig on  = toolchanger_config({ "PLA", "PETG" }, true);
        DynamicPrintConfig off = toolchanger_config({ "PLA", "PETG" }, false);
        on.set_key_value(key, value->clone());
        off.set_key_value(key, value->clone());
        const Tower t_on  = build(on, orders);
        const Tower t_off = build(off, orders);
        REQUIRE(t_on.wt->material_blocks_active());
        REQUIRE_FALSE(t_off.wt->material_blocks_active());
        REQUIRE(all_gcode(t_off).find("MATERIAL BAND") == std::string::npos);
        DynamicPrintConfig one_on  = toolchanger_config({ "PLA", "PLA" }, true);
        DynamicPrintConfig one_off = toolchanger_config({ "PLA", "PLA" }, false);
        one_on.set_key_value(key, value->clone());
        one_off.set_key_value(key, value);
        REQUIRE(all_gcode(build(one_on, orders)) == all_gcode(build(one_off, orders)));
    };
    SECTION("Single extruder multi-material is banded (PR 2)")
    {
        check_mode("single_extruder_multi_material", new ConfigOptionBool(true));
    }
    SECTION("No sparse layers is banded (PR 2)")
    {
        check_mode("wipe_tower_no_sparse_layers", new ConfigOptionBool(true));
    }
    SECTION("Sparse layer combination is banded (PR 2)")
    {
        check_mode("wipe_tower_sparse_layers_combination", new ConfigOptionBool(true));
    }
    SECTION("A final purge that rams is banded (PR 2)")
    {
        check_mode("enable_filament_ramming", new ConfigOptionBool(true));
    }
}

TEST_CASE("Material blocks: PLA + PETG purges stay in their bands on both layer parities", "[WipeTower2][Blocks]")
{
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    const Tower t = build(toolchanger_config({ "PLA", "PETG" }, true, wall), alternating(12));
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> bands = t.wt->material_bands();
    REQUIRE(bands.size() == 2);
    REQUIRE(bands[0].category == 100);
    REQUIRE(bands[1].category == 300);
    // The bands meet and span the tower body: total depth + one perimeter width.
    REQUIRE_THAT(bands[0].y_max, WithinAbs(bands[1].y_min, 1e-4f));
    REQUIRE_THAT(t.wt->get_depth(), WithinAbs(bands[1].y_max - bands[0].y_min + 0.5f, 1e-3f));
    require_purges_in_bands(t, { 100, 300 });

    // Stability: every layer lays each band at the same absolute span.
    const auto per_layer = t.wt->material_bands_per_layer();
    REQUIRE(per_layer.size() == 12);
    for (size_t li = 0; li < per_layer.size(); ++li)
        for (size_t b = 0; b < bands.size(); ++b) {
            CAPTURE(li, b);
            REQUIRE_THAT(per_layer[li][b].y_min, WithinAbs(bands[b].y_min, 1e-3f));
            REQUIRE_THAT(per_layer[li][b].y_max, WithinAbs(bands[b].y_max, 1e-3f));
        }
}

TEST_CASE("Material blocks: a split change wipes on fresh rows, entering through its wall gap", "[WipeTower2][Blocks]")
{
    const Tower t = build(toolchanger_config({ "PLA", "PETG" }, true), alternating(8));
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const Vec2f                                 offset = t.wt->get_rib_offset();
    const std::vector<int>                      cat    = { 100, 300 };
    size_t                                      turned = 0, unturned = 0;
    for (size_t li = 0; li < t.layers.size(); ++li)
        for (const WipeTower::ToolChangeResult &tcr : t.layers[li]) {
            if (tcr.new_tool == tcr.initial_tool)
                continue;
            // Review (a): no move between the old filament's ram and the tool change (its retraction is there, in its
            // own band); the positioning move after the change takes the new tool to its band.
            const size_t band_mark = tcr.gcode.find("; CP TOOLCHANGE MATERIAL BAND");
            const size_t change_at = tcr.gcode.find("[change_filament_gcode]");
            REQUIRE(band_mark != std::string::npos);
            REQUIRE(change_at != std::string::npos);
            REQUIRE(band_mark < change_at);
            REQUIRE(tcr.gcode.substr(band_mark, change_at - band_mark).find("\nG1") == std::string::npos);
            const size_t back_at = tcr.gcode.find("\nG1 X", change_at);
            REQUIRE(back_at != std::string::npos);
            const size_t y_at = tcr.gcode.find(" Y", back_at + 1);
            REQUIRE(y_at != std::string::npos);
            const float back_y = std::stof(tcr.gcode.substr(y_at + 2)) - offset.y();
            const std::vector<Seg> segs  = extrusions(tcr);
            const Seg             *first = nullptr;
            for (const Seg &s : segs)
                if (s.section == "wipe") {
                    first = &s;
                    break;
                }
            REQUIRE(first != nullptr);
            // The first wipe row is the band's first row (no first_wipe_line on the ram): its bead's edge on the
            // band's edge, at the band start on unturned layers and the band end on turned ones (layer 0 is turned).
            const WipeTower2::MaterialBand &band  = band_of(bands, cat[tcr.new_tool]);
            const float                     y     = first->a.y() - offset.y();
            const bool                      is_turned = li % 2 == 0;
            const float                     half  = 0.5f * first->width;
            CAPTURE(li, y, back_y, band.y_min, band.y_max);
            REQUIRE_THAT(y, WithinAbs(is_turned ? band.y_max - half : band.y_min + half, TOL));
            REQUIRE(back_y >= band.y_min - TOL);
            REQUIRE(back_y <= band.y_max + TOL);
            // The wall gap is level with that first row (stagger off).
            REQUIRE(tcr.has_gap_entry);
            REQUIRE_THAT(tcr.gap_entry.y() - offset.y(), WithinAbs(y, TOL));
            (is_turned ? turned : unturned) += 1;
        }
    REQUIRE(turned > 0);
    REQUIRE(unturned > 0);
}

TEST_CASE("Material blocks: a band's leftover is filled by its own category, or by the shell solid under a purge",
          "[WipeTower2][Blocks]")
{
    // Layer 2 prints PLA only (no tool change); PETG purges again on layer 3.
    std::vector<std::vector<unsigned int>> orders = { { 0, 1 }, { 1, 0 }, { 0 }, { 0, 1 }, { 1, 0 }, { 0, 1 } };
    const Tower t = build(toolchanger_config({ "PLA", "PETG" }, true), orders);
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const Vec2f                                 offset = t.wt->get_rib_offset();
    const WipeTower2::MaterialBand             &petg   = band_of(bands, 300);
    const WipeTower2::MaterialBand             &pla    = band_of(bands, 100);
    auto in_band = [&offset](const Seg &s, const WipeTower2::MaterialBand &b) {
        const float y = 0.5f * (s.a.y() + s.b.y()) - offset.y();
        return y > b.y_min + 0.1f && y < b.y_max - 0.1f;
    };

    // Layer 2: one tcr, the PLA shell. PETG's band gets a solid fill (horizontal rows), PLA's a sparse one.
    REQUIRE(t.layers[2].size() == 1);
    size_t petg_rows = 0, petg_tool_other = 0, pla_vertical = 0;
    for (const Seg &s : extrusions(t.layers[2].front())) {
        if (s.section != "grid")
            continue;
        if (in_band(s, petg)) {
            if (s.tool != 0)
                ++petg_tool_other;
            if (std::abs(s.a.y() - s.b.y()) < 1e-3f && std::abs(s.a.x() - s.b.x()) > 5.f)
                ++petg_rows;
        }
        if (in_band(s, pla) && std::abs(s.a.x() - s.b.x()) < 1e-3f && std::abs(s.a.y() - s.b.y()) > 1.f)
            ++pla_vertical;
    }
    REQUIRE(petg_tool_other == 0);
    REQUIRE(petg_rows >= 3);
    REQUIRE(pla_vertical >= 2);

    // On a layer with both filaments, each fills its own band: no grid extrusion of one tool in the other's band.
    for (size_t li : { size_t(1), size_t(3), size_t(4) })
        for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
            for (const Seg &s : extrusions(tcr)) {
                if (s.section != "grid")
                    continue;
                CAPTURE(li, s.tool);
                if (in_band(s, petg))
                    REQUIRE(s.tool == 1);
                if (in_band(s, pla))
                    REQUIRE(s.tool == 0);
            }
}

TEST_CASE("Material blocks: a stretch of layers without one material", "[WipeTower2][Blocks]")
{
    // Review (d): PETG is absent on layers 2-4. PLA fills PETG's band there (rule 2): sparse on 2 and 3, solid on 4
    // under layer 5's PETG purge; layer 5's first PETG row lands on that PLA and starts slowly (D5).
    const std::vector<std::vector<unsigned int>> orders = { { 0, 1 }, { 1, 0 }, { 0 }, { 0 }, { 0 }, { 0, 1 }, { 1, 0 }, { 0, 1 } };
    DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PETG" }, true);
    cfg.set_deserialize_strict({ { "initial_layer_speed", "20" }, { "sparse_infill_speed", "100" }, { "wipe_tower_max_purge_speed", "90" } });
    const Tower t = build(cfg, orders);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 300 });
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const Vec2f                                 offset = t.wt->get_rib_offset();
    const WipeTower2::MaterialBand             &petg   = band_of(bands, 300);
    auto rows_in_petg = [&](size_t li, size_t &tool_other) {
        size_t rows = 0;
        for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
            for (const Seg &s : extrusions(tcr)) {
                const float y = 0.5f * (s.a.y() + s.b.y()) - offset.y();
                if (s.section != "grid" || y < petg.y_min + 0.1f || y > petg.y_max - 0.1f)
                    continue;
                if (s.tool != 0)
                    ++tool_other;
                if (std::abs(s.a.y() - s.b.y()) < 1e-3f && std::abs(s.a.x() - s.b.x()) > 5.f)
                    ++rows;
            }
        return rows;
    };
    for (size_t li : { size_t(2), size_t(3), size_t(4) }) {
        CAPTURE(li);
        size_t     other = 0;
        const auto rows  = rows_in_petg(li, other);
        REQUIRE(other == 0);
        if (li == 4)
            REQUIRE(rows >= 3); // solid
        else
            REQUIRE(rows == 0); // sparse: vertical lines only
    }

    // The first wipe row's speed: slow on layer 5 (over PLA), as usual on layer 7 (over PETG's own purge).
    auto first_petg_wipe_feedrate = [&](size_t li) {
        for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
            for (const Seg &s : extrusions(tcr))
                if (s.section == "wipe" && s.tool == 1)
                    return s.feedrate;
        return 0.f;
    };
    const float slow = first_petg_wipe_feedrate(5), usual = first_petg_wipe_feedrate(7);
    CAPTURE(slow, usual);
    REQUIRE(slow > 0.f);
    REQUIRE(slow < usual);
}

TEST_CASE("Material blocks: four tools, two categories", "[WipeTower2][Blocks]")
{
    // PLA, PLA, PETG, PETG; every layer uses all four, starting with the loaded one.
    std::vector<std::vector<unsigned int>> orders;
    unsigned int                           loaded = 0;
    for (size_t li = 0; li < 10; ++li) {
        std::vector<unsigned int> order;
        for (unsigned int k = 0; k < 4; ++k)
            order.push_back((loaded + k) % 4);
        orders.push_back(order);
        loaded = order.back();
    }
    const Tower t = build(toolchanger_config({ "PLA", "PLA", "PETG", "PETG" }, true), orders);
    REQUIRE(t.wt->material_blocks_active());
    REQUIRE(t.wt->material_bands().size() == 2);
    require_purges_in_bands(t, { 100, 100, 300, 300 });
}

TEST_CASE("Material blocks: the rib tower is squared from the band depth", "[WipeTower2][Blocks]")
{
    const auto  orders = alternating(10);
    const Tower rect   = build(toolchanger_config({ "PLA", "PETG" }, true, "rectangle"), orders);
    const Tower rib    = build(toolchanger_config({ "PLA", "PETG" }, true, "rib"), orders);
    REQUIRE(rect.wt->material_blocks_active());
    REQUIRE(rib.wt->material_blocks_active());
    const float pw     = 0.4f * 1.25f;
    // generate() squares the width from the depth the bands give at the configured width (align_ceil).
    const float square = std::ceil(std::sqrt(std::fabs(rect.wt->get_depth() * 35.f)) / pw) * pw;
    REQUIRE_THAT(rib.wt->width(), WithinAbs(square, 1e-3f));
    // Re-planned at the square width: its own bands make its depth, and the purges stay in them.
    const auto bands = rib.wt->material_bands();
    REQUIRE_THAT(rib.wt->get_depth(), WithinAbs(bands.back().y_max - bands.front().y_min + pw, 1e-3f));
    require_purges_in_bands(rib, { 100, 300 });
}

TEST_CASE("Material blocks: the footprint estimate covers the generated tower", "[WipeTower2][Blocks]")
{
    struct Case
    {
        std::vector<std::string>               types;
        std::vector<std::vector<unsigned int>> orders;
    };
    std::vector<std::vector<unsigned int>> four;
    unsigned int                           loaded = 0;
    for (size_t li = 0; li < 30; ++li) {
        std::vector<unsigned int> order;
        for (unsigned int k = 0; k < 4; ++k)
            order.push_back((loaded + k) % 4);
        four.push_back(order);
        loaded = order.back();
    }
    const std::vector<Case> cases = { { { "PLA", "PETG" }, alternating(30) },
                                      { { "PLA", "TPU" }, alternating(30) },
                                      { { "PLA", "PLA", "PETG", "PETG" }, four } };
    for (const Case &c : cases)
        for (const char *wall : { "rectangle", "rib" }) {
            CAPTURE(c.types.size(), c.types.back(), wall);
            // A large purge, so the bands and not the stability minimum decide the estimate.
            DynamicPrintConfig cfg = toolchanger_config(c.types, true, wall);
            cfg.set_key_value("prime_volume", new ConfigOptionFloat(90.));
            const Tower t = build(cfg, c.orders, -1, 90.f);
            REQUIRE(t.wt->material_blocks_active());
            std::vector<unsigned int> ids;
            for (unsigned int i = 0; i < c.types.size(); ++i)
                ids.push_back(i);
            const WipeTowerFootprint est = estimate_wipe_tower_footprint(cfg, WipeTowerType::Type2, ids, 0.2, t.height);
            const Vec2f              real = t.wt->get_footprint_size();
            CAPTURE(real.x(), real.y(), est.width, est.depth);
            REQUIRE(real.y() <= est.depth + 1e-3);
            REQUIRE(real.x() <= est.width + 1e-3);
            // And close to it (review (c): arrange clearance): at most a quarter more on either side.
            REQUIRE(est.depth <= 1.25 * real.y());
            REQUIRE(est.width <= 1.25 * real.x());
            // The key off estimates today's tower.
            DynamicPrintConfig plain_cfg = cfg;
            plain_cfg.set_key_value("wipe_tower_material_blocks", new ConfigOptionBool(false));
            const WipeTowerFootprint plain = estimate_wipe_tower_footprint(plain_cfg, WipeTowerType::Type2, ids, 0.2, t.height);
            REQUIRE(est.depth >= plain.depth - 1e-6);
        }
}

TEST_CASE("Material blocks: the estimate is banded in every mode the tower bands (PR 2)", "[WipeTower2][Blocks]")
{
    auto estimate = [](DynamicPrintConfig cfg, bool blocks) {
        cfg.set_key_value("wipe_tower_material_blocks", new ConfigOptionBool(blocks));
        cfg.set_key_value("prime_volume", new ConfigOptionFloat(90.));
        return estimate_wipe_tower_footprint(cfg, WipeTowerType::Type2, { 0, 1 }, 0.2, 6.).depth;
    };
    const DynamicPrintConfig base = toolchanger_config({ "PLA", "PETG" }, true);
    REQUIRE(estimate(base, true) > estimate(base, false) + 1.);
    SECTION("per-object towers")
    {
        DynamicPrintConfig cfg = base;
        cfg.set_deserialize_strict({ { "prime_tower_per_object", "1" }, { "print_sequence", "by object" } });
        REQUIRE(estimate(cfg, true) > estimate(cfg, false) + 1.);
    }
    SECTION("a final purge that rams")
    {
        DynamicPrintConfig cfg = base;
        cfg.set_key_value("enable_filament_ramming", new ConfigOptionBool(true));
        REQUIRE(estimate(cfg, true) > estimate(cfg, false) + 1.);
    }
    SECTION("single extruder multi-material")
    {
        DynamicPrintConfig cfg = base;
        cfg.set_key_value("single_extruder_multi_material", new ConfigOptionBool(true));
        cfg.set_key_value("purge_in_prime_tower", new ConfigOptionBool(false)); // the prime volume, not the flush matrix
        REQUIRE(estimate(cfg, true) > estimate(cfg, false) + 1.);
    }
    SECTION("no sparse layers, sparse layer combination")
    {
        for (const char *key : { "wipe_tower_no_sparse_layers", "wipe_tower_sparse_layers_combination" }) {
            DynamicPrintConfig cfg = base;
            cfg.set_key_value(key, new ConfigOptionBool(true));
            REQUIRE(estimate(cfg, true) > estimate(cfg, false) + 1.);
        }
    }
    SECTION("one category stays unbanded")
    {
        const DynamicPrintConfig one = toolchanger_config({ "PLA", "PLA" }, true);
        REQUIRE_THAT(estimate(one, true), WithinAbs(estimate(one, false), 1e-9));
    }
}

TEST_CASE("Material blocks: a copy of a banded tower keeps its bands", "[WipeTower2][Blocks]")
{
    const Tower t = build(toolchanger_config({ "PLA", "PETG" }, true), alternating(6));
    REQUIRE(t.wt->material_blocks_active());
    WipeTower2 copy(*t.wt);
    WipeTower2 assigned = copy;
    REQUIRE(copy.material_blocks_active());
    const auto a = t.wt->material_bands(), b = copy.material_bands(), c = assigned.material_bands();
    REQUIRE(a.size() == b.size());
    REQUIRE(a.size() == c.size());
    for (size_t i = 0; i < a.size(); ++i) {
        REQUIRE(a[i].category == b[i].category);
        REQUIRE_THAT(a[i].y_min, WithinAbs(b[i].y_min, 1e-6f));
        REQUIRE_THAT(a[i].y_max, WithinAbs(c[i].y_max, 1e-6f));
    }
    // The end-of-print unload (Print's final purge path) is the same from the tower and its copies.
    WipeTower2 &orig = *t.wt;
    for (WipeTower2 *w : { &orig, &copy, &assigned })
        w->set_layer(t.height + 0.2f, 0.2f, 0, false, true);
    const std::string from_orig = orig.tool_change((unsigned int) -1).gcode;
    REQUIRE(copy.tool_change((unsigned int) -1).gcode == from_orig);
    REQUIRE(assigned.tool_change((unsigned int) -1).gcode == from_orig);
}

// ---- PR 2: single extruder multi-material, the end-of-print unload, the sparse layer modes, the wait-for-temp park ----

namespace {

// A SEMM printer (MK4 MMU3 / Voron style): one nozzle, the printer rams with the default filament_ramming_parameters,
// cools in the cooling tube and loads with moves along the row; every change purges what build() is given.
DynamicPrintConfig semm_config(const std::vector<std::string> &types, bool blocks, const char *wall = "rectangle")
{
    DynamicPrintConfig config = toolchanger_config(types, blocks, wall);
    config.set_deserialize_strict({ { "single_extruder_multi_material", "1" }, { "enable_filament_ramming", "1" },
                                    { "purge_in_prime_tower", "0" } });
    return config;
}

// `tools` filaments, every layer uses all of them, starting with the loaded one.
std::vector<std::vector<unsigned int>> rotating(size_t layers, unsigned int tools)
{
    std::vector<std::vector<unsigned int>> out;
    unsigned int                           loaded = 0;
    for (size_t li = 0; li < layers; ++li) {
        std::vector<unsigned int> order;
        for (unsigned int k = 0; k < tools; ++k)
            order.push_back((loaded + k) % tools);
        out.push_back(order);
        loaded = order.back();
    }
    return out;
}

void require_bands_stable(const Tower &t)
{
    const std::vector<WipeTower2::MaterialBand>              bands     = t.wt->material_bands();
    const std::vector<std::vector<WipeTower2::MaterialBand>> per_layer = t.wt->material_bands_per_layer();
    REQUIRE_FALSE(per_layer.empty());
    // D3 follow-up: a layer lists the bands it lays (all of them unless the bands shrink), each at its one span.
    for (size_t li = 0; li < per_layer.size(); ++li)
        for (size_t b = 0; b < per_layer[li].size(); ++b) {
            CAPTURE(li, b);
            const WipeTower2::MaterialBand &band = band_of(bands, per_layer[li][b].category);
            REQUIRE_THAT(per_layer[li][b].y_min, WithinAbs(band.y_min, 1e-3f));
            REQUIRE_THAT(per_layer[li][b].y_max, WithinAbs(band.y_max, 1e-3f));
        }
}

// A split change's wipe starts at a row end (the first wipe extrusion, the gap-wall ironing stub, begins there): one
// perimeter width in from the wipe box edge on either side, in the turned or unturned frame alike.
void require_split_wipes_start_at_row_ends(const Tower &t)
{
    const Vec2f offset = t.wt->get_rib_offset();
    const float pw     = 2.f * t.wt->material_bands().front().y_min; // the first band starts half a perimeter width in
    const float w      = t.wt->width();
    size_t      splits = 0;
    for (const auto &layer : t.layers)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            if (tcr.gcode.find("; CP TOOLCHANGE MATERIAL BAND") == std::string::npos)
                continue;
            for (const Seg &s : extrusions(tcr))
                if (s.section == "wipe") {
                    const float x = s.a.x() - offset.x();
                    CAPTURE(x, w);
                    REQUIRE(std::min(std::abs(x - 1.5f * pw), std::abs(x - (w - 1.5f * pw))) < TOL);
                    ++splits;
                    break;
                }
        }
    REQUIRE(splits > 0);
}

float first_wipe_feedrate(const Tower &t, size_t li, size_t tool)
{
    for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
        for (const Seg &s : extrusions(tcr))
            if (s.section == "wipe" && s.tool == tool)
                return s.feedrate;
    return 0.f;
}

// Rows along X of a band's fill (the solid grid) on one layer.
size_t fill_rows_in(const Tower &t, size_t li, const WipeTower2::MaterialBand &band)
{
    const Vec2f offset = t.wt->get_rib_offset();
    size_t      rows   = 0;
    for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
        for (const Seg &s : extrusions(tcr)) {
            const float y = 0.5f * (s.a.y() + s.b.y()) - offset.y();
            if (s.section == "grid" && y > band.y_min + 0.1f && y < band.y_max - 0.1f && std::abs(s.a.y() - s.b.y()) < 1e-3f &&
                std::abs(s.a.x() - s.b.x()) > 5.f)
                ++rows;
        }
    return rows;
}

} // namespace

TEST_CASE("Material blocks (PR 2): SEMM rams, loads and purges stay in their bands", "[WipeTower2][Blocks]")
{
    const char *wall  = GENERATE("rectangle", "rib");
    const float purge = GENERATE(45.f, 140.f);
    CAPTURE(wall, purge);
    SECTION("PLA + PETG")
    {
        const Tower t = build(semm_config({ "PLA", "PETG" }, true, wall), alternating(12), -1, purge);
        REQUIRE(t.wt->material_blocks_active());
        require_purges_in_bands(t, { 100, 300 });
        require_bands_stable(t);
        require_split_wipes_start_at_row_ends(t);
        // The load moves are there, and in the new filament's band (require_purges_in_bands() checks them).
        size_t loads = 0;
        for (const auto &layer : t.layers)
            for (const WipeTower::ToolChangeResult &tcr : layer)
                for (const Seg &s : extrusions(tcr))
                    loads += s.section == "load" ? 1 : 0;
        REQUIRE(loads > 0);
    }
    SECTION("PLA, PLA, PETG, PETG")
    {
        const Tower t = build(semm_config({ "PLA", "PLA", "PETG", "PETG" }, true, wall), rotating(10, 4), -1, purge);
        REQUIRE(t.wt->material_blocks_active());
        require_purges_in_bands(t, { 100, 100, 300, 300 });
        require_bands_stable(t);
    }
}

TEST_CASE("Material blocks (PR 2): a toolchanger's split wipe starts at a row end", "[WipeTower2][Blocks]")
{
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    const Tower t = build(toolchanger_config({ "PLA", "PETG" }, true, wall), alternating(10));
    REQUIRE(t.wt->material_blocks_active());
    require_split_wipes_start_at_row_ends(t);
}

TEST_CASE("Material blocks (PR 2): the end-of-print unload rams into the last filament's band", "[WipeTower2][Blocks]")
{
    const bool   semm   = GENERATE(true, false);
    const size_t layers = GENERATE(size_t(6), size_t(7)); // both turns of the tower's last layer
    CAPTURE(semm, layers);
    DynamicPrintConfig cfg = semm ? semm_config({ "PLA", "PETG" }, true) : toolchanger_config({ "PLA", "PETG" }, true);
    if (!semm)
        cfg.set_key_value("enable_filament_ramming", new ConfigOptionBool(true)); // a toolchanger whose printer rams
    const auto  orders = alternating(layers);
    const Tower t      = build(cfg, orders, -1, semm ? 140.f : 45.f);
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<int>          category = { 100, 300 };
    const unsigned int              last     = orders.back().back();
    const std::vector<WipeTower2::MaterialBand> bands = t.wt->material_bands();
    const WipeTower2::MaterialBand &band     = band_of(bands, category[last]);
    const Vec2f                     offset   = t.wt->get_rib_offset();

    // Print's drop variant: a copy of the tower, one layer up, ramming on the tower.
    WipeTower2 drop(*t.wt);
    drop.set_layer(t.height + 0.2f, 0.2f, 0, false, true);
    drop.set_final_purge_on_tower(true);
    const WipeTower::ToolChangeResult tcr = drop.tool_change((unsigned int) -1);
    size_t rams = 0;
    for (const Seg &s : extrusions(tcr)) {
        if (s.section != "ram")
            continue;
        const float ya = s.a.y() - offset.y(), yb = s.b.y() - offset.y();
        CAPTURE(ya, yb, s.width, band.y_min, band.y_max);
        REQUIRE(std::min(ya, yb) >= band.y_min - TOL);
        REQUIRE(std::max(ya, yb) <= band.y_max + TOL);
        if (std::abs(ya - yb) < 1e-3f) {
            REQUIRE(ya - 0.5f * s.width >= band.y_min - BEAD_TOL);
            REQUIRE(ya + 0.5f * s.width <= band.y_max + BEAD_TOL);
        }
        ++rams;
    }
    REQUIRE(rams > 0);

    // Print's stay variant (no ram): its unload starts in the same band, and lays nothing there.
    WipeTower2 stay(*t.wt);
    stay.set_layer(t.height + 0.2f, 0.2f, 0, false, true);
    stay.set_suppress_ramming(true);
    for (const Seg &s : extrusions(stay.tool_change((unsigned int) -1)))
        REQUIRE(s.section != "ram");

    // #1271 review (e): a tower that is not banded keeps today's unload, drop and stay alike: the key off, and the key on
    // with one category, give the same unload G-code as the key off.
    auto unloads = [&](const DynamicPrintConfig &c, const std::vector<std::string> &types) {
        DynamicPrintConfig typed = c;
        typed.option<ConfigOptionStrings>("filament_type")->values = types;
        const Tower w = build(typed, orders, -1, semm ? 140.f : 45.f);
        REQUIRE_FALSE(w.wt->material_blocks_active());
        WipeTower2 d(*w.wt), st(*w.wt);
        d.set_layer(w.height + 0.2f, 0.2f, 0, false, true);
        d.set_final_purge_on_tower(true);
        st.set_layer(w.height + 0.2f, 0.2f, 0, false, true);
        st.set_suppress_ramming(true);
        return d.tool_change((unsigned int) -1).gcode + st.tool_change((unsigned int) -1).gcode;
    };
    DynamicPrintConfig off_cfg = cfg;
    off_cfg.set_key_value("wipe_tower_material_blocks", new ConfigOptionBool(false));
    const std::string off_unload = unloads(off_cfg, { "PLA", "PETG" });
    REQUIRE(off_unload.find("CP TOOLCHANGE UNLOAD") != std::string::npos);
    REQUIRE(unloads(cfg, { "PLA", "PLA" }) == unloads(off_cfg, { "PLA", "PLA" }));
}

TEST_CASE("Material blocks (PR 2): no sparse layers", "[WipeTower2][Blocks]")
{
    // PLA (0), PLA (1), PETG (2). Layers 3, 6 and 7 have no tool change: with no sparse layers the tower does not lay them.
    const std::vector<std::vector<unsigned int>> orders = { { 0, 2 }, { 2, 0 }, { 0, 1 }, { 1 }, { 1, 2 },
                                                            { 2, 0 }, { 0 },    { 0 },    { 0, 2 }, { 2, 0 } };
    auto config = [](bool no_sparse) {
        DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PLA", "PETG" }, true);
        cfg.set_deserialize_strict({ { "initial_layer_speed", "20" }, { "sparse_infill_speed", "100" }, { "wipe_tower_max_purge_speed", "90" },
                                     { "wipe_tower_no_sparse_layers", no_sparse ? "1" : "0" } });
        return cfg;
    };
    const Tower laid = build(config(true), orders);
    const Tower all  = build(config(false), orders);
    REQUIRE(laid.wt->material_blocks_active());
    REQUIRE(all.wt->material_blocks_active());
    require_purges_in_bands(laid, { 100, 100, 300 });
    require_bands_stable(laid);
    // The bands are where every-layer towers put them.
    const auto a = laid.wt->material_bands(), b = all.wt->material_bands();
    REQUIRE(a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        REQUIRE_THAT(a[i].y_min, WithinAbs(b[i].y_min, 1e-4f));
        REQUIRE_THAT(a[i].y_max, WithinAbs(b[i].y_max, 1e-4f));
    }

    const WipeTower2::MaterialBand &petg = band_of(a, 300);
    // Layer 2 lays PLA in PETG's band (rule 2). The next layer laid is 4, which purges PETG there: solid. With every layer
    // laid the next one is 3 (no PETG): sparse.
    CHECK(fill_rows_in(laid, 2, petg) >= 3);
    CHECK(fill_rows_in(all, 2, petg) == 0);
    // Layers 6 and 7 are not laid, so layer 8's first PETG row lands on layer 5's PETG: no slow first row (D5), where the
    // every-layer tower's lands on layers 6-7's PLA fill and starts slowly. Layer 4's lands on layer 2's PLA: slow.
    const float laid_8 = first_wipe_feedrate(laid, 8, 2), all_8 = first_wipe_feedrate(all, 8, 2), laid_4 = first_wipe_feedrate(laid, 4, 2);
    CAPTURE(laid_8, all_8, laid_4);
    REQUIRE(laid_8 > 0.f);
    REQUIRE(all_8 > 0.f);
    REQUIRE(laid_4 > 0.f);
    CHECK(all_8 < laid_8);
    CHECK(laid_4 < laid_8);
}

TEST_CASE("Material blocks (PR 2): sparse layer combination", "[WipeTower2][Blocks]")
{
    // PETG is absent on layers 2-4: they fold into one thicker layer (4), which PLA fills, solid in PETG's band under
    // layer 5's PETG purge.
    const std::vector<std::vector<unsigned int>> orders = { { 0, 1 }, { 1, 0 }, { 0 }, { 0 }, { 0 }, { 0, 1 }, { 1, 0 }, { 0, 1 } };
    DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PETG" }, true);
    cfg.set_key_value("wipe_tower_sparse_layers_combination", new ConfigOptionBool(true));
    cfg.option<ConfigOptionFloats>("max_layer_height")->values = std::vector<double>(2, 0.8);
    const Tower t = build(cfg, orders);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 300 });
    require_bands_stable(t);
    size_t folded = 0;
    for (const auto &layer : t.layers)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            folded += tcr.combined_away ? 1 : 0;
    REQUIRE(folded >= 2);
    REQUIRE_FALSE(t.layers[4].front().combined_away);
    CHECK(fill_rows_in(t, 4, band_of(t.wt->material_bands(), 300)) >= 3);
}

TEST_CASE("Material blocks (PR 2): the footprint estimate covers SEMM and no-sparse towers", "[WipeTower2][Blocks]")
{
    const char *wall = GENERATE("rectangle", "rib");
    for (int mode = 0; mode < 3; ++mode) {
        CAPTURE(wall, mode);
        DynamicPrintConfig cfg = mode == 0 ? semm_config({ "PLA", "PETG" }, true, wall) : toolchanger_config({ "PLA", "PETG" }, true, wall);
        if (mode == 1)
            cfg.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(true));
        if (mode == 2)
            cfg.set_key_value("enable_filament_ramming", new ConfigOptionBool(true));
        cfg.set_key_value("prime_volume", new ConfigOptionFloat(90.));
        const Tower t = build(cfg, alternating(30), -1, 90.f);
        REQUIRE(t.wt->material_blocks_active());
        const WipeTowerFootprint est  = estimate_wipe_tower_footprint(cfg, WipeTowerType::Type2, { 0, 1 }, 0.2, t.height);
        const Vec2f              real = t.wt->get_footprint_size();
        CAPTURE(real.x(), real.y(), est.width, est.depth);
        REQUIRE(real.y() <= est.depth + 1e-3);
        REQUIRE(real.x() <= est.width + 1e-3);
        REQUIRE(est.depth <= 1.5 * real.y());
    }
}

TEST_CASE("Material blocks (PR 2): the SEMM flush-matrix estimate covers the tower", "[WipeTower2][Blocks]")
{
    // #1271 review (a): purge_in_prime_tower on, as on the MK4 MMU3 and Voron profiles. An asymmetric matrix: 200 mm3 into
    // PETG, 10 into PLA, which is below PLA's minimal purge (30), so the estimate takes 30 there.
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    DynamicPrintConfig cfg = semm_config({ "PLA", "PETG" }, true, wall);
    cfg.set_deserialize_strict({ { "purge_in_prime_tower", "1" }, { "flush_volumes_matrix", "0,200,10,0" }, { "flush_multiplier", "1" },
                                 { "filament_minimal_purge_on_wipe_tower", "30,15" } });
    // What Print plans with nothing wiped into infill: the matrix value (the minimal purge is taken off and put back).
    const std::vector<std::vector<float>> purges = { { 0.f, 200.f }, { 10.f, 0.f } };
    const Tower t = build(cfg, alternating(30), -1, 0.f, &purges);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 300 });
    const WipeTowerFootprint est  = estimate_wipe_tower_footprint(cfg, WipeTowerType::Type2, { 0, 1 }, 0.2, t.height);
    const Vec2f              real = t.wt->get_footprint_size();
    CAPTURE(real.x(), real.y(), est.width, est.depth);
    REQUIRE(real.y() <= est.depth + 1e-3);
    REQUIRE(real.x() <= est.width + 1e-3);
    REQUIRE(est.depth <= 2.0 * real.y());
    // The matrix, not the prime volume: the key-on estimate grows with the flush into PETG.
    DynamicPrintConfig more = cfg;
    more.set_deserialize_strict({ { "flush_volumes_matrix", "0,400,10,0" } });
    REQUIRE(estimate_wipe_tower_footprint(more, WipeTowerType::Type2, { 0, 1 }, 0.2, t.height).depth > est.depth + 1.);
}

TEST_CASE("Material blocks (PR 2): with no sparse layers a first layer without a tool change is not laid", "[WipeTower2][Blocks]")
{
    // #1271 review (c): G-code export skips every tower layer without a tool change with no sparse layers, the first too.
    const std::vector<std::vector<unsigned int>> orders = { { 0 }, { 0, 1 }, { 1, 0 }, { 0 }, { 0, 1 }, { 1, 0 } };
    DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PETG" }, true);
    cfg.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(true));
    const Tower t = build(cfg, orders);
    REQUIRE(t.wt->material_blocks_active());
    CHECK_FALSE(t.wt->material_blocks_layer_laid(0));
    CHECK(t.wt->material_blocks_layer_laid(1));
    CHECK_FALSE(t.wt->material_blocks_layer_laid(3));
    CHECK(t.wt->material_blocks_layer_laid(4));
    require_purges_in_bands(t, { 100, 300 });
    require_bands_stable(t);
    // Every layer laid: all of them count.
    DynamicPrintConfig every = toolchanger_config({ "PLA", "PETG" }, true);
    const Tower        all   = build(every, orders);
    CHECK(all.wt->material_blocks_layer_laid(0));
    CHECK(all.wt->material_blocks_layer_laid(3));
}

TEST_CASE("Material blocks (PR 2): the wait-for-temp park after a split is beside the new filament's band", "[WipeTower2][Blocks]")
{
    DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PETG" }, true);
    cfg.set_key_value("wait_for_temp_on_wipe_tower", new ConfigOptionBool(true));
    cfg.option<ConfigOptionFloats>("wipe_tower_x")->values = { 80. };
    cfg.option<ConfigOptionFloats>("wipe_tower_y")->values = { 80. };
    const Tower t = build(cfg, alternating(8));
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const Vec2f                                 offset = t.wt->get_rib_offset();
    const std::vector<int>                      cat    = { 100, 300 };
    auto xy_after = [](const std::string &gcode, size_t from, size_t &at) {
        at = gcode.find("\nG1 X", from);
        REQUIRE(at != std::string::npos);
        const size_t y = gcode.find(" Y", at + 1);
        REQUIRE(y != std::string::npos);
        return Vec2f(std::stof(gcode.substr(at + 5)), std::stof(gcode.substr(y + 2)));
    };
    size_t parks = 0;
    for (const auto &layer : t.layers)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            const size_t band_mark = tcr.gcode.find("; CP TOOLCHANGE MATERIAL BAND");
            if (band_mark == std::string::npos)
                continue;
            const size_t change = tcr.gcode.find("[change_filament_gcode]", band_mark);
            const size_t wait   = tcr.gcode.find(WipeTower2::wait_for_temp_tag(), band_mark);
            REQUIRE(change != std::string::npos);
            REQUIRE(wait != std::string::npos);
            size_t      park_at = 0, entry_at = 0;
            const Vec2f park  = xy_after(tcr.gcode, change, park_at) - offset;
            const Vec2f entry = xy_after(tcr.gcode, wait, entry_at) - offset;
            REQUIRE(park_at < wait);
            const WipeTower2::MaterialBand &band = band_of(bands, cat[tcr.new_tool]);
            CAPTURE(park.x(), park.y(), entry.x(), entry.y(), band.y_min, band.y_max, t.wt->width());
            // Beside the tower body, level with the new filament's first wipe row, then straight back into that row.
            REQUIRE((park.x() < -TOL || park.x() > t.wt->width() + TOL));
            REQUIRE(park.y() >= band.y_min - TOL);
            REQUIRE(park.y() <= band.y_max + TOL);
            REQUIRE_THAT(entry.y(), WithinAbs(park.y(), TOL));
            ++parks;
        }
    REQUIRE(parks > 0);
}

namespace {

void add_cube_per_tool(Model &model, int tools)
{
    for (int tool = 1; tool <= tools; ++tool) {
        ModelObject *object = model.add_object();
        object->name        = "cube-" + std::to_string(tool) + ".stl";
        TriangleMesh m      = Test::mesh(Test::TestMesh::cube_20x20x20);
        m.scale(Vec3f(1.f, 1.f, 0.2f)); // 4 mm: 20 layers
        object->add_volume(m);
        object->add_instance()->set_offset(Vec3d(60. + 30. * tool, 80., 0.));
        object->ensure_on_bed();
        object->volumes.front()->config.set("extruder", tool);
    }
}

std::string slice(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    add_cube_per_tool(model, 2);
    DynamicPrintConfig c = config;
    c.option<ConfigOptionFloats>("wipe_tower_x")->values = { 20. };
    c.option<ConfigOptionFloats>("wipe_tower_y")->values = { 150. };
    c.set_deserialize_strict({ { "skirt_loops", "0" }, { "brim_type", "no_brim" }, { "machine_start_gcode", "" },
                               { "change_filament_gcode", "T{next_extruder}" } });
    print.apply(model, c);
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

// The G-code without its config block (the new key's line) and the header lines that name the time.
std::string without_config(const std::string &gcode)
{
    std::istringstream in(gcode);
    std::string        line, out;
    bool               in_config = false;
    while (std::getline(in, line)) {
        if (line.find("CONFIG_BLOCK_START") != std::string::npos)
            in_config = true;
        if (!in_config && line.find("generated by") == std::string::npos)
            out += line + "\n";
        if (line.find("CONFIG_BLOCK_END") != std::string::npos)
            in_config = false;
    }
    return out;
}

} // namespace

TEST_CASE("Material blocks: slicing two cubes", "[WipeTower2][Blocks]")
{
    SECTION("PLA + PLA: the key changes nothing but its config line")
    {
        const std::string off = slice(toolchanger_config({ "PLA", "PLA" }, false));
        const std::string on  = slice(toolchanger_config({ "PLA", "PLA" }, true));
        REQUIRE(on.find("; wipe_tower_material_blocks = 1") != std::string::npos);
        REQUIRE(without_config(on) == without_config(off));
    }
    SECTION("PLA + PETG: the bands are laid")
    {
        const std::string on = slice(toolchanger_config({ "PLA", "PETG" }, true));
        REQUIRE(on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
        const std::string off = slice(toolchanger_config({ "PLA", "PETG" }, false));
        REQUIRE(off.find("; CP TOOLCHANGE MATERIAL BAND") == std::string::npos);
    }
}

// Orca #18464 on the banded tower: a result is joined once behind its change (a band fill or the shell) and once in
// front of it (the start filament's band fill), and each join's travel across the tower may retract. Each side has its
// own placeholders, at most once, on its side of [change_filament_gcode], so append_tcr2 fills each with the
// retraction of the filament loaded there.
TEST_CASE("Material blocks: each crossing of a banded result has its own placeholders", "[WipeTower2][Blocks]")
{
    // PLA, PETG, PETG, PLA. Each layer starts on a filament whose band it does not purge into, so that band's fill is
    // laid in front of the first change (fill rule 1), and the other band is purged twice. Without one wall filament
    // (D7) the shell follows the first change, so that change is joined on both sides on every layer.
    const std::vector<std::vector<unsigned int>> orders = { { 1, 0, 3 }, { 3, 2, 1 }, { 1, 0, 3 }, { 3, 2, 1 },
                                                            { 1, 0, 3 }, { 3, 2, 1 }, { 1, 0, 3 }, { 3, 2, 1 } };
    const int local_z_layer = GENERATE(-1, 4);
    INFO((local_z_layer < 0 ? "nominal changes only" : "with Local-Z changes on layer 4"));
    auto count = [](const std::string &s, const std::string &what) {
        size_t n = 0;
        for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + 1))
            ++n;
        return n;
    };
    const std::string before_r = "[wipe_tower_crossing_retraction_before_change]";
    const std::string before_u = "[wipe_tower_crossing_deretraction_before_change]";
    const std::string after_r  = "[wipe_tower_crossing_retraction_after_change]";
    const std::string after_u  = "[wipe_tower_crossing_deretraction_after_change]";
    const std::string change   = "[change_filament_gcode]";

    SECTION("Every travel retracts")
    {
        DynamicPrintConfig config = toolchanger_config({ "PLA", "PETG", "PETG", "PLA" }, true);
        config.set_deserialize_strict({ { "retraction_length", "0.8" }, { "retraction_minimum_travel", "0" } });
        const Tower t = build(config, orders, local_z_layer, 45.f, nullptr, true, false);
        REQUIRE(t.wt->material_blocks_active());
        size_t before = 0, after = 0, both = 0;
        auto check = [&](const WipeTower::ToolChangeResult &tcr) {
            CAPTURE(tcr.initial_tool, tcr.new_tool, tcr.print_z);
            CHECK(count(tcr.gcode, before_r) == (tcr.crossing_before_change ? 1u : 0u));
            CHECK(count(tcr.gcode, before_u) == (tcr.crossing_before_change ? 1u : 0u));
            CHECK(count(tcr.gcode, after_r) == (tcr.crossing_after_change ? 1u : 0u));
            CHECK(count(tcr.gcode, after_u) == (tcr.crossing_after_change ? 1u : 0u));
            const size_t at_change = tcr.gcode.find(change);
            if (tcr.crossing_before_change) {
                ++before;
                CHECK(tcr.gcode.find(before_r) < tcr.gcode.find(before_u));
                if (at_change != std::string::npos)
                    CHECK(tcr.gcode.find(before_u) < at_change);
            }
            if (tcr.crossing_after_change) {
                ++after;
                CHECK(tcr.gcode.find(after_r) < tcr.gcode.find(after_u));
                if (at_change != std::string::npos)
                    CHECK(tcr.gcode.find(after_r) > at_change);
            }
            if (tcr.crossing_before_change && tcr.crossing_after_change)
                ++both;
        };
        for (const auto &layer : t.layers)
            for (const WipeTower::ToolChangeResult &tcr : layer)
                check(tcr);
        for (const auto &layer : t.local_z)
            for (const WipeTower::ToolChangeResult &tcr : layer)
                check(tcr);
        CAPTURE(before, after, both);
        CHECK(before > 0);
        CHECK(after > 0);
        // The case #1594 filled with one pair: a result with a crossing on each side of its change.
        CHECK(both > 0);
    }
    SECTION("No travel reaches the threshold")
    {
        DynamicPrintConfig config = toolchanger_config({ "PLA", "PETG", "PETG", "PLA" }, true);
        config.set_deserialize_strict({ { "retraction_length", "0.8" }, { "retraction_minimum_travel", "1000" } });
        const Tower t = build(config, orders, local_z_layer, 45.f, nullptr, true, false);
        REQUIRE(t.wt->material_blocks_active());
        for (const auto *results : { &t.layers, &t.local_z })
            for (const auto &layer : *results)
                for (const WipeTower::ToolChangeResult &tcr : layer) {
                    CHECK_FALSE(tcr.crossing_before_change);
                    CHECK_FALSE(tcr.crossing_after_change);
                    CHECK(tcr.gcode.find("[wipe_tower_crossing") == std::string::npos);
                }
    }
}

// ---- PR 2: per-object prime towers (prime_tower_per_object, by object) ----

namespace {

// The U1 presets from the shipped profiles, with three filaments, set up as test_object_prime_towers.cpp does.
DynamicPrintConfig u1_per_object_config(const std::vector<std::string> &types, bool blocks)
{
    static std::unique_ptr<PresetBundle> library, bundle;
    if (!bundle) {
        const std::string             saved_data_dir = data_dir();
        const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("t2blocks_%%%%-%%%%");
        boost::filesystem::create_directories(scratch);
        set_data_dir(scratch.string());
        const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
        bundle = std::make_unique<PresetBundle>();
        bundle->load_vendor_configs_from_json(profiles, "Snapmaker", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                              library.get());
        set_data_dir(saved_data_dir);
    }
    PresetBundle     &b        = *bundle;
    const std::string filament = "Generic PLA @U1 0.4 nozzle";
    REQUIRE(b.printers.select_preset_by_name("Snapmaker U1 (0.4 nozzle)", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @Snapmaker U1 (0.4 nozzle)", true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    b.filament_presets = { filament };
    std::vector<std::string> colours;
    for (size_t i = 0; i < types.size(); ++i)
        colours.push_back(i % 2 ? "#1943E0" : "#E01919");
    b.set_num_filaments(unsigned(types.size()), colours);
    b.filament_presets = std::vector<std::string>(types.size(), filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.option<ConfigOptionStrings>("filament_type")->values = types;
    cfg.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "prime_tower_per_object", "1" },
        { "print_sequence", "by object" },
        { "wipe_tower_rotation_angle", 0 },
        { "gcode_comments", 1 },
        { "wipe_tower_material_blocks", blocks ? "1" : "0" },
    });
    return cfg;
}

// A 20 x 20 x 2 mm cube with its walls in filament 1 and its infill in `infill` (every layer changes filament).
void add_two_colour_cube(Model &model, const std::string &name, int infill, double x)
{
    TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
    cube.scale(Vec3f(1.f, 1.f, 0.1f));
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(cube);
    object->config.set("wall_filament", 1);
    object->config.set("sparse_infill_filament", infill);
    object->config.set("solid_infill_filament", infill);
    ModelInstance *instance = object->add_instance();
    instance->set_offset(Vec3d(x, 135., 0.));
    object->center_around_origin();
    object->ensure_on_bed();
}

std::string tower_gcode(const WipeTowerData &data)
{
    std::string out;
    for (const auto &layer : data.tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            out += tcr.gcode;
    return out;
}

} // namespace

TEST_CASE("Material blocks (PR 2): each per-object tower decides on its own plan", "[WipeTower2][Blocks]")
{
    // Filaments PLA, PETG, PLA. Copy 0 prints PLA + PETG, copy 1 PLA + PLA.
    auto slice = [](bool blocks, std::string *gcode) {
        auto  print = std::make_unique<Print>();
        Model model;
        add_two_colour_cube(model, "pla_petg", 2, 80.);
        add_two_colour_cube(model, "pla_pla", 3, 190.);
        const DynamicPrintConfig cfg = u1_per_object_config({ "PLA", "PETG", "PLA" }, blocks);
        print->apply(model, cfg);
        const StringObjectException error = print->validate();
        REQUIRE(error.string.empty());
        print->set_status_silent();
        if (gcode != nullptr)
            *gcode = Test::gcode(*print);
        else
            print->process();
        return print;
    };
    std::string gcode_on, gcode_off;
    const auto  on  = slice(true, &gcode_on);
    const auto  off = slice(false, &gcode_off);
    REQUIRE(on->object_wipe_towers().size() == 2);
    REQUIRE(off->object_wipe_towers().size() == 2);
    for (size_t i = 0; i < 2; ++i) {
        CAPTURE(i);
        const WipeTowerData &t_on  = *on->object_wipe_towers()[i]->data;
        const WipeTowerData &t_off = *off->object_wipe_towers()[i]->data;
        const std::string    g_on  = tower_gcode(t_on);
        const std::string    name  = on->object_wipe_towers()[i]->instance->model_instance->get_object()->name;
        CAPTURE(name);
        REQUIRE_FALSE(g_on.empty());
        CHECK(tower_gcode(t_off).find("MATERIAL BAND") == std::string::npos);
        if (name == "pla_petg") {
            // Two categories: banded, and deeper than without the bands.
            CHECK(g_on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
            CHECK(t_on.depth > t_off.depth + 1.);
            // The copy's placement estimate (Print::plan_object_towers()) covers its banded tower.
            const WipeTowerFootprint est = estimate_wipe_tower_footprint(on->config(), WipeTowerType::Type2, { 0, 1 }, 0.2, 2.);
            CHECK(t_on.depth <= est.depth + 1e-3);
        } else {
            // One category: the key changes nothing.
            CHECK(name == "pla_pla");
            CHECK(g_on == tower_gcode(t_off));
            CHECK(t_on.depth == t_off.depth);
        }
        // No final purge on a copy's tower, banded or not.
        CHECK(t_on.final_purge->gcode.empty());
    }
    CHECK(gcode_on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
    CHECK(gcode_off.find("; CP TOOLCHANGE MATERIAL BAND") == std::string::npos);
}

// ---- D8: the slow first row and the tower interface read the band's substrate -------------------------------------

namespace {

size_t count_of(const std::string &text, const std::string &what)
{
    size_t n = 0;
    for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + what.size()))
        ++n;
    return n;
}

// "; tower interface" once per interface tool change (interface_before_wipe()).
size_t interface_changes(const Tower &t) { return count_of(all_gcode(t), "; tower interface\n"); }

DynamicPrintConfig with_interface(DynamicPrintConfig cfg, const char *trigger = "material_change")
{
    cfg.set_deserialize_strict({ { "wipe_tower_interface_extra_prime", "1" }, { "wipe_tower_interface_trigger", trigger },
                                 { "initial_layer_speed", "20" }, { "sparse_infill_speed", "100" }, { "wipe_tower_max_purge_speed", "90" } });
    return cfg;
}

size_t slow_rows(const std::vector<std::vector<WipeTower2::BlockSubstrate>> &s)
{
    size_t n = 0;
    for (const auto &layer : s)
        for (const WipeTower2::BlockSubstrate &c : layer)
            n += c.slow ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("Material blocks (D8): a purge on its own category is no interface, one on another category's fill is",
          "[WipeTower2][Blocks]")
{
    // PETG is absent on layers 2-4, where PLA fills PETG's band. Only layer 5's PETG purge lands on another material.
    const std::vector<std::vector<unsigned int>> orders = { { 0, 1 }, { 1, 0 }, { 0 }, { 0 }, { 0 }, { 0, 1 }, { 1, 0 }, { 0, 1 } };
    const bool semm = GENERATE(false, true);
    CAPTURE(semm);
    auto cfg = [semm](bool blocks) {
        return with_interface(semm ? semm_config({ "PLA", "PETG" }, blocks) : toolchanger_config({ "PLA", "PETG" }, blocks));
    };
    const Tower on  = build(cfg(true), orders);
    const Tower off = build(cfg(false), orders);
    REQUIRE(on.wt->material_blocks_active());
    REQUIRE_FALSE(off.wt->material_blocks_active());
    require_purges_in_bands(on, { 100, 300 });

    const auto s = on.wt->material_blocks_substrates();
    REQUIRE(s.size() == orders.size());
    // Layer 5: PLA -> PETG over layer 4's PLA fill: slow and an interface.
    REQUIRE(s[5].size() == 1);
    CHECK(s[5][0].tool == 0);
    CHECK(s[5][0].slow);
    CHECK(s[5][0].is_interface);
    // Layers 1, 6, 7: each purge lands on its own filament: neither.
    for (size_t li : { size_t(1), size_t(6), size_t(7) }) {
        CAPTURE(li);
        REQUIRE(s[li].size() == 1);
        CHECK(s[li][0].tool == int(orders[li].back()));
        CHECK_FALSE(s[li][0].slow);
        CHECK_FALSE(s[li][0].is_interface);
    }
    // The first layer is never an interface and never "slow" on top of the first-layer speed.
    CHECK_FALSE(s[0][0].slow);
    CHECK_FALSE(s[0][0].is_interface);
    CHECK(slow_rows(s) == 1);
    CHECK(interface_changes(on) == 1);
    // Without the bands every change but the first layer's is an interface (PLA <-> PETG), as on main.
    CHECK(interface_changes(off) == 4);
    // The G-code follows the flags: layer 5's PETG purge starts slower than layer 7's.
    const float slow = first_wipe_feedrate(on, 5, 1), usual = first_wipe_feedrate(on, 7, 1);
    CAPTURE(slow, usual);
    REQUIRE(slow > 0.f);
    CHECK(slow < usual);

    // A copy of the tower carries the substrates (Print copies it for the final purge).
    WipeTower2 copy(*on.wt);
    const auto c = copy.material_blocks_substrates();
    REQUIRE(c.size() == s.size());
    for (size_t li = 0; li < s.size(); ++li)
        for (size_t k = 0; k < s[li].size(); ++k) {
            CHECK(c[li][k].tool == s[li][k].tool);
            CHECK(c[li][k].slow == s[li][k].slow);
            CHECK(c[li][k].is_interface == s[li][k].is_interface);
        }
}

TEST_CASE("Material blocks (D8): every purge into a band topped by another material starts slowly", "[WipeTower2][Blocks]")
{
    // PLA (0), PLA (1), PETG (2). Layers 3-4 print PETG only, so PETG fills PLA's band. Layer 5 purges both PLA tools into
    // that band: both land on PETG (before D8 only the first one started slowly). Layer 6's land on PLA.
    const std::vector<std::vector<unsigned int>> orders = { { 0, 2 }, { 2, 0 }, { 0, 2 }, { 2 }, { 2 }, { 2, 0, 1 }, { 1, 2, 0 }, { 0, 2 } };
    const Tower t = build(with_interface(toolchanger_config({ "PLA", "PLA", "PETG" }, true)), orders);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 100, 300 });
    const auto s = t.wt->material_blocks_substrates();
    REQUIRE(s[5].size() == 2);
    for (size_t k = 0; k < 2; ++k) {
        CAPTURE(k);
        CHECK(s[5][k].tool == 2);
        CHECK(s[5][k].slow);
        CHECK(s[5][k].is_interface);
    }
    REQUIRE(s[6].size() == 2);
    // 1 -> 2: PETG over layer 5's PETG fill. 2 -> 0 wipes after 1 -> 2's PLA ram rows; through the turn that is the far
    // end of layer 5's PLA band, where the 0 -> 1 box laid tool 1's wipe.
    CHECK(s[6][0].tool == 2);
    CHECK(s[6][1].tool == 1);
    for (const WipeTower2::BlockSubstrate &c : s[6]) {
        CHECK_FALSE(c.slow);
        CHECK_FALSE(c.is_interface);
    }
    CHECK(slow_rows(s) == 2);
    CHECK(interface_changes(t) == 2);
    const float slow_0 = first_wipe_feedrate(t, 5, 0), slow_1 = first_wipe_feedrate(t, 5, 1), usual = first_wipe_feedrate(t, 6, 0);
    CAPTURE(slow_0, slow_1, usual);
    REQUIRE(slow_0 > 0.f);
    REQUIRE(slow_1 > 0.f);
    CHECK(slow_0 < usual);
    CHECK(slow_1 < usual);
    CHECK_THAT(slow_1, WithinAbs(slow_0, 1e-3f));
    // Without the bands: every change between PLA and PETG after the first layer.
    const Tower off = build(with_interface(toolchanger_config({ "PLA", "PLA", "PETG" }, false)), orders);
    CHECK(interface_changes(off) == 6);
}

TEST_CASE("Material blocks (D8): one category, two types: the interface compares with the filament under the purge",
          "[WipeTower2][Blocks]")
{
    // PLA (0), PLA-CF (1), PETG (2): PLA and PLA-CF share PLA's band. Even layers 0 -> 1 -> 2, odd layers 2 -> 1 -> 0. The
    // 0 -> 1 purge is small, so on even layers PLA-CF (the last to purge there) fills most of PLA's band.
    std::vector<std::vector<unsigned int>> orders;
    for (size_t li = 0; li < 8; ++li)
        orders.push_back(li % 2 == 0 ? std::vector<unsigned int>{ 0, 1, 2 } : std::vector<unsigned int>{ 2, 1, 0 });
    const std::vector<std::vector<float>> purge = { { 0.f, 10.f, 45.f }, { 45.f, 0.f, 45.f }, { 45.f, 45.f, 0.f } };
    const char *trigger = GENERATE("material_change", "material_family_change", "every_toolchange");
    CAPTURE(trigger);
    const Tower t = build(with_interface(toolchanger_config({ "PLA", "PLA-CF", "PETG" }, true), trigger), orders, -1, 45.f, &purge);
    REQUIRE(t.wt->material_blocks_active());
    REQUIRE(t.wt->material_bands().size() == 2);
    require_purges_in_bands(t, { 100, 100, 300 });
    const auto s = t.wt->material_blocks_substrates();
    const bool every = std::string(trigger) == "every_toolchange", by_type = std::string(trigger) == "material_change";
    size_t     interfaces = 0;
    for (size_t li = 1; li < s.size(); ++li) {
        CAPTURE(li);
        REQUIRE(s[li].size() == 2);
        for (const WipeTower2::BlockSubstrate &c : s[li]) {
            // Every purge lands on its own category: never slow.
            CHECK_FALSE(c.slow);
            REQUIRE(c.tool >= 0);
            interfaces += c.is_interface ? 1 : 0;
        }
        if (li % 2 == 1) {
            // 2 -> 1: PLA-CF wipes where the layer below's PLA-CF fill lies (the band's far end after the turn).
            CHECK(s[li][0].tool == 1);
            CHECK(s[li][0].is_interface == every);
        } else {
            // 0 -> 1: PLA-CF wipes after PLA's ram rows, over the layer below's last PLA purge.
            CHECK(s[li][0].tool == 0);
            CHECK(s[li][0].is_interface == (every || by_type));
        }
        // Even 1 -> 2: PETG over the odd layer's PETG. Odd 1 -> 0: PLA after the PLA-CF ram rows, over the even layer's
        // PLA-CF fill (a material change, the same family).
        CHECK(s[li][1].tool == (li % 2 == 0 ? 2 : 1));
        CHECK(s[li][1].is_interface == (every || (by_type && li % 2 == 1)));
    }
    CHECK(interface_changes(t) == interfaces);
    // Layers 1-7: every change; material change: the even 0 -> 1 (layers 2, 4, 6) and the odd 1 -> 0 (1, 3, 5, 7); family:
    // none.
    CHECK(interfaces == (every ? 2 * (s.size() - 1) : by_type ? 7 : 0));
}

TEST_CASE("Material blocks (D8): with staggered purge starts the trigger reads the staggered row", "[WipeTower2][Blocks]")
{
    // As above (PLA, PLA-CF, PETG; small 0 -> 1 purge) with wipe_tower_stagger_toolchange_start on, as the U1 ships. A
    // change that is no interface prints its first row staggered, so the trigger compares with the filament there; an
    // interface prints unstaggered, and its recorded substrate and slow row follow the unstaggered row.
    std::vector<std::vector<unsigned int>> orders;
    for (size_t li = 0; li < 10; ++li)
        orders.push_back(li % 2 == 0 ? std::vector<unsigned int>{ 0, 1, 2 } : std::vector<unsigned int>{ 2, 1, 0 });
    const std::vector<std::vector<float>> purge = { { 0.f, 10.f, 45.f }, { 45.f, 0.f, 45.f }, { 45.f, 45.f, 0.f } };
    DynamicPrintConfig cfg = with_interface(toolchanger_config({ "PLA", "PLA-CF", "PETG" }, true));
    cfg.set_deserialize_strict({ { "wipe_tower_stagger_toolchange_start", "1" } });
    const Tower t = build(cfg, orders, -1, 45.f, &purge);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 100, 300 });
    const std::vector<std::string> types = { "PLA", "PLA-CF", "PETG" };
    const auto s = t.wt->material_blocks_substrates();
    REQUIRE(s.size() == orders.size());
    size_t interfaces = 0, moved = 0;
    for (size_t li = 1; li < s.size(); ++li)
        for (size_t k = 0; k < s[li].size(); ++k) {
            const WipeTower2::BlockSubstrate &c   = s[li][k];
            const unsigned int                nt  = orders[li][k + 1];
            CAPTURE(li, k, c.tool, c.staggered, c.flat, c.is_interface);
            REQUIRE(c.staggered >= 0);
            REQUIRE(c.flat >= 0);
            // Every purge lands on its own category, staggered or not: never slow.
            const bool petg = nt == 2, on_petg_staggered = c.staggered == 2, on_petg_flat = c.flat == 2;
            CHECK(petg == on_petg_staggered);
            CHECK(petg == on_petg_flat);
            CHECK_FALSE(c.slow);
            // The decision: a material change on the staggered row.
            CHECK(c.is_interface == (types[size_t(c.staggered)] != types[nt]));
            // The recorded row is the printed one.
            CHECK(c.tool == (c.is_interface ? c.flat : c.staggered));
            interfaces += c.is_interface ? 1 : 0;
            moved += c.staggered != c.flat ? 1 : 0;
        }
    CHECK(interfaces > 0);
    CHECK(interface_changes(t) == interfaces);
    // How many changes the stagger moved onto another filament of the band (informational; depends on the purge sizes).
    INFO("lookups moved by the stagger: " << moved);
    CHECK(slow_rows(s) == 0);
}

TEST_CASE("Material blocks (D8): with no sparse layers the substrate is the last laid layer, through its turn",
          "[WipeTower2][Blocks]")
{
    // PLA (0), PLA (1), PETG (2), as the PR 2 no-sparse case. Layers 3, 6 and 7 are not laid: layer 4 lands on layer 2 and
    // layer 8 on layer 5, both of the same turn as the layer they land on.
    const std::vector<std::vector<unsigned int>> orders = { { 0, 2 }, { 2, 0 }, { 0, 1 }, { 1 }, { 1, 2 },
                                                            { 2, 0 }, { 0 },    { 0 },    { 0, 2 }, { 2, 0 } };
    DynamicPrintConfig cfg = with_interface(toolchanger_config({ "PLA", "PLA", "PETG" }, true));
    cfg.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", "1" } });
    const Tower t = build(cfg, orders);
    REQUIRE(t.wt->material_blocks_active());
    const auto s = t.wt->material_blocks_substrates();
    // Layer 4's PETG (1 -> 2) lands on layer 2's fill of PETG's band, laid by the shell filament (tool 1, the new filament
    // of layer 2's first change): slow, interface.
    REQUIRE(s[4].size() == 1);
    CHECK(s[4][0].tool == 1);
    CHECK(s[4][0].slow);
    CHECK(s[4][0].is_interface);
    // Layer 8's PETG (0 -> 2) lands on layer 5's PETG: neither (the every-layer tower's lands on layers 6-7's PLA).
    REQUIRE(s[8].size() == 1);
    CHECK(s[8][0].tool == 2);
    CHECK_FALSE(s[8][0].slow);
    CHECK_FALSE(s[8][0].is_interface);
    // Layers not laid have no changes; the slow rows in the G-code are the flagged ones.
    CHECK(slow_rows(s) == 1);
    const float laid_8 = first_wipe_feedrate(t, 8, 2), laid_4 = first_wipe_feedrate(t, 4, 2);
    CAPTURE(laid_8, laid_4);
    CHECK(laid_4 < laid_8);
}

TEST_CASE("Material blocks (D8): sparse layer combination: a folded stretch is one layer under the next purge",
          "[WipeTower2][Blocks]")
{
    const std::vector<std::vector<unsigned int>> orders = { { 0, 1 }, { 1, 0 }, { 0 }, { 0 }, { 0 }, { 0, 1 }, { 1, 0 }, { 0, 1 } };
    DynamicPrintConfig cfg = with_interface(toolchanger_config({ "PLA", "PETG" }, true));
    cfg.set_key_value("wipe_tower_sparse_layers_combination", new ConfigOptionBool(true));
    cfg.option<ConfigOptionFloats>("max_layer_height")->values = std::vector<double>(2, 0.8);
    const Tower t = build(cfg, orders);
    REQUIRE(t.wt->material_blocks_active());
    const auto s = t.wt->material_blocks_substrates();
    // Layer 5's PETG lands on the merged slab's PLA: slow and an interface; nothing else is.
    REQUIRE(s[5].size() == 1);
    CHECK(s[5][0].tool == 0);
    CHECK(s[5][0].slow);
    CHECK(s[5][0].is_interface);
    CHECK(slow_rows(s) == 1);
    CHECK(interface_changes(t) == 1);
}

TEST_CASE("Material blocks (D8): with the key off or one category the interface trigger reads the old filament",
          "[WipeTower2][Blocks]")
{
    // PLA + PLA-CF: one category, never banded; PLA <-> PLA-CF is a material change on every layer but the first.
    const Tower one = build(with_interface(toolchanger_config({ "PLA", "PLA-CF" }, true)), alternating(6));
    REQUIRE_FALSE(one.wt->material_blocks_active());
    CHECK(one.wt->material_blocks_substrates().empty());
    CHECK(interface_changes(one) == 5);
    const Tower off = build(with_interface(toolchanger_config({ "PLA", "PETG" }, false)), alternating(6));
    CHECK(interface_changes(off) == 5);
    // Banded, alternating every layer: every purge lands on its own filament.
    const Tower on = build(with_interface(toolchanger_config({ "PLA", "PETG" }, true)), alternating(6));
    REQUIRE(on.wt->material_blocks_active());
    CHECK(interface_changes(on) == 0);
    CHECK(slow_rows(on.wt->material_blocks_substrates()) == 0);
}

// ---- D6 follow-up: Local-Z / mixed colour sublayer tool changes are banded ----

namespace {

// Every fill row (a grid row along X, the band fills) inside a band is laid by a filament of that band's category: the
// band is one material all the way up, when every category is loaded on every layer (fill rule 1).
void require_fills_pure(const Tower &t, const std::vector<int> &category_of_tool)
{
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const Vec2f                                 offset = t.wt->get_rib_offset();
    size_t                                      rows   = 0;
    for (size_t li = 0; li < t.layers.size(); ++li)
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
            for (const Seg &s : extrusions(*tcr)) {
                if (s.section != "grid" || std::abs(s.a.y() - s.b.y()) > 1e-3f || std::abs(s.a.x() - s.b.x()) < 5.f)
                    continue;
                const float y = s.a.y() - offset.y();
                for (const WipeTower2::MaterialBand &band : bands)
                    if (y > band.y_min + 0.1f && y < band.y_max - 0.1f) {
                        CAPTURE(li, y, s.tool, band.category);
                        REQUIRE(category_of_tool[s.tool] == band.category);
                        ++rows;
                    }
            }
    REQUIRE(rows > 0);
}

// Two filaments, n layers. lz: each layer's Local-Z passes; orders: its nominal ones (build_with_local_z()).
struct LocalZPlan
{
    std::vector<std::vector<unsigned int>> lz, orders;
    size_t                                 lz_changes_per_layer = 0;
};

// A Ratio row on two heads covering the layer: the two passes start with the loaded filament, one Local-Z change per
// layer and no nominal one.
LocalZPlan ratio_plan(size_t n)
{
    LocalZPlan   p;
    unsigned int loaded = 0;
    for (size_t li = 0; li < n; ++li) {
        const unsigned int other = 1 - loaded;
        p.lz.push_back({ loaded, other });
        p.orders.push_back({ other });
        loaded = other;
    }
    p.lz_changes_per_layer = 1;
    return p;
}

// Local-Z passes there and back (A -> B -> A), then the layer's plain part in the other filament (a nominal A -> B).
LocalZPlan ratio_then_nominal_plan(size_t n)
{
    LocalZPlan   p;
    unsigned int loaded = 0;
    for (size_t li = 0; li < n; ++li) {
        const unsigned int other = 1 - loaded;
        p.lz.push_back({ loaded, other, loaded });
        p.orders.push_back({ loaded, other });
        loaded = other;
    }
    p.lz_changes_per_layer = 2;
    return p;
}

} // namespace

TEST_CASE("Material blocks (D6): Local-Z changes purge and fill in their bands", "[WipeTower2][Blocks][LocalZ]")
{
    const char *wall = GENERATE("rectangle", "rib");
    const bool  then_nominal = GENERATE(false, true);
    CAPTURE(wall, then_nominal);
    const LocalZPlan plan = then_nominal ? ratio_then_nominal_plan(10) : ratio_plan(10);

    const Tower off = build_with_local_z(toolchanger_config({ "PLA", "PETG" }, false, wall), plan.lz, plan.orders);
    REQUIRE_FALSE(off.wt->material_blocks_active());
    REQUIRE(all_gcode(off).find("MATERIAL BAND") == std::string::npos);

    const Tower t = build_with_local_z(toolchanger_config({ "PLA", "PETG" }, true, wall), plan.lz, plan.orders);
    REQUIRE(t.wt->material_blocks_active());
    REQUIRE(t.local_z.size() == t.layers.size());
    // Every Local-Z change keeps its own result, in plan order, starting from the filament the previous one left (what
    // WipeTowerIntegration::tool_change() matches it by); a fill merged in front keeps the start filament.
    for (size_t li = 0; li < t.layers.size(); ++li) {
        CAPTURE(li);
        REQUIRE(t.local_z[li].size() == plan.lz_changes_per_layer);
        for (size_t k = 0; k < t.local_z[li].size(); ++k) {
            REQUIRE(t.local_z[li][k].initial_tool == int(plan.lz[li][k]));
            REQUIRE(t.local_z[li][k].new_tool == int(plan.lz[li][k + 1]));
        }
        REQUIRE_FALSE(t.layers[li].empty());
    }
    // The splits (each filament rams a little) put the ram in the old band and the wipe in the new one, Local-Z or not.
    REQUIRE(all_gcode(t).find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
    require_purges_in_bands(t, { 100, 300 });
    require_bands_stable(t);
    // Both filaments load on every layer, so every band is filled by its own material (rule 1) and every purge lands on
    // its own material (D8: no slow first row).
    require_fills_pure(t, { 100, 300 });
    CHECK(slow_rows(t.wt->material_blocks_substrates()) == 0);
    // The substrates list the Local-Z changes first.
    const auto subs = t.wt->material_blocks_substrates();
    REQUIRE(subs.size() == t.layers.size());
    for (size_t li = 0; li < subs.size(); ++li)
        REQUIRE(subs[li].size() == plan.lz_changes_per_layer + (then_nominal ? 1 : 0));
}

TEST_CASE("Material blocks (D6): a Local-Z purge on another material's fill starts slowly", "[WipeTower2][Blocks][LocalZ]")
{
    // PETG is absent on layers 2-4 (PLA fills its band there); layer 5 brings it back through a Local-Z pass.
    const std::vector<std::vector<unsigned int>> lz     = { {}, {}, {}, {}, {}, { 0, 1, 0 }, {}, {} };
    const std::vector<std::vector<unsigned int>> orders = { { 0, 1 }, { 1, 0 }, { 0 }, { 0 }, { 0 }, { 0 }, { 0, 1 }, { 1, 0 } };
    const Tower t = build_with_local_z(toolchanger_config({ "PLA", "PETG" }, true), lz, orders);
    REQUIRE(t.wt->material_blocks_active());
    const auto s = t.wt->material_blocks_substrates();
    REQUIRE(s[5].size() == 2);
    // Layer 5's Local-Z PETG purge lands on PLA's fill of the PETG band: slow. Its PLA purge lands on PLA.
    CHECK(s[5][0].tool == 0);
    CHECK(s[5][0].slow);
    CHECK_FALSE(s[5][1].slow);
    CHECK(slow_rows(s) == 1);
    require_purges_in_bands(t, { 100, 300 });
}

TEST_CASE("Material blocks (D6): Local-Z changes reserve band depth with the nominal ramming rule", "[WipeTower2][Blocks][LocalZ]")
{
    // A toolchanger with the printer's ramming on and a PLA that does not ram: plan_local_z_toolchange() alone would reserve
    // PLA ram rows that toolchange_Unload() never lays. Banded, a Local-Z plan is planned as the same changes made nominal.
    DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PETG" }, true);
    cfg.set_deserialize_strict({ { "enable_filament_ramming", "1" }, { "filament_multitool_ramming", "0,1" } });
    const LocalZPlan plan  = ratio_plan(8);
    const Tower      lz    = build_with_local_z(cfg, plan.lz, plan.orders);
    const Tower      nom   = build(cfg, alternating(8));
    REQUIRE(lz.wt->material_blocks_active());
    REQUIRE(nom.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> b_lz = lz.wt->material_bands(), b_nom = nom.wt->material_bands();
    REQUIRE(b_lz.size() == b_nom.size());
    for (size_t b = 0; b < b_lz.size(); ++b) {
        CAPTURE(b, b_lz[b].category, b_lz[b].y_min, b_lz[b].y_max, b_nom[b].y_min, b_nom[b].y_max);
        REQUIRE(b_lz[b].category == b_nom[b].category);
        REQUIRE_THAT(b_lz[b].y_min, WithinAbs(b_nom[b].y_min, 1e-4f));
        REQUIRE_THAT(b_lz[b].y_max, WithinAbs(b_nom[b].y_max, 1e-4f));
    }
    require_purges_in_bands(lz, { 100, 300 });
}

namespace {

// MixedFilamentManager's auto-generated pairs are a process-wide switch: off for a test, restored after it.
struct BlocksAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    BlocksAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~BlocksAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};


// The toolchanger above with a mixed colour sublayer row of filaments 1 and 2 (30 % of 2), as
// test_mixed_sublayer_slice.cpp's tower case sets it up. The row's two heads are separate nozzles, so a Ratio layer's
// pass changes are planned on the Type 2 tower as Local-Z tool changes. The row is filament types.size() + 1.
// wall / stagger: the U1 ships a rib wall with staggered purge starts.
DynamicPrintConfig sublayer_tower_config(const std::vector<std::string> &types, bool blocks, const char *wall = "rectangle",
                                         bool stagger = false)
{
    const size_t       n      = types.size();
    DynamicPrintConfig config = toolchanger_config(types, blocks, wall);
    config.set_key_value("wipe_tower_stagger_toolchange_start", new ConfigOptionBool(stagger));
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(n, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(n, 0.4);
    config.option<ConfigOptionFloats>("min_layer_height")->values  = std::vector<double>(n, 0.04);
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = { 15. };
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = { 15. };
    for (const char *key : { "line_width", "initial_layer_line_width", "outer_wall_line_width", "inner_wall_line_width",
                             "top_surface_line_width", "sparse_infill_line_width", "internal_solid_infill_line_width" })
        if (auto *opt = config.option<ConfigOptionFloatOrPercent>(key); opt != nullptr) {
            opt->value   = 0.42;
            opt->percent = false;
        }
    config.set_deserialize_strict({
        { "use_relative_e_distances", "1" },
        { "enable_mixed_color_sublayer", "1" },
        { "dithering_local_z_mode", "0" },
        { "wipe_tower_type", "type2" },
        { "precise_z_height", "1" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 30, config.option<ConfigOptionStrings>("filament_colour")->values);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    return config;
}

// A 10 x 10 x 4 mm cube painted all over with the mixed row and, with plain_filament > 0, a plain 10 x 10 x 4 mm cube in
// that filament next to it; sliced, returns the G-code.
std::string slice_sublayer_cubes(Print &print, Model &model, const DynamicPrintConfig &config, int mixed_state, int plain_filament)
{
    ModelObject *object = model.add_object();
    object->name        = "mixed_cube";
    ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., 4.)));
    v->config.set("extruder", 1);
    TriangleSelector selector(v->mesh());
    for (int f = 0; f < int(v->mesh().its.indices.size()); ++f)
        selector.set_facet(f, EnforcerBlockerType(mixed_state));
    REQUIRE(v->mmu_segmentation_facets.set(selector));
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    if (plain_filament > 0) {
        ModelObject *plain = model.add_object();
        plain->name        = "plain_cube";
        plain->add_volume(TriangleMesh(its_make_cube(10., 10., 4.)));
        plain->volumes.front()->config.set("extruder", plain_filament);
        plain->add_instance()->set_offset(Vec3d(130., 100., 0.));
        plain->ensure_on_bed();
    }
    // A second apply, as the wipe tower tests do: the first one can still see one filament and drop the tower.
    print.apply(model, config);
    print.apply(model, config);
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);
    REQUIRE(print.has_wipe_tower());
    return gcode;
}

// Every ram, load and wipe extrusion of the sliced tower (nominal and Local-Z results), by adhesiveness category: its Y
// range in the tower frame, beads included.
struct YRange
{
    float  lo = 1e9f, hi = -1e9f;
    size_t n  = 0;
};
std::map<int, YRange> purge_y_ranges(const WipeTowerData &data, const std::vector<int> &category_of_tool)
{
    std::map<int, YRange> out;
    auto add = [&](const std::vector<std::vector<WipeTower::ToolChangeResult>> &layers) {
        for (const auto &layer : layers)
            for (const WipeTower::ToolChangeResult &tcr : layer)
                for (const Seg &s : extrusions(tcr))
                    if ((s.section == "ram" || s.section == "wipe" || s.section == "load") && s.tool < category_of_tool.size()) {
                        YRange &r = out[category_of_tool[s.tool]];
                        r.lo      = std::min({ r.lo, s.a.y() - 0.5f * s.width, s.b.y() - 0.5f * s.width });
                        r.hi      = std::max({ r.hi, s.a.y() + 0.5f * s.width, s.b.y() + 0.5f * s.width });
                        ++r.n;
                    }
    };
    add(data.tool_changes);
    add(data.local_z_tool_changes);
    return out;
}

bool ranges_apart(const YRange &a, const YRange &b) { return a.hi <= b.lo + 0.02f || b.hi <= a.lo + 0.02f; }

size_t local_z_results(const WipeTowerData &data)
{
    size_t n = 0;
    for (const auto &layer : data.local_z_tool_changes)
        n += layer.size();
    return n;
}

size_t count_of_text(const std::string &text, const std::string &what)
{
    size_t n = 0;
    for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + what.size()))
        ++n;
    return n;
}

// Export lays every tower tool change it was given: each result's "; CP TOOLCHANGE START" blocks (a Local-Z result whose
// filament sequence does not match what export asks for is dropped with a "sequence mismatch" warning and becomes a bare
// tool change with no purge, and its band fills go with it) show up in the G-code as many times as in the results.
void require_export_lays_every_tower_change(const WipeTowerData &data, const std::string &gcode)
{
    const std::string mark = "; CP TOOLCHANGE START";
    size_t            nominal = 0, local_z = 0, other = 0, final_n = 0;
    for (const auto &layer : data.tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            nominal += count_of_text(tcr.gcode, mark);
    for (const auto &layer : data.local_z_tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            local_z += count_of_text(tcr.gcode, mark);
    if (data.priming)
        for (const WipeTower::ToolChangeResult &tcr : *data.priming)
            other += count_of_text(tcr.gcode, mark);
    if (data.final_purge)
        final_n = count_of_text(data.final_purge->gcode, mark);
    const size_t in_gcode = count_of_text(gcode, mark);
    CAPTURE(nominal, local_z, other, final_n, in_gcode);
    REQUIRE(local_z > 0);
    CHECK(in_gcode >= nominal + local_z + other);
    CHECK(in_gcode <= nominal + local_z + other + final_n);
}

bool has_banded_local_z(const WipeTowerData &data)
{
    for (const auto &layer : data.local_z_tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            if (tcr.gcode.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos)
                return true;
    return false;
}

} // namespace

TEST_CASE("Material blocks (D6): slicing mixed colour sublayer cubes", "[WipeTower2][Blocks][LocalZ][Slice]")
{
    const BlocksAutoGenerateOff auto_generate_off;

    SECTION("A PLA + PETG row: the Local-Z purges are banded, each material in its own band")
    {
        // The GUI allows a row of two types (the CLI refuses it).
        Print             print_on, print_off;
        Model             model_on, model_off;
        const std::string on  = slice_sublayer_cubes(print_on, model_on, sublayer_tower_config({ "PLA", "PETG" }, true), 3, 0);
        const std::string off = slice_sublayer_cubes(print_off, model_off, sublayer_tower_config({ "PLA", "PETG" }, false), 3, 0);
        const WipeTowerData &d_on = print_on.wipe_tower_data(), &d_off = print_off.wipe_tower_data();
        REQUIRE(local_z_results(d_on) > 0);
        REQUIRE(local_z_results(d_off) == local_z_results(d_on));
        REQUIRE(on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
        REQUIRE(off.find("; CP TOOLCHANGE MATERIAL BAND") == std::string::npos);
        REQUIRE(has_banded_local_z(d_on));
        require_export_lays_every_tower_change(d_on, on);
        require_export_lays_every_tower_change(d_off, off);

        // Every PLA purge and every PETG purge, beads included, on its own side of the tower: the bands do not meet.
        // Without the key they share the tower.
        std::map<int, YRange> r_on = purge_y_ranges(d_on, { 100, 300 }), r_off = purge_y_ranges(d_off, { 100, 300 });
        REQUIRE(r_on[100].n > 0);
        REQUIRE(r_on[300].n > 0);
        CAPTURE(r_on[100].lo, r_on[100].hi, r_on[300].lo, r_on[300].hi, r_off[100].lo, r_off[100].hi, r_off[300].lo, r_off[300].hi);
        CHECK(ranges_apart(r_on[100], r_on[300]));
        CHECK_FALSE(ranges_apart(r_off[100], r_off[300]));

        // Banding costs little depth here (each material purges about once per layer either way). The pre-slice estimate
        // counts no Local-Z changes, banded or not, so both towers are deeper than it (28 / 26 mm against 20 mm on
        // 2026-11-30); the sliced depth replaces it after slicing (design §9).
        CAPTURE(d_on.depth, d_off.depth);
        CHECK(d_on.depth <= 1.25f * d_off.depth);
    }
    SECTION("A PLA + PLA row next to a PETG cube: Local-Z purges in the PLA band, PETG in its own")
    {
        Print             print_on, print_off;
        Model             model_on, model_off;
        const std::string on  = slice_sublayer_cubes(print_on, model_on, sublayer_tower_config({ "PLA", "PLA", "PETG" }, true), 4, 3);
        const std::string off = slice_sublayer_cubes(print_off, model_off, sublayer_tower_config({ "PLA", "PLA", "PETG" }, false), 4, 3);
        const WipeTowerData &d_on = print_on.wipe_tower_data(), &d_off = print_off.wipe_tower_data();
        REQUIRE(local_z_results(d_on) > 0);
        REQUIRE(local_z_results(d_off) == local_z_results(d_on));
        REQUIRE(on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
        require_export_lays_every_tower_change(d_on, on);
        require_export_lays_every_tower_change(d_off, off);
        std::map<int, YRange> r_on = purge_y_ranges(d_on, { 100, 100, 300 }), r_off = purge_y_ranges(d_off, { 100, 100, 300 });
        REQUIRE(r_on[100].n > 0);
        REQUIRE(r_on[300].n > 0);
        CAPTURE(r_on[100].lo, r_on[100].hi, r_on[300].lo, r_on[300].hi, r_off[100].lo, r_off[100].hi, r_off[300].lo, r_off[300].hi);
        CHECK(ranges_apart(r_on[100], r_on[300]));
        CHECK_FALSE(ranges_apart(r_off[100], r_off[300]));
    }
    SECTION("U1 shape (rib wall, staggered purge starts): a PLA + PLA row next to a PETG cube, then a PLA + PETG row")
    {
        for (const bool two_type_row : { false, true }) {
            CAPTURE(two_type_row);
            const std::vector<std::string> types = two_type_row ? std::vector<std::string>{ "PLA", "PETG" } :
                                                                  std::vector<std::string>{ "PLA", "PLA", "PETG" };
            const std::vector<int>         cats  = two_type_row ? std::vector<int>{ 100, 300 } : std::vector<int>{ 100, 100, 300 };
            const int                      state = two_type_row ? 3 : 4, plain = two_type_row ? 0 : 3;
            Print             print_on, print_off;
            Model             model_on, model_off;
            const std::string on  = slice_sublayer_cubes(print_on, model_on, sublayer_tower_config(types, true, "rib", true), state, plain);
            const std::string off = slice_sublayer_cubes(print_off, model_off, sublayer_tower_config(types, false, "rib", true), state, plain);
            const WipeTowerData &d_on = print_on.wipe_tower_data(), &d_off = print_off.wipe_tower_data();
            REQUIRE(local_z_results(d_on) > 0);
            REQUIRE(on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
            REQUIRE(off.find("; CP TOOLCHANGE MATERIAL BAND") == std::string::npos);
            require_export_lays_every_tower_change(d_on, on);
            require_export_lays_every_tower_change(d_off, off);
            std::map<int, YRange> r_on = purge_y_ranges(d_on, cats);
            REQUIRE(r_on[100].n > 0);
            REQUIRE(r_on[300].n > 0);
            CAPTURE(r_on[100].lo, r_on[100].hi, r_on[300].lo, r_on[300].hi);
            CHECK(ranges_apart(r_on[100], r_on[300]));
        }
    }
    SECTION("A PLA + PLA row: the key changes nothing but its config line")
    {
        Print             print_on, print_off;
        Model             model_on, model_off;
        const std::string on  = slice_sublayer_cubes(print_on, model_on, sublayer_tower_config({ "PLA", "PLA" }, true), 3, 0);
        const std::string off = slice_sublayer_cubes(print_off, model_off, sublayer_tower_config({ "PLA", "PLA" }, false), 3, 0);
        REQUIRE(local_z_results(print_on.wipe_tower_data()) > 0);
        REQUIRE(on.find("; wipe_tower_material_blocks = 1") != std::string::npos);
        REQUIRE(without_config(on) == without_config(off));
    }
}

// ---- D3 follow-up: shrinking bands (design section 10) ------------------------------------------------------------

namespace {

// Filaments PLA (0), PLA (1), PETG (2): every layer below `petg_layers` uses all three, starting with the loaded one; above
// it the two PLAs alternate (the first of those layers still starts with PETG loaded when PETG ended the layer below).
std::vector<std::vector<unsigned int>> petg_ends_early(size_t layers, size_t petg_layers)
{
    std::vector<std::vector<unsigned int>> out;
    unsigned int                           loaded = 0;
    for (size_t li = 0; li < layers; ++li) {
        std::vector<unsigned int> order;
        if (li < petg_layers) {
            for (unsigned int k = 0; k < 3; ++k)
                order.push_back((loaded + k) % 3);
        } else if (loaded == 2)
            order = { 2, 0, 1 };
        else
            order = { loaded, loaded == 0 ? 1u : 0u };
        out.push_back(order);
        loaded = order.back();
    }
    return out;
}

size_t last_layer_with(const std::vector<std::vector<unsigned int>> &orders, unsigned int tool)
{
    size_t last = 0;
    for (size_t li = 0; li < orders.size(); ++li)
        if (std::find(orders[li].begin(), orders[li].end(), tool) != orders[li].end())
            last = li;
    return last;
}

// The Y range of every extrusion centre line a planned layer lays (Local-Z and nominal results), in the tower frame.
YRange layer_y_range(const Tower &t, size_t li)
{
    YRange      r;
    const Vec2f offset = t.wt->get_rib_offset();
    for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
        for (const Seg &s : extrusions(*tcr)) {
            r.lo = std::min({ r.lo, s.a.y() - offset.y(), s.b.y() - offset.y() });
            r.hi = std::max({ r.hi, s.a.y() - offset.y(), s.b.y() - offset.y() });
            ++r.n;
        }
    return r;
}

// Every layer lies inside the layer below it: what a shrinking tower lays always stands on what it laid before.
void require_layers_nested(const Tower &t)
{
    for (size_t li = 1; li < t.layers.size(); ++li) {
        const YRange below = layer_y_range(t, li - 1), here = layer_y_range(t, li);
        if (here.n == 0 || below.n == 0)
            continue;
        CAPTURE(li, here.lo, here.hi, below.lo, below.hi);
        REQUIRE(here.lo >= below.lo - TOL);
        REQUIRE(here.hi <= below.hi + TOL);
    }
}

float tower_filament(const Tower &t)
{
    float sum = 0.f;
    for (float l : t.wt->get_used_filament())
        sum += l;
    return sum;
}

} // namespace

TEST_CASE("Material blocks (D3 shrink): the planner orders bands by last use and drops them from the back",
          "[WipeTower2][Blocks][Shrink]")
{
    using WipeTowerBands::plan;
    // PETG (300) first appears before PLA (100) but is last used on layer 2; PLA goes on to layer 3.
    std::vector<WipeTowerBands::Layer> layers(4);
    layers[0].changes.push_back({ 300, 100, 5.f, 1.f, 4.5f });
    layers[1].changes.push_back({ 100, 300, 5.f, 1.f, 4.5f });
    layers[2].changes.push_back({ 300, 100, 5.f, 1.f, 4.5f });
    layers[3].changes.push_back({ 100, 100, 5.f, 1.f, 4.5f });
    auto turned = [](size_t li) { return li % 2 == 1; };

    const WipeTowerBands::Plan prism = plan(layers, turned, 0.f, false);
    REQUIRE(prism.categories == std::vector<int>{ 300, 100 });
    for (const WipeTowerBands::LayerPlan &lp : prism.layers) {
        REQUIRE(lp.depth == prism.total);
        REQUIRE(lp.shift == 0.f);
        REQUIRE(std::all_of(lp.live.begin(), lp.live.end(), [](bool l) { return l; }));
    }

    const WipeTowerBands::Plan p = plan(layers, turned, 0.f, true);
    REQUIRE(p.categories == std::vector<int>{ 100, 300 });
    REQUIRE(p.last_use == std::vector<size_t>{ 3, 2 });
    // PLA: 4.5 wipes, a 5 mm joined box on layer 3; PETG: 4.5 wipes.
    REQUIRE_THAT(p.depth[0], WithinAbs(5.f, 1e-6f));
    REQUIRE_THAT(p.depth[1], WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(p.start[1], WithinAbs(5.f, 1e-6f));
    REQUIRE_THAT(p.total, WithinAbs(9.5f, 1e-6f));
    for (size_t li = 0; li < 3; ++li) {
        CAPTURE(li);
        REQUIRE(p.layers[li].live == std::vector<bool>{ true, true });
        REQUIRE_THAT(p.layers[li].depth, WithinAbs(9.5f, 1e-6f));
        REQUIRE_THAT(p.layers[li].shift, WithinAbs(0.f, 1e-6f));
    }
    // Layer 3 (turned) lays PLA alone, as a 5 mm prism turned about its own middle and shifted back by the dropped 4.5 mm,
    // so the writer puts it at [0, 5] like every other layer: local d -> total - (d + shift).
    const WipeTowerBands::LayerPlan &top = p.layers[3];
    REQUIRE(top.live == std::vector<bool>{ true, false });
    REQUIRE(top.turned);
    REQUIRE_THAT(top.depth, WithinAbs(5.f, 1e-6f));
    REQUIRE_THAT(top.shift, WithinAbs(4.5f, 1e-6f));
    REQUIRE_THAT(top.local_start[0], WithinAbs(0.f, 1e-6f));
    REQUIRE_THAT(p.total - (top.local_start[0] + top.shift) - p.depth[0], WithinAbs(p.start[0], 1e-6f));
    // On a turned full layer (1) PLA's band is mirrored about the whole depth.
    REQUIRE_THAT(p.layers[1].local_start[0], WithinAbs(4.5f, 1e-6f));

    // A sizing-only layer (the end-of-print unload) is no use: it neither moves PETG's last use nor the order.
    std::vector<WipeTowerBands::Layer> sized = layers;
    WipeTowerBands::Layer &unload = sized.emplace_back();
    unload.changes.push_back({ 300, 300, 2.f, 2.f, 0.f });
    unload.sizing_only = true;
    const WipeTowerBands::Plan ps = plan(sized, turned, 0.f, true);
    REQUIRE(ps.categories == p.categories);
    REQUIRE(ps.last_use == p.last_use);

    // A floor (the rib wall's): PETG's band starts at 5, below a 6 mm floor, so it stays laid to the top; at a 5 mm floor
    // it starts on it and drops as before.
    const WipeTowerBands::Plan floored = plan(layers, turned, 0.f, true, 6.f);
    REQUIRE(floored.last_use == p.last_use);
    REQUIRE(floored.last_laid == std::vector<size_t>{ 3, 3 });
    REQUIRE(floored.layers[3].live == std::vector<bool>{ true, true });
    REQUIRE_THAT(floored.layers[3].depth, WithinAbs(9.5f, 1e-6f));
    REQUIRE_THAT(floored.layers[3].shift, WithinAbs(0.f, 1e-6f));
    REQUIRE(plan(layers, turned, 0.f, true, 5.f).last_laid == std::vector<size_t>{ 3, 2 });

    // Every category used on the last layer: nothing shrinks and the plan is the prism's, bit for bit.
    std::vector<WipeTowerBands::Layer> even(4);
    for (size_t li = 0; li < 4; ++li)
        even[li].changes.push_back(li % 2 ? WipeTowerBands::Change{ 100, 300, 5.f, 1.f, 4.5f } : WipeTowerBands::Change{ 300, 100, 5.f, 1.f, 4.5f });
    const WipeTowerBands::Plan a = plan(even, turned, 0.25f, false), b = plan(even, turned, 0.25f, true);
    REQUIRE(a.categories == b.categories);
    REQUIRE(a.start == b.start);
    REQUIRE(a.total == b.total);
    for (size_t li = 0; li < 4; ++li) {
        REQUIRE(a.layers[li].local_start == b.layers[li].local_start);
        REQUIRE(a.layers[li].depth == b.layers[li].depth);
        REQUIRE(b.layers[li].shift == 0.f);
        for (size_t k = 0; k < a.layers[li].placements.size(); ++k) {
            REQUIRE(a.layers[li].placements[k].ram_cursor == b.layers[li].placements[k].ram_cursor);
            REQUIRE(a.layers[li].placements[k].wipe_cursor == b.layers[li].placements[k].wipe_cursor);
        }
    }
}

TEST_CASE("Material blocks (D3 shrink): PETG ends early, its band drops out and the tower narrows", "[WipeTower2][Blocks][Shrink]")
{
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    const auto   orders    = petg_ends_early(18, 6);
    const size_t last_petg = last_layer_with(orders, 2);
    REQUIRE(last_petg >= 5);
    REQUIRE(last_petg + 6 < orders.size());
    const Tower t = build(toolchanger_config({ "PLA", "PLA", "PETG" }, true, wall), orders);
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> bands = t.wt->material_bands();
    REQUIRE(bands.size() == 2);
    REQUIRE(bands[0].category == 100); // the longest-used band first
    REQUIRE(bands[1].category == 300);
    require_purges_in_bands(t, { 100, 100, 300 });
    require_bands_stable(t);
    require_split_wipes_start_at_row_ends(t);

    // PETG's band is laid up to PETG's last use (its last change into or out of PETG), not above.
    const auto per_layer = t.wt->material_bands_per_layer();
    REQUIRE(per_layer.size() == orders.size());
    for (size_t li = 0; li < per_layer.size(); ++li) {
        CAPTURE(li);
        REQUIRE(per_layer[li].size() == (li <= last_petg ? 2u : 1u));
        REQUIRE(per_layer[li].front().category == 100);
    }

    // Nothing above the drop lies in PETG's band: no purge, no fill (the wall is around PLA's band); every layer stands on
    // the one below.
    const Vec2f offset = t.wt->get_rib_offset();
    for (size_t li = last_petg + 1; li < t.layers.size(); ++li)
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
            for (const Seg &s : extrusions(*tcr)) {
                if (s.section == "other")
                    continue;
                const float y = 0.5f * (s.a.y() + s.b.y()) - offset.y();
                CAPTURE(li, s.section, y, bands[0].y_max);
                REQUIRE(y <= bands[0].y_max + TOL);
            }
    require_layers_nested(t);
    if (std::string(wall) == "rectangle") {
        // The wall goes around the footprint that is laid: PLA's band plus the wall's half perimeter width.
        const float pw = 2.f * bands[0].y_min;
        for (size_t li = last_petg + 1; li < t.layers.size(); ++li) {
            CAPTURE(li);
            REQUIRE(layer_y_range(t, li).hi <= bands[0].y_max + pw + TOL);
        }
        REQUIRE(layer_y_range(t, last_petg).hi >= bands[1].y_max - TOL);
    }
}

TEST_CASE("Material blocks (D3 shrink): below the drop the tower is the prism's, above it lays less", "[WipeTower2][Blocks][Shrink]")
{
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    const auto   orders    = petg_ends_early(20, 5);
    const size_t last_petg = last_layer_with(orders, 2);
    const DynamicPrintConfig cfg    = toolchanger_config({ "PLA", "PLA", "PETG" }, true, wall);
    const Tower              shrunk = build(cfg, orders);
    const Tower              prism  = build(cfg, orders, -1, 45.f, nullptr, false);
    REQUIRE(shrunk.wt->material_blocks_active());
    REQUIRE(prism.wt->material_blocks_active());
    // Same bands (PLA appears first, so the prism has the same order), same footprint and rib square.
    REQUIRE_THAT(shrunk.wt->get_depth(), WithinAbs(prism.wt->get_depth(), 1e-6f));
    REQUIRE_THAT(shrunk.wt->width(), WithinAbs(prism.wt->width(), 1e-6f));
    for (size_t li = 0; li <= last_petg; ++li) {
        CAPTURE(li);
        std::string a, b;
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(shrunk, li))
            a += tcr->gcode;
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(prism, li))
            b += tcr->gcode;
        REQUIRE(a == b);
    }
    const float f_shrunk = tower_filament(shrunk), f_prism = tower_filament(prism);
    CAPTURE(f_shrunk, f_prism);
    REQUIRE(f_shrunk < f_prism);
    // The prism keeps PETG's band (filled with PLA) all the way up.
    REQUIRE(prism.wt->material_bands_per_layer().back().size() == 2);
    REQUIRE(shrunk.wt->material_bands_per_layer().back().size() == 1);
}

TEST_CASE("Material blocks (D3 shrink): a cone wall keeps the prism", "[WipeTower2][Blocks][Shrink]")
{
    const auto  orders = petg_ends_early(14, 4);
    const Tower t      = build(toolchanger_config({ "PLA", "PLA", "PETG" }, true, "cone"), orders);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 100, 300 });
    for (const auto &layer : t.wt->material_bands_per_layer())
        REQUIRE(layer.size() == 2);
}

TEST_CASE("Material blocks (D3 shrink): the end-of-print unload rams into the last filament's band on a shrunk tower",
          "[WipeTower2][Blocks][Shrink]")
{
    const size_t layers = GENERATE(size_t(12), size_t(13)); // both turns of the tower's last layer
    const char  *wall   = GENERATE("rectangle", "rib");
    CAPTURE(layers, wall);
    const auto  orders = petg_ends_early(layers, 4);
    const Tower t      = build(semm_config({ "PLA", "PLA", "PETG" }, true, wall), orders, -1, 140.f);
    REQUIRE(t.wt->material_blocks_active());
    REQUIRE(t.wt->material_bands_per_layer().back().size() == 1);
    require_purges_in_bands(t, { 100, 100, 300 });
    require_bands_stable(t);
    const std::vector<WipeTower2::MaterialBand> bands  = t.wt->material_bands();
    const WipeTower2::MaterialBand             &band   = band_of(bands, 100);
    const Vec2f                                 offset = t.wt->get_rib_offset();
    WipeTower2 drop(*t.wt);
    drop.set_layer(t.height + 0.2f, 0.2f, 0, false, true);
    drop.set_final_purge_on_tower(true);
    const WipeTower::ToolChangeResult tcr = drop.tool_change((unsigned int) -1);
    size_t rams = 0;
    for (const Seg &s : extrusions(tcr)) {
        if (s.section != "ram")
            continue;
        const float ya = s.a.y() - offset.y(), yb = s.b.y() - offset.y();
        CAPTURE(ya, yb, band.y_min, band.y_max);
        REQUIRE(std::min(ya, yb) >= band.y_min - TOL);
        REQUIRE(std::max(ya, yb) <= band.y_max + TOL);
        ++rams;
    }
    REQUIRE(rams > 0);
    // A copy keeps the shrunk plan: the same bands per layer and the same unload.
    WipeTower2 copy(*t.wt);
    REQUIRE(copy.material_bands_per_layer().size() == t.wt->material_bands_per_layer().size());
    REQUIRE(copy.material_bands_per_layer().back().size() == 1);
    copy.set_layer(t.height + 0.2f, 0.2f, 0, false, true);
    copy.set_final_purge_on_tower(true);
    REQUIRE(copy.tool_change((unsigned int) -1).gcode == tcr.gcode);
}

TEST_CASE("Material blocks (D3 shrink): layers above the last tool change sit on the narrowed top", "[WipeTower2][Blocks][Shrink]")
{
    // Two trailing layers without a tool change (as a smooth timelapse plans them), one of each turn.
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    auto orders = petg_ends_early(12, 4);
    orders.push_back({ orders.back().back() });
    orders.push_back({ orders.back().back() });
    const Tower t = build(toolchanger_config({ "PLA", "PLA", "PETG" }, true, wall), orders);
    REQUIRE(t.wt->material_blocks_active());
    REQUIRE(t.wt->material_bands_per_layer().size() == 12); // the banded layers
    const YRange top = layer_y_range(t, 11);
    for (size_t li : { size_t(12), size_t(13) }) {
        const YRange r = layer_y_range(t, li);
        CAPTURE(li, r.lo, r.hi, top.lo, top.hi);
        REQUIRE(r.n > 0);
        REQUIRE(r.lo >= top.lo - TOL);
        REQUIRE(r.hi <= top.hi + TOL);
    }
}

TEST_CASE("Material blocks (D3 shrink): the sparse modes, Local-Z and four tools", "[WipeTower2][Blocks][Shrink]")
{
    SECTION("no sparse layers")
    {
        DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PLA", "PETG" }, true, "rib");
        cfg.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(true));
        auto orders = petg_ends_early(16, 5);
        orders[9] = { orders[8].back() }; // a layer the tower does not lay
        for (size_t li = 10; li < orders.size(); ++li)
            orders[li] = { orders[li - 1].back(), orders[li - 1].back() == 0 ? 1u : 0u };
        const Tower t = build(cfg, orders);
        REQUIRE(t.wt->material_blocks_active());
        CHECK_FALSE(t.wt->material_blocks_layer_laid(9));
        require_purges_in_bands(t, { 100, 100, 300 });
        require_bands_stable(t);
        REQUIRE(t.wt->material_bands_per_layer().back().size() == 1);
    }
    SECTION("sparse layer combination")
    {
        DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PLA", "PETG" }, true, "rib");
        cfg.set_key_value("wipe_tower_sparse_layers_combination", new ConfigOptionBool(true));
        cfg.option<ConfigOptionFloats>("max_layer_height")->values = std::vector<double>(3, 0.8);
        auto orders = petg_ends_early(16, 5);
        orders[8] = orders[9] = orders[10] = { orders[7].back() }; // folded into one layer
        orders[11] = { orders[7].back(), orders[7].back() == 0 ? 1u : 0u };
        for (size_t li = 12; li < orders.size(); ++li)
            orders[li] = { orders[li - 1].back(), orders[li - 1].back() == 0 ? 1u : 0u };
        const Tower t = build(cfg, orders);
        REQUIRE(t.wt->material_blocks_active());
        require_purges_in_bands(t, { 100, 100, 300 });
        require_bands_stable(t);
        REQUIRE(t.wt->material_bands_per_layer().back().size() == 1);
    }
    SECTION("Local-Z changes into PETG early on")
    {
        // A Local-Z pass loads PETG on layer 3 and goes back to PLA; PETG is not used above it.
        auto orders = petg_ends_early(14, 3);
        std::vector<std::vector<unsigned int>> lz(orders.size());
        lz[3]       = { 2, orders[3].front() };
        const Tower t = build_with_local_z(toolchanger_config({ "PLA", "PLA", "PETG" }, true, "rib"), lz, orders);
        REQUIRE(t.wt->material_blocks_active());
        REQUIRE(t.local_z[3].size() == 2);
        require_purges_in_bands(t, { 100, 100, 300 });
        require_bands_stable(t);
        const auto per_layer = t.wt->material_bands_per_layer();
        REQUIRE(per_layer[3].size() == 2);
        REQUIRE(per_layer.back().size() == 1);
        require_layers_nested(t);
    }
    SECTION("PLA, PLA, PETG, PETG with PETG ending early")
    {
        std::vector<std::vector<unsigned int>> orders = rotating(4, 4);
        unsigned int                           loaded = orders.back().back();
        for (size_t li = 4; li < 14; ++li) {
            std::vector<unsigned int> order = { loaded };
            if (loaded >= 2)
                order.push_back(0);
            order.push_back(order.back() == 0 ? 1u : 0u);
            orders.push_back(order);
            loaded = order.back();
        }
        const Tower t = build(toolchanger_config({ "PLA", "PLA", "PETG", "PETG" }, true, "rib"), orders);
        REQUIRE(t.wt->material_blocks_active());
        require_purges_in_bands(t, { 100, 100, 300, 300 });
        require_bands_stable(t);
        require_layers_nested(t);
        REQUIRE(t.wt->material_bands_per_layer().back().size() == 1);
    }
}

TEST_CASE("Material blocks (D3 shrink): slicing two tall PLA cubes and a short PETG cube", "[WipeTower2][Blocks][Shrink][Slice]")
{
    Print print;
    Model model;
    const double heights[] = { 6., 6., 2. };
    for (int tool = 1; tool <= 3; ++tool) {
        ModelObject *object = model.add_object();
        object->name        = "cube-" + std::to_string(tool) + ".stl";
        object->add_volume(TriangleMesh(its_make_cube(12., 12., heights[tool - 1])));
        object->add_instance()->set_offset(Vec3d(60. + 25. * tool, 80., 0.));
        object->ensure_on_bed();
        object->volumes.front()->config.set("extruder", tool);
    }
    DynamicPrintConfig c = toolchanger_config({ "PLA", "PLA", "PETG" }, true, "rib");
    c.option<ConfigOptionFloats>("wipe_tower_x")->values = { 20. };
    c.option<ConfigOptionFloats>("wipe_tower_y")->values = { 150. };
    c.set_deserialize_strict({ { "skirt_loops", "0" }, { "brim_type", "no_brim" }, { "machine_start_gcode", "" },
                               { "change_filament_gcode", "T{next_extruder}" } });
    print.apply(model, c);
    print.validate();
    print.set_status_silent();
    const std::string on = Test::gcode(print);
    REQUIRE(on.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
    std::map<int, YRange> r = purge_y_ranges(print.wipe_tower_data(), { 100, 100, 300 });
    REQUIRE(r[100].n > 0);
    REQUIRE(r[300].n > 0);
    CAPTURE(r[100].lo, r[100].hi, r[300].lo, r[300].hi);
    CHECK(ranges_apart(r[100], r[300]));
}

// ---- D3 shrink, #1288 review: the early material first (F2), two drops (F3), the rib branch (F1), the unload with
// trailing layers (F5), per-object towers (F7) ------------------------------------------------------------------------

namespace {

// Tool t is used on the layers below end_layer[t]. Every layer starts with the loaded tool, then changes to every other
// tool still in use (in tool order after the loaded one), so a tool that has ended is only the old filament of its
// layer's first change.
std::vector<std::vector<unsigned int>> tools_ending(size_t layers, const std::vector<size_t> &end_layer)
{
    const unsigned int                     n = (unsigned int) end_layer.size();
    std::vector<std::vector<unsigned int>> out;
    unsigned int                           loaded = 0;
    for (size_t li = 0; li < layers; ++li) {
        std::vector<unsigned int> order = { loaded };
        for (unsigned int k = 1; k < n; ++k) {
            const unsigned int t = (loaded + k) % n;
            if (li < end_layer[t])
                order.push_back(t);
        }
        out.push_back(order);
        loaded = order.back();
    }
    return out;
}

std::string layer_gcode(const Tower &t, size_t li)
{
    std::string out;
    for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
        out += tcr->gcode;
    return out;
}

// The SEMM end-of-print unload of a copy of the tower, one layer up: its ram extrusions (tower frame, rib offset off).
std::vector<Seg> unload_rams(const Tower &t)
{
    WipeTower2 drop(*t.wt);
    drop.set_layer(t.height + 0.2f, 0.2f, 0, false, true);
    drop.set_final_purge_on_tower(true);
    const Vec2f      offset = t.wt->get_rib_offset();
    std::vector<Seg> out;
    for (Seg s : extrusions(drop.tool_change((unsigned int) -1)))
        if (s.section == "ram") {
            s.a -= offset;
            s.b -= offset;
            out.push_back(s);
        }
    return out;
}

} // namespace

TEST_CASE("Material blocks (D3 shrink): the material that ends early appeared first", "[WipeTower2][Blocks][Shrink]")
{
    // PETG is tool 0 (loaded first, so its category appears first) and ends after layer 4; PLA 1 and 2 go on.
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    const auto orders = tools_ending(16, { 5, 16, 16 });
    const std::vector<int> cat = { 300, 100, 100 };
    const DynamicPrintConfig cfg    = toolchanger_config({ "PETG", "PLA", "PLA" }, true, wall);
    const Tower              shrunk = build(cfg, orders);
    const Tower              prism  = build(cfg, orders, -1, 45.f, nullptr, false);
    REQUIRE(shrunk.wt->material_blocks_active());
    // The prism keeps first appearance (PETG at the front); the shrinking tower puts PLA, used to the top, first.
    const auto b_prism = prism.wt->material_bands(), b_shrunk = shrunk.wt->material_bands();
    REQUIRE(b_prism.front().category == 300);
    REQUIRE(b_shrunk.front().category == 100);
    REQUIRE(b_shrunk.back().category == 300);
    // Same body: same total depth and width, the bands only swapped.
    REQUIRE_THAT(shrunk.wt->get_depth(), WithinAbs(prism.wt->get_depth(), 1e-4f));
    REQUIRE_THAT(shrunk.wt->width(), WithinAbs(prism.wt->width(), 1e-4f));
    REQUIRE_THAT(band_of(b_shrunk, 300).y_max - band_of(b_shrunk, 300).y_min,
                 WithinAbs(band_of(b_prism, 300).y_max - band_of(b_prism, 300).y_min, 1e-4f));
    // So the layout differs from the first layer on.
    REQUIRE(layer_gcode(shrunk, 0) != layer_gcode(prism, 0));
    // Purges (first layer included), fills and wall gaps against the flipped bands; the bands keep their place; PETG's
    // band is gone above its last use.
    require_purges_in_bands(shrunk, cat);
    require_bands_stable(shrunk);
    require_split_wipes_start_at_row_ends(shrunk);
    require_layers_nested(shrunk);
    const size_t last_petg = last_layer_with(orders, 0);
    REQUIRE(last_petg >= 4);
    REQUIRE(last_petg + 6 < orders.size());
    const auto per_layer = shrunk.wt->material_bands_per_layer();
    for (size_t li = 0; li < per_layer.size(); ++li) {
        CAPTURE(li);
        REQUIRE(per_layer[li].size() == (li <= last_petg ? 2u : 1u));
    }
    // A tool change's wall gap is where its wipe enters, so every wipe still starts at a row end in its (moved) band:
    // require_split_wipes_start_at_row_ends() above. The unload of a SEMM tower with the same plan rams into PLA's band.
    const Tower semm = build(semm_config({ "PETG", "PLA", "PLA" }, true, wall), orders, -1, 140.f);
    REQUIRE(semm.wt->material_blocks_active());
    require_purges_in_bands(semm, cat);
    const std::vector<WipeTower2::MaterialBand> b_semm = semm.wt->material_bands();
    REQUIRE(b_semm.front().category == 100);
    const WipeTower2::MaterialBand &pla = band_of(b_semm, 100);
    const std::vector<Seg>          rams = unload_rams(semm);
    REQUIRE_FALSE(rams.empty());
    for (const Seg &s : rams) {
        CAPTURE(s.a.y(), s.b.y(), pla.y_min, pla.y_max);
        REQUIRE(std::min(s.a.y(), s.b.y()) >= pla.y_min - TOL);
        REQUIRE(std::max(s.a.y(), s.b.y()) <= pla.y_max + TOL);
    }
}

TEST_CASE("Material blocks (D3 shrink): three categories, two drops", "[WipeTower2][Blocks][Shrink]")
{
    // PLA 0 and 1 to the top, PETG (2) until layer 4, TPU (3) until layer 9: bands PLA, TPU, PETG; three widths.
    const char *wall = GENERATE("rectangle", "rib");
    const bool  semm = GENERATE(false, true);
    CAPTURE(wall, semm);
    const auto orders = tools_ending(16, { 16, 16, 4, 9 });
    const std::vector<std::string> types = { "PLA", "PLA", "PETG", "TPU" };
    const std::vector<int>         cat   = { 100, 100, 300, 600 };
    const Tower t = build(semm ? semm_config(types, true, wall) : toolchanger_config(types, true, wall), orders, -1, semm ? 140.f : 45.f);
    REQUIRE(t.wt->material_blocks_active());
    const std::vector<WipeTower2::MaterialBand> bands = t.wt->material_bands();
    REQUIRE(bands.size() == 3);
    REQUIRE(bands[0].category == 100);
    REQUIRE(bands[1].category == 600);
    REQUIRE(bands[2].category == 300);
    require_purges_in_bands(t, cat);
    require_bands_stable(t);
    require_layers_nested(t);
    const size_t last_petg = last_layer_with(orders, 2), last_tpu = last_layer_with(orders, 3);
    REQUIRE(last_petg < last_tpu);
    REQUIRE(last_tpu + 1 < orders.size());
    const auto per_layer = t.wt->material_bands_per_layer();
    for (size_t li = 0; li < per_layer.size(); ++li) {
        CAPTURE(li);
        REQUIRE(per_layer[li].size() == (li <= last_petg ? 3u : li <= last_tpu ? 2u : 1u));
    }
    // Nothing above a drop lies in a dropped band (purges, fills).
    const Vec2f offset = t.wt->get_rib_offset();
    for (size_t li = last_petg + 1; li < t.layers.size(); ++li) {
        const float live_end = per_layer[li].back().y_max;
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
            for (const Seg &s : extrusions(*tcr)) {
                if (s.section == "other" || s.section == "cooling")
                    continue;
                const float y = 0.5f * (s.a.y() + s.b.y()) - offset.y();
                CAPTURE(li, s.section, y, live_end);
                REQUIRE(y <= live_end + TOL);
            }
    }
    if (semm) {
        const WipeTower2::MaterialBand &pla  = band_of(bands, 100);
        const std::vector<Seg>          rams = unload_rams(t);
        REQUIRE_FALSE(rams.empty());
        for (const Seg &s : rams) {
            CAPTURE(s.a.y(), s.b.y(), pla.y_min, pla.y_max);
            REQUIRE(std::min(s.a.y(), s.b.y()) >= pla.y_min - TOL);
            REQUIRE(std::max(s.a.y(), s.b.y()) <= pla.y_max + TOL);
        }
    }
}

TEST_CASE("Material blocks (D3 shrink): a rib tower narrows no further than its rib floor (review F1)", "[WipeTower2][Blocks][Shrink]")
{
    // PLA 0 and 1 purge little into each other (10 mm3), PETG and TPU purge a lot (250 mm3) and end early (PETG first).
    // Bands: PLA (shallow), TPU, PETG. PLA's band alone would end far below the point where the rib diagonals' inner edges
    // meet; a box ending there leaves a hole in the rib union and an open back edge. Owner decision F1: the rib tower stops
    // narrowing at that floor. TPU's band starts below it, so it stays laid (sparse PLA fill) to the top; PETG's still drops.
    const auto orders = tools_ending(16, { 16, 16, 4, 7 });
    std::vector<std::vector<float>> purges(4, std::vector<float>(4, 0.f));
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = 0; j < 4; ++j)
            purges[i][j] = i == j ? 0.f : j < 2 ? 10.f : 250.f;
    const std::vector<std::string> types = { "PLA", "PLA", "PETG", "TPU" };
    const std::vector<int>         cat   = { 100, 100, 300, 600 };
    const Tower t = build(toolchanger_config(types, true, "rib"), orders, -1, 0.f, &purges);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, cat);
    require_bands_stable(t);
    require_layers_nested(t);

    const std::vector<WipeTower2::MaterialBand> bands = t.wt->material_bands();
    REQUIRE(bands.size() == 3);
    REQUIRE(bands[0].category == 100);
    REQUIRE(bands[1].category == 600);
    REQUIRE(bands[2].category == 300);
    const float pw    = 2.f * bands.front().y_min;
    const float depth = t.wt->get_depth();
    const float width = t.wt->width();
    const float rib_w = std::min(8.f, std::min(depth, width) / 2.f); // wipe_tower_rib_width's default, as generate() clamps it
    // Where the inner edges of the two lower rib legs meet (the diagonals of the whole tower, rib_w wide).
    const float inner = 0.5f * depth - 0.5f * rib_w * std::sqrt(width * width + depth * depth) / width;
    CAPTURE(depth, width, pw, rib_w, inner, bands[0].y_max);
    // Unclamped, PLA's band alone would end below that point.
    REQUIRE(bands[0].y_max + 0.5f * pw < inner);

    const auto   per_layer = t.wt->material_bands_per_layer();
    const size_t last_tpu  = last_layer_with(orders, 3), last_petg = last_layer_with(orders, 2);
    REQUIRE(last_petg < last_tpu);
    for (size_t li = last_tpu + 1; li < per_layer.size(); ++li) {
        CAPTURE(li);
        // PLA and (laid past its last use) TPU; PETG dropped.
        REQUIRE(per_layer[li].size() == 2);
        // The laid box's back wall line (T + pw) is at least one perimeter width past the inner crossing: no hole.
        const float edge = per_layer[li].back().y_max + 0.5f * pw;
        REQUIRE(edge >= inner + pw - TOL);
        // Still narrower than the whole tower.
        REQUIRE(edge < depth - 1.f);
    }
    // TPU's band above TPU's last use holds no purge, only fill: nothing but PLA.
    const Vec2f                     offset = t.wt->get_rib_offset();
    const WipeTower2::MaterialBand &tpu    = band_of(bands, 600);
    size_t                          fill   = 0;
    for (size_t li = last_tpu + 1; li < t.layers.size(); ++li)
        for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
            for (const Seg &s : extrusions(*tcr)) {
                const float y = 0.5f * (s.a.y() + s.b.y()) - offset.y();
                if (y <= tpu.y_min + 0.1f || y >= tpu.y_max - 0.1f || s.section == "other")
                    continue;
                CAPTURE(li, s.section, s.tool, y);
                REQUIRE(s.section == "grid");
                REQUIRE(cat[s.tool] == 100);
                ++fill;
            }
    REQUIRE(fill > 0);

    // The rectangle wall has no floor: the same plan narrows to PLA's band alone.
    const Tower rect = build(toolchanger_config(types, true, "rectangle"), orders, -1, 0.f, &purges);
    REQUIRE(rect.wt->material_bands_per_layer().back().size() == 1);
    require_layers_nested(rect);
}

TEST_CASE("Material blocks (D3 shrink): the SEMM unload of a shrunk tower with layers above its last change (review F5)",
          "[WipeTower2][Blocks][Shrink]")
{
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    auto orders = petg_ends_early(12, 4);
    orders.push_back({ orders.back().back() });
    orders.push_back({ orders.back().back() });
    const Tower t = build(semm_config({ "PLA", "PLA", "PETG" }, true, wall), orders, -1, 140.f);
    REQUIRE(t.wt->material_blocks_active());
    REQUIRE(t.wt->material_bands_per_layer().back().size() == 1);
    // No band for the unload (the tower does not end with its last change): it keeps the last layer's frame, centred on
    // the narrowed top, so its rams stay on the narrowed tower: inside the last banded layer's wall, [0, T + pw].
    const auto  per_layer = t.wt->material_bands_per_layer();
    REQUIRE(per_layer.size() == 12);
    const float pw   = 2.f * t.wt->material_bands().front().y_min;
    const float lo   = 0.f, hi = per_layer.back().back().y_max + 0.5f * pw;
    const std::vector<Seg> rams = unload_rams(t);
    REQUIRE_FALSE(rams.empty());
    for (const Seg &s : rams) {
        CAPTURE(s.a.y(), s.b.y(), lo, hi);
        REQUIRE(std::min(s.a.y(), s.b.y()) >= lo - TOL);
        REQUIRE(std::max(s.a.y(), s.b.y()) <= hi + TOL);
    }
}

TEST_CASE("Material blocks (D3 shrink): a per-object tower shrinks on its own plan (review F7)", "[WipeTower2][Blocks][Shrink][Slice]")
{
    // One object: a 4 mm cube with PLA walls (filament 1) and PLA infill (filament 3), and a 1 mm PETG part (filament 2)
    // beside it. Its own tower (by object) bands PLA and PETG and drops PETG's band above the part.
    auto  print = std::make_unique<Print>();
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "pla_petg_part";
    TriangleMesh cube   = Test::mesh(Test::TestMesh::cube_20x20x20);
    cube.scale(Vec3f(1.f, 1.f, 0.2f));
    ModelVolume *tall = object->add_volume(cube);
    tall->config.set("wall_filament", 1);
    tall->config.set("sparse_infill_filament", 3);
    tall->config.set("solid_infill_filament", 3);
    ModelVolume *part = object->add_volume(TriangleMesh(its_make_cube(8., 8., 1.)));
    part->set_offset(Vec3d(24., 0., 0.));
    part->config.set("extruder", 2);
    part->config.set("wall_filament", 2);
    part->config.set("sparse_infill_filament", 2);
    part->config.set("solid_infill_filament", 2);
    // Two copies, as the per-object tower test lays them out.
    object->add_instance()->set_offset(Vec3d(80., 135., 0.));
    object->add_instance()->set_offset(Vec3d(190., 135., 0.));
    object->center_around_origin();
    object->ensure_on_bed();
    DynamicPrintConfig cfg = u1_per_object_config({ "PLA", "PETG", "PLA" }, true);
    cfg.set_deserialize_strict({ { "wipe_tower_wall_type", "rectangle" } });
    print->apply(model, cfg);
    REQUIRE(print->validate().string.empty());
    print->set_status_silent();
    const std::string gcode = Test::gcode(*print);
    REQUIRE_FALSE(print->object_wipe_towers().empty());
    for (const auto &tower : print->object_wipe_towers()) {
        const WipeTowerData &data = *tower->data;
        REQUIRE(tower_gcode(data).find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos);
        std::map<int, YRange> r = purge_y_ranges(data, { 100, 300, 100 });
        REQUIRE(r[100].n > 0);
        REQUIRE(r[300].n > 0);
        CAPTURE(r[100].lo, r[100].hi, r[300].lo, r[300].hi);
        CHECK(ranges_apart(r[100], r[300]));
        // The tower narrows: its top layer's extrusions span less depth than its second layer's (the first has the brim).
        auto span = [&data](size_t li) {
            YRange y;
            for (const WipeTower::ToolChangeResult &tcr : data.tool_changes[li])
                for (const Seg &s : extrusions(tcr)) {
                    y.lo = std::min({ y.lo, s.a.y(), s.b.y() });
                    y.hi = std::max({ y.hi, s.a.y(), s.b.y() });
                }
            return y.hi - y.lo;
        };
        REQUIRE(data.tool_changes.size() > 6);
        const float low = span(1), high = span(data.tool_changes.size() - 1);
        CAPTURE(low, high);
        CHECK(high < low - 1.f);
    }
}

// ---- D7 follow-up (owner go 2026-12-01): one wall filament for the whole banded tower ----

namespace {

// The filament that prints a layer's wall: the extrusion furthest out in X outside the purge rows and fills (section
// "other": the wall, the brim, the fills' inner perimeters), on both layer parities and for the rib wall too.
int wall_tool(const Tower &t, size_t li)
{
    int   tool = -1;
    float best = std::numeric_limits<float>::max();
    for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li))
        for (const Seg &s : extrusions(*tcr))
            if (s.section == "other" && std::min(s.a.x(), s.b.x()) < best) {
                best = std::min(s.a.x(), s.b.x());
                tool = int(s.tool);
            }
    return tool;
}

// The filament loaded where the first layer's brim starts.
int brim_tool(const Tower &t)
{
    for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, 0)) {
        std::istringstream in(tcr->gcode);
        std::string        line;
        int                tool = tcr->initial_tool;
        while (std::getline(in, line)) {
            if (line.rfind("[change_filament_gcode]", 0) == 0)
                tool = tcr->new_tool;
            if (line.rfind("; WIPE_TOWER_BRIM_START", 0) == 0)
                return tool;
        }
    }
    return -1;
}

size_t tool_changes_of(const Tower &t) { return count_of(all_gcode(t), "[change_filament_gcode]"); }

// Review F4: per layer, each result's filaments and the E its purge (wipe) section lays, in print order.
struct ChangeSummary
{
    int   from = -1, to = -1;
    float wipe_e = 0.f;
};
std::vector<ChangeSummary> changes_of(const Tower &t, size_t li)
{
    std::vector<ChangeSummary> out;
    for (const WipeTower::ToolChangeResult *tcr : layer_tcrs(t, li)) {
        ChangeSummary      c{ tcr->initial_tool, tcr->new_tool, 0.f };
        std::istringstream in(tcr->gcode);
        std::string        line;
        bool               wipe = false;
        while (std::getline(in, line)) {
            if (line.rfind("; CP TOOLCHANGE WIPE", 0) == 0)
                wipe = true;
            else if (line.rfind("; CP TOOLCHANGE END", 0) == 0)
                wipe = false;
            if (!wipe || line.rfind("G1 ", 0) != 0)
                continue;
            const size_t pos = line.find(" E");
            if (pos != std::string::npos)
                c.wipe_e += std::stof(line.substr(pos + 2));
        }
        out.push_back(c);
    }
    return out;
}

// The same tool changes in the same order, each purging as much, as the twin with the per-layer wall rule.
void require_same_changes(const Tower &on, const Tower &off)
{
    REQUIRE(on.layers.size() == off.layers.size());
    for (size_t li = 0; li < on.layers.size(); ++li) {
        const std::vector<ChangeSummary> a = changes_of(on, li), b = changes_of(off, li);
        REQUIRE(a.size() == b.size());
        for (size_t k = 0; k < a.size(); ++k) {
            CAPTURE(li, k);
            CHECK(a[k].from == b[k].from);
            CHECK(a[k].to == b[k].to);
            CHECK_THAT(a[k].wipe_e, WithinAbs(b[k].wipe_e, 1e-3f));
        }
    }
}

// Review F1: per layer, whether a piece is laid in front of its first nominal change, and whether the way from that
// piece to the change retracts, travels, then unretracts (the text between the piece's tower block end and the change).
struct FrontJoin
{
    bool front = false, retracts = false;
};
FrontJoin front_join(const Tower &t, size_t li)
{
    FrontJoin j;
    if (t.layers[li].empty())
        return j;
    const std::string &g      = t.layers[li].front().gcode;
    const size_t       change = g.find(";--------------------\n; CP TOOLCHANGE START");
    if (change == std::string::npos || change == 0)
        return j;
    const size_t end = g.rfind("; WIPE_TOWER_END", change);
    if (end == std::string::npos)
        return j;
    j.front                = true;
    const std::string join = g.substr(end, change - end);
    const size_t      r = join.find("G1 E-"), tr = join.find(" F7200"), u = join.find("G1 E", r + 1);
    j.retracts             = r != std::string::npos && tr != std::string::npos && u != std::string::npos && r < tr && tr < u;
    return j;
}

// The wall each layer of `t` is printed with is the shell filament the tower planned for it.
void require_wall_is_shell(const Tower &t)
{
    const std::vector<int> shell = t.wt->material_blocks_shell_tools();
    REQUIRE(shell.size() == t.layers.size());
    for (size_t li = 0; li < t.layers.size(); ++li) {
        CAPTURE(li);
        CHECK(wall_tool(t, li) == shell[li]);
    }
    CHECK(brim_tool(t) == shell.front());
}

// Each layer starts with the loaded filament, then visits the other filaments still in use (tool t below end_layer[t]) in
// `visit` order.
std::vector<std::vector<unsigned int>> visiting(size_t layers, const std::vector<size_t> &end_layer, const std::vector<unsigned int> &visit)
{
    std::vector<std::vector<unsigned int>> out;
    unsigned int                           loaded = 0;
    for (size_t li = 0; li < layers; ++li) {
        std::vector<unsigned int> order = { loaded };
        for (unsigned int t : visit)
            if (t != loaded && li < end_layer[t])
                order.push_back(t);
        out.push_back(order);
        loaded = order.back();
    }
    return out;
}

} // namespace

TEST_CASE("Material blocks (D7): PLA, PLA, PETG, TPU: one PLA wall from the bottom to the top", "[WipeTower2][Blocks][Wall]")
{
    // The owner's U1 slice: TPU ends first (layer 6), then PETG (layer 10); the two PLAs go to the top. Each layer changes to
    // TPU first, so the per-layer rule walled layers 0-5 in TPU and 6-9 in PETG, then PLA on top of them.
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(wall);
    const auto orders = visiting(16, { 16, 16, 10, 6 }, { 3, 2, 0, 1 });
    const DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PLA", "PETG", "TPU" }, true, wall);
    const Tower on  = build(cfg, orders);
    const Tower off = build(cfg, orders, -1, 45.f, nullptr, true, false);
    REQUIRE(on.wt->material_blocks_active());
    REQUIRE(off.wt->material_blocks_active());
    require_purges_in_bands(on, { 100, 100, 300, 600 });
    require_bands_stable(on);
    require_layers_nested(on);
    require_wall_is_shell(on);
    require_wall_is_shell(off);

    // Both PLAs are loaded on every layer and on the last one: the lower index takes the wall.
    CHECK(on.wt->material_blocks_wall_filament() == 0);
    CHECK(off.wt->material_blocks_wall_filament() == -1);
    const std::vector<int> shell_on = on.wt->material_blocks_shell_tools(), shell_off = off.wt->material_blocks_shell_tools();
    for (size_t li = 0; li < orders.size(); ++li) {
        CAPTURE(li);
        CHECK(shell_on[li] == 0);
        CHECK(shell_off[li] == (li < 6 ? 3 : li < 10 ? 2 : int(orders[li][1])));
    }
    CHECK(brim_tool(on) == 0);
    CHECK(brim_tool(off) == 3);

    // Only the shell moves within its layer: the same tool changes, the same results per layer, the same bands.
    CHECK(tool_changes_of(on) == tool_changes_of(off));
    require_same_changes(on, off);
    // Review F1: on the layers that start with PLA 0 loaded the shell goes in front, and the way from the wall to the first
    // change retracts. The per-layer rule never lays a shell in front here.
    for (size_t li = 0; li < orders.size(); ++li) {
        CAPTURE(li);
        const FrontJoin j = front_join(on, li);
        CHECK(j.front == (orders[li][0] == 0));
        CHECK(j.retracts == j.front);
        CHECK_FALSE(front_join(off, li).retracts);
    }
    for (size_t li = 0; li < orders.size(); ++li)
        CHECK(on.layers[li].size() == off.layers[li].size());
    REQUIRE(on.wt->material_bands().size() == off.wt->material_bands().size());
    for (size_t b = 0; b < on.wt->material_bands().size(); ++b) {
        CHECK(on.wt->material_bands()[b].category == off.wt->material_bands()[b].category);
        CHECK_THAT(on.wt->material_bands()[b].y_max, WithinAbs(off.wt->material_bands()[b].y_max, 1e-4f));
    }
}

TEST_CASE("Material blocks (D7): where the wall filament is not loaded", "[WipeTower2][Blocks][Wall]")
{
    // PLA (0), PLA (1), PETG (2), TPU (3).
    const std::vector<std::vector<unsigned int>> orders = {
        { 0, 1, 2, 3 }, //  0: in front of the changes (PLA 0 loaded at the start)
        { 3, 2, 1, 0 }, //  1: after the last change, to PLA 0
        { 0, 2 },       //  2: in front
        { 2, 3 },       //  3: no PLA: PETG, never TPU (the per-layer rule took TPU)
        { 3 },          //  4: TPU only, no change: the per-layer rule
        { 3, 1, 2 },    //  5: no PLA 0: PLA 1, of its category
        { 2, 3, 0, 1 }, //  6: after the change to PLA 0
        { 1, 0 },       //  7
        { 0, 1 },       //  8
        { 1, 0 },       //  9
    };
    const DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PLA", "PETG", "TPU" }, true);
    const Tower on  = build(cfg, orders);
    const Tower off = build(cfg, orders, -1, 45.f, nullptr, true, false);
    REQUIRE(on.wt->material_blocks_active());
    require_purges_in_bands(on, { 100, 100, 300, 600 });
    require_wall_is_shell(on);
    require_wall_is_shell(off);
    // PLA 0 and PLA 1 are each loaded on 7 layers and on the last one: the tie goes to the lower index.
    REQUIRE(on.wt->material_blocks_wall_filament() == 0);
    const std::vector<int> expect_on  = { 0, 0, 0, 2, 3, 1, 0, 0, 0, 0 };
    const std::vector<int> expect_off = { 1, 2, 2, 3, 3, 1, 3, 0, 1, 0 };
    CHECK(on.wt->material_blocks_shell_tools() == expect_on);
    CHECK(off.wt->material_blocks_shell_tools() == expect_off);
    CHECK(tool_changes_of(on) == tool_changes_of(off));
    require_same_changes(on, off);
}

TEST_CASE("Material blocks (D7): PLA + PETG: one wall filament instead of alternating ones", "[WipeTower2][Blocks][Wall]")
{
    const bool  semm = GENERATE(false, true);
    const char *wall = GENERATE("rectangle", "rib");
    CAPTURE(semm, wall);
    const DynamicPrintConfig cfg = semm ? semm_config({ "PLA", "PETG" }, true, wall) : toolchanger_config({ "PLA", "PETG" }, true, wall);
    const Tower on  = build(cfg, alternating(8));
    const Tower off = build(cfg, alternating(8), -1, 45.f, nullptr, true, false);
    REQUIRE(on.wt->material_blocks_active());
    require_purges_in_bands(on, { 100, 300 });
    require_wall_is_shell(on);
    require_wall_is_shell(off);
    CHECK(on.wt->material_blocks_wall_filament() == 0);
    for (size_t li = 0; li < 8; ++li) {
        CAPTURE(li);
        CHECK(on.wt->material_blocks_shell_tools()[li] == 0);
        // The per-layer rule: the filament each layer changes to.
        CHECK(off.wt->material_blocks_shell_tools()[li] == (li % 2 == 0 ? 1 : 0));
    }
    CHECK(tool_changes_of(on) == tool_changes_of(off));
    require_same_changes(on, off);
}

TEST_CASE("Material blocks (D7): Local-Z changes, then a nominal one", "[WipeTower2][Blocks][Wall][LocalZ]")
{
    const LocalZPlan plan = ratio_then_nominal_plan(8);
    const Tower      t    = build_with_local_z(toolchanger_config({ "PLA", "PETG" }, true), plan.lz, plan.orders);
    REQUIRE(t.wt->material_blocks_active());
    require_purges_in_bands(t, { 100, 300 });
    require_fills_pure(t, { 100, 300 });
    require_wall_is_shell(t);
    CHECK(t.wt->material_blocks_wall_filament() == 0);
    for (int tool : t.wt->material_blocks_shell_tools())
        CHECK(tool == 0);
}

TEST_CASE("Material blocks (D7): the per-layer rule when no filament qualifies, with a forced tower filament and with no "
          "sparse layers",
          "[WipeTower2][Blocks][Wall]")
{
    const int which = GENERATE(0, 1, 2);
    CAPTURE(which);
    DynamicPrintConfig cfg;
    if (which == 0) {
        // TPU and a soluble PVA: neither may be the one wall.
        cfg = toolchanger_config({ "TPU", "PVA" }, true);
        cfg.set_deserialize_strict({ { "filament_soluble", "0,1" } });
    } else {
        cfg = toolchanger_config({ "PLA", "PETG" }, true);
        if (which == 1)
            cfg.set_deserialize_strict({ { "wipe_tower_filament", "2" } });
        else
            cfg.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", "1" } });
    }
    const Tower on  = build(cfg, alternating(6));
    const Tower off = build(cfg, alternating(6), -1, 45.f, nullptr, true, false);
    REQUIRE(on.wt->material_blocks_active());
    CHECK(on.wt->material_blocks_wall_filament() == -1);
    CHECK(on.wt->material_blocks_shell_tools() == off.wt->material_blocks_shell_tools());
    CHECK(all_gcode(on) == all_gcode(off));
}

TEST_CASE("Material blocks (D7): layers above the last tool change: the filament that reaches the top", "[WipeTower2][Blocks][Wall]")
{
    // The owner's plan, then five layers without a tool change (the tower goes on, e.g. a smooth timelapse). Both PLAs are
    // loaded on every banded layer; only the last one loaded reaches the top, so it takes the wall even when it is PLA 1.
    auto orders = visiting(17, { 17, 17, 10, 6 }, { 3, 2, 0, 1 });
    const unsigned int top = orders.back().back();
    for (size_t k = 0; k < 5; ++k)
        orders.push_back({ top });
    const DynamicPrintConfig cfg = toolchanger_config({ "PLA", "PLA", "PETG", "TPU" }, true, "rib");
    const Tower on  = build(cfg, orders);
    const Tower off = build(cfg, orders, -1, 45.f, nullptr, true, false);
    REQUIRE(on.wt->material_blocks_active());
    REQUIRE(on.layers.size() == orders.size());
    CHECK(on.wt->material_blocks_wall_filament() == int(top));
    const std::vector<int> shell = on.wt->material_blocks_shell_tools();
    REQUIRE(shell.size() == 17); // the banded layers
    for (size_t li = 0; li < orders.size(); ++li) {
        CAPTURE(li);
        if (li < shell.size())
            CHECK(shell[li] == int(top));
        // Above the last change the loaded filament prints the whole layer, the wall included.
        CHECK(wall_tool(on, li) == int(top));
    }
    require_same_changes(on, off);
    require_layers_nested(on);
}
