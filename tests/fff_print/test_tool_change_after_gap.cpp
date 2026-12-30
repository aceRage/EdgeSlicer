#include <catch2/catch.hpp>

#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "gcode_tool_walk.hpp"
#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace Slic3r;

// Every extrusion is made with the tool its feature was given, also above a layer on which nothing prints. Such a layer is
// ordinary: the support's Z gap under a part that floats over the plate. ToolOrdering::fill_wipe_tower_partitions() used to
// stop there, so a layer of support alone above it changed tools without a tower layer. The tower was planned from a tool
// that was no longer loaded, and the object above was printed with the support interface's filament.

namespace {

struct Machine
{
    const char *name;
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament;
    const char *nozzles;    // nullptr: the preset's
    const char *tower_type; // nullptr: the preset's
    const char *no_sparse;
};

const Machine MACHINES[] = {
    { "X1C", "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", nullptr, nullptr, "0" },
    { "H2D", "BBL", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", nullptr, nullptr, "0" },
    { "U1", "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle",
      nullptr, "type2", "0" },
    { "U1, Type 1 tower", "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)",
      "Generic PLA @U1 0.4 nozzle", nullptr, "type1", "0" },
    { "U1, no sparse layers", "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)",
      "Generic PLA @U1 0.4 nozzle", nullptr, "type2", "1" },
    { "U1, 0.2 / 0.4 / 0.6 / 0.8 nozzles", "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)",
      "Generic PLA @U1 0.4 nozzle", "0.2,0.4,0.6,0.8", "type2", "0" },
    { "Voron 2.4", "Voron", "Voron 2.4 300 0.4 nozzle", "0.20mm Standard @Voron", "Generic PLA @System", nullptr, "type2", "0" },
};

PresetBundle &bundle_for(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    std::unique_ptr<PresetBundle>                              &bundle = bundles[vendor];
    if (! bundle) {
        const std::string             saved_data_dir = data_dir();
        const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("toolgap_%%%%-%%%%");
        boost::filesystem::create_directories(scratch);
        set_data_dir(scratch.string());
        const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        if (! library) {
            library = std::make_unique<PresetBundle>();
            library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                                   ForwardCompatibilitySubstitutionRule::EnableSilent);
        }
        bundle = std::make_unique<PresetBundle>();
        bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                              library.get());
        set_data_dir(saved_data_dir);
    }
    return *bundle;
}

// Four filaments, support in filament 4 and its interface in filament 3.
DynamicPrintConfig machine_config(const Machine &m, bool tower)
{
    PresetBundle &b = bundle_for(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    b.set_num_filaments(4u, std::vector<std::string>{ "#E01919", "#1943E0", "#19E043", "#E0E019" });
    b.filament_presets = std::vector<std::string>(4, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_support", "1" },
        { "support_type", "normal(auto)" },
        { "support_filament", "4" },
        { "support_interface_filament", "3" },
        { "enable_prime_tower", tower ? "1" : "0" },
        { "wipe_tower_no_sparse_layers", m.no_sparse },
        { "wipe_tower_x", "60" },
        { "wipe_tower_y", "190" },
    });
    if (m.tower_type != nullptr)
        cfg.set_deserialize_strict({ { "wipe_tower_type", m.tower_type } });
    if (m.nozzles != nullptr)
        cfg.set_deserialize_strict({ { "nozzle_diameter", m.nozzles }, { "initial_layer_print_height", "0.2" }, { "layer_height", "0.14" } });
    if (std::string(m.name) == "H2D")
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2,1,2" } });
    return cfg;
}

ModelObject *add_object(Model &model, const char *name, TriangleMesh mesh, const Vec2d &at, int filament)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(std::move(mesh));
    object->volumes.front()->name = name;
    object->config.set("extruder", filament);
    object->add_instance();
    object->center_around_origin();
    object->instances.front()->set_offset(Vec3d(at.x(), at.y(), 0.));
    object->ensure_on_bed();
    return object;
}

// Slabs that float over each other: support alone prints between them, and its Z gap leaves layers without any tool.
TriangleMesh floating_slabs()
{
    TriangleMesh mesh = make_cube(50., 50., 2.);
    TriangleMesh middle = make_cube(40., 40., 2.);
    middle.translate(5.f, 5.f, 6.f);
    TriangleMesh top = make_cube(20., 20., 1.);
    top.translate(15.f, 15.f, 12.f);
    mesh.merge(middle);
    mesh.merge(top);
    return mesh;
}

bool is_object_role(const std::string &role)
{
    static const std::vector<std::string> roles{ "Outer wall",   "Inner wall",  "Overhang wall",  "Bridge",         "Internal Bridge",
                                                 "Sparse infill", "Top surface", "Bottom surface", "Internal solid infill" };
    return std::find(roles.begin(), roles.end(), role) != roles.end();
}

size_t count_role(const std::vector<Test::ToolWalkExtrusion> &walk, const std::string &role)
{
    return size_t(std::count_if(walk.begin(), walk.end(), [&role](const Test::ToolWalkExtrusion &e) { return e.role == role; }));
}

// Layers with nothing to print, below the last layer that prints.
size_t count_empty_layers(const ToolOrdering &ordering)
{
    size_t empty = 0, pending = 0;
    for (const LayerTools &lt : ordering)
        if (lt.extruders.empty())
            ++ pending;
        else {
            empty += pending;
            pending = 0;
        }
    return empty;
}

// A tower layer is never printed further above the one below than a nozzle can lay, unless no layer prints between them.
std::string tower_jumps(const ToolOrdering &ordering, double limit)
{
    std::string       out;
    const LayerTools *last    = nullptr;
    bool              between = false;
    for (const LayerTools &lt : ordering) {
        if (lt.extruders.empty())
            continue;
        if (lt.has_wipe_tower) {
            if (last != nullptr && between && lt.print_z - last->print_z > limit)
                out += "tower from Z " + std::to_string(last->print_z) + " to " + std::to_string(lt.print_z) + "\n";
            last    = &lt;
            between = false;
        } else
            between = true;
    }
    return out;
}

} // namespace

TEST_CASE("Every feature prints with its own filament above a layer that prints nothing", "[ToolOrdering][WipeTower][ToolWalk][slow]")
{
    for (const Machine &m : MACHINES)
        for (const bool tower : { true, false }) {
            DYNAMIC_SECTION(m.name << (tower ? ", prime tower" : ", no prime tower")) {
                const DynamicPrintConfig cfg = machine_config(m, tower);
                Model                    model;
                Print                    print;
                print.is_BBL_printer() = std::string(m.vendor) == "BBL";
                add_object(model, "slabs", floating_slabs(), Vec2d(200., 70.), 1);
                print.apply(model, cfg);
                REQUIRE(print.validate().string == "");
                const std::string gcode = Test::gcode(print);

                REQUIRE(count_empty_layers(print.tool_ordering()) > 0);
                CHECK(print.has_wipe_tower() == tower);

                const std::vector<Test::ToolWalkExtrusion> walk = Test::walk_tools(gcode, 4);
                CHECK(count_role(walk, "Outer wall") > 0);
                CHECK(count_role(walk, "Support") > 0);
                CHECK(count_role(walk, "Support interface") > 0);
                CHECK(Test::wrong_tool_report(walk, [](const Test::ToolWalkExtrusion &e) {
                          return is_object_role(e.role) ? 0 : e.role == "Support" ? 3 : e.role == "Support interface" ? 2 : -1;
                      }) == "");

                if (tower) {
                    CHECK(count_role(walk, "Prime tower") > 0);
                    const std::vector<double> &nozzles = cfg.option<ConfigOptionFloats>("nozzle_diameter")->values;
                    CHECK(tower_jumps(print.tool_ordering(), 0.8 * *std::max_element(nozzles.begin(), nozzles.end())) == "");
                }
            }
        }
}

// The two projects the fault was reported with: a small object beside a mushroom on tree support, on a U1 with four nozzle
// sizes. The first printed the mushroom's head with the support interface's filament, the second failed to slice.
TEST_CASE("A mushroom on tree support keeps its filament with four nozzle sizes", "[ToolOrdering][WipeTower][ToolWalk][slow]")
{
    const Machine   u1{ "U1", "Snapmaker", "Snapmaker U1 (0.6 nozzle)", "0.30mm Standard @Snapmaker U1 (0.6 nozzle)",
                        "Generic PLA @U1 0.6 nozzle", "0.2,0.4,0.6,0.8", "type2", "0" };
    const bool      default_w = GENERATE(false, true);
    CAPTURE(default_w);
    DynamicPrintConfig cfg = machine_config(u1, true);
    cfg.set_deserialize_strict({
        { "support_type", "tree(auto)" },
        { "tree_support_tip_diameter", "1.2" },
        { "wall_generator", "arachne" },
        { "layer_height", "0.12" },
        { "initial_layer_print_height", "0.14" },
    });
    // Widths made for the finest nozzle, as the reported project had them.
    if (! default_w)
        cfg.set_deserialize_strict({
            { "line_width_nozzle_diameter", "0.2" },
            { "line_width", "0.22" },
            { "initial_layer_line_width", "0.25" },
            { "outer_wall_line_width", "0.22" },
            { "inner_wall_line_width", "0.22" },
            { "top_surface_line_width", "0.22" },
            { "internal_solid_infill_line_width", "0.22" },
            { "sparse_infill_line_width", "0.22" },
            { "support_line_width", "0.22" },
            { "support_top_z_distance", "0.1" },
        });

    TriangleMesh mushroom = make_cylinder(3., 6., 2. * PI / 64.);
    TriangleMesh head     = make_cylinder(7., 1.5, 2. * PI / 64.);
    head.translate(0.f, 0.f, 6.f);
    mushroom.merge(head);

    Model model;
    Print print;
    add_object(model, "block", make_cube(15., 10., 4.), Vec2d(119.8, 115.), 1);
    add_object(model, "mushroom", std::move(mushroom), Vec2d(170.6, 155.6), 4);
    print.apply(model, cfg);
    REQUIRE(print.validate().string == "");
    const std::string gcode = Test::gcode(print);

    REQUIRE(count_empty_layers(print.tool_ordering()) > 0);
    const std::vector<Test::ToolWalkExtrusion> walk = Test::walk_tools(gcode, 4);
    CHECK(count_role(walk, "Support interface") > 0);
    CHECK(Test::wrong_tool_report(walk, [](const Test::ToolWalkExtrusion &e) {
              if (e.role == "Support")
                  return 3;
              if (e.role == "Support interface")
                  return 2;
              // Top and bottom surfaces have filament settings of their own.
              if (e.role == "Outer wall" || e.role == "Inner wall" || e.role == "Overhang wall")
                  return e.x < 145. ? 0 : 3;
              return -1;
          }) == "");
}

TEST_CASE("A tower layer planned with the filament already loaded is told from one that changes to it", "[WipeTower][ToolWalk]")
{
    auto result = [](int from, int to) {
        WipeTower::ToolChangeResult tcr;
        tcr.initial_tool = from;
        tcr.new_tool     = to;
        return tcr;
    };
    // Finishes the layer with filament 3 "already loaded": a change to it has no place in that G-code.
    CHECK(wipe_tower_layer_drops_change({ result(3, 3) }, 3));
    CHECK(wipe_tower_layer_drops_change({ result(3, 3), result(3, 1) }, 3));
    CHECK_FALSE(wipe_tower_layer_drops_change({ result(2, 3) }, 3));
    CHECK_FALSE(wipe_tower_layer_drops_change({ result(3, 3), result(3, 1), result(1, 3) }, 3));
    // Not planned at all: the export stops with its own message.
    CHECK_FALSE(wipe_tower_layer_drops_change({ result(2, 1) }, 3));
    CHECK_FALSE(wipe_tower_layer_drops_change({}, 3));
}
