// Edge: Type 2 prime tower material-category bands (wipe_tower_material_blocks), PR 1.
// Design: tests/design_type2_tower_material_blocks.md. The tower is built directly (WipeTower2 with a planned
// tool change sequence) so every layer and tool change is known; the slice cases at the end go through Print.

#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/GCode/WipeTower2.hpp"
#include "libslic3r/GCode/WipeTowerBands.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "test_data.hpp"

#include <cmath>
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
    float                                                 height = 0.f;
};

// orders[layer]: the filaments of the layer in print order, the first one being the one loaded at its start
// (LayerTools::nominal_extruder_order). local_z_layer >= 0 plans a Local-Z change on that layer.
Tower build(const DynamicPrintConfig &dyn, const std::vector<std::vector<unsigned int>> &orders, int local_z_layer = -1,
            float purge = 45.f, bool force_off = false)
{
    PrintConfig config;
    config.apply(dyn, true);
    PrintRegionConfig region;
    region.apply(dyn, true);
    Tower t;
    t.wt = std::make_unique<WipeTower2>(config, region, 0, Vec3d::Zero(), WipeTower2::extract_wipe_volumes(config), orders.front().front());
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
                t.wt->plan_toolchange(z, 0.2f, current, tool, purge);
                current = tool;
            }
        t.height = z;
    }
    std::vector<std::vector<WipeTower::ToolChangeResult>> local_z;
    if (force_off)
        t.wt->set_material_blocks(false); // what Print does for a per-object tower
    t.wt->generate(t.layers, local_z);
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

std::string all_gcode(const Tower &t)
{
    std::string out;
    for (const auto &layer : t.layers)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            out += tcr.gcode;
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
        for (const WipeTower::ToolChangeResult &tcr : t.layers[li])
            for (const Seg &s : extrusions(tcr)) {
                const float ya = s.a.y() - offset.y(), yb = s.b.y() - offset.y();
                if (s.section == "ram" || s.section == "wipe") {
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
    SECTION("Local-Z tool changes fall back (D6)")
    {
        const Tower off = build(toolchanger_config({ "PLA", "PETG" }, false), orders, 5);
        const Tower on  = build(toolchanger_config({ "PLA", "PETG" }, true), orders, 5);
        REQUIRE_FALSE(on.wt->material_blocks_active());
        REQUIRE(all_gcode(on) == all_gcode(off));
    }
    SECTION("Single extruder multi-material falls back in PR 1 (D11)")
    {
        DynamicPrintConfig semm_off = toolchanger_config({ "PLA", "PETG" }, false);
        DynamicPrintConfig semm_on  = toolchanger_config({ "PLA", "PETG" }, true);
        semm_off.set_key_value("single_extruder_multi_material", new ConfigOptionBool(true));
        semm_on.set_key_value("single_extruder_multi_material", new ConfigOptionBool(true));
        const Tower off = build(semm_off, orders);
        const Tower on  = build(semm_on, orders);
        REQUIRE_FALSE(on.wt->material_blocks_active());
        REQUIRE(all_gcode(on) == all_gcode(off));
    }
    // The PR 1 fallbacks (D11): the same G-code as with the key off.
    auto same_as_off = [&orders](const char *key, ConfigOption *value_on, ConfigOption *value_off) {
        DynamicPrintConfig on  = toolchanger_config({ "PLA", "PETG" }, true);
        DynamicPrintConfig off = toolchanger_config({ "PLA", "PETG" }, false);
        on.set_key_value(key, value_on);
        off.set_key_value(key, value_off);
        const Tower t_on  = build(on, orders);
        const Tower t_off = build(off, orders);
        REQUIRE_FALSE(t_on.wt->material_blocks_active());
        REQUIRE(all_gcode(t_on) == all_gcode(t_off));
    };
    SECTION("No sparse layers falls back in PR 1 (D11)")
    {
        same_as_off("wipe_tower_no_sparse_layers", new ConfigOptionBool(true), new ConfigOptionBool(true));
    }
    SECTION("Sparse layer combination falls back in PR 1 (D11)")
    {
        same_as_off("wipe_tower_sparse_layers_combination", new ConfigOptionBool(true), new ConfigOptionBool(true));
    }
    SECTION("A final purge that rams falls back in PR 1 (D11)")
    {
        same_as_off("enable_filament_ramming", new ConfigOptionBool(true), new ConfigOptionBool(true));
    }
    SECTION("A per-object tower falls back in PR 1 (D11)")
    {
        const Tower on  = build(toolchanger_config({ "PLA", "PETG" }, true), orders, -1, 45.f, true);
        const Tower off = build(toolchanger_config({ "PLA", "PETG" }, false), orders);
        REQUIRE_FALSE(on.wt->material_blocks_active());
        REQUIRE(all_gcode(on) == all_gcode(off));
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

TEST_CASE("Material blocks: the estimate is not banded where the tower falls back", "[WipeTower2][Blocks]")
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
        REQUIRE_THAT(estimate(cfg, true), WithinAbs(estimate(cfg, false), 1e-9));
    }
    SECTION("a final purge that rams")
    {
        DynamicPrintConfig cfg = base;
        cfg.set_key_value("enable_filament_ramming", new ConfigOptionBool(true));
        REQUIRE_THAT(estimate(cfg, true), WithinAbs(estimate(cfg, false), 1e-9));
    }
    SECTION("single extruder multi-material")
    {
        DynamicPrintConfig cfg = base;
        cfg.set_key_value("single_extruder_multi_material", new ConfigOptionBool(true));
        REQUIRE_THAT(estimate(cfg, true), WithinAbs(estimate(cfg, false), 1e-9));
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
