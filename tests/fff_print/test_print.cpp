#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/MixedFilamentCliGates.hpp"
#include "libslic3r/MemoryMode.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

SCENARIO("PrintObject: Perimeter generation", "[PrintObject]") {
    GIVEN("20mm cube and default config") {
        WHEN("make_perimeters() is called")  {
            Slic3r::Print print;
            // Pin the Slic3r-era geometry this scenario was written against:
            // 0.5 + 65*0.3 = 20mm -> 66 layers, and 3 classic perimeter loops.
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
                { "sparse_infill_density",               0 },
                { "nozzle_diameter",            0.6 },
                { "layer_height",               0.3 },
                { "initial_layer_print_height", 0.5 },
                { "wall_loops",                 3 }
            });
			const PrintObject &object = *print.objects().front();
			THEN("67 layers exist in the model") {
                REQUIRE(object.layers().size() == 66);
            }
            THEN("Every layer in region 0 has 1 island of perimeters") {
                for (const Layer *layer : object.layers())
                    REQUIRE(layer->regions().front()->perimeters.entities.size() == 1);
            }
            THEN("Every layer in region 0 has 3 paths in its perimeters list.") {
                for (const Layer *layer : object.layers())
                    REQUIRE(layer->regions().front()->perimeters.items_count() == 3);
            }
        }
    }
}

SCENARIO("Print: Skirt generation", "[Print]") {
    GIVEN("20mm cube and default config") {
        WHEN("Skirts is set to 2 loops")  {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
            	{ "skirt_height", 	1 },
        		{ "skirt_distance", 1 },
        		{ "skirt_loops", 		2 }
            });
            THEN("Skirt Extrusion collection has 2 loops in it") {
                REQUIRE(print.skirt().items_count() == 2);
                REQUIRE(print.skirt().flatten().entities.size() == 2);
            }
        }
    }
}

SCENARIO("Print: Changing number of solid surfaces does not cause all surfaces to become internal.", "[Print]") {
    GIVEN("sliced 20mm cube and config with top_solid_surfaces = 2 and bottom_solid_surfaces = 1") {
        Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();
		config.set_deserialize_strict({
			{ "top_shell_layers",		2 },
			{ "bottom_shell_layers",	1 },
			{ "layer_height",			0.25 }, // get a known number of layers
			{ "initial_layer_print_height",		0.25 }
			});
        Slic3r::Print print;
        Slic3r::Model model;
        Slic3r::Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
        // Precondition: Ensure that the model has 2 solid top layers (39, 38)
        // and one solid bottom layer (0).
		auto test_is_solid_infill = [&print](size_t obj_id, size_t layer_id) {
		    const Layer &layer = *(print.objects().at(obj_id)->get_layer((int)layer_id));
		    // iterate over all of the regions in the layer
		    for (const LayerRegion *region : layer.regions()) {
		        // for each region, iterate over the fill surfaces
		        for (const Surface &surface : region->fill_surfaces.surfaces)
		            CHECK(surface.is_solid());
		    }
		};
        print.process();
        test_is_solid_infill(0,  0); // should be solid
        test_is_solid_infill(0, 79); // should be solid
        test_is_solid_infill(0, 78); // should be solid
        WHEN("Model is re-sliced with top_solid_layers == 3") {
			config.set("top_shell_layers", 3);
			print.apply(model, config);
            print.process();
            THEN("Print object does not have 0 solid bottom layers.") {
                test_is_solid_infill(0, 0);
            }
            AND_THEN("Print object has 3 top solid layers") {
                test_is_solid_infill(0, 79);
                test_is_solid_infill(0, 78);
                test_is_solid_infill(0, 77);
            }
        }
    }
}

SCENARIO("Print: Brim generation", "[Print]") {
    GIVEN("20mm cube and default config, 1mm first layer width") {
        WHEN("Brim is set to 3mm")  {
	        Slic3r::Print print;
	        Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
	        	{ "initial_layer_line_width", 	1 },
	        	{ "brim_width", 					3 },
	        	// brim_type defaults to auto_brim in this fork, which ignores
	        	// brim_width for a shape that needs no brim (a plain cube).
	        	{ "brim_type", 					"outer_only" }
	        });
            THEN("Brim Extrusion collection has 2 loops in it") {
            // FORK BEHAVIOUR: Brim.cpp:385 quantises the requested brim_width DOWN to an
            // EVEN number of flow widths - floor(brim_width / flowWidth / 2) * flowWidth * 2 -
            // so the loop count is 2*floor(width / (2*flow)), not the upstream width/flow.
            // flow 1mm: 3mm -> 2 loops (not 3), 6mm -> 6; flow 0.5mm: 6mm -> 12 (not 14).
                size_t total_items = 0;
                for (const auto& pair : print.get_brimMap()) {
                    total_items += pair.second.items_count();
                }
                REQUIRE(total_items == 2);
            }
        }
        WHEN("Brim is set to 6mm")  {
	        Slic3r::Print print;
	        Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
	        	{ "initial_layer_line_width", 	1 },
	        	{ "brim_width", 					6 },
	        	{ "brim_type", 					"outer_only" }
	        });
            THEN("Brim Extrusion collection has 6 loops in it") {
                size_t total_items = 0;
                for (const auto& pair : print.get_brimMap()) {
                    total_items += pair.second.items_count();
                }
                REQUIRE(total_items == 6);
            }
        }
        WHEN("Brim is set to 6mm, extrusion width 0.5mm")  {
	        Slic3r::Print print;
	        Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
	        	{ "initial_layer_line_width", 	1 },
	        	{ "brim_width", 					6 },
	        	{ "brim_type", 					"outer_only" },
	        	{ "initial_layer_line_width", 	0.5 }
	        });
			print.process();
            THEN("Brim Extrusion collection has 12 loops in it") {
            // FORK BEHAVIOUR: Brim.cpp:385 quantises the requested brim_width DOWN to an
            // EVEN number of flow widths - floor(brim_width / flowWidth / 2) * flowWidth * 2 -
            // so the loop count is 2*floor(width / (2*flow)), not the upstream width/flow.
            // flow 1mm: 3mm -> 2 loops (not 3), 6mm -> 6; flow 0.5mm: 6mm -> 12 (not 14).
                size_t total_items = 0;
                for (const auto& pair : print.get_brimMap()) {
                    total_items += pair.second.items_count();
                }
                REQUIRE(total_items == 12);
            }
        }
    }
}

// Orca #15924: inner-outer-inner (IOI) wall order. After the first layer, a 3-wall island is
// supposed to print the second internal wall, then the outer wall, then the first internal wall.
// Arachne's old centreline-distance test ignored variable width, so a widened odd centre line on a
// narrow wall was not grouped with its neighbours and the outer wall printed first.
namespace {

std::vector<int> island_wall_insets(const ExtrusionEntity *island)
{
    std::vector<int> insets;
    auto take = [&](const ExtrusionEntity *entity) {
        if (entity->inset_idx >= 0)
            insets.push_back(entity->inset_idx);
    };
    if (island->is_collection()) {
        for (const ExtrusionEntity *entity : static_cast<const ExtrusionEntityCollection *>(island)->entities)
            take(entity);
    } else {
        take(island);
    }
    return insets;
}

std::string insets_to_string(const std::vector<int> &insets)
{
    std::ostringstream os;
    for (size_t i = 0; i < insets.size(); ++i) {
        if (i)
            os << ',';
        os << insets[i];
    }
    return os.str();
}

TriangleMesh thin_ring(double wall_mm, double height_mm = 1.2)
{
    // Square-section ring: a hole plus an outer contour, matching the upstream thin-ring case.
    const double inner = 8.0;
    const double outer = inner + wall_mm;
    std::vector<Vec2d> profile{{inner, 0.}, {outer, 0.}, {outer, height_mm}, {inner, height_mm}};
    return TriangleMesh(its_make_revolved(profile, 64));
}

std::vector<int> sandwich_core(const std::vector<int> &insets)
{
    std::vector<int> core;
    for (int inset : insets) {
        if (inset == 0 || inset == 1 || inset == 2)
            core.push_back(inset);
    }
    return core;
}

bool has_insets_0_1_2(const std::vector<int> &insets)
{
    bool has0 = false, has1 = false, has2 = false;
    for (int inset : insets) {
        has0 = has0 || inset == 0;
        has1 = has1 || inset == 1;
        has2 = has2 || inset == 2;
    }
    return has0 && has1 && has2;
}

int count_ioi_sandwiches(const Print &print)
{
    int sandwiches = 0;
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.layer_count() > 1);
    for (const Layer *layer : object.layers()) {
        if (layer->id() == 0)
            continue; // IOI is disabled on the first layer
        for (const LayerRegion *region : layer->regions()) {
            for (const ExtrusionEntity *island : region->perimeters.entities) {
                const std::vector<int> insets = island_wall_insets(island);
                if (!has_insets_0_1_2(insets))
                    continue;
                const std::vector<int> core = sandwich_core(insets);
                CAPTURE(layer->id(), insets_to_string(insets), insets_to_string(core));
                // Inner-outer-inner prints the second internal wall (inset 2) before the outer wall.
                REQUIRE_FALSE(core.empty());
                REQUIRE(core.front() == 2);
                ++sandwiches;
            }
        }
    }
    return sandwiches;
}

} // namespace

// ---------------------------------------------------------------------------
// OrcaSlicer #13892: built-in placeholders in custom G-code and output file names
// ---------------------------------------------------------------------------
TEST_CASE("PrintStatistics exposes initial_extruder and the extruded_*_total aliases", "[Print][Placeholders]")
{
    PrintStatistics stats;
    stats.initial_tool          = 1;
    stats.total_weight          = 12.5;
    stats.total_extruded_volume = 3400.;

    const DynamicConfig config = stats.config();
    CHECK(config.opt_int("initial_tool") == 1);
    CHECK(config.opt_int("initial_extruder") == 1);
    CHECK(config.opt_float("extruded_weight_total") == Approx(12.5));
    CHECK(config.opt_float("extruded_volume_total") == Approx(3400.));

    // Before the export finishes the file name keeps the placeholders as text, so every
    // documented name has to exist there too or naming the file throws "not a variable name".
    const DynamicConfig placeholders = PrintStatistics::placeholders();
    for (const std::string key : {"initial_extruder", "extruded_weight_total", "extruded_volume_total"})
        CHECK(placeholders.opt_string(key) == "{" + key + "}");
}

TEST_CASE("version placeholder survives Print::apply and the new aliases name an unfinished print", "[Print][Placeholders]")
{
    Model        model;
    ModelObject *obj = model.add_object();
    obj->name        = "Cube";
    obj->add_volume(make_cube(20.0, 20.0, 20.0));
    obj->add_instance();
    obj->ensure_on_bed();

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("filename_format",
                         new ConfigOptionString("{initial_extruder}_{extruded_weight_total}_{extruded_volume_total}"));
    Print print;
    print.auto_assign_extruders(obj);
    print.apply(model, config);

    // Print::apply() clears the parser config; "version" used to vanish with it.
    CHECK(print.placeholder_parser().process("{version}") == std::string(Snapmaker_VERSION));
    CHECK(print.placeholder_parser().process("[version]") == std::string(Snapmaker_VERSION));

    std::string name;
    REQUIRE_NOTHROW(name = print.output_filename());
    CHECK(name == "{initial_extruder}_{extruded_weight_total}_{extruded_volume_total}.gcode");
}

// ---------------------------------------------------------------------------
// {first_object_name} filename placeholder (OrcaSlicer #14497)
// ---------------------------------------------------------------------------
namespace {

// Add a printable 20mm cube named `name` to `model`; returns it so the caller can tweak it.
ModelObject* add_named_cube(Model& model, const std::string& name)
{
    ModelObject* obj = model.add_object();
    obj->name = name;
    obj->add_volume(make_cube(20.0, 20.0, 20.0));
    obj->add_instance();
    obj->ensure_on_bed();
    return obj;
}

// Resolve `format` to an output file name for a print of `model`. `filename_base`, when set,
// is the saved-project name passed to output_filename().
std::string resolved_output_name(Model& model, const std::string& format, const std::string& filename_base = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("filename_format", new ConfigOptionString(format));

    Print print;
    for (ModelObject* obj : model.objects)
        print.auto_assign_extruders(obj);
    print.apply(model, config);
    return print.output_filename(filename_base);
}

} // namespace

TEST_CASE("Print: {first_object_name} names the first printable object on the plate", "[Print]")
{
    Model model;

    SECTION("uses the object's name") {
        add_named_cube(model, "WidgetPart");
        CHECK(resolved_output_name(model, "{first_object_name}") == "WidgetPart.gcode");
    }

    SECTION("picks the first when several objects are printable") {
        add_named_cube(model, "FirstPart");
        add_named_cube(model, "SecondPart");
        CHECK(resolved_output_name(model, "{first_object_name}") == "FirstPart.gcode");
    }

    SECTION("skips objects outside the print volume (e.g. on another plate)") {
        // First in model order, but not on the current plate, so is_printable() is false.
        add_named_cube(model, "OtherPlatePart")->instances.front()->print_volume_state = ModelInstancePVS_Fully_Outside;
        add_named_cube(model, "OnPlatePart");
        CHECK(resolved_output_name(model, "{first_object_name}") == "OnPlatePart.gcode");
    }

    SECTION("is empty when the object has no name") {
        add_named_cube(model, "");
        CHECK(resolved_output_name(model, "part_{first_object_name}") == "part_.gcode");
    }
}

TEST_CASE("Print: {first_object_name} is not replaced by the saved-project file name", "[Print]")
{
    // Passing a saved-project file name as the filename_base must not change {first_object_name}.
    Model model;
    add_named_cube(model, "WidgetPart");
    CHECK(resolved_output_name(model, "{first_object_name}", "SavedProject") == "WidgetPart.gcode");
    // Edge: {input_filename_base} does take the project name, the two stay independent.
    CHECK(resolved_output_name(model, "{input_filename_base}_{first_object_name}", "SavedProject") == "SavedProject_WidgetPart.gcode");
}

TEST_CASE("Print: regex_replace() reshapes {first_object_name} in the file name", "[Print]")
{
    // OrcaSlicer #14650: the documented use, dropping an extension carried in the object name.
    Model model;
    add_named_cube(model, "Bracket v2.stl");
    CHECK(resolved_output_name(model, "{regex_replace(first_object_name, /\\.[^.]*$/, \"\")}") == "Bracket v2.gcode");
    CHECK(resolved_output_name(model, "{regex_replace(first_object_name, /\\s+/, \"_\")}.gcode") == "Bracket_v2.stl.gcode");
}

TEST_CASE("Inner-outer-inner wall order starts with the second internal wall on a cube", "[PrintObject][IOI]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    CAPTURE(wall_generator);

    Slic3r::Print print;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(20., 20., 1.2)}, print, {
        { "wall_generator",             wall_generator },
        { "wall_sequence",              "inner-outer-inner wall" },
        { "wall_loops",                 3 },
        { "layer_height",               0.2 },
        { "initial_layer_print_height", 0.2 },
        { "nozzle_diameter",            0.4 },
        { "line_width",                 0.4 },
        { "outer_wall_line_width",      0.4 },
        { "inner_wall_line_width",      0.4 },
        { "only_one_wall_top",          0 },
        { "sparse_infill_density",      0 },
        { "enable_support",             0 },
        { "brim_width",                 0 },
        { "detect_overhang_wall",       0 },
        { "offset_layers",              0 },
        { "precise_outer_wall",         0 },
        { "spiral_mode",                0 }
    });

    REQUIRE(count_ioi_sandwiches(print) > 0);
}

TEST_CASE("Arachne inner-outer-inner wall order holds on a narrow wall", "[PrintObject][IOI][Arachne]")
{
    // Upstream #15924 failed on a thin RING (outer contour + hole), not a solid strip. A solid
    // strip is one island; sandwich reordering still fires even when the width-aware touching
    // test misses the widened centre line. A ring has two outers, so grouping has to attach the
    // odd centre line or one side prints outer-first.
    //
    // Discriminator (old centreline test vs this PR, 0.4 mm line, 5 walls):
    //   1.6 mm  — fewer than three insets, sandwich never runs
    //   1.8 mm  — sandwich still fires without the width-aware test
    //   2.0 mm  — FAILS without the fix (first wall is inset 0), PASSES with it
    const double wall_mm = 2.0;
    Slic3r::Print print;
    Slic3r::Test::init_and_process_print({thin_ring(wall_mm)}, print, {
        { "wall_generator",             "arachne" },
        { "wall_sequence",              "inner-outer-inner wall" },
        { "wall_loops",                 5 },
        { "layer_height",               0.2 },
        { "initial_layer_print_height", 0.2 },
        { "nozzle_diameter",            0.4 },
        { "line_width",                 0.4 },
        { "outer_wall_line_width",      0.4 },
        { "inner_wall_line_width",      0.4 },
        { "only_one_wall_top",          0 },
        { "sparse_infill_density",      0 },
        { "enable_support",             0 },
        { "brim_width",                 0 },
        { "detect_overhang_wall",       0 },
        { "offset_layers",              0 },
        { "precise_outer_wall",         0 },
        { "spiral_mode",                0 }
    });

    REQUIRE(count_ioi_sandwiches(print) > 0);
}

TEST_CASE("outer_wall_filament is counted by slicing and matches the Prepare plate helper", "[Print][WipeTower]")
{
    // Prepare's plate set used to miss outer_wall_filament, so the estimate had depth 0 while
    // Print::extruders() still listed both filaments and built a real tower. Lock them together:
    // volume extruder 1 plus resolve_outer_wall_filament must equal print.extruders() as 1-based
    // project ids. A SINGLE apply (the CLI / GUI Slice-all path) must keep the tower: Print::apply
    // re-checks enable_prime_tower after regions exist.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75, 1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4, 0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00", "#0000FF", "#FFFF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionBool>("spiral_mode")->value          = false;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("purge_in_prime_tower")->value           = false;
    config.option<ConfigOptionInt>("outer_wall_filament")->value   = 2;
    config.option<ConfigOptionInt>("wall_filament")->value         = 1;
    config.option<ConfigOptionInt>("sparse_infill_filament")->value = 1;
    config.option<ConfigOptionInt>("solid_infill_filament")->value  = 1;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values       = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values       = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value    = 35.;
    config.set_key_value("printer_model", new ConfigOptionString("Snapmaker U1"));

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);

    REQUIRE(print.default_region_config().outer_wall_filament.value == 2);
    REQUIRE(print.extruders() == std::vector<unsigned int>{0, 1});
    REQUIRE(print.has_wipe_tower());
    REQUIRE(print.config().enable_prime_tower.value);

    std::vector<int> prepare_ids;
    append_object_plate_filament_ids(*model.objects.front(), config, prepare_ids);
    std::sort(prepare_ids.begin(), prepare_ids.end());
    prepare_ids.erase(std::unique(prepare_ids.begin(), prepare_ids.end()), prepare_ids.end());
    prepare_ids.erase(std::remove(prepare_ids.begin(), prepare_ids.end(), 0), prepare_ids.end());

    std::vector<int> slice_ids;
    for (unsigned int e : print.extruders())
        slice_ids.push_back(int(e) + 1);
    REQUIRE(prepare_ids == slice_ids);

    const std::string gcode = Test::gcode(print);
    REQUIRE(gcode.find("WIPE_TOWER_START") != std::string::npos);
    REQUIRE(gcode.find("CP TOOLCHANGE") != std::string::npos);
}

TEST_CASE("a single-filament plate still has no wipe tower after one apply", "[Print][WipeTower]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(1);
    config.set_num_filaments(1);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionInt>("outer_wall_filament")->value   = 1;

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.extruders().size() == 1);
    REQUIRE_FALSE(print.config().enable_prime_tower.value);
}

TEST_CASE("Precise Seam helper does not turn the prime tower on", "[Print][PreciseSeam]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75, 1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4, 0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00", "#0000FF", "#FFFF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("purge_in_prime_tower")->value           = false;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value   = 35.;
    config.set_key_value("printer_model", new ConfigOptionString("Snapmaker U1"));

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelVolume *helper = model.objects.front()->add_volume(make_cube(2., 2., 2.));
    helper->set_type(ModelVolumeType::PRECISE_SEAM_LEFT);
    helper->config.set("extruder", 3);
    helper->config.set("wall_filament", 4);
    print.apply(model, config);

    REQUIRE(helper->is_precise_seam());
    CHECK_FALSE(volume_contributes_feature_filaments(*helper));

    std::vector<int> plate_ids;
    append_object_plate_filament_ids(*model.objects.front(), config, plate_ids);
    std::sort(plate_ids.begin(), plate_ids.end());
    plate_ids.erase(std::unique(plate_ids.begin(), plate_ids.end()), plate_ids.end());
    CHECK(std::find(plate_ids.begin(), plate_ids.end(), 3) == plate_ids.end());
    CHECK(std::find(plate_ids.begin(), plate_ids.end(), 4) == plate_ids.end());
    REQUIRE(print.extruders().size() == 1);
    REQUIRE_FALSE(print.has_wipe_tower());
    REQUIRE_FALSE(print.config().enable_prime_tower.value);
}

TEST_CASE("BBL two-volume filament slice still has a tower after one apply", "[Print][WipeTower][BBLIdentity]")
{
    // Volume extruders are visible as soon as objects exist, so a single apply of a 2-volume
    // BBL plate must match main: the post-region normalize is a no-op when used_filaments>1.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionBool>("spiral_mode")->value          = false;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value   = 35.;
    config.set_deserialize_strict({{"brim_type", "no_brim"}, {"skirt_loops", "0"}, {"wipe_tower_wall_type", "rectangle"}});

    Print print;
    Model model;
    ModelObject *first = model.add_object();
    first->name        = "cube-a.stl";
    first->add_volume(mesh(TestMesh::cube_20x20x20));
    first->add_instance()->set_offset(Vec3d(80., 40., 0.));
    first->ensure_on_bed();
    ModelObject *second = model.add_object();
    second->name        = "cube-b.stl";
    second->add_volume(mesh(TestMesh::cube_20x20x20));
    second->add_instance()->set_offset(Vec3d(120., 40., 0.));
    second->ensure_on_bed();
    second->volumes.front()->config.set("extruder", 2);

    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.set_status_silent();

    REQUIRE(print.extruders() == std::vector<unsigned int>{0, 1});
    REQUIRE(print.has_wipe_tower());
    REQUIRE(print.config().enable_prime_tower.value);

    const std::string gcode = Test::gcode(print);
    REQUIRE(gcode.find("CP TOOLCHANGE") != std::string::npos);
    if (const char *path = std::getenv("BBL_GCODE_OUT")) {
        std::ofstream out(path, std::ios::binary);
        out << gcode;
    }
}

TEST_CASE("turning the tower on clears independent_support_layer_height before slicing params", "[Print][WipeTower]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75, 1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4, 0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00", "#0000FF", "#FFFF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = true;
    config.option<ConfigOptionBool>("independent_support_layer_height")->value = true;
    config.option<ConfigOptionBool>("spiral_mode")->value          = false;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("purge_in_prime_tower")->value           = false;
    config.option<ConfigOptionInt>("outer_wall_filament")->value   = 2;
    config.option<ConfigOptionInt>("wall_filament")->value         = 1;
    config.option<ConfigOptionFloat>("layer_height")->value        = 0.2;
    config.option<ConfigOptionFloat>("support_top_z_distance")->value = 0.15;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values       = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values       = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value    = 35.;
    config.set_key_value("printer_model", new ConfigOptionString("Snapmaker U1"));

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);

    REQUIRE(print.has_wipe_tower());
    REQUIRE(print.config().enable_prime_tower.value);
    REQUIRE_FALSE(print.config().independent_support_layer_height.value);
    const SlicingParameters &sp = print.objects().front()->slicing_parameters();
    REQUIRE(sp.valid);
    // islh true would leave the 0.15 mm gap; clearing it rounds to layer_height 0.2.
    REQUIRE(sp.gap_support_object == Approx(0.2));

    const std::string gcode = Test::gcode(print);
    REQUIRE(gcode.find("WIPE_TOWER_START") != std::string::npos);
}

TEST_CASE("BBL AMS slot 3 single object is filament 3 only", "[Print][WipeTower][BBLIdentity]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75, 1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4, 0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00", "#0000FF", "#FFFF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionBool>("spiral_mode")->value          = false;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value   = 35.;
    config.set_deserialize_strict({{"brim_type", "no_brim"}, {"skirt_loops", "0"}, {"wipe_tower_wall_type", "rectangle"}});

    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "cube-ams3.stl";
    object->add_volume(mesh(TestMesh::cube_20x20x20));
    object->add_instance()->set_offset(Vec3d(80., 40., 0.));
    object->ensure_on_bed();
    object->config.set("extruder", 3);

    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.set_status_silent();

    std::vector<int> plate_ids;
    append_object_plate_filament_ids(*model.objects.front(), config, plate_ids);
    std::sort(plate_ids.begin(), plate_ids.end());
    plate_ids.erase(std::unique(plate_ids.begin(), plate_ids.end()), plate_ids.end());
    plate_ids.erase(std::remove(plate_ids.begin(), plate_ids.end(), 0), plate_ids.end());
    REQUIRE(plate_ids == std::vector<int>{3});
    REQUIRE(print.extruders() == std::vector<unsigned int>{2});
    REQUIRE_FALSE(print.has_wipe_tower());

    const std::string gcode = Test::gcode(print);
    if (const char *path = std::getenv("BBL_GCODE_SLOT3_OUT")) {
        std::ofstream out(path, std::ios::binary);
        out << gcode;
    }
}

namespace {

std::string mixed_ab_definition()
{
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, {"#FF0000", "#00FF00"});
    mgr.mixed_filaments().front().manual_pattern = MixedFilamentManager::normalize_manual_pattern("12");
    return mgr.serialize_custom_entries();
}

unsigned int mixed_ab_virtual_id()
{
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, {"#FF0000", "#00FF00"});
    return mgr.filament_id_from_mixed_index(0, 2);
}

DynamicPrintConfig two_filament_config(bool by_object, bool mixed_walls)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        {"nozzle_diameter",            "0.4,0.4"},
        {"filament_diameter",          "1.75,1.75"},
        {"enable_prime_tower",         "0"},
        {"enable_support",             "0"},
        {"sparse_infill_density",      "0"},
        {"layer_height",               "0.3"},
        {"initial_layer_print_height", "0.3"},
        {"skirt_loops",                "0"},
        {"brim_type",                  "no_brim"},
        {"print_sequence",             by_object ? "by object" : "by layer"},
        {"wall_loops",                 "2"},
        {"gcode_comments",             "1"},
        {"single_extruder_multi_material", "1"},
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#FF0000", "#00FF00"};
    if (mixed_walls) {
        const unsigned int virtual_id = mixed_ab_virtual_id();
        config.set_deserialize_strict({
            {"wall_filament",          std::to_string(virtual_id)},
            {"sparse_infill_filament", std::to_string(virtual_id)},
            {"solid_infill_filament",  std::to_string(virtual_id)},
        });
        config.set("mixed_filament_definitions", mixed_ab_definition());
    } else {
        config.set_deserialize_strict({
            {"wall_filament",          "1"},
            {"sparse_infill_filament", "1"},
            {"solid_infill_filament",  "1"},
        });
    }
    return config;
}

std::string mixed_ac_pattern13_definition()
{
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, {"#FF0000", "#00FF00", "#0000FF"});
    mgr.mixed_filaments().front().manual_pattern = MixedFilamentManager::normalize_manual_pattern("13");
    return mgr.serialize_custom_entries();
}

unsigned int mixed_ac_virtual_id()
{
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, {"#FF0000", "#00FF00", "#0000FF"});
    return mgr.filament_id_from_mixed_index(0, 3);
}

DynamicPrintConfig three_filament_config(bool by_object)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.set_deserialize_strict({
        {"nozzle_diameter",            "0.4,0.4,0.4"},
        {"filament_diameter",          "1.75,1.75,1.75"},
        {"enable_prime_tower",         "0"},
        {"enable_support",             "0"},
        {"sparse_infill_density",      "0"},
        {"layer_height",               "0.3"},
        {"initial_layer_print_height", "0.3"},
        {"skirt_loops",                "0"},
        {"brim_type",                  "no_brim"},
        {"print_sequence",             by_object ? "by object" : "by layer"},
        {"wall_loops",                 "2"},
        {"gcode_comments",             "1"},
        {"single_extruder_multi_material", "1"},
        {"wall_filament",              "1"},
        {"sparse_infill_filament",     "1"},
        {"solid_infill_filament",      "1"},
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#FF0000", "#00FF00", "#0000FF"};
    config.set("mixed_filament_definitions", mixed_ac_pattern13_definition());
    return config;
}

std::string export_print_gcode(Print &print)
{
    print.set_status_silent();
    print.process();
    const boost::filesystem::path out = scratch_path(".gcode");
    print.export_gcode(out.string(), nullptr, nullptr);
    boost::nowide::ifstream in(out.string());
    std::string             gcode((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    boost::nowide::remove(out.string().c_str());
    return gcode;
}

// Strip the lines that legitimately differ across runs (generation timestamp and M73
// estimates) so two exports of the same job can be compared byte-for-byte.
std::string strip_gcode_timestamps(const std::string &gcode)
{
    std::string out;
    out.reserve(gcode.size());
    size_t pos = 0;
    while (pos < gcode.size()) {
        const size_t eol  = gcode.find('\n', pos);
        const size_t end  = eol == std::string::npos ? gcode.size() : eol + 1;
        const std::string line = gcode.substr(pos, end - pos);
        const bool volatile_line =
            line.find("; generated by") != std::string::npos ||
            line.find("M73") != std::string::npos ||
            line.find("estimated") != std::string::npos ||
            line.find("total estimated time") != std::string::npos;
        if (!volatile_line)
            out += line;
        pos = end;
    }
    return out;
}

// Non-BBL export appends the full config after this marker (GCode.cpp), so two
// slices that only differ in unused keys will still mismatch if the block is kept.
std::string gcode_before_config_block(const std::string &gcode)
{
    const std::string stripped = strip_gcode_timestamps(gcode);
    const size_t      pos      = stripped.find("; CONFIG_BLOCK_START");
    return pos == std::string::npos ? stripped : stripped.substr(0, pos);
}

size_t count_toolchange(const std::string &gcode, unsigned int extruder_id)
{
    const std::string needle = "T" + std::to_string(extruder_id);
    size_t            count  = 0;
    size_t            pos    = 0;
    while (pos < gcode.size()) {
        const size_t eol  = gcode.find('\n', pos);
        const size_t end  = eol == std::string::npos ? gcode.size() : eol;
        std::string  line = gcode.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // "T<n>" or "T<n> ; change extruder" — comments are optional when gcode_comments is off.
        if (line.compare(0, needle.size(), needle) == 0 &&
            (line.size() == needle.size() || line[needle.size()] == ' ' || line[needle.size()] == ';'))
            ++count;
        pos = end == gcode.size() ? gcode.size() : end + 1;
    }
    return count;
}

struct AutoGenerateGuard
{
    AutoGenerateGuard() : previous(MixedFilamentManager::auto_generate_enabled())
    {
        MixedFilamentManager::set_auto_generate_enabled(true);
    }
    ~AutoGenerateGuard() { MixedFilamentManager::set_auto_generate_enabled(previous); }
    bool previous;
};

struct SupportExtrusionHit
{
    double   z    = 0.;
    unsigned tool = 0;
};

std::vector<SupportExtrusionHit> parse_support_extrusions(const std::string &gcode)
{
    std::vector<SupportExtrusionHit> hits;
    double                           z    = 0.;
    unsigned                         tool = 0;
    size_t                           pos  = 0;
    while (pos < gcode.size()) {
        const size_t      eol  = gcode.find('\n', pos);
        const size_t      end  = eol == std::string::npos ? gcode.size() : eol;
        std::string       line = gcode.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if ((line.compare(0, 2, "G0") == 0 || line.compare(0, 2, "G1") == 0) &&
            (line.size() == 2 || line[2] == ' ' || line[2] == 'X' || line[2] == 'Y' || line[2] == 'Z' || line[2] == 'F' ||
             line[2] == 'E')) {
            const size_t zpos = line.find('Z');
            if (zpos != std::string::npos && zpos + 1 < line.size()) {
                char *endptr = nullptr;
                const double parsed = std::strtod(line.c_str() + zpos + 1, &endptr);
                if (endptr != line.c_str() + zpos + 1)
                    z = parsed;
            }
        }
        if (!line.empty() && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = unsigned(std::strtoul(line.c_str() + 1, nullptr, 10));
        }
        if (line.find("support material") != std::string::npos)
            hits.push_back({z, tool});
        pos = end == gcode.size() ? gcode.size() : end + 1;
    }
    return hits;
}

bool support_hit_at_z(const std::vector<SupportExtrusionHit> &hits, double print_z, unsigned expected_tool)
{
    for (const SupportExtrusionHit &hit : hits) {
        if (std::abs(hit.z - print_z) < 0.05 && hit.tool == expected_tool)
            return true;
    }
    return false;
}

std::vector<SupportExtrusionHit> parse_wall_infill_extrusions(const std::string &gcode)
{
    std::vector<SupportExtrusionHit> hits;
    double                           z    = 0.;
    unsigned                         tool = 0;
    size_t                           pos  = 0;
    while (pos < gcode.size()) {
        const size_t      eol  = gcode.find('\n', pos);
        const size_t      end  = eol == std::string::npos ? gcode.size() : eol;
        std::string       line = gcode.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if ((line.compare(0, 2, "G0") == 0 || line.compare(0, 2, "G1") == 0) &&
            (line.size() == 2 || line[2] == ' ' || line[2] == 'X' || line[2] == 'Y' || line[2] == 'Z' || line[2] == 'F' ||
             line[2] == 'E')) {
            const size_t zpos = line.find('Z');
            if (zpos != std::string::npos && zpos + 1 < line.size()) {
                char *endptr = nullptr;
                const double parsed = std::strtod(line.c_str() + zpos + 1, &endptr);
                if (endptr != line.c_str() + zpos + 1)
                    z = parsed;
            }
        }
        if (!line.empty() && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = unsigned(std::strtoul(line.c_str() + 1, nullptr, 10));
        }
        const size_t comment = line.find(';');
        if (comment != std::string::npos && line.compare(0, 2, "G1") == 0 && line.find('E') < comment) {
            const std::string desc = line.substr(comment);
            const bool wall_or_infill =
                (desc.find("perimeter") != std::string::npos || desc.find("infill") != std::string::npos) &&
                desc.find("width") == std::string::npos && desc.find("move to") == std::string::npos;
            if (wall_or_infill)
                hits.push_back({z, tool});
        }
        pos = end == gcode.size() ? gcode.size() : end + 1;
    }
    return hits;
}

bool wall_infill_hit_at_z_on_scheduled(const std::vector<SupportExtrusionHit> &hits,
                                       double                                  print_z,
                                       const LayerTools                       &lt)
{
    bool saw = false;
    for (const SupportExtrusionHit &hit : hits) {
        if (std::abs(hit.z - print_z) > 0.05)
            continue;
        saw = true;
        if (!lt.has_extruder(hit.tool))
            return false;
    }
    return saw;
}

} // namespace

// S1: ByObject + mixed virtual wall_filament used to SIGSEGV in GCode::needs_retraction
// (writer().extruder() dangling because Print::extruders() clamped the virtual id to 0, so
// GCodeWriter never registered the mixed component-B physical extruder).
TEST_CASE("ByObject mixed virtual wall filament exports with physical toolchanges", "[Print][MixedFilament][GCode]")
{
    REQUIRE(mixed_ab_virtual_id() == 3);

    const bool by_object = GENERATE(true, false);
    DYNAMIC_SECTION((by_object ? "by object" : "by layer"))
    {
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, two_filament_config(by_object, true));
        REQUIRE(print.mixed_filament_manager().is_mixed(3, 2));

        // Export first: on main this SIGSEGVs in GCode::needs_retraction before any
        // post-export check can run. Print::extruders() is asserted afterwards.
        std::string gcode;
        REQUIRE_NOTHROW(gcode = export_print_gcode(print));
        REQUIRE_FALSE(gcode.empty());

        const std::vector<unsigned int> used = print.extruders();
        REQUIRE(std::find(used.begin(), used.end(), 0u) != used.end());
        REQUIRE(std::find(used.begin(), used.end(), 1u) != used.end());
        if (const char *dir = std::getenv("DUMP_GCODE_DIR")) {
            boost::nowide::ofstream dump(std::string(dir) + (by_object ? "/mixed_byobject.gcode" : "/mixed_bylayer.gcode"));
            dump << strip_gcode_timestamps(gcode);
        }
        const size_t t0 = count_toolchange(gcode, 0);
        const size_t t1 = count_toolchange(gcode, 1);
        INFO("T0=" << t0 << " T1=" << t1);
        REQUIRE(t0 + t1 >= 2);
        REQUIRE(t0 >= 1);
        REQUIRE(t1 >= 1);
    }
}

TEST_CASE("Non-mixed two-filament G-code is unchanged by mixed-id expansion", "[Print][GCode]")
{
    const bool by_object = GENERATE(true, false);
    DYNAMIC_SECTION((by_object ? "by object" : "by layer"))
    {
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, two_filament_config(by_object, false));
        const std::vector<unsigned int> used = print.extruders();
        REQUIRE(used == std::vector<unsigned int>{0});

        std::string gcode;
        REQUIRE_NOTHROW(gcode = export_print_gcode(print));
        REQUIRE_FALSE(gcode.empty());
        REQUIRE(count_toolchange(gcode, 0) >= 1);
        REQUIRE(count_toolchange(gcode, 1) == 0);
        REQUIRE(count_toolchange(gcode, 2) == 0);
        REQUIRE_FALSE(strip_gcode_timestamps(gcode).empty());
        if (const char *dir = std::getenv("DUMP_GCODE_DIR")) {
            boost::nowide::ofstream dump(std::string(dir) + (by_object ? "/nonmixed_byobject.gcode" : "/nonmixed_bylayer.gcode"));
            dump << strip_gcode_timestamps(gcode);
        }
    }
}

// OrcaSlicer #13895: without a wipe tower, total_toolchanges (custom G-code and the
// "; total filament change" statistics line) came from WipeTowerData::number_of_toolchanges,
// which stays -1 there, so it always read 0. It now falls back to the tool ordering.
TEST_CASE("total_toolchanges counts tool changes without a wipe tower", "[Print][GCode][Placeholders]")
{
    // Integer after the first occurrence of `prefix`, or -1 when the prefix is missing.
    auto int_after = [](const std::string &gcode, const std::string &prefix) {
        const size_t pos = gcode.find(prefix);
        return pos == std::string::npos ? -1 : std::atoi(gcode.c_str() + pos + prefix.size());
    };
    // Tool changes in the G-code body: every "T<n>" command that selects a different tool than the last one.
    auto body_toolchanges = [](const std::string &gcode) {
        int    changes = 0;
        int    last    = -1;
        size_t pos     = 0;
        while (pos < gcode.size()) {
            const size_t eol  = gcode.find('\n', pos);
            const size_t end  = eol == std::string::npos ? gcode.size() : eol;
            std::string  line = gcode.substr(pos, end - pos);
            if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
                const int tool = std::atoi(line.c_str() + 1);
                if (last >= 0 && tool != last)
                    ++changes;
                last = tool;
            }
            pos = end == gcode.size() ? gcode.size() : end + 1;
        }
        return changes;
    };

    SECTION("two filaments, no tower: walls on 1, infill on 2") {
        DynamicPrintConfig config = two_filament_config(false, false);
        config.set_deserialize_strict({
            {"sparse_infill_density",  "20%"},
            {"sparse_infill_filament", "2"},
            {"solid_infill_filament",  "2"},
            // Skins on the infill filament, as before the surface filaments followed the walls.
            {"top_surface_filament",  "2"},
            {"bottom_surface_filament",  "2"},
            {"machine_start_gcode",    "; TT=[total_toolchanges] TT2={total_toolchanges}\n"},
        });
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        REQUIRE(print.extruders() == std::vector<unsigned int>{0, 1});
        REQUIRE_FALSE(print.has_wipe_tower());

        std::string gcode;
        REQUIRE_NOTHROW(gcode = export_print_gcode(print));
        const int from_start_gcode = int_after(gcode, "; TT=");
        CHECK(from_start_gcode > 0);
        CHECK(int_after(gcode, " TT2=") == from_start_gcode);
        // The statistics line is written for non-BBL printers once the count is non-zero.
        CHECK(int_after(gcode, "; total filament change = ") == from_start_gcode);
        // Each layer prints both filaments, so the count tracks the tool changes actually emitted.
        CHECK(from_start_gcode == body_toolchanges(gcode));
    }

    SECTION("one filament used: still 0 and no statistics line") {
        DynamicPrintConfig config = two_filament_config(false, false);
        config.set_deserialize_strict({{"machine_start_gcode", "; TT=[total_toolchanges]\n"}});
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        REQUIRE(print.extruders() == std::vector<unsigned int>{0});

        std::string gcode;
        REQUIRE_NOTHROW(gcode = export_print_gcode(print));
        CHECK(int_after(gcode, "; TT=") == 0);
        CHECK(gcode.find("; total filament change") == std::string::npos);
    }
}

// Pattern "13" names physical 1 and 3. Expanding those tokens in Print::extruders(), or
// unioning the later object's ToolOrdering, is each enough to register T0 and T2. Component B
// (filament 2) is unused and must stay out of Print::extruders() — over-including it would
// trip temp-compat / CLI hard-block / bed-max / tower validation.
TEST_CASE("ByObject later object mixed pattern 13 exports T0 and T2", "[Print][MixedFilament][GCode]")
{
    REQUIRE(mixed_ac_virtual_id() == 4);

    Print print;
    Model model;
    DynamicPrintConfig config = three_filament_config(true);
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    REQUIRE(print.mixed_filament_manager().is_mixed(4, 3));

    model.objects[1]->volumes[0]->config.set_key_value("wall_filament", new ConfigOptionInt(4));
    model.objects[1]->volumes[0]->config.set_key_value("sparse_infill_filament", new ConfigOptionInt(4));
    model.objects[1]->volumes[0]->config.set_key_value("solid_infill_filament", new ConfigOptionInt(4));
    print.apply(model, config);
    print.validate();

    const std::vector<unsigned int> used = print.extruders();
    REQUIRE(std::find(used.begin(), used.end(), 0u) != used.end());
    REQUIRE(std::find(used.begin(), used.end(), 2u) != used.end());
    REQUIRE(std::find(used.begin(), used.end(), 1u) == used.end());

    std::string gcode;
    REQUIRE_NOTHROW(gcode = export_print_gcode(print));
    REQUIRE_FALSE(gcode.empty());
    INFO("T0=" << count_toolchange(gcode, 0) << " T2=" << count_toolchange(gcode, 2));
    REQUIRE(count_toolchange(gcode, 0) >= 1);
    REQUIRE(count_toolchange(gcode, 2) >= 1);
    REQUIRE(count_toolchange(gcode, 1) == 0);
}

TEST_CASE("ByObject mixed support filament exports with physical toolchanges", "[Print][MixedFilament][GCode]")
{
    DynamicPrintConfig config = two_filament_config(true, true);
    config.set_deserialize_strict({
        {"wall_filament",                 "1"},
        {"sparse_infill_filament",        "1"},
        {"solid_infill_filament",         "1"},
        {"enable_support",                "1"},
        {"support_type",                  "normal(auto)"},
        {"support_filament",               "3"},
        {"support_interface_filament",     "3"},
        {"support_on_build_plate_only",    "0"},
    });

    Print print;
    Model model;
    init_print({TestMesh::overhang}, print, model, config);
    REQUIRE(print.mixed_filament_manager().is_mixed(3, 2));

    const std::vector<unsigned int> used = print.extruders();
    REQUIRE(std::find(used.begin(), used.end(), 0u) != used.end());
    REQUIRE(std::find(used.begin(), used.end(), 1u) != used.end());

    std::string gcode;
    REQUIRE_NOTHROW(gcode = export_print_gcode(print));
    REQUIRE_FALSE(gcode.empty());
    INFO("T0=" << count_toolchange(gcode, 0) << " T1=" << count_toolchange(gcode, 1));
    REQUIRE(count_toolchange(gcode, 0) >= 1);
    REQUIRE(count_toolchange(gcode, 1) >= 1);
}

TEST_CASE("Auto mixed support with A/B layer heights matches ToolOrdering", "[Print][MixedFilament][GCode]")
{
    AutoGenerateGuard auto_mixed;
    const bool        by_object = GENERATE(true, false);
    DYNAMIC_SECTION((by_object ? "by object" : "by layer"))
    {
        DynamicPrintConfig config = two_filament_config(by_object, false);
        config.set_deserialize_strict({
            {"enable_support",             "1"},
            {"support_type",               "normal(auto)"},
            {"support_filament",           "3"},
            {"support_interface_filament", "3"},
            {"support_on_build_plate_only","0"},
            {"mixed_color_layer_height_a", "0.3"},
            {"mixed_color_layer_height_b", "0.6"},
        });

        Print print;
        Model model;
        init_print({TestMesh::overhang}, print, model, config);
        REQUIRE(print.mixed_filament_manager().is_mixed(3, 2));
        REQUIRE_FALSE(print.mixed_filament_manager().mixed_filaments().front().custom);

        std::string gcode;
        REQUIRE_NOTHROW(gcode = export_print_gcode(print));
        REQUIRE_FALSE(gcode.empty());
        const std::vector<SupportExtrusionHit> hits = parse_support_extrusions(gcode);

        const PrintObject &object = *print.objects().front();
        REQUIRE_FALSE(object.support_layers().empty());
        ToolOrdering ordering = by_object ? ToolOrdering(object, (unsigned int) -1) : print.tool_ordering();

        bool saw_height_cycle_disagreement = false;
        size_t filled_support_layers       = 0;
        for (const SupportLayer *sl : object.support_layers()) {
            if (sl == nullptr || sl->support_fills.entities.empty())
                continue;
            ++filled_support_layers;
            const LayerTools  &lt     = ordering.tools_for_layer(sl->print_z);
            const unsigned int via_to = lt.resolve_mixed_1based_at(3, float(sl->print_z), float(sl->height), &object);
            REQUIRE(via_to >= 1);
            REQUIRE(lt.has_extruder(via_to - 1));

            unsigned int via_direct = 3;
            if (lt.mixed_mgr != nullptr)
                via_direct = lt.mixed_mgr->resolve(3, lt.num_physical, lt.layer_index, float(sl->print_z), float(sl->height), false, &object);
            if (via_direct != via_to)
                saw_height_cycle_disagreement = true;

            INFO("print_z=" << sl->print_z << " scheduled_tool=" << (via_to - 1) << " direct=" << (via_direct >= 1 ? via_direct - 1 : -1)
                            << " hits=" << hits.size());
            REQUIRE(support_hit_at_z(hits, sl->print_z, via_to - 1));
        }
        REQUIRE(filled_support_layers >= 1);
        REQUIRE(saw_height_cycle_disagreement);
    }
}

TEST_CASE("Non-mixed multi-object ByObject G-code dump", "[Print][GCode]")
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, two_filament_config(true, false));
    REQUIRE(print.extruders() == std::vector<unsigned int>{0});

    std::string gcode;
    REQUIRE_NOTHROW(gcode = export_print_gcode(print));
    REQUIRE_FALSE(gcode.empty());
    REQUIRE(count_toolchange(gcode, 0) >= 1);
    REQUIRE(count_toolchange(gcode, 1) == 0);
    if (const char *dir = std::getenv("DUMP_GCODE_DIR")) {
        boost::nowide::ofstream dump(std::string(dir) + "/nonmixed_byobject_multi.gcode");
        dump << strip_gcode_timestamps(gcode);
    }
}

// Print by object builds a prime tower only for a plate with one copy on it (Bambu 93b1a335d2; the plater
// and the CLI's tower placement count copies). Print::apply counted PrintObjects, and several copies of one
// object are one PrintObject: the tower stayed on, and the G-code, which prints by object only without a
// tower, printed the copies layer by layer with a tower the plater did not show.
TEST_CASE("Print by object with two copies of one object prints the copies one after the other", "[Print][GCode][ByObject]")
{
    const int copies = GENERATE(1, 2);
    DYNAMIC_SECTION(copies << " copies")
    {
        DynamicPrintConfig config = two_filament_config(true, false);
        config.set_deserialize_strict({
            {"enable_prime_tower",     "1"},
            {"wall_filament",          "2"},
            {"gcode_label_objects",    "1"},
            {"wipe_tower_x",           "20"},
            {"wipe_tower_y",           "100"},
        });
        Model        model;
        ModelObject *object = model.add_object();
        object->name        = "cube";
        TriangleMesh cube   = Test::mesh(TestMesh::cube_20x20x20);
        cube.scale(Vec3f(0.5f, 0.5f, 0.15f));
        object->add_volume(cube);
        for (int i = 0; i < copies; ++i)
            object->add_instance();
        object->center_around_origin();
        for (int i = 0; i < copies; ++i)
            object->instances[i]->set_offset(Vec3d(40. + 80. * i, 40., 0.));
        object->ensure_on_bed();

        Print print;
        print.apply(model, config);
        print.validate();
        REQUIRE(print.objects().size() == 1);
        REQUIRE(print.objects().front()->instances().size() == size_t(copies));
        // One copy keeps the tower; several turn it off, as several objects do.
        CHECK(print.has_wipe_tower() == (copies == 1));

        const std::string gcode = export_print_gcode(print);
        REQUIRE(count_toolchange(gcode, 1) >= 1);
        // The copy each "; printing object" marker names, in order: printed by object, it changes once.
        std::vector<int> order;
        std::istringstream lines(gcode);
        for (std::string line; std::getline(lines, line);)
            if (line.rfind("; printing object ", 0) == 0) {
                const size_t at = line.rfind(" copy ");
                REQUIRE(at != std::string::npos);
                order.push_back(std::atoi(line.c_str() + at + 6));
            }
        REQUIRE_FALSE(order.empty());
        size_t switches = 0;
        for (size_t i = 1; i < order.size(); ++i)
            switches += order[i] != order[i - 1];
        CHECK(switches == size_t(copies - 1));
    }
}

// A printer with several tools whose start G-code sets no nozzle temperature: the slicer sets the first layer's
// temperature of every printing tool before the start G-code. Without ooze prevention only the highest-numbered
// tool's was written, so the tool that printed first started cold.
TEST_CASE("Every printing tool is heated when the start G-code sets no nozzle temperature", "[Print][GCode]")
{
    const bool ooze = GENERATE(false, true);
    DYNAMIC_SECTION((ooze ? "ooze prevention" : "no ooze prevention"))
    {
        DynamicPrintConfig config = two_filament_config(false, false);
        config.set_deserialize_strict({
            {"single_extruder_multi_material",   "0"},
            {"gcode_flavor",                     "marlin2"},
            {"machine_start_gcode",              "G28 ; start"},
            {"nozzle_temperature_initial_layer", "211,212"},
            {"ooze_prevention",                  ooze ? "1" : "0"},
            {"standby_temperature_delta",        "-40"},
            {"idle_temperature",                 "0,0"},
            {"wall_filament",                    "1"},
            {"sparse_infill_filament",           "2"},
            {"solid_infill_filament",            "2"},
            // Skins on the infill filament, as before the surface filaments followed the walls.
            {"top_surface_filament",            "2"},
            {"bottom_surface_filament",            "2"},
        });
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        REQUIRE(print.extruders() == std::vector<unsigned int>{0, 1});
        const std::string gcode = export_print_gcode(print);

        // The temperatures set before the start G-code, and the tool selected first after it.
        const size_t start = gcode.find("G28 ; start");
        REQUIRE(start != std::string::npos);
        std::map<int, int> set_before; // tool -> last temperature set
        std::vector<int>   order;
        std::istringstream before(gcode.substr(0, start));
        for (std::string line; std::getline(before, line);) {
            int s = 0, t = 0;
            if (std::sscanf(line.c_str(), "M104 S%d T%d", &s, &t) == 2 || std::sscanf(line.c_str(), "M109 S%d T%d", &s, &t) == 2) {
                set_before[t] = s;
                order.push_back(t);
            }
        }
        int first_tool = -1;
        std::istringstream after(gcode.substr(start));
        for (std::string line; std::getline(after, line);)
            if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
                first_tool = std::atoi(line.c_str() + 1);
                break;
            }
        REQUIRE((first_tool == 0 || first_tool == 1));
        CAPTURE(first_tool, order);
        // The first tool at its first layer temperature, written last; the other at its own or, with ooze
        // prevention, at standby.
        REQUIRE(set_before.count(first_tool) == 1);
        CHECK(set_before[first_tool] == 211 + first_tool);
        CHECK(order.back() == first_tool);
        const int other = 1 - first_tool;
        REQUIRE(set_before.count(other) == 1);
        CHECK(set_before[other] == 211 + other + (ooze ? -40 : 0));
    }
}

// Catch2 treats "[n]" in a test name as a tag, so keep the name free of brackets.
TEST_CASE("ByObject mixed pattern bracket-3 token exports T0 and T2", "[Print][MixedFilament][GCode]")
{
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, {"#FF0000", "#00FF00", "#0000FF"});
    mgr.mixed_filaments().front().manual_pattern = MixedFilamentManager::normalize_manual_pattern("1[3]");
    REQUIRE(mgr.filament_id_from_mixed_index(0, 3) == 4);

    DynamicPrintConfig config = three_filament_config(true);
    config.set("mixed_filament_definitions", mgr.serialize_custom_entries());
    config.set_deserialize_strict({
        {"wall_filament",          "4"},
        {"sparse_infill_filament", "4"},
        {"solid_infill_filament",  "4"},
    });

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.mixed_filament_manager().is_mixed(4, 3));
    const std::vector<unsigned int> used = print.extruders();
    REQUIRE(std::find(used.begin(), used.end(), 0u) != used.end());
    REQUIRE(std::find(used.begin(), used.end(), 2u) != used.end());
    REQUIRE(std::find(used.begin(), used.end(), 1u) == used.end());

    std::string gcode;
    REQUIRE_NOTHROW(gcode = export_print_gcode(print));
    REQUIRE_FALSE(gcode.empty());
    REQUIRE(count_toolchange(gcode, 0) >= 1);
    REQUIRE(count_toolchange(gcode, 2) >= 1);
    REQUIRE(count_toolchange(gcode, 1) == 0);
}

// ByLayer shares LayerTools across objects. This plate is taller first, shorter
// second. Stamping every entry in collect_extruders let the later shorter object
// overwrite the taller object's layer_index above the short top, so mixed
// walls/infill resolved to a tool that was not in layer_tools.extruders.
TEST_CASE("ByLayer mixed walls on a tall-then-short plate stay on scheduled tools", "[Print][MixedFilament][GCode]")
{
    REQUIRE(mixed_ab_virtual_id() == 3);

    DynamicPrintConfig config = two_filament_config(false, true);
    config.set_deserialize_strict({{"sparse_infill_density", "20"}});

    Print print;
    Model model;
    init_print({make_cube(20., 20., 20.), make_cube(20., 20., 6.)}, print, model, config);
    REQUIRE(print.objects().size() == 2);
    REQUIRE(print.mixed_filament_manager().is_mixed(3, 2));

    std::string gcode;
    REQUIRE_NOTHROW(gcode = export_print_gcode(print));
    REQUIRE_FALSE(gcode.empty());

    const PrintObject &tall = *print.objects().front();
    const PrintObject &shrt = *print.objects().back();
    REQUIRE_FALSE(tall.layers().empty());
    REQUIRE_FALSE(shrt.layers().empty());
    const double short_top = shrt.layers().back()->print_z;
    REQUIRE(tall.layers().back()->print_z > short_top + 0.5);

    const ToolOrdering                    &ordering = print.tool_ordering();
    const std::vector<SupportExtrusionHit> hits     = parse_wall_infill_extrusions(gcode);
    REQUIRE_FALSE(hits.empty());

    size_t layers_above_short = 0;
    for (const Layer *layer : tall.layers()) {
        if (layer == nullptr || layer->print_z <= short_top + 0.05)
            continue;
        bool has_walls_or_infill = false;
        for (const LayerRegion *region : layer->regions()) {
            if (region != nullptr && region->has_extrusions()) {
                has_walls_or_infill = true;
                break;
            }
        }
        if (!has_walls_or_infill)
            continue;
        ++layers_above_short;
        const LayerTools &lt = ordering.tools_for_layer(layer->print_z);
        INFO("print_z=" << layer->print_z << " layer_index=" << lt.layer_index);
        REQUIRE(wall_infill_hit_at_z_on_scheduled(hits, layer->print_z, lt));
    }
    REQUIRE(layers_above_short >= 1);
}

TEST_CASE("Exporting a sliced print again gives the same G-code", "[Print][GCode][Regression]")
{
    const int instances = GENERATE(1, 3);
    CAPTURE(instances);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"layer_change_gcode", "G92 E0"},
        {"skirt_loops", "0"},
        {"brim_type", "no_brim"},
        // ipadstand is ~98 mm in X; 3 copies need a plate wider than the default 200 mm.
        {"printable_area", "0x0,400x0,400x400,0x400"},
    });
    auto check_reexport = [&](TestMesh mesh) {
        Model        model  = Test::model("reexport", Test::mesh(mesh));
        ModelObject *object = model.objects.front();
        const double spacing = (mesh == TestMesh::ipadstand) ? 110. : 40.;
        for (int i = 1; i < instances; ++i)
            object->add_instance()->set_offset(Vec3d(spacing * i, 0., 0.));
        object->ensure_on_bed();

        Print print;
        print.auto_assign_extruders(object);
        print.apply(model, config);
        const StringObjectException err = print.validate();
        INFO(err.string);
        REQUIRE(err.string.empty());
        print.set_status_silent();

        const std::string first  = strip_gcode_timestamps(Test::gcode(print));
        const std::string second = strip_gcode_timestamps(Test::gcode(print));

        // Shows the first differing line on failure.
        const size_t diff       = std::mismatch(first.begin(), first.end(), second.begin(), second.end()).first - first.begin();
        const size_t line_start = diff == 0 ? 0 : first.rfind('\n', diff - 1) + 1;
        const size_t line_end   = first.find('\n', diff);
        INFO("first export:  " << first.substr(line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start));
        INFO("second export: " << second.substr(line_start, second.find('\n', diff) == std::string::npos ?
                                                                 std::string::npos :
                                                                 second.find('\n', diff) - line_start));
        REQUIRE(first == second);
        REQUIRE(first.size() == second.size());
    };

    SECTION("infill reversed by chaining") {
        // Upstream Orca #16025 uses ipadstand + gyroid so chain_and_reorder actually
        // reverses infill. The cube fixture passed on main and did not exercise that hunk.
        config.set_deserialize_strict({
            {"sparse_infill_pattern", "gyroid"},
            {"sparse_infill_density", "20"},
        });
        check_reexport(TestMesh::ipadstand);
    }
    SECTION("support reversed by chaining") {
        config.set_deserialize_strict({
            {"enable_support", "1"},
            {"support_interface_pattern", "concentric"},
        });
        check_reexport(TestMesh::overhang);
    }
}

TEST_CASE("Adaptive layer height profile is bounded by the uncompensated object height", "[Print][Slicing][Orca12080]")
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, DynamicPrintConfig::full_print_config());

    SlicingParameters sp = print.objects().front()->slicing_parameters();
    REQUIRE(sp.valid);
    const double uncompensated_height = sp.object_print_z_uncompensated_height();
    REQUIRE(uncompensated_height > 1.);
    // Emulate 110 % Z shrinkage compensation: the compensated height is 10 % taller than the real one.
    sp.object_print_z_max = sp.object_print_z_min + uncompensated_height * 1.1;
    REQUIRE(sp.object_print_z_height() > uncompensated_height + 1.);

    const std::vector<double> profile = layer_height_profile_adaptive(sp, *model.objects.front(), 0.5f);
    REQUIRE(profile.size() >= 4);
    // The profile is validated against the uncompensated height; running past it made the profile get dropped.
    const double last_z = profile[profile.size() - 2];
    CHECK(last_z <= uncompensated_height + 1e-6);
    CHECK(last_z > uncompensated_height - sp.max_layer_height - 1e-6);
}

TEST_CASE("A variable layer height profile survives a different first layer height", "[Print][Slicing][VLH][Snap757]")
{
    // Snapmaker #757: a profile whose first segment differs from the first layer height used to be thrown away
    // and replaced by a fixed one. The first layer comes from the config either way (generate_object_layers).
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, {{"layer_height", 0.2}, {"initial_layer_print_height", 0.3}});
    const SlicingParameters sp = print.objects().front()->slicing_parameters();
    REQUIRE(sp.valid);
    REQUIRE(sp.first_object_layer_height_fixed());
    REQUIRE(sp.first_object_layer_height == Approx(0.3));
    const coordf_t top = sp.object_print_z_uncompensated_max - sp.object_print_z_min;

    ModelObject &object = *model.objects.front();

    SECTION("a valid profile made for a 0.2 mm first layer is kept") {
        const std::vector<coordf_t> vlh = {0., 0.2, 0.2, 0.12, top, 0.12};
        object.layer_height_profile.set(vlh);
        std::vector<coordf_t> profile;
        PrintObject::update_layer_height_profile(object, sp, profile);
        CHECK(profile == vlh);

        const std::vector<coordf_t> z = generate_object_layers(sp, profile, false);
        REQUIRE(z.size() >= 6);
        CHECK(z[1] == Approx(0.3));         // the configured first layer
        CHECK(z[3] - z[2] == Approx(0.12)); // then the profile, not a fixed 0.2 mm
    }
    SECTION("a profile that does not reach the object top is still regenerated") {
        const std::vector<coordf_t> short_profile = {0., 0.2, 0.2, 0.12, top - 1., 0.12};
        object.layer_height_profile.set(short_profile);
        std::vector<coordf_t> profile;
        PrintObject::update_layer_height_profile(object, sp, profile);
        REQUIRE(profile.size() >= 2);
        CHECK(profile != short_profile);
        CHECK(profile[1] == Approx(0.3));
    }
}

// Orca #15734: a non-Bambu i3 printing by layer wrote time_lapse_gcode at the layer start and again
// at the traditional timelapse spot later in the layer, two photos per layer. Every printer kind
// gets it once per layer; the Bambu cases go through our BambuStudio timelapse port.
TEST_CASE("Timelapse g-code is emitted once per layer for Bambu and non-Bambu printers", "[Print][Regression]")
{
    struct PrinterCase
    {
        const char *name;
        const char *structure;
        bool        is_bbl;
    };
    const PrinterCase cases[] = {
        {"non-BBL undefined", "undefine", false},
        {"non-BBL CoreXY", "corexy", false},
        {"non-BBL i3", "i3", false},
        {"non-BBL H-Bot", "hbot", false},
        {"non-BBL Delta", "delta", false},
        {"Bambu CoreXY", "corexy", true},
        {"Bambu i3", "i3", true},
    };
    for (const PrinterCase &printer : cases) {
        DYNAMIC_SECTION(printer.name)
        {
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_deserialize_strict({
                {"initial_layer_print_height", 0.2},
                {"layer_change_gcode", ";TEST_LAYER_CHANGE"},
                {"layer_height", 0.2},
                {"printer_structure", printer.structure},
                {"spiral_mode", false},
                {"time_lapse_gcode", "TIMELAPSE_TAKE_FRAME"},
            });
            Print print;
            print.is_BBL_printer() = printer.is_bbl;
            Model model;
            init_print({TestMesh::cube_20x20x20}, print, model, config);
            const std::string gcode = Slic3r::Test::gcode(print);

            const auto count = [&gcode](const std::string &token) {
                size_t occurrences = 0;
                for (size_t pos = gcode.find(token); pos != std::string::npos; pos = gcode.find(token, pos + token.size()))
                    ++occurrences;
                return occurrences;
            };
            const size_t layer_changes = count("\n;TEST_LAYER_CHANGE\n");
            REQUIRE(layer_changes > 0);
            CHECK(count("\nTIMELAPSE_TAKE_FRAME\n") == layer_changes);
        }
    }
}

// Orca #16066: two copies of one object share a single slice. A copy that sliced itself and then becomes identical
// to an earlier object frees its own layers when it takes the shared layers over (they used to leak). Upstream's
// test watches the hand-over through a slicing-pipeline hook we do not have; this one checks the hand-over and
// that later re-slices neither free the shared layers twice nor keep stale aliases.
TEST_CASE("An object that starts sharing another object's slices takes the shared layers over", "[Print][Regression][Orca16066]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "raft_layers",                "1" },   // each object gets support layers of its own
        { "sparse_infill_density",      "20%" }, // object_a's override below differs from this
    });

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject *object_a = model.objects.front();
    // add_object() gives the copy extruder 1, and objects only share slices when their configs match.
    object_a->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelObject *object_b = model.add_object(*object_a); // shares object_a's mesh
    for (ModelInstance *instance : object_b->instances)
        instance->set_offset(instance->get_offset() + Vec3d(40., 0., 0.));
    // A per-object override makes the objects differ, so each slices itself.
    object_a->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(40));

    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);
    PrintObject *print_b = print.get_object(1);
    REQUIRE(print_b->model_object()->id() == object_b->id());
    REQUIRE(print_b->get_shared_object() == nullptr);
    REQUIRE(!print_b->layers().empty());
    REQUIRE(!print_b->support_layers().empty());
    const size_t own_layer_count         = print_b->layers().size();
    const size_t own_support_layer_count = print_b->support_layers().size();

    // Without the override the objects are identical again: print_b takes print_a's layers over.
    object_a->config.erase("sparse_infill_density");
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);
    PrintObject *print_a = print.get_object(0);
    CHECK(print.objects()[1] == print_b);
    CHECK(print_b->get_shared_object() == print_a);
    REQUIRE(!print_a->layers().empty());
    CHECK(print_b->layers() == print_a->layers());
    CHECK(print_b->support_layers() == print_a->support_layers());
    CHECK(print_b->layers().size() == own_layer_count);
    CHECK(print_b->support_layers().size() == own_support_layer_count);

    // Slicing again while still shared drops the aliases and takes them over again.
    print.process();
    CHECK(print_b->get_shared_object() == print.get_object(0));
    CHECK(print_b->layers() == print.get_object(0)->layers());

    // Making them differ again: print_b slices itself once more, into layers of its own.
    object_a->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(40));
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);
    print_b = print.get_object(1);
    CHECK(print_b->get_shared_object() == nullptr);
    REQUIRE(print_b->layers().size() == own_layer_count);
    CHECK(print_b->layers().front() != print.get_object(0)->layers().front());
}

// Orca #17279: a copy that shares the mesh of another object shares its slices only when its height ranges are the
// same: a height range gives the layers in its range other regions, which the other object's layers do not have.
TEST_CASE("Objects share slices only when their height ranges are the same", "[Print][Regression][Orca17279]")
{
    struct HeightRange {
        t_layer_height_range range;
        double               density;
    };
    struct RangesCase {
        std::string              name;
        std::vector<HeightRange> ranges_a; // on the object that slices first
        std::vector<HeightRange> ranges_b; // on its copy
        bool                     shared;
    };
    // The first two differ in the number of ranges, the next two in the heights or the settings of one range.
    const RangesCase ranges_case = GENERATE(from_range(std::vector<RangesCase>{
        { "a range on the first object only", { { { 10., 20. }, 40. } }, {},                         false },
        { "a range on the copy only",         {},                         { { { 10., 20. }, 40. } }, false },
        { "same heights, other settings",     { { { 10., 20. }, 40. } }, { { { 10., 20. }, 30. } }, false },
        { "other heights, same settings",     { { { 10., 20. }, 40. } }, { { { 12., 20. }, 40. } }, false },
        { "the same range on both",           { { { 10., 20. }, 40. } }, { { { 10., 20. }, 40. } }, true },
    }));
    INFO("height ranges: " << ranges_case.name);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "sparse_infill_density",      "20%" },
    });

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject *object_a = model.objects.front();
    // add_object() gives the copy extruder 1, and objects only share slices when their configs match.
    object_a->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelObject *object_b = model.add_object(*object_a); // shares object_a's mesh
    for (ModelInstance *instance : object_b->instances)
        instance->set_offset(instance->get_offset() + Vec3d(40., 0., 0.));

    const auto add_ranges = [](ModelObject *object, const std::vector<HeightRange> &ranges) {
        for (const HeightRange &height_range : ranges) {
            DynamicPrintConfig range_config;
            // Every layer range must carry a layer_height (see layer_height_profile_from_ranges).
            range_config.set_key_value("layer_height", new ConfigOptionFloat(0.2));
            range_config.set_key_value("sparse_infill_density", new ConfigOptionPercent(height_range.density));
            object->layer_config_ranges[height_range.range].assign_config(std::move(range_config));
        }
    };
    add_ranges(object_a, ranges_case.ranges_a);
    add_ranges(object_b, ranges_case.ranges_b);

    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);
    const PrintObject *print_a = print.objects()[0];
    const PrintObject *print_b = print.objects()[1];
    REQUIRE(print_b->model_object()->id() == object_b->id()); // Print slices its own copy of the model
    CHECK(print_a->get_shared_object() == nullptr);
    CHECK(print_b->get_shared_object() == (ranges_case.shared ? print_a : nullptr));

    // The infill density of each object at a height is the one of its own height range there, or the default without
    // one. A height range has regions of its own, so the density is read from the region that has the slices there.
    const auto density_at = [](const PrintObject *object, double print_z) {
        const Layer *layer = object->get_layer_at_printz(print_z, 0.1);
        REQUIRE(layer != nullptr);
        std::vector<double> densities;
        for (const LayerRegion *region : layer->regions())
            if (!region->slices.empty())
                densities.push_back(region->region().config().sparse_infill_density.value);
        REQUIRE(densities.size() == 1);
        return densities.front();
    };
    const auto expected_density = [](const std::vector<HeightRange> &ranges, double print_z) {
        for (const HeightRange &height_range : ranges)
            if (height_range.range.first < print_z && print_z <= height_range.range.second)
                return height_range.density;
        return 20.;
    };
    // 11 mm is in the ranges that start at 10 mm, and not in the one that starts at 12 mm.
    for (const double print_z : { 11., 15. }) {
        INFO("at " << print_z << " mm");
        CHECK(density_at(print_a, print_z) == expected_density(ranges_case.ranges_a, print_z));
        CHECK(density_at(print_b, print_z) == expected_density(ranges_case.ranges_b, print_z));
    }
}

// Orca #16066: elephant-foot compensation on a layer with more than one region closes the merged layer with
// 1.5 x slice_closing_radius. The value used to sit in a function-local static, so the first object sliced in the
// process fixed it for every later one. Two otherwise identical objects with different closing radii must now
// compensate differently: two parts 1 mm apart are closed into one island by the 1 mm radius (so the facing
// edges are not shrunk) but not by the 0.049 mm one.
TEST_CASE("Elephant-foot compensation uses each object's own slice closing radius", "[Print][Slicing][Orca16066]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",                     "0.2" },
        { "initial_layer_print_height",       "0.2" },
        { "elefant_foot_compensation",        "0.3" },
        { "elefant_foot_compensation_layers", "1" },
        { "raft_layers",                      "0" },
        { "enable_support",                   "0" },
        { "brim_type",                        "no_brim" },
        { "skirt_loops",                      "0" },
    });

    Print print;
    Model model;
    auto add_two_part_object = [&model, &print](double x, double closing_radius) {
        ModelObject *object = model.add_object();
        object->name        = "two_parts";
        TriangleMesh left   = make_cube(10., 10., 2.);
        TriangleMesh right  = make_cube(10., 10., 2.);
        right.translate(11.f, 0.f, 0.f); // 1 mm gap
        object->add_volume(std::move(left));
        ModelVolume *right_volume = object->add_volume(std::move(right));
        // A second region: the right part prints with a different infill density.
        right_volume->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(40));
        object->config.set_key_value("slice_closing_radius", new ConfigOptionFloat(closing_radius));
        object->add_instance()->set_offset(Vec3d(x, 50., 0.));
        object->ensure_on_bed();
        print.auto_assign_extruders(object);
    };
    add_two_part_object(30., 0.049);
    add_two_part_object(90., 1.0);

    print.apply(model, config);
    print.set_status_silent();
    print.process();
    REQUIRE(print.objects().size() == 2);
    const PrintObject *small_radius = print.objects()[0];
    const PrintObject *large_radius = print.objects()[1];
    REQUIRE(small_radius->get_shared_object() == nullptr);
    REQUIRE(large_radius->get_shared_object() == nullptr);
    REQUIRE(small_radius->layers().size() > 1);
    REQUIRE(large_radius->layers().size() > 1);
    REQUIRE(small_radius->layers().front()->regions().size() == 2);

    const double first_small = area(small_radius->layers().front()->lslices);
    const double first_large = area(large_radius->layers().front()->lslices);
    // Above the compensated layer both objects are the same.
    CHECK_THAT(area(large_radius->layers()[1]->lslices), Catch::Matchers::WithinRel(area(small_radius->layers()[1]->lslices), 1e-6));
    // On the first layer the 1 mm radius keeps the gap-facing edges, so its first layer is larger.
    CHECK(first_large > first_small * 1.01);
}

// Orca #16066: tree supports dropped the support layers above the topmost overhang without freeing them, and
// the support step kept its collision/avoidance cache until the next slice. Slicing the same tree-supported
// object twice must give the same support layers, none of them empty-height leftovers.
TEST_CASE("Tree supports re-slice to the same support layers", "[Print][TreeSupport][Orca16066]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "enable_support",             "1" },
        { "support_type",               "tree(auto)" },
        { "support_style",              "tree_hybrid" },
        { "support_top_z_distance",     "0.2" },
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
    });
    Print print;
    Model model;
    init_print({TestMesh::overhang}, print, model, config);
    print.process();
    REQUIRE(print.objects().size() == 1);
    const size_t first_count = print.objects().front()->support_layers().size();
    REQUIRE(first_count > 0);
    for (const SupportLayer *layer : print.objects().front()->support_layers())
        CHECK(layer->height >= EPSILON);

    // Invalidate the support step and slice again in the same process.
    config.set_deserialize_strict({ { "support_top_z_distance", "0.24" } });
    print.apply(model, config);
    print.process();
    config.set_deserialize_strict({ { "support_top_z_distance", "0.2" } });
    print.apply(model, config);
    print.process();
    CHECK(print.objects().front()->support_layers().size() == first_count);
    for (const SupportLayer *layer : print.objects().front()->support_layers())
        CHECK(layer->height >= EPSILON);
}

// Orca #16313: generate_object_layers() already applies Z shrinkage; comparing that height
// against printable_height / shrinkage counted the compensation twice. The raft is also
// missing from layers.back() (those start at object_print_z_min).
TEST_CASE("The build height check counts the Z shrinkage compensation once", "[Print][validate][Regression]")
{
    struct Case { double height; const char *expected; };
    const Case cases[] = {
        { 92.,  "" },
        { 97.,  "because of material shrinkage compensation" },
        { 101., "exceeds the maximum build volume height." },
    };
    for (const Case &test_case : cases) {
        DYNAMIC_SECTION("height " << test_case.height)
        {
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_deserialize_strict({
                { "printable_height", 100. },
                { "filament_shrinkage_compensation_z", "95%" },
                { "layer_height", 0.2 },
                { "initial_layer_print_height", 0.2 },
                { "layer_change_gcode", "G92 E0\n" },
            });

            Print print;
            Model model;
            init_print({ make_cube(20., 20., test_case.height) }, print, model, config);
            const std::string error = print.validate().string;
            INFO(error);
            if (test_case.expected[0] == '\0')
                CHECK(error.empty());
            else
                CHECK(error.find(test_case.expected) != std::string::npos);
        }
    }
}

TEST_CASE("The build height check counts the raft", "[Print][validate][Regression]")
{
    struct Case { double height; bool fits; };
    const Case cases[] = { { 98.8, true }, { 99.8, false } };
    for (const Case &test_case : cases) {
        DYNAMIC_SECTION("height " << test_case.height)
        {
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_deserialize_strict({
                { "printable_height", 100. },
                { "raft_layers", 3 },
                { "layer_height", 0.2 },
                { "initial_layer_print_height", 0.2 },
                { "layer_change_gcode", "G92 E0\n" },
            });

            Print print;
            Model model;
            init_print({ make_cube(20., 20., test_case.height) }, print, model, config);
            const SlicingParameters &slicing_params = print.objects().front()->slicing_parameters();
            // Edge's raft with these settings puts the object at 1.0 mm (raft layers plus the object gap).
            REQUIRE_THAT(slicing_params.object_print_z_min, Catch::Matchers::WithinAbs(1.0, EPSILON));
            const std::string error = print.validate().string;
            INFO(error);
            if (test_case.fits)
                CHECK(error.empty());
            else
                CHECK(error.find("maximum build volume height") != std::string::npos);
        }
    }
}

TEST_CASE("Bridge expansion extra 0: G-code is identical to the default", "[Print][BridgeExpansion]")
{
    const std::string unset = strip_gcode_timestamps(slice({ TestMesh::overhang }, {
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "3" },
    }));
    const std::string zero = strip_gcode_timestamps(slice({ TestMesh::overhang }, {
        { "bridge_expansion_extra", "0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "3" },
    }));
    REQUIRE_FALSE(unset.empty());
    CHECK(unset == zero);
}

TEST_CASE("Bridge expansion extra above 0 grows the bridged area", "[Print][BridgeExpansion]")
{
    // The slab is thin enough that the whole bridge layer sits inside the top shells, so the
    // area around the bridge is solid infill, which is what the extra expansion grows into.
    // Two pillars joined by a slab that overlaps them by 0.5 mm, so the slab underside is a
    // bridge over a 18 mm gap with solid material on both sides.
    auto bridge_area = [](const char *extra, const char *walls) {
        TriangleMesh mesh = make_cube(6., 10., 5.);
        TriangleMesh pillar = make_cube(6., 10., 5.);
        pillar.translate(24.f, 0.f, 0.f);
        mesh.merge(pillar);
        TriangleMesh slab = make_cube(30., 10., 1.5);
        slab.translate(0.f, 0.f, 4.5f);
        mesh.merge(slab);
        Print print;
        Model model;
        init_print({ mesh }, print, model, {
            { "bridge_expansion_extra", extra },
            { "wall_loops", walls },
            { "layer_height", "0.2" },
            { "initial_layer_print_height", "0.2" },
            { "bottom_shell_layers", "3" }, { "top_shell_layers", "8" }, { "top_shell_thickness", "0" },
            { "sparse_infill_density", "15%" },
        }, false);
        print.process();
        double area = 0.;
        for (const Layer *layer : print.objects().front()->layers())
            for (const LayerRegion *region : layer->regions())
                for (const Surface *surface : region->fill_surfaces.filter_by_type(stBottomBridge))
                    area += unscale<double>(unscale<double>(surface->expolygon.area()));
        return area;
    };
    for (const char *walls : { "2", "4" }) {
        CAPTURE(walls);
        const double base  = bridge_area("0", walls);
        const double extra = bridge_area("3", walls);
        REQUIRE(base > 0.);
        CHECK(extra > base);
        // The extra zone must not eat the bridge: a second run at 0 matches the first.
        CHECK(bridge_area("0", walls) == Approx(base));
    }
}

TEST_CASE("Overhang shadow off: G-code is identical to ratio 0", "[Print][OverhangShadow]")
{
    const std::string off = gcode_before_config_block(slice({ TestMesh::overhang }, {
        { "overhang_shadow_inner_wall", "0" },
        { "overhang_shadow_speed_ratio", "30%" },
        { "overhang_shadow_distance", "200%" },
        { "enable_overhang_speed", "1" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "3" },
    }));
    const std::string zero = gcode_before_config_block(slice({ TestMesh::overhang }, {
        { "overhang_shadow_inner_wall", "1" },
        { "overhang_shadow_speed_ratio", "0%" },
        { "overhang_shadow_distance", "200%" },
        { "enable_overhang_speed", "1" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "3" },
    }));
    REQUIRE_FALSE(off.empty());
    CHECK(off == zero);
}

TEST_CASE("Overhang shadow on: inner walls slow down, off stays the stock path", "[Print][OverhangShadow]")
{
    // Slowest feedrate of any G1 move in the motion part of the G-code.
    auto min_feedrate = [](const std::string &gcode) {
        double min_f = 1e9;
        std::istringstream in(gcode);
        std::string line;
        while (std::getline(in, line)) {
            if (line.compare(0, 3, "G1 ") != 0)
                continue;
            const size_t pos = line.find(" F");
            if (pos == std::string::npos)
                continue;
            const double f = std::atof(line.c_str() + pos + 2);
            if (f > 0.)
                min_f = std::min(min_f, f);
        }
        return min_f;
    };
    auto run = [](const char *on, const char *ratio) {
        return gcode_before_config_block(slice({ TestMesh::overhang }, {
            { "overhang_shadow_inner_wall", on },
            { "overhang_shadow_speed_ratio", ratio },
            { "overhang_shadow_distance", "200%" },
            { "enable_overhang_speed", "1" },
            { "layer_height", "0.2" },
            { "initial_layer_print_height", "0.2" },
            { "wall_loops", "3" },
        }));
    };
    const std::string off  = run("0", "100%");
    const std::string on   = run("1", "100%");
    const std::string on50 = run("1", "50%");
    REQUIRE_FALSE(off.empty());
    REQUIRE_FALSE(on.empty());
    // Enabled with a real ratio must change the output, and never raise the slowest speed.
    CHECK(on != off);
    CHECK(min_feedrate(on) <= min_feedrate(off));
    // A smaller ratio is a different (gentler) grading than the full one.
    CHECK(on50 != on);
    CHECK(min_feedrate(on50) <= min_feedrate(off));
    // The setting is a pure function of the config: slicing twice gives the same G-code.
    CHECK(run("1", "100%") == on);
}

// The GUI keeps the copies of an object at one size; a project or a script can give each its own.
TEST_CASE("Copies of one object at different sizes are each printed to their own height", "[Print][Regression]")
{
    const bool        small_first = GENERATE(true, false);
    const std::string parts       = GENERATE(as<std::string>{}, "one part", "two parts", "a height range");
    CAPTURE(small_first, parts);

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "copies.stl";
    if (parts == "two parts") {
        // One on the other: which part prints at a height differs between the copies.
        object->add_volume(make_cube(20., 20., 10.));
        TriangleMesh upper = make_cube(16., 16., 10.);
        upper.translate(2.f, 2.f, 10.f);
        object->add_volume(upper);
    } else
        object->add_volume(make_cube(20., 20., 20.));
    if (parts == "a height range") {
        DynamicPrintConfig range;
        range.set_key_value("layer_height", new ConfigOptionFloat(0.2));
        range.set_key_value("wall_loops", new ConfigOptionInt(1));
        object->layer_config_ranges[{ 14., 16. }].assign_config(std::move(range));
    }
    for (int i = 0; i < 2; ++i) {
        ModelInstance *copy = object->add_instance();
        copy->set_scaling_factor(Vec3d::Constant((i == 0) == small_first ? 0.5 : 1.));
        copy->set_offset(Vec3d(60. + 60. * i, 100., 0.));
    }

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", 0.2 },
        { "initial_layer_print_height", 0.2 },
        { "precise_z_height", false },
        { "raft_layers", 0 },
        { "xy_contour_compensation", 0. },
        { "layer_change_gcode", "G92 E0\n" },
    });
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();

    REQUIRE(print.objects().size() == 2);
    for (const PrintObject *printed : print.objects()) {
        const double scale = printed->instances().front().model_instance->get_scaling_factor().z();
        CAPTURE(scale);
        CHECK(unscale<double>(printed->size().z()) == Approx(20. * scale));
        CHECK(printed->layers().back()->print_z == Approx(20. * scale));
        const bool every_layer_prints = std::all_of(printed->layers().begin(), printed->layers().end(),
                                                    [](const Layer *layer) { return ! layer->lslices.empty(); });
        CHECK(every_layer_prints);
        const double top_width = (parts == "two parts" ? 16. : 20.) * scale;
        CHECK(unscale<double>(get_extents(printed->layers().back()->lslices).size().x()) == Approx(top_width).margin(0.01));
    }
}

// Orca #16312: shrinkage used to be derived from Print::extruders(), which is empty on the first
// apply() before PrintObjects exist, so the first slice never compensated. Cache it from the model.
TEST_CASE("Filament shrinkage compensation scales the sliced object", "[Print][Regression]")
{
    struct Case { double xy; double z; };
    const Case cases[] = { { 100., 100. }, { 90., 100. }, { 100., 95. } };
    const double layer_height = 0.2;
    for (const Case &test_case : cases) {
        DYNAMIC_SECTION("xy " << test_case.xy << " z " << test_case.z)
        {
            Print print;
            init_and_process_print({ TestMesh::cube_20x20x20 }, print, {
                { "filament_shrink", std::to_string(test_case.xy) + "%" },
                { "filament_shrinkage_compensation_z", std::to_string(test_case.z) + "%" },
                { "layer_height", layer_height },
                { "initial_layer_print_height", layer_height },
                { "precise_z_height", false },
                { "raft_layers", 0 },
                { "xy_contour_compensation", 0. },
            });

            const PrintObject &object = *print.objects().front();
            const Layer &middle = *object.get_layer(int(object.layer_count() / 2));
            const BoundingBox extents = get_extents(middle.lslices);
            CHECK_THAT(unscale<double>(extents.size().x()), Catch::Matchers::WithinAbs(20. * 100. / test_case.xy, 0.01));
            CHECK_THAT(unscale<double>(extents.size().y()), Catch::Matchers::WithinAbs(20. * 100. / test_case.xy, 0.01));
            CHECK_THAT(object.layers().back()->print_z, Catch::Matchers::WithinAbs(20. * 100. / test_case.z, layer_height));
        }
    }
}

TEST_CASE("Filament shrinkage compensation keeps a part whose mesh is off its origin in place", "[Print][Regression]")
{
    const double off    = GENERATE(0., 40.); // where the mesh's centre lies in the object, in X
    const double turned = GENERATE(0., 90.);
    CAPTURE(off, turned);
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "off.stl";
    TriangleMesh cube = make_cube(20., 20., 10.);
    cube.translate(float(off - 10.), -10.f, 0.f);
    // Without centring the mesh, as a project file can hold it.
    object->add_volume(cube, false);
    for (int i = 0; i < 2; ++i) {
        ModelInstance *copy = object->add_instance();
        copy->set_rotation(Vec3d(0., 0., i == 0 ? 0. : Geometry::deg2rad(turned)));
        copy->set_offset(Vec3d(60. + 70. * i, 60., 0.));
    }

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "filament_shrink", "80%" },
        { "xy_contour_compensation", 0. },
        { "layer_change_gcode", "G92 E0\n" },
    });
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();

    int copies = 0;
    for (const PrintObject *printed : print.objects()) {
        const BoundingBox layer = get_extents(printed->get_layer(int(printed->layer_count() / 2))->lslices);
        CHECK(unscale<double>(layer.size().x()) == Approx(25.).margin(0.01));
        for (const PrintInstance &instance : printed->instances()) {
            const Vec2d printed_at = unscale(Point(layer.center() + instance.shift));
            const Vec3d placed_at  = object->instance_bounding_box(*object->instances[instance.model_instance->get_offset().x() < 100. ? 0 : 1]).center();
            CHECK(printed_at.x() == Approx(placed_at.x()).margin(0.01));
            CHECK(printed_at.y() == Approx(placed_at.y()).margin(0.01));
            ++copies;
        }
    }
    CHECK(copies == 2);
}

TEST_CASE("Filament shrinkage compensation follows the filaments the object prints with", "[Print][Regression]")
{
    struct Case { int wall_filament; double expected_width; };
    const Case cases[] = { { 1, 20. * 100. / 90. }, { 2, 20. } };
    for (const Case &test_case : cases) {
        DYNAMIC_SECTION("wall_filament " << test_case.wall_filament)
        {
            DynamicPrintConfig config = two_filament_config(false, false);
            config.set_deserialize_strict({
                { "filament_shrink", "90%,100%" },
                { "wall_filament", std::to_string(test_case.wall_filament) },
                { "outer_wall_filament", std::to_string(test_case.wall_filament) },
                { "xy_contour_compensation", "0" },
                { "layer_change_gcode", "G92 E0\n" },
            });

            Print print;
            init_and_process_print({ TestMesh::cube_20x20x20 }, print, config);

            const PrintObject &object = *print.objects().front();
            const BoundingBox extents = get_extents(object.get_layer(int(object.layer_count() / 2))->lslices);
            CHECK_THAT(unscale<double>(extents.size().x()), Catch::Matchers::WithinAbs(test_case.expected_width, 0.01));

            std::vector<StringObjectException> warnings;
            CHECK(print.validate(&warnings).string.empty());
            const bool mismatch_warning = std::any_of(warnings.begin(), warnings.end(), [](const StringObjectException &w) {
                return w.string.find("Filament shrinkage will not be used") != std::string::npos;
            });
            CHECK(mismatch_warning == (test_case.wall_filament == 2));
        }
    }
}

TEST_CASE("Applying the same model again keeps the filament shrinkage compensation", "[Print][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "filament_shrink", "90%" }, { "xy_contour_compensation", 0. } });

    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    const auto width = [&print]() {
        print.process();
        const PrintObject &object = *print.objects().front();
        return unscale<double>(get_extents(object.get_layer(int(object.layer_count() / 2))->lslices).size().x());
    };
    CHECK_THAT(width(), Catch::Matchers::WithinAbs(20. * 100. / 90., 0.01));
    print.apply(model, config);
    CHECK_THAT(width(), Catch::Matchers::WithinAbs(20. * 100. / 90., 0.01));
}

TEST_CASE("Height ranges and modifiers count for the filament shrinkage compensation", "[Print][Regression]")
{
    enum class Setup { RangeWall, ModifierInfill, ModifierInheritingObjectFilament };
    const Setup setups[] = { Setup::RangeWall, Setup::ModifierInfill, Setup::ModifierInheritingObjectFilament };
    for (const Setup setup : setups) {
        const bool object_on_filament_2 = setup == Setup::ModifierInheritingObjectFilament;
        DYNAMIC_SECTION("setup " << int(setup))
        {
            DynamicPrintConfig config = two_filament_config(false, false);
            config.set_deserialize_strict({
                { "filament_shrink", object_on_filament_2 ? "100%,90%" : "90%,100%" },
                { "xy_contour_compensation", "0" },
                { "layer_change_gcode", "G92 E0\n" },
            });

            Model model;
            ModelObject *object = model.add_object();
            object->add_volume(make_cube(20., 20., 20.));
            DynamicPrintConfig override;
            switch (setup) {
            case Setup::RangeWall:
                override.set_key_value("wall_filament", new ConfigOptionInt(2));
                override.set_key_value("layer_height", new ConfigOptionFloat(0.2));
                object->layer_config_ranges[{ 5., 10. }].assign_config(std::move(override));
                break;
            case Setup::ModifierInfill:
                override.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
                object->add_volume(make_cube(10., 10., 10.), ModelVolumeType::PARAMETER_MODIFIER, false)->config.apply(override);
                break;
            case Setup::ModifierInheritingObjectFilament:
                object->config.set_key_value("extruder", new ConfigOptionInt(2));
                override.set_key_value("sparse_infill_density", new ConfigOptionPercent(30));
                object->add_volume(make_cube(10., 10., 10.), ModelVolumeType::PARAMETER_MODIFIER, false)->config.apply(override);
                break;
            }
            object->add_instance()->set_offset(Vec3d(90., 90., 0.));
            object->ensure_on_bed();

            Print print;
            print.auto_assign_extruders(object);
            print.apply(model, config);
            print.set_status_silent();
            print.process();

            const PrintObject &print_object = *print.objects().front();
            const BoundingBox extents = get_extents(print_object.get_layer(int(print_object.layer_count() / 2))->lslices);
            const double expected_width = object_on_filament_2 ? 20. * 100. / 90. : 20.;
            CHECK_THAT(unscale<double>(extents.size().x()), Catch::Matchers::WithinAbs(expected_width, 0.01));
            std::vector<StringObjectException> warnings;
            CHECK(print.validate(&warnings).string.empty());
            const bool mismatch_warning = std::any_of(warnings.begin(), warnings.end(), [](const StringObjectException &w) {
                return w.string.find("Filament shrinkage will not be used") != std::string::npos;
            });
            CHECK(mismatch_warning == ! object_on_filament_2);
        }
    }
}

TEST_CASE("Filament shrinkage compensation compares the physical filaments of a mixed slot", "[MixedFilament][Print][Regression]")
{
    // The mixed slot blends filament 1 (90 %) and filament 2 (100 %); its own 90 % does not count.
    DynamicPrintConfig config = two_filament_config(false, true);
    config.set_deserialize_strict({
        { "filament_shrink", "90%,100%" },
        { "xy_contour_compensation", "0" },
        { "layer_change_gcode", "G92 E0\n" },
    });

    Print print;
    init_and_process_print({ TestMesh::cube_20x20x20 }, print, config);

    const PrintObject &object = *print.objects().front();
    const BoundingBox extents = get_extents(object.get_layer(int(object.layer_count() / 2))->lslices);
    CHECK_THAT(unscale<double>(extents.size().x()), Catch::Matchers::WithinAbs(20., 0.01));
    std::vector<StringObjectException> warnings;
    CHECK(print.validate(&warnings).string.empty());
    CHECK(std::any_of(warnings.begin(), warnings.end(), [](const StringObjectException &w) {
        return w.string.find("Filament shrinkage will not be used") != std::string::npos;
    }));
}

TEST_CASE("Filament shrinkage compensation counts the wipe tower filament next to a mixed slot", "[MixedFilament][Print][Regression]")
{
    // The object prints only with the mixed slot of filaments 1 and 2 (both 90 %). The wipe tower
    // filament 3 (100 %) may be flushed into the object, so the compensation is off.
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, { "#FF0000", "#00FF00" });
    const unsigned int virtual_id = mgr.filament_id_from_mixed_index(0, 3);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(3);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.4,0.4" },
        { "filament_diameter", "1.75,1.75,1.75" },
        { "wall_filament", std::to_string(virtual_id) },
        { "sparse_infill_filament", std::to_string(virtual_id) },
        { "solid_infill_filament", std::to_string(virtual_id) },
        { "mixed_filament_definitions", mgr.serialize_custom_entries() },
        { "enable_prime_tower", "1" },
        { "wipe_tower_filament", "3" },
        { "prime_tower_width", "35" },
        { "wipe_tower_x", "50" },
        { "wipe_tower_y", "50" },
        { "filament_shrink", "90%,90%,100%" },
        { "xy_contour_compensation", "0" },
        { "layer_change_gcode", "G92 E0\n" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "enable_support", "0" },
        { "sparse_infill_density", "0" },
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = { "#FF0000", "#00FF00", "#0000FF" };

    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->add_volume(make_cube(20., 20., 20.));
    object->config.set_key_value("extruder", new ConfigOptionInt(int(virtual_id)));
    object->add_instance()->set_offset(Vec3d(90., 90., 0.));
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    print.process();

    const PrintObject &print_object = *print.objects().front();
    const BoundingBox extents = get_extents(print_object.get_layer(int(print_object.layer_count() / 2))->lslices);
    CHECK_THAT(unscale<double>(extents.size().x()), Catch::Matchers::WithinAbs(20., 0.01));
    std::vector<StringObjectException> warnings;
    CHECK(print.validate(&warnings).string.empty());
    CHECK(std::any_of(warnings.begin(), warnings.end(), [](const StringObjectException &w) {
        return w.string.find("Filament shrinkage will not be used") != std::string::npos;
    }));
}

// Orca #17232: validate() numbers the instances through sort_object_instances_by_model_order(print, true). Copies of
// one object used to share one order key, and print.objects() does not list them in list order: every second copy
// is rotated here, which splits them into separate PrintObjects. The G-code export prints in the order those numbers
// assign. Upstream's test_data init_print() takes an instance count; ours does not, so the copies are added here.
TEST_CASE("By-layer As object list keeps copies of one object in their list order", "[Print]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence", "by layer" },
        { "print_order",    "as_obj_list" },
        { "skirt_loops",    0 },
    });
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0\n")); // validate() relative-E reset

    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->name = "copies.stl";
    object->add_volume(make_cube(5, 5, 2));
    for (size_t k = 0; k < 200; ++k) {
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(10. + 12. * double(k % 15), 10. + 12. * double(k / 15), 0.));
        if (k % 2 != 0)
            instance->set_rotation(Vec3d(0., 0., PI / 2));
    }
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    REQUIRE(print.objects().size() > 1);

    std::vector<StringObjectException> warnings;
    const StringObjectException error = print.validate(&warnings);
    INFO(error.string);
    REQUIRE(error.string.empty());

    // validate() numbered the instances it ordered; copies must be numbered in list order.
    const ModelInstancePtrs &copies = print.model().objects.front()->instances;
    for (size_t k = 0; k < copies.size(); ++k) {
        CAPTURE(k);
        REQUIRE(copies[k]->arrange_order == int(k + 1));
    }

    // The As object list path of the G-code export orders the instances from those numbers.
    const std::vector<const PrintInstance *> ordered = sort_object_instances_by_model_order(print);
    REQUIRE(ordered.size() == copies.size());
    for (size_t k = 0; k < copies.size(); ++k) {
        CAPTURE(k);
        REQUIRE(ordered[k]->model_instance == copies[k]);
    }
}

// Orca #16491: the height ranges are uncompensated print heights; their layer height and their settings both
// follow the Z shrinkage compensation.
// A 20 mm cube on the bed with a height range override.
static ModelObject* cube_with_height_range(Model &model, const t_layer_height_range &range, DynamicPrintConfig &&range_config)
{
    ModelObject *object = model.add_object();
    object->add_volume(make_cube(20., 20., 20.));
    // Every layer range must carry a layer_height (see layer_height_profile_from_ranges).
    object->layer_config_ranges[range].assign_config(std::move(range_config));
    object->add_instance()->set_offset(Vec3d(90., 90., 0.));
    object->ensure_on_bed();
    return object;
}

static DynamicPrintConfig height_range_test_config(double shrinkage_z)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "filament_shrinkage_compensation_z", shrinkage_z },
        { "layer_height", 0.2 },
        { "initial_layer_print_height", 0.2 },
        { "precise_z_height", false },
        { "sparse_infill_density", "15%" },
    });
    return config;
}

// The 0.1 mm / 50 % height range [10, 15] has to print both its layer height and its infill from 10 * 100 / z
// up to 15 * 100 / z of the object.
static void check_thin_dense_height_range(const PrintObject &print_object, double shrinkage_z)
{
    size_t mismatched = 0;
    double first_dense_z = -1.;
    for (const Layer *layer : print_object.layers()) {
        const bool thin  = layer->height < 0.15;
        const bool dense = std::any_of(layer->regions().begin(), layer->regions().end(), [](const LayerRegion *region) {
            return ! region->slices.empty() && region->region().config().sparse_infill_density.value > 40.;
        });
        if (thin != dense)
            ++ mismatched;
        if (dense && first_dense_z < 0.)
            first_dense_z = layer->slice_z;
    }
    CHECK(mismatched == 0);
    CHECK_THAT(first_dense_z, Catch::Matchers::WithinAbs(10. * 100. / shrinkage_z, 0.2));
}

static DynamicPrintConfig thin_dense_height_range()
{
    DynamicPrintConfig range;
    range.set_key_value("layer_height", new ConfigOptionFloat(0.1));
    range.set_key_value("sparse_infill_density", new ConfigOptionPercent(50));
    return range;
}

TEST_CASE("A height range above the object keeps its layer height up to the compensated top", "[Print][Shrinkage][Regression]")
{
    // The range [10, 100] covers the top of the 20 mm cube, which the Z shrinkage compensation moves to 20 * 100 / z.
    const double z = GENERATE(95., 105.);
    DynamicPrintConfig range;
    range.set_key_value("layer_height", new ConfigOptionFloat(0.1));
    Model model;
    cube_with_height_range(model, { 10., 100. }, std::move(range));
    Print print;
    print.apply(model, height_range_test_config(z));
    print.process();

    const PrintObject &print_object = *print.objects().front();
    CHECK_THAT(print_object.layers().back()->print_z, Catch::Matchers::WithinAbs(20. * 100. / z, 0.1));
    const size_t thick_layers_in_range = std::count_if(print_object.layers().begin(), print_object.layers().end(),
        [z](const Layer *layer) { return layer->slice_z > 11. * 100. / z && layer->height > 0.15; });
    CHECK(thick_layers_in_range == 0);
}

TEST_CASE("Height range settings apply where the height range prints", "[Print][Shrinkage][Regression]")
{
    // The range [10, 15] prints with 0.1 mm layers and 50 % infill. The Z shrinkage compensation moves both
    // to 10 * 100 / z ... 15 * 100 / z.
    const double z = GENERATE(100., 95., 105.);
    Model model;
    cube_with_height_range(model, { 10., 15. }, thin_dense_height_range());
    Print print;
    print.apply(model, height_range_test_config(z));
    print.process();

    check_thin_dense_height_range(*print.objects().front(), z);
}

TEST_CASE("Height range settings follow a Z shrinkage change that comes with a modifier change", "[Print][Shrinkage][Regression]")
{
    // Adding a modifier lets Print::apply() reuse the cached regions; the cached height ranges were
    // compensated for the old Z shrinkage.
    Model model;
    ModelObject *object = cube_with_height_range(model, { 10., 15. }, thin_dense_height_range());
    Print print;
    print.apply(model, height_range_test_config(100.));
    print.process();

    DynamicPrintConfig modifier_config;
    modifier_config.set_key_value("wall_loops", new ConfigOptionInt(3));
    object->add_volume(make_cube(5., 5., 5.), ModelVolumeType::PARAMETER_MODIFIER, false)->config.apply(modifier_config);
    print.apply(model, height_range_test_config(95.));
    print.process();

    check_thin_dense_height_range(*print.objects().front(), 95.);
}

// ---------------------------------------------------------------------------
// Orca #14112: Print::validate() warning collection
//
// validate() returns its warnings in a vector. The warning paths deliberately
// differ in how many entries they produce; these tests pin down each behaviour:
//   * independent checks    -> stack (one entry each)
//   * motion-ability        -> coalesce into one (mutually exclusive, gated)
//   * null warnings pointer -> no-op, no crash, no blocking error
// ---------------------------------------------------------------------------
namespace {

// Build `n` 20mm cubes (spread apart, or stacked at the origin when `overlap`) into
// `model`/`print` and apply `config`, leaving the print ready to validate(). No slicing needed.
void validate_build_cubes(Slic3r::Model& model, Slic3r::Print& print, DynamicPrintConfig config, int n, bool overlap)
{
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0\n")); // validate() relative-E reset

    for (int i = 0; i < n; ++i) {
        ModelObject* object = model.add_object();
        object->add_volume(Slic3r::Test::mesh(TestMesh::cube_20x20x20));
        ModelInstance* inst = object->add_instance();
        inst->set_offset(Vec3d(overlap ? 0.0 : i * 60.0, 0.0, 0.0));
    }
    for (ModelObject* mo : model.objects) {
        mo->ensure_on_bed();
        print.auto_assign_extruders(mo);
    }
    print.apply(model, config);
}

// Build cubes and run validate(), collecting warnings; returns the blocking error.
// The Model dies on return, so callers must not touch a warning's `object` pointer;
// use validate_build_cubes() with a test-scope Model/Print for that.
StringObjectException validate_cubes(const DynamicPrintConfig& config,
                                     std::vector<StringObjectException>& warnings,
                                     int n = 1, bool overlap = false)
{
    Slic3r::Model model;
    Slic3r::Print print;
    validate_build_cubes(model, print, config, n, overlap);
    return print.validate(&warnings);
}

size_t count_opt_key(const std::vector<StringObjectException>& warnings, const std::string& key)
{
    return std::count_if(warnings.begin(), warnings.end(),
        [&](const StringObjectException& w) { return w.opt_key == key; });
}

// Make `default_acceleration` exceed the machine's extruding-acceleration limit.
void trigger_acceleration_warning(DynamicPrintConfig& c)
{
    c.set_key_value("machine_max_acceleration_extruding", new ConfigOptionFloats{ 100. });
    c.set_key_value("default_acceleration", new ConfigOptionFloats{ 100000. });
}

// Make `default_jerk` exceed the machine's jerk limit (junction deviation off so
// the jerk check is not skipped).
void trigger_jerk_warning(DynamicPrintConfig& c)
{
    c.set_key_value("machine_max_junction_deviation", new ConfigOptionFloats{ 0. });
    c.set_key_value("machine_max_jerk_x", new ConfigOptionFloats{ 1. });
    c.set_key_value("machine_max_jerk_y", new ConfigOptionFloats{ 1. });
    c.set_key_value("default_jerk", new ConfigOptionFloats{ 9999. });
}

// Precise outer wall is ignored unless the wall sequence is inner-outer.
void trigger_precise_wall_warning(DynamicPrintConfig& c)
{
    c.set_key_value("precise_outer_wall", new ConfigOptionBool(true));
    c.set_key_value("wall_sequence", new ConfigOptionEnum<WallSequence>(WallSequence::OuterInner));
}

} // namespace

TEST_CASE("Print::validate stacks independent warnings", "[Print][validate]")
{
    // Two unrelated checks (region precise-wall + machine acceleration) must each
    // contribute their own entry.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    trigger_precise_wall_warning(config);
    trigger_acceleration_warning(config);

    std::vector<StringObjectException> warnings;
    StringObjectException err = validate_cubes(config, warnings);

    CHECK(err.string.empty());
    CHECK(warnings.size() >= 2);
    CHECK(count_opt_key(warnings, "precise_outer_wall") == 1);  // jump-to key is preserved
    for (const auto& w : warnings)
        CHECK(w.is_warning);                                   // every collected entry is a warning
}

TEST_CASE("Print::validate coalesces motion-ability warnings into one", "[Print][validate]")
{
    // The jerk/junction/acceleration checks are mutually exclusive (gated on a shared
    // key), so adding a second motion trigger must NOT add a second warning.
    DynamicPrintConfig accel_only = DynamicPrintConfig::full_print_config();
    trigger_acceleration_warning(accel_only);
    std::vector<StringObjectException> w_accel;
    CHECK(validate_cubes(accel_only, w_accel).string.empty());

    DynamicPrintConfig accel_and_jerk = DynamicPrintConfig::full_print_config();
    trigger_acceleration_warning(accel_and_jerk);
    trigger_jerk_warning(accel_and_jerk);
    std::vector<StringObjectException> w_both;
    CHECK(validate_cubes(accel_and_jerk, w_both).string.empty());

    CHECK(w_accel.size() >= 1);
    CHECK(w_both.size() == w_accel.size());  // the extra motion trigger collapses into the same warning
}

namespace {
// Two filaments, one 20 mm cube printed with filament `cube_filament` (1-based), and the given flow ratios.
// tool_change_filament (1-based, 0 = none) adds a "Change filament" custom G-code at z 5 mm on the plate.
StringObjectException validate_flow_ratios(const std::vector<double> &flow_ratios, int cube_filament, int tool_change_filament = 0)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = false;
    config.option<ConfigOptionFloats>("filament_flow_ratio")->values = flow_ratios;
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0\n")); // validate() relative-E reset

    Slic3r::Model model;
    Slic3r::Print print;
    ModelObject  *object = model.add_object();
    object->add_volume(Slic3r::Test::mesh(TestMesh::cube_20x20x20));
    object->add_instance()->set_offset(Vec3d(80., 40., 0.));
    object->ensure_on_bed();
    object->config.set("extruder", cube_filament);
    if (tool_change_filament > 0)
        model.plates_custom_gcodes[model.curr_plate_index].gcodes.push_back(
            CustomGCode::Item{ 5., CustomGCode::ToolChange, tool_change_filament, "", "" });
    print.apply(model, config);
    std::vector<StringObjectException> warnings;
    return print.validate(&warnings);
}
} // namespace

// ORCA #16719: a flow ratio of 0 used to write NaN extrusion lengths; validation now refuses it.
TEST_CASE("Print::validate refuses a used filament with a flow ratio of 0", "[Print][validate][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.option<ConfigOptionFloats>("filament_flow_ratio")->values = {0.};

    std::vector<StringObjectException> warnings;
    StringObjectException err = validate_cubes(config, warnings);

    CHECK_FALSE(err.string.empty());
    CHECK_FALSE(err.is_warning);
    CHECK(err.opt_key == "filament_flow_ratio");
}

TEST_CASE("Print::validate ignores a flow ratio of 0 on an unused filament", "[Print][validate]")
{
    // The cube prints with filament 1, so filament 2's ratio is never used.
    StringObjectException err = validate_flow_ratios({1., 0.}, 1);
    CHECK(err.string.empty());
}

TEST_CASE("Print::validate refuses a flow ratio of 0 on the filament the plate prints", "[Print][validate][Regression]")
{
    StringObjectException err = validate_flow_ratios({1., 0.}, 2);
    CHECK(err.opt_key == "filament_flow_ratio");
    CHECK(err.string.find("filament 2") != std::string::npos);
}

// Edge: without flow variants, GCode::_extrude scales and divides every extrusion by filament 1's ratio
// (ResolvedFilamentFlow::uncached_flow_ratio keeps get_at(0)), so a 0 there still writes NaN for a plate
// that prints only filament 2.
TEST_CASE("Print::validate refuses filament 1's flow ratio of 0 while flow variants are off", "[Print][validate][Regression]")
{
    StringObjectException err = validate_flow_ratios({0., 1.}, 2);
    CHECK(err.opt_key == "filament_flow_ratio");
    CHECK(err.string.find("filament 1") != std::string::npos);
}

// Edge (Fable review of #759): a filament reached only by a "Change filament" custom G-code extrudes too.
TEST_CASE("Print::validate refuses a flow ratio of 0 on a filament only a custom tool change uses", "[Print][validate][Regression]")
{
    StringObjectException err = validate_flow_ratios({1., 0.}, 1, 2);
    CHECK(err.opt_key == "filament_flow_ratio");
    CHECK(err.string.find("filament 2") != std::string::npos);
}

// Ported from OrcaSlicer #18109.
TEST_CASE("Print::validate refuses a plate temperature of 0 only on Bambu Lab printers", "[Print][validate][Regression]")
{
    // Filament presets use 0 to mark an unsupported plate type; other printers also use it to print on an unheated bed.
    const bool bbl = GENERATE(false, true);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("support_multi_bed_types", new ConfigOptionBool(true));
    config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(btPTE));
    config.set_key_value("textured_plate_temp", new ConfigOptionInts{ 0 });
    config.set_key_value("textured_plate_temp_initial_layer", new ConfigOptionInts{ 0 });

    Slic3r::Model model;
    Slic3r::Print print;
    print.is_BBL_printer() = bbl;
    validate_build_cubes(model, print, config, /*n=*/1, /*overlap=*/false);
    std::vector<StringObjectException> warnings;
    const StringObjectException err = print.validate(&warnings);

    const auto is_bed_type = [](const StringObjectException& e) { return e.type == STRING_EXCEPT_FILAMENT_NOT_MATCH_BED_TYPE; };
    const auto bed_type_warnings = std::count_if(warnings.begin(), warnings.end(), is_bed_type);
    INFO("BBL " << bbl << ", error: " << err.string);
    if (bbl) {
        CHECK(is_bed_type(err));
        CHECK(bed_type_warnings == 0);
    } else {
        CHECK(err.string.empty());
        CHECK(bed_type_warnings == 1);
        for (const StringObjectException& w : warnings)
            if (is_bed_type(w))
                CHECK(w.is_warning);
    }
}

TEST_CASE("Print::validate accepts non-zero flow ratios", "[Print][validate]")
{
    CHECK(validate_flow_ratios({0.95, 1.05}, 2).string.empty());
}

TEST_CASE("Print::validate accepts a thin bridge as wide as the layer is tall", "[Print][validate][Regression]")
{
    const auto [bridge_line_width, rejected] = GENERATE(table<const char *, bool>({ { "100%", false }, { "0.15", true } }));

    // 0.2 mm layers on a 0.2 mm nozzle, without thick bridges.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "nozzle_diameter",            "0.2" },
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "thick_bridges",              "0" },
        { "bridge_line_width",          bridge_line_width },
    });

    std::vector<StringObjectException> warnings;
    const StringObjectException err = validate_cubes(config, warnings);

    if (rejected)
        CHECK(err.opt_key == "bridge_line_width");
    else
        CHECK(err.string.empty());
}

TEST_CASE("Print::validate tolerates a null warnings pointer", "[Print][validate]")
{
    // Callers may pass no warnings sink: a warning-producing config must not crash
    // and must still return without a blocking error.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    trigger_precise_wall_warning(config);
    trigger_acceleration_warning(config);

    Slic3r::Model model;
    Slic3r::Print print;
    validate_build_cubes(model, print, config, /*n=*/1, /*overlap=*/false);

    StringObjectException err = print.validate();  // warnings == nullptr
    CHECK(err.string.empty());
}

TEST_CASE("Print::validate concatenates layered-clearance collisions into one warning", "[Print][validate]")
{
    // Orca #12122: in by-layer mode, layered_print_cleareance_valid folds every too-close instance
    // into a single warning entry (newline-joined), unlike the per-check stacking above. Isolate
    // that entry by type so unrelated default-config warnings don't affect the assertion.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();

    // Model/Print live in the test scope: the warning's `object` points into the Model.
    Slic3r::Model model;
    Slic3r::Print print;
    validate_build_cubes(model, print, config, /*n=*/3, /*overlap=*/true);

    std::vector<StringObjectException> warnings;
    StringObjectException err = print.validate(&warnings);

    CHECK(err.string.empty());
    auto is_layered = [](const StringObjectException& w) {
        return w.type == STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT; };
    REQUIRE(std::count_if(warnings.begin(), warnings.end(), is_layered) == 1);  // 3 objects, 2 collisions, 1 entry
    auto it = std::find_if(warnings.begin(), warnings.end(), is_layered);
    CHECK(it->string.find('\n') != std::string::npos);  // the collisions were concatenated
    // The jump target is one ModelInstance, not the whole object.
    CHECK(dynamic_cast<const ModelInstance*>(it->object) != nullptr);
}

TEST_CASE("Print::validate flags each of several overlapping instances of one object", "[Print][validate]")
{
    // Orca #12122: instances of ONE object that overlap are reported too, and name an instance.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0\n"));

    Slic3r::Model model;
    ModelObject* object = model.add_object();
    object->add_volume(Slic3r::Test::mesh(TestMesh::cube_20x20x20));
    for (int i = 0; i < 2; ++i)
        object->add_instance()->set_offset(Vec3d(i * 5.0, 0.0, 0.0));
    object->ensure_on_bed();
    Slic3r::Print print;
    print.auto_assign_extruders(object);
    print.apply(model, config);

    std::vector<StringObjectException> warnings;
    CHECK(print.validate(&warnings).string.empty());
    auto it = std::find_if(warnings.begin(), warnings.end(), [](const StringObjectException& w) {
        return w.type == STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT; });
    REQUIRE(it != warnings.end());
    CHECK(dynamic_cast<const ModelInstance*>(it->object) != nullptr);
}

// Bambu #12861: identical objects share sliced layers only when their layers sit in the same place.
// Layers are stored relative to PrintObject::center_offset(), which follows the first instance of each
// ModelObject. Two copies of one mesh can then get PrintObjects with the same trafo but a different
// center_offset; sharing the layers between them printed one copy in the wrong place.
TEST_CASE("Print: shared layers need the same center offset, not only the same trafo", "[Print][SharedObject][Regression]")
{
    Model model;
    // A right-triangle prism: not point-symmetric, so the centre of its XY bounding box is not the image of the
    // original box centre once it is rotated about Z by an angle other than a multiple of 90 degrees.
    // (A cube would pass either way: rotating its box centre gives the box centre of the rotated cube.)
    indexed_triangle_set prism;
    prism.vertices = { {0.f, 0.f, 0.f}, {30.f, 0.f, 0.f}, {0.f, 10.f, 0.f}, {0.f, 0.f, 10.f}, {30.f, 0.f, 10.f}, {0.f, 10.f, 10.f} };
    prism.indices  = { {0, 2, 1}, {3, 4, 5}, {0, 1, 4}, {0, 4, 3}, {1, 2, 5}, {1, 5, 4}, {2, 0, 3}, {2, 3, 5} };
    ModelObject *a = model.add_object();
    a->name        = "A";
    // Model::add_object(const ModelObject&) gives the copies an "extruder" key; give A the same one, or no object shares.
    a->config.set_key_value("extruder", new ConfigOptionInt(1));
    a->add_volume(TriangleMesh(prism));
    a->add_instance()->set_offset(Vec3d(40., 40., 0.));
    a->ensure_on_bed();

    // B is a copy of A (same mesh, volumes and settings) whose first instance is turned by 30 degrees.
    // Its second, unrotated instance gets a PrintObject with A's trafo but a rotated center_offset.
    ModelObject *b = model.add_object(*a);
    b->name        = "B";
    b->instances.front()->set_offset(Vec3d(100., 40., 0.));
    b->instances.front()->set_rotation(Vec3d(0., 0., PI / 6.));
    b->add_instance()->set_offset(Vec3d(40., 100., 0.));
    b->ensure_on_bed();

    // C is a plain copy of A elsewhere on the bed: same trafo and same center_offset, so it must still share.
    ModelObject *c = model.add_object(*a);
    c->name        = "C";
    c->instances.front()->set_offset(Vec3d(100., 100., 0.));
    c->ensure_on_bed();

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    Print print;
    for (ModelObject *obj : model.objects)
        print.auto_assign_extruders(obj);
    print.apply(model, config);
    print.process();

    bool same_trafo_other_offset = false;
    for (const PrintObject *o1 : print.objects())
        for (const PrintObject *o2 : print.objects())
            if (o1 != o2 && o1->trafo().matrix() == o2->trafo().matrix() && o1->center_offset() != o2->center_offset())
                same_trafo_other_offset = true;
    // Without such a pair this test would not exercise the fix.
    REQUIRE(same_trafo_other_offset);

    size_t num_shared = 0;
    for (const PrintObject *obj : print.objects()) {
        if (const PrintObject *shared = obj->get_shared_object()) {
            ++num_shared;
            CAPTURE(obj->model_object()->name, shared->model_object()->name);
            CHECK(obj->center_offset() == shared->center_offset());
        }
    }
    // Layer sharing itself must still happen (C with A), otherwise the check above proves nothing.
    REQUIRE(num_shared >= 1);
}

namespace {

// Orca #17000. The slicing parameters of an object printed with one filament, on a printer whose first
// extruder allows layers up to 0.32 mm and the second one up to 0.28 mm. The layers are 0.2 mm, within both.
SlicingParameters slicing_parameters_on_filament(unsigned int filament, const char *nozzle_assignment = nullptr)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        { "nozzle_diameter",   "0.4,0.4" },
        { "filament_diameter", "1.75,1.75" },
        { "min_layer_height",  "0.08,0.08" },
        { "max_layer_height",  "0.32,0.28" },
        { "layer_height",      0.2 },
        { "enable_support",    0 },
        { "raft_layers",       0 },
    });
    if (nozzle_assignment)
        config.set_deserialize_strict({ { "filament_nozzle_assignment", nozzle_assignment } });
    PrintConfig       print_config;
    PrintObjectConfig object_config;
    print_config.apply(config, true);
    object_config.apply(config, true);
    // The extruders of an object are 0-based.
    return SlicingParameters::create_from_config(print_config, object_config, 20., { filament - 1 }, Vec3d(1., 1., 1.));
}

// One vase object made of a 20 mm cube and a separate 5 mm column in the same volume, so a spiral
// (largest contour) slice keeps one island while a regular slice keeps two. Its 6-12 mm range only
// changes the outer wall speed, which splits the object into regions that are not perimeter compatible
// while it still prints a single filament.
void init_vase_with_height_range(Print &print, Model &model, DynamicPrintConfig config, const DynamicPrintConfig &range)
{
    config.set_deserialize_strict({
        { "spiral_mode",           "1" },
        { "wall_loops",            "1" },
        { "top_shell_layers",      "0" },
        { "sparse_infill_density", "0" },
        { "layer_change_gcode",    "G92 E0\n" },
    });
    TriangleMesh mesh   = make_cube(20., 20., 20.);
    TriangleMesh column = make_cube(5., 5., 20.);
    column.translate(30.f, 0.f, 0.f);
    mesh.merge(column);
    ModelObject *object = model.add_object();
    object->add_volume(std::move(mesh));
    // Like the GUI, every height range carries its own layer_height (layer_height_profile_from_ranges reads it).
    DynamicPrintConfig range_config = range;
    if (! range_config.has("layer_height"))
        range_config.set_key_value("layer_height", new ConfigOptionFloat(config.opt_float("layer_height")));
    object->layer_config_ranges[{ 6., 12. }].assign_config(range_config);
    object->add_instance()->set_offset(Vec3d(80., 80., 0.));
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
}

} // namespace

TEST_CASE("An object takes the layer height limits of the extruder of its own filament", "[Print][PerNozzle]")
{
    CHECK_THAT(slicing_parameters_on_filament(1).max_layer_height, Catch::Matchers::WithinAbs(0.32, EPSILON));
    CHECK_THAT(slicing_parameters_on_filament(2).max_layer_height, Catch::Matchers::WithinAbs(0.28, EPSILON));
    // Edge: the limits follow the filament -> nozzle mapping, not the filament index.
    CHECK_THAT(slicing_parameters_on_filament(1, "2,1").max_layer_height, Catch::Matchers::WithinAbs(0.28, EPSILON));
    CHECK_THAT(slicing_parameters_on_filament(2, "2,1").max_layer_height, Catch::Matchers::WithinAbs(0.32, EPSILON));
}

TEST_CASE("equal_layering ignores the variable layer height limits", "[Print][PerNozzle]")
{
    const SlicingParameters a = slicing_parameters_on_filament(1);
    const SlicingParameters b = slicing_parameters_on_filament(2);
    REQUIRE(a.max_layer_height != b.max_layer_height);
    CHECK(equal_layering(a, b));
    SlicingParameters c = b;
    c.layer_height = 0.16;
    CHECK_FALSE(equal_layering(a, c));
}

// The limits only bound a variable layer height, so with fixed 0.2 mm layers both objects share every layer.
TEST_CASE("Objects on extruders with different layer height limits can share a prime tower", "[Print][PerNozzle]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.set_deserialize_strict({
        { "nozzle_diameter",    "0.4,0.4,0.4" },
        { "filament_diameter",  "1.75,1.75,1.75" },
        { "min_layer_height",   "0.08,0.08,0.08" },
        { "max_layer_height",   "0.32,0.28,0.28" },
        { "layer_height",       0.2 },
        { "enable_support",     0 },
        { "enable_prime_tower", 1 },
        { "printable_area",     "0x0,250x0,250x250,0x250" },
        { "wipe_tower_x",       "170" },
        { "wipe_tower_y",       "170" },
        { "layer_change_gcode", "G92 E0\n" },
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = { "#FF0000", "#00FF00", "#0000FF" };

    Model model;
    const int filaments[] = { 1, 3 };
    for (size_t i = 0; i < 2; ++ i) {
        ModelObject *object = model.add_object();
        object->add_volume(make_cube(20., 20., 20.));
        object->config.set_key_value("extruder", new ConfigOptionInt(filaments[i]));
        object->add_instance()->set_offset(Vec3d(60. + 40. * double(i), 80., 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    REQUIRE(print.objects().size() == 2);
    REQUIRE(print.objects()[0]->slicing_parameters().max_layer_height != print.objects()[1]->slicing_parameters().max_layer_height);
    const StringObjectException error = print.validate();
    INFO(error.string);
    // Explicit bed and a tower clear of both cubes, so no earlier validation stage can mask the layering rule:
    // the whole validation must pass.
    CHECK(error.string.empty());
}

TEST_CASE("Spiral vase allows a height range that keeps one filament", "[Print][SpiralVase][Regression]")
{
    DynamicPrintConfig range;
    // outer_wall_speed is per extruder in Edge (ConfigOptionFloats).
    range.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 25. }));
    Print print;
    Model model;
    init_vase_with_height_range(print, model, two_filament_config(false, false), range);
    const StringObjectException error = print.validate();
    INFO(error.string);
    REQUIRE(error.string.empty());

    // Orca #17154: the layers in and around the range are sliced in the spiral (largest contour) mode too.
    REQUIRE_NOTHROW(print.process());
    const PrintObject &object = *print.objects().front();
    for (const double z : { 4., 9., 16. }) {
        const Layer *layer = object.get_layer_at_printz(z, 0.16);
        REQUIRE(layer != nullptr);
        INFO("z " << z);
        CHECK(layer->lslices.size() == 1);
    }
}

TEST_CASE("Spiral vase still refuses a height range that prints a second filament", "[Print][SpiralVase]")
{
    DynamicPrintConfig range;
    range.set_key_value("wall_filament", new ConfigOptionInt(2));
    Print print;
    Model model;
    init_vase_with_height_range(print, model, two_filament_config(false, false), range);
    const StringObjectException error = print.validate();
    INFO(error.string);
    CHECK(error.opt_key == "spiral_mode");
    CHECK(error.string.find("more than one materials") != std::string::npos);
}

TEST_CASE("Spiral vase still refuses an Edge mixed filament", "[Print][SpiralVase]")
{
    DynamicPrintConfig range;
    // outer_wall_speed is per extruder in Edge (ConfigOptionFloats).
    range.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 25. }));
    Print print;
    Model model;
    // Mixed walls: object_extruders() expands the virtual filament into both physical components.
    init_vase_with_height_range(print, model, two_filament_config(false, true), range);
    const StringObjectException error = print.validate();
    INFO(error.string);
    CHECK(error.opt_key == "spiral_mode");
    CHECK(error.string.find("more than one materials") != std::string::npos);
}

// Orca #16900: a finished export is reused, so a renamed plate needs the export step invalidated.
// Orca #17680: tree supports are clipped to the bed shape at the first instance, normal supports are not.
TEST_CASE("Moving an object regenerates its supports only where they depend on the position", "[Print][Support][Regression]")
{
    const std::string support_type = GENERATE(as<std::string>{}, "tree(auto)", "normal(auto)");
    CAPTURE(support_type);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    // init_print may turn gcode_comments on in its own copy, so the re-apply below differs in the position only.
    config.set_deserialize_strict({ { "enable_support", 1 }, { "support_type", support_type }, { "gcode_comments", 1 } });
    Print print;
    Model model;
    init_print({ TestMesh::overhang }, print, model, config);
    print.process();
    REQUIRE(print.objects().front()->is_step_done(posSupportMaterial));

    // Tree supports follow the first instance only, so a copy beside it keeps them.
    ModelInstance &instance = *model.objects.front()->instances.front();
    model.objects.front()->add_instance(instance)->set_offset(instance.get_offset() + Vec3d(60., 0., 0.));
    print.apply(model, config);
    CHECK(print.objects().front()->is_step_done(posSupportMaterial));

    instance.set_offset(instance.get_offset() + Vec3d(10., 0., 0.));
    print.apply(model, config);
    CHECK(print.objects().front()->is_step_done(posSupportMaterial) == (support_type == "normal(auto)"));
}

TEST_CASE("Plate name reaches the G-code once G-code export is invalidated", "[Print][PlateName]")
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, {{"machine_start_gcode", "; Plate {plate_name}"}});
    print.set_status_silent();

    const auto export_and_read = [&print]() {
        print.process();
        const boost::filesystem::path out = scratch_path(".gcode");
        print.export_gcode(out.string(), nullptr, nullptr);
        boost::nowide::ifstream in(out.string());
        std::string gcode((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        boost::nowide::remove(out.string().c_str());
        return gcode;
    };

    print.set_plate_name("First");
    CHECK(export_and_read().find("; Plate First") != std::string::npos);
    REQUIRE(print.finished());

    // Renaming alone keeps the old export.
    print.set_plate_name("Second");
    CHECK(print.finished());

    // Invalidating the export step re-emits the name without re-slicing.
    print.set_gcode_file_invalidated();
    CHECK_FALSE(print.finished());
    CHECK(print.objects().front()->is_step_done(posSlice));
    const std::string regenerated = export_and_read();
    CHECK(regenerated.find("; Plate Second") != std::string::npos);
    CHECK(regenerated.find("; Plate First") == std::string::npos);
}

// Orca #17240: the GUI resets infill, walls and top shells in the global config only, so a height range
// can still override them; Print::validate() warns about the object instead of printing a broken vase.
TEST_CASE("Spiral vase mode warns about a height range that overrides infill, walls or top shells", "[Print][SpiralVase]")
{
    struct Case { const char *opt_key; };
    const auto check = [](const std::string &opt_key) {
        DynamicPrintConfig range;
        if (opt_key.empty())
            range.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 25. }));
        else if (opt_key == "sparse_infill_density")
            range.set_key_value(opt_key, new ConfigOptionPercent(13.));
        else if (opt_key == "wall_loops")
            range.set_key_value(opt_key, new ConfigOptionInt(2));
        else
            range.set_key_value(opt_key, new ConfigOptionInt(3));
        Print print;
        Model model;
        init_vase_with_height_range(print, model, two_filament_config(false, false), range);
        std::vector<StringObjectException> warnings;
        INFO(opt_key);
        REQUIRE(print.validate(&warnings).string.empty());
        const PrintObject *object = print.objects().front();
        const auto         warning = std::find_if(warnings.begin(), warnings.end(),
                                                  [object](const StringObjectException &w) { return w.object == object && w.string.find("Spiral vase mode needs") != std::string::npos; });
        if (opt_key.empty()) {
            CHECK(warning == warnings.end());
        } else {
            REQUIRE(warning != warnings.end());
            CHECK(warning->opt_key == opt_key);
        }
    };
    check("");
    check("sparse_infill_density");
    check("wall_loops");
    check("top_shell_layers");
}

// Orca #17095: the background thread drops its own export when an in-place edit of the file fails. The print's
// cancel callback stops that thread and waits for it, so the invalidation must not call it.
TEST_CASE("An export the background thread invalidates is written again without re-slicing", "[Print][PlateName]")
{
    // Declared before the print, whose destructor calls the cancel callback too.
    bool cancel_called = false;
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model);
    print.set_status_silent();
    print.set_cancel_callback([&cancel_called]() { cancel_called = true; });

    const boost::filesystem::path out = scratch_path(".gcode");
    print.process();
    print.export_gcode(out.string(), nullptr, nullptr);
    REQUIRE(print.finished());
    // What a post-processing script that failed half way leaves in the file.
    {
        boost::nowide::ofstream half(out.string(), std::ios::app);
        half << "; half edited\n";
    }

    print.invalidate_gcode_export_from_worker();
    CHECK_FALSE(print.finished());
    CHECK_FALSE(cancel_called);
    CHECK(print.objects().front()->is_step_done(posSlice));

    print.process();
    print.export_gcode(out.string(), nullptr, nullptr);
    CHECK(print.finished());
    boost::nowide::ifstream in(out.string());
    const std::string gcode((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    boost::nowide::remove(out.string().c_str());
    CHECK(gcode.find("; half edited") == std::string::npos);
}

TEST_CASE("Sequential printing keeps copies of one object in their list order", "[Print]")
{
    // Every copy of an object shares its object index, so ordering by that alone leaves the copies to
    // the sort, which shuffles them once there are enough. Nothing here comes near the rod: 200 copies
    // of a part lower than the nozzle, on a grid, so nothing needs reordering.
    // Edge: init_print always arranges, so the copies are placed by hand and applied like the
    // Print::validate helper cases in this file.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence",     "by object" },
        { "skirt_loops",        0 },
        { "layer_change_gcode", "G92 E0\n" } // validate() relative-E reset
    });
    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->add_volume(make_cube(5., 5., 2.));
    for (int k = 0; k < 200; ++k) {
        ModelInstance *inst = object->add_instance();
        inst->set_offset(Vec3d(10. + 12. * double(k % 15), 10. + 12. * double(k / 15), 0.));
    }
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);

    std::vector<StringObjectException> warnings;
    const StringObjectException error = print.validate(&warnings);
    INFO(error.string);
    REQUIRE(error.string.empty());
    // validate() records the print order on the print's own copy of the model.
    const ModelInstancePtrs &copies = print.model().objects.front()->instances;
    CHECK(std::is_sorted(copies.begin(), copies.end(),
                         [](const ModelInstance *l, const ModelInstance *r) { return l->arrange_order < r->arrange_order; }));
}

TEST_CASE("Sequential printing keeps rotated copies of one object in their list order", "[Print][Orca17286]")
{
    // Copies of one object that differ in rotation get one PrintObject each, and print.objects() lists
    // those groups by transformation. Ordering by the object index alone therefore follows that
    // grouping instead of the object list, and every second copy here prints out of place.
    // The mesh is centred on the object origin, so the rotation turns the footprint in place instead
    // of moving it, and the grid spacing below stays clear of the clearance radius.
    // Edge: init_print always arranges, so the copies are placed by hand as in the case above.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence",     "by object" },
        { "skirt_loops",        0 },
        { "layer_change_gcode", "G92 E0\n" } // validate() relative-E reset
    });
    Print print;
    Model model;
    ModelObject *object = model.add_object();
    TriangleMesh cube = make_cube(5., 5., 2.);
    cube.translate(-2.5f, -2.5f, 0.f);
    object->add_volume(std::move(cube));
    for (int k = 0; k < 200; ++k) {
        ModelInstance *inst = object->add_instance();
        inst->set_offset(Vec3d(10. + 12. * double(k % 15), 10. + 12. * double(k / 15), 0.));
        if (k % 2 != 0)
            inst->set_rotation(Vec3d(0., 0., PI / 2));
    }
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    REQUIRE(print.objects().size() == 2); // one PrintObject per distinct rotation

    std::vector<StringObjectException> warnings;
    const StringObjectException error = print.validate(&warnings);
    INFO(error.string);
    REQUIRE(error.string.empty());

    // validate() numbered the instances it ordered; the copies must be numbered in list order.
    const ModelInstancePtrs &copies = print.model().objects.front()->instances;
    for (size_t k = 0; k < copies.size(); ++k)
        REQUIRE(copies[k]->arrange_order == int(k + 1));

    // The G-code export orders the instances from those numbers.
    const std::vector<const PrintInstance *> ordered = sort_object_instances_by_model_order(print);
    REQUIRE(ordered.size() == copies.size());
    for (size_t k = 0; k < copies.size(); ++k)
        REQUIRE(ordered[k]->model_instance == copies[k]);
}

namespace {
// Edge: init_print always arranges. The by-object cases below need the objects where they put them, so they add
// one box per position, each as its own object, and put it on the bed like init_print does.
ModelObject *add_box_at(Model &model, Print &print, double sx, double sy, double sz, const Vec2d &position)
{
    ModelObject *object = model.add_object();
    object->name += "object.stl";
    object->add_volume(make_cube(sx, sy, sz));
    ModelInstance *instance = object->add_instance();
    instance->set_offset(Vec3d(position.x(), position.y(), 0.));
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    return object;
}
} // namespace

TEST_CASE("Sequential printing prints last a raised object that only clears the lid there", "[Print][Orca17235]")
{
    // A raised object (snap to the bed turned off) whose own height is below the lid but whose top is above
    // it. Only the last object may reach above the lid, so it has to print last, although it comes first in
    // the object list.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence",                   "by object" },
        { "extruder_clearance_height_to_lid", 30 },
        { "extruder_clearance_height_to_rod", 25 },
        { "skirt_loops",                      0 },
        { "layer_change_gcode",               "G92 E0\n" } // validate() relative-E reset
    });
    Print print;
    Model model;
    ModelObject *raised = add_box_at(model, print, 10., 10., 10., Vec2d(40., 40.));
    add_box_at(model, print, 10., 10., 5., Vec2d(140., 140.));
    ModelInstance *instance = raised->instances.front();
    instance->set_offset(instance->get_offset() + Vec3d(0., 0., 25.));
    print.apply(model, config);
    REQUIRE(print.objects().front()->height() <= scale_(30.));
    REQUIRE(print.objects().front()->max_z() > scale_(30.));

    const std::string error = print.validate().string;
    INFO(error);
    CHECK(error.empty());
    // validate() records the print order on the print's own copy of the model.
    const ModelObjectPtrs &objects = print.model().objects;
    CHECK(objects[0]->instances.front()->arrange_order > objects[1]->instances.front()->arrange_order);
}

TEST_CASE("Sequential printing counts a raft toward the height checked against the rod", "[Print][Orca17235]")
{
    // Two 24.8 mm boxes that share a Y band, on a 3 layer raft. The boxes alone stay below the 25 mm rod,
    // but the raft lifts their tops above it, so whichever prints first is in the rod's way while the other
    // one prints.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence",                   "by object" },
        { "extruder_clearance_height_to_rod", 25 },
        { "skirt_loops",                      0 },
        { "raft_layers",                      3 },
        { "layer_change_gcode",               "G92 E0\n" } // validate() relative-E reset
    });
    Print print;
    Model model;
    for (double x : { 40., 150. })
        add_box_at(model, print, 20., 20., 24.8, Vec2d(x, 80.));
    print.apply(model, config);
    REQUIRE(24.8 + print.objects().front()->slicing_parameters().object_print_z_min > 25.);

    const std::string error = print.validate().string;
    INFO(error);
    CHECK(error.find("too tall") != std::string::npos);
}

TEST_CASE("Sequential printing counts a raft toward whether an object is short", "[Print][Orca17445]")
{
    // Objects below nozzle_height only need to clear the nozzle cone, so they may stand close together,
    // and their skirt is kept at its full distance. A raft lifts a 2 mm slab past the 2.5 mm nozzle_height,
    // so the slabs need the toolhead radius between them and the skirt offset of a tall object.
    const bool raft = GENERATE(false, true);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence",            "by object" },
        { "nozzle_height",             2.5 },
        { "extruder_clearance_radius", 40 },
        { "skirt_loops",               1 },
        { "skirt_type",                "perobject" },
        { "raft_layers",               raft ? 3 : 0 },
        { "layer_change_gcode",        "G92 E0\n" } // validate() relative-E reset
    });
    Print print;
    Model model;
    for (double x : { 80., 110. }) // 10 mm apart, within the 40 mm toolhead radius
        add_box_at(model, print, 20., 20., 2., Vec2d(x, 80.));
    print.apply(model, config);
    REQUIRE((2. + print.objects().front()->slicing_parameters().object_print_z_min > 2.5) == raft);

    CHECK(print.is_all_objects_are_short() == ! raft);
    CHECK((std::get<0>(print.object_skirt_offset()) > 0.f) == ! raft);
    const std::string error = print.validate().string;
    INFO(error);
    if (raft)
        CHECK(error.find("too close to others") != std::string::npos);
    else
        CHECK(error.empty());
}

TEST_CASE("Sequential printing without a raft keeps boxes just below the rod", "[Print][Orca17235]")
{
    // Edge regression for the case above: the same boxes without a raft stay below the rod and validate.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "print_sequence",                   "by object" },
        { "extruder_clearance_height_to_rod", 25 },
        { "skirt_loops",                      0 },
        { "raft_layers",                      0 },
        { "layer_change_gcode",               "G92 E0\n" } // validate() relative-E reset
    });
    Print print;
    Model model;
    for (double x : { 40., 150. })
        add_box_at(model, print, 20., 20., 24.8, Vec2d(x, 80.));
    print.apply(model, config);

    const std::string error = print.validate().string;
    INFO(error);
    CHECK(error.empty());
}

namespace {

// A plate printed by layer with the prime tower on and both filaments loaded. The tower stands in a
// corner of the 200 mm bed, far from where the objects are placed. Edge's default wipe_tower_y is
// 220 (off the 200 mm bed), so the tests pin both coordinates.
DynamicPrintConfig prime_tower_config(std::initializer_list<Slic3r::ConfigBase::SetDeserializeItem> extra = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    // Edge: laid out with Orca's old flush_multiplier default (0.3; 1.0 since the per-printer multiplier).
    config.set_key_value("flush_multiplier", new ConfigOptionFloat(0.3));
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        { "nozzle_diameter",            "0.4,0.4" },
        { "filament_diameter",          "1.75,1.75" },
        { "enable_prime_tower",         1 },
        { "printable_area",             "0x0,200x0,200x200,0x200" },
        { "wipe_tower_x",               160 },
        { "wipe_tower_y",               160 },
        { "prime_tower_width",          20 },
        { "layer_height",               0.2 },
        { "initial_layer_print_height", 0.2 },
        { "skirt_loops",                0 },
        { "brim_type",                  "no_brim" },
        { "single_extruder_multi_material", 1 },
        { "layer_change_gcode",         "G92 E0\n" }, // validate() relative-E reset
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = { "#FF0000", "#00FF00" };
    config.set_deserialize_strict(extra);
    return config;
}

// Support on filament 1 with its interface on filament 2, for the objects that need any.
const std::initializer_list<Slic3r::ConfigBase::SetDeserializeItem> support_interface_on_filament_2 = {
    { "enable_support",             1 },
    { "support_type",               "normal(auto)" },
    { "support_threshold_angle",    30 },
    { "support_filament",           1 },
    { "support_interface_filament", 2 },
};

ModelObject *add_object(Model &model, TriangleMesh &&mesh, double x, double y)
{
    ModelObject *object = model.add_object();
    object->add_volume(std::move(mesh));
    object->add_instance()->set_offset(Vec3d(x, y, 0.));
    object->ensure_on_bed();
    return object;
}

// Slices the lower half of a 20 mm cube at 0.1 mm, so that it shares none of its layers there with an
// object sliced at 0.2 mm.
void slice_lower_half_finer(ModelObject &object)
{
    DynamicPrintConfig range;
    range.set_key_value("layer_height", new ConfigOptionFloat(0.1));
    object.layer_config_ranges[{ 0., 10. }].assign_config(std::move(range));
}

void print_upper_part_with_filament_2(ModelObject &object, double from_z, double to_z)
{
    DynamicPrintConfig range;
    range.set_key_value("extruder", new ConfigOptionInt(2));
    // Every layer range must carry a layer_height (see layer_height_profile_from_ranges).
    range.set_key_value("layer_height", new ConfigOptionFloat(0.2));
    object.layer_config_ranges[{ from_z, to_z }].assign_config(std::move(range));
}

} // namespace

// The parts use one filament and only their support would use the other, so the plate changes filaments
// only if slicing generates support. Without any, no tower is printed, and the objects need not share
// their layers.
// Mixed layer heights with a prime tower (PR 3): objects that do not share their layers may share a plate tower,
// which is then deeper than one over shared layers; the pre-slice estimate says so, so the tower stands where that
// deeper tower fits (wipe_tower_y 100, not 160).
static DynamicPrintConfig unshared_layers_config(std::initializer_list<Slic3r::ConfigBase::SetDeserializeItem> extra)
{
    DynamicPrintConfig config = prime_tower_config(extra);
    config.set_deserialize_strict({{"wipe_tower_y", 100}});
    return config;
}

TEST_CASE("A plate is sliced with objects that do not share their layers when no support changes filaments", "[Print][PrimeTower]")
{
    Model model;
    slice_lower_half_finer(*add_object(model, make_cube(20., 20., 20.), 20., 20.));
    add_object(model, make_cube(20., 20., 20.), 60., 20.);
    Print print;
    print.apply(model, unshared_layers_config(support_interface_on_filament_2));

    CHECK(print.validate().string.empty());
    print.set_status_silent();
    REQUIRE_NOTHROW(print.process());
    CHECK(print.wipe_tower_data().tool_changes.empty());

    // PR 3 review (d): where the tower stood before PR 3 (y 160), the deeper box of a plate whose layers differ leaves
    // the bed, so the plate is refused before slicing, with the hint, although no support may change filaments and no
    // tower may print. Pinned here so a change to the estimate cannot move it silently.
    Print at_160;
    at_160.apply(model, prime_tower_config(support_interface_on_filament_2));
    const std::string error = at_160.validate().string;
    INFO("validate at y 160: " << error);
    CHECK_THAT(error, Catch::Contains("outside the printable area"));
    CHECK_THAT(error, Catch::Contains("different layer heights"));
}

TEST_CASE("Objects that do not share their layers share a prime tower once their support changes filaments", "[Print][PrimeTower]")
{
    Model model;
    slice_lower_half_finer(*add_object(model, make_cube(20., 20., 20.), 20., 20.));
    TriangleMesh overhang = mesh(TestMesh::overhang);
    overhang.scale(2.f);
    add_object(model, std::move(overhang), 60., 20.);
    Print print;
    print.apply(model, unshared_layers_config(support_interface_on_filament_2));

    // Before slicing it is not known whether the overhang gets support.
    CHECK(print.validate().string.empty());
    print.set_status_silent();
    REQUIRE_NOTHROW(print.process());
    CHECK(print.wipe_tower_mixed_layering());
    CHECK_FALSE(print.wipe_tower_data().tool_changes.empty());
}

TEST_CASE("Objects that do not share their layers are refused once their support changes filaments under a v1 exclusion", "[Print][PrimeTower]")
{
    // "No sparse layers" keeps refusing a tower over objects that do not share their layers (mixed layer heights, v1).
    Model model;
    slice_lower_half_finer(*add_object(model, make_cube(20., 20., 20.), 20., 20.));
    TriangleMesh overhang = mesh(TestMesh::overhang);
    overhang.scale(2.f);
    add_object(model, std::move(overhang), 60., 20.);
    Print print;
    DynamicPrintConfig config = unshared_layers_config(support_interface_on_filament_2);
    config.set_deserialize_strict({{"wipe_tower_no_sparse_layers", 1}});
    print.apply(model, config);

    // Before slicing it is not known whether the overhang gets support.
    CHECK(print.validate().string.empty());
    print.set_status_silent();
    REQUIRE_THROWS_WITH(print.process(), Catch::Contains("different layer heights"));
}

TEST_CASE("Objects that do not share their layers share a prime tower when their parts use two filaments", "[Print][PrimeTower]")
{
    Model model;
    slice_lower_half_finer(*add_object(model, make_cube(20., 20., 20.), 20., 20.));
    add_object(model, make_cube(20., 20., 20.), 60., 20.)->config.set_key_value("extruder", new ConfigOptionInt(2));
    {
        Print print;
        print.apply(model, unshared_layers_config({}));
        const std::string error = print.validate().string;
        INFO("validate: " << error);
        CHECK(error.empty());
        CHECK(print.wipe_tower_mixed_layering());
    }
    {
        // Under a v1 exclusion the old refusal stays, before slicing.
        Print print;
        print.apply(model, unshared_layers_config({{"wipe_tower_no_sparse_layers", 1}}));
        CHECK_THAT(print.validate().string, Catch::Contains("different layer heights"));
    }
}

// "No sparse layers" refuses an object that rises too far above the compacted tower. Away from the
// toolhead that limit is the lid clearance above the tower, which slicing alone tells how tall it is.
TEST_CASE("No sparse layers lets an object away from the tower rise past the lid clearance when the tower keeps up", "[Print][PrimeTower]")
{
    Model model;
    // A tool change on every layer, so the compacted tower is as tall as the objects.
    add_object(model, make_cube(20., 20., 40.), 20., 20.);
    add_object(model, make_cube(20., 20., 40.), 60., 20.)->config.set_key_value("extruder", new ConfigOptionInt(2));
    Print print;
    print.apply(model, prime_tower_config({
        { "wipe_tower_no_sparse_layers",      1 },
        { "extruder_clearance_height_to_lid", 20 },
        { "extruder_clearance_height_to_rod", 20 },
    }));

    CHECK(print.validate().string.empty());
    print.set_status_silent();
    REQUIRE_NOTHROW(print.process());
    CHECK_FALSE(print.wipe_tower_data().tool_changes.empty());
}

TEST_CASE("No sparse layers still refuses an object that rises past the lid clearance above the tower", "[Print][PrimeTower]")
{
    Model model;
    // The filament only changes from 30 mm up, by when the compacted tower is still a few layers tall.
    print_upper_part_with_filament_2(*add_object(model, make_cube(20., 20., 40.), 20., 20.), 30., 40.);
    Print print;
    print.apply(model, prime_tower_config({
        { "wipe_tower_no_sparse_layers",      1 },
        { "extruder_clearance_height_to_lid", 20 },
        { "extruder_clearance_height_to_rod", 20 },
    }));

    CHECK(print.validate().string.empty());
    print.set_status_silent();
    REQUIRE_THROWS_WITH(print.process(), Catch::Contains("No sparse layers"));
}

// Orca #17445. The head body passes over an object that stays below nozzle_height however close to the tower
// it stands. A raft lifts a 2 mm slab past the 2.5 mm nozzle_height, so the same slab within the toolhead
// radius is refused before slicing once it stands on one.
TEST_CASE("No sparse layers counts a raft toward whether an object near the tower is short", "[Print][PrimeTower][Orca17445]")
{
    const bool raft = GENERATE(false, true);
    Model model;
    add_object(model, make_cube(10., 10., 2.), 140., 140.); // 10 mm from the tower in X and in Y
    add_object(model, make_cube(20., 20., 10.), 20., 20.)->config.set_key_value("extruder", new ConfigOptionInt(2));
    Print print;
    print.apply(model, prime_tower_config({
        { "wipe_tower_no_sparse_layers", 1 },
        { "nozzle_height",               2.5 },
        { "raft_layers",                 raft ? 3 : 0 },
    }));
    REQUIRE((2. + print.objects().front()->slicing_parameters().object_print_z_min > 2.5) == raft);

    const std::string error = print.validate().string;
    INFO(error);
    if (raft)
        CHECK(error.find("No sparse layers") != std::string::npos);
    else
        CHECK(error.empty());
}

TEST_CASE("Print validation rejects a zero layer height", "[Print]")
{
    Print print;
    Model model;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "layer_height", 0. } });
    Slic3r::Test::init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    const StringObjectException result = print.validate();
    CHECK_FALSE(result.string.empty());
    CHECK(result.opt_key == "layer_height");
}

// Orca #17681: supports printed with the object's filament list it twice before the filaments are deduplicated,
// and two entries were taken for two filaments.
TEST_CASE("A plate that prints a single filament leaves out the prime tower filament", "[Print][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        { "nozzle_diameter",            "0.4,0.4" },
        { "filament_diameter",          "1.75,1.75" },
        { "enable_prime_tower",         "1" },
        { "wipe_tower_filament",        "2" },
        { "enable_support",             "1" },
        { "support_filament",           "0" },
        { "support_interface_filament", "0" },
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = { "#FF0000", "#00FF00" };
    Print print;
    Model model;
    Slic3r::Test::init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    REQUIRE(print.objects().front()->has_support_material());
    CHECK(print.extruders() == std::vector<unsigned int>{ 0 });
}

// Orca #17645. EdgeSlicer: only an explicit Crossing warns; Default prints the same crossing walls on the
// rectilinear patterns and does not.
TEST_CASE("Print validation warns about crossing sparse infill walls of more than 3 lines", "[Print][InfillStrategy]")
{
    const auto [pattern, strategy, lines, warned] = GENERATE(table<std::string, std::string, int, bool>({
        { "grid", "crossing", 4, true },
        { "adaptivecubic", "crossing", 4, true },
        { "grid", "crossing", 3, false },
        { "grid", "non_crossing", 4, false },
        { "grid", "default", 4, false },
        { "gyroid", "crossing", 4, false } }));
    CAPTURE(pattern, strategy, lines);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "sparse_infill_pattern", pattern },
                                    { "sparse_infill_strategy", strategy },
                                    { "fill_multiline", lines },
                                    { "sparse_infill_density", "20%" } });
    std::vector<StringObjectException> warnings;
    REQUIRE(validate_cubes(config, warnings).string.empty());
    CHECK(count_opt_key(warnings, "sparse_infill_strategy") == (warned ? 1u : 0u));
}

// Ported from OrcaSlicer #17388 (Edge has no test_conflict_checker.cpp, so the setup is written here).
TEST_CASE("Overlapping objects are reported at their lowest conflicting layer", "[Print][ConflictChecker]")
{
    // Two 20 mm cubes that overlap by 10 mm cross each other's walls on every layer. The layers are checked in
    // parallel, and the lowest of them is reported, whichever thread finds a conflict first. Before the fix the
    // first task to finish was reported, so the layer varied: a few slices make a wrong layer likelier to show.
    for (int run = 0; run < 3; ++run) {
        INFO("run " << run);
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({ { "layer_height", 0.2 }, { "initial_layer_print_height", 0.2 } });
        Slic3r::Model model;
        Slic3r::Print print;
        for (double x : { 0., 10. }) {
            ModelObject *object = model.add_object();
            object->name        = x == 0. ? "left" : "right";
            // Not the same mesh twice, so the second object slices its own layers rather than sharing the first's.
            object->add_volume(make_cube(20., 20., x == 0. ? 20. : 18.));
            object->add_instance()->set_offset(Vec3d(100. + x, 100., 0.));
            object->ensure_on_bed();
            print.auto_assign_extruders(object);
        }
        print.set_status_silent();
        print.apply(model, config);
        print.process();

        const ConflictResultOpt conflict = print.get_conflict_result();
        REQUIRE(conflict.has_value());
        CHECK(std::abs(conflict->_height - print.objects().front()->layers().front()->bottom_z()) < EPSILON);
    }
}

// OrcaSlicer #17335 hashes the conflict checker's grid cells and moves the paths instead of copying them; its other two
// cases (upstream test_conflict_checker.cpp), with the models set up here as above.
namespace {

// The conflict result of a print of the given objects, each a cube of its own height (so that none shares another's
// layers) placed at the given offsets, every copy of an object at one offset, not arranged apart.
ConflictResultOpt conflict_of_cubes(const std::vector<std::vector<double>> &copies_x_of_objects)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "layer_height", 0.2 }, { "initial_layer_print_height", 0.2 } });
    Slic3r::Model model;
    Slic3r::Print print;
    for (size_t i = 0; i < copies_x_of_objects.size(); ++ i) {
        ModelObject *object = model.add_object();
        object->name        = "cube " + std::to_string(i);
        object->add_volume(make_cube(10., 10., 10. - 0.6 * double(i)));
        for (double x : copies_x_of_objects[i])
            object->add_instance()->set_offset(Vec3d(100. + x, 100., 0.));
        object->ensure_on_bed();
        print.auto_assign_extruders(object);
    }
    print.set_status_silent();
    print.apply(model, config);
    print.process();
    return print.get_conflict_result();
}

} // namespace

TEST_CASE("Objects apart from each other have no path conflict", "[Print][ConflictChecker]")
{
    // 30 mm between the cube origins leaves a 20 mm gap between the 10 mm cubes; 5 mm puts half of each in the other.
    CHECK_FALSE(conflict_of_cubes({ { 0. }, { 30. } }).has_value());
    const ConflictResultOpt crossing = conflict_of_cubes({ { 0. }, { 5. } });
    REQUIRE(crossing.has_value());
    CHECK(crossing->_obj1 != crossing->_obj2);
    CHECK(crossing->_height <= 10.);
}

TEST_CASE("Copies of an object printed over each other are reported as a path conflict", "[Print][ConflictChecker]")
{
    // Half of each copy in the other, then right on top of each other: the same lines, which do not cross.
    CHECK(conflict_of_cubes({ { 0., 5. } }).has_value());
    CHECK(conflict_of_cubes({ { 0., 0. } }).has_value());
    CHECK_FALSE(conflict_of_cubes({ { 0., 30. } }).has_value());
}

namespace {

struct ConflictBox
{
    Vec3d size;
    Vec3d pos;
};

// The conflict result of a print of the given objects, each made of the given boxes and turned by `angle` about the
// first corner of the plate's first object.
ConflictResultOpt conflict_of_boxes(const std::vector<std::vector<ConflictBox>> &objects, double angle = 0.,
                                    std::initializer_list<ConfigBase::SetDeserializeItem> options = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "layer_height", 0.2 }, { "initial_layer_print_height", 0.2 }, { "line_width", 0.42 },
                                    { "outer_wall_line_width", 0.42 }, { "inner_wall_line_width", 0.42 },
                                    { "initial_layer_line_width", 0.42 } });
    config.set_deserialize_strict(options);
    Slic3r::Model model;
    Slic3r::Print print;
    for (const std::vector<ConflictBox> &boxes : objects) {
        ModelObject *object = model.add_object();
        object->name        = "part " + std::to_string(model.objects.size());
        const Vec3d origin  = boxes.front().pos;
        for (const ConflictBox &box : boxes) {
            TriangleMesh mesh = make_cube(box.size.x(), box.size.y(), box.size.z());
            const Vec3d  move = box.pos - origin;
            mesh.translate(float(move.x()), float(move.y()), float(move.z()));
            object->add_volume(mesh);
        }
        ModelInstance *instance = object->add_instance();
        instance->set_rotation(Vec3d(0., 0., angle));
        instance->set_offset(Vec3d(80., 80., 0.) + Eigen::AngleAxisd(angle, Vec3d::UnitZ()) * origin);
        print.auto_assign_extruders(object);
    }
    print.set_status_silent();
    print.apply(model, config);
    print.process();
    return print.get_conflict_result();
}

} // namespace

TEST_CASE("Objects pushed into each other with their sides in line are a path conflict", "[Print][ConflictChecker]")
{
    const double angle = GENERATE(0., PI / 6.);
    CAPTURE(angle);
    // 0.5 mm, more than a line: the walls cross only at their ends, but run along each other there.
    CHECK(conflict_of_boxes({ { { { 20., 20., 4. }, { 0., 0., 0. } } }, { { { 20., 20., 3. }, { 19.5, 0., 0. } } } }, angle).has_value());
    CHECK(conflict_of_boxes({ { { { 20., 20., 4. }, { 0., 0., 0. } } }, { { { 20., 20., 3. }, { 0., 19.5, 0. } } } }, angle).has_value());
    // The same with the sides 0.1 mm out of line, which was always reported.
    CHECK(conflict_of_boxes({ { { { 20., 20., 4. }, { 0., 0., 0. } } }, { { { 20., 20., 3. }, { 19.5, 0.1, 0. } } } }, angle).has_value());
}

TEST_CASE("Objects that only touch have no path conflict", "[Print][ConflictChecker]")
{
    const double angle = GENERATE(0., PI / 6.);
    CAPTURE(angle);
    const ConflictBox first { { 20., 20., 4. }, { 0., 0., 0. } };
    SECTION("side by side") {
        const double y = GENERATE(0., 0.1, 7.);
        CAPTURE(y);
        CHECK_FALSE(conflict_of_boxes({ { first }, { { { 20., 20., 3. }, { 20., y, 0. } } } }, angle).has_value());
    }
    SECTION("corner to corner") {
        CHECK_FALSE(conflict_of_boxes({ { first }, { { { 20., 20., 3. }, { 20., 20., 0. } } } }, angle).has_value());
    }
    SECTION("four in a square") {
        CHECK_FALSE(conflict_of_boxes({ { first }, { { { 20., 20., 3. }, { 20., 0., 0. } } }, { { { 20., 20., 3. }, { 0., 20., 0. } } },
                                        { { { 20., 20., 3. }, { 20., 20., 0. } } } }, angle).has_value());
    }
    SECTION("in each other by less than a line") {
        CHECK_FALSE(conflict_of_boxes({ { first }, { { { 20., 20., 3. }, { 19.8, 0., 0. } } } }, angle).has_value());
    }
    SECTION("parts of one object in each other, another object beside it") {
        CHECK_FALSE(conflict_of_boxes({ { first, { { 20., 20., 4. }, { 19.5, 0., 0. } } }, { { { 20., 20., 3. }, { 39.5, 0., 0. } } } },
                                      angle).has_value());
    }
    SECTION("different layer heights are not needed: a lower part under the other's ledge") {
        // The ledge starts where the lower part ends.
        CHECK_FALSE(conflict_of_boxes({ { first, { { 10., 20., 2. }, { 20., 0., 2. } } }, { { { 10., 20., 1.6 }, { 20., 0., 0. } } } },
                                      angle).has_value());
    }
}

TEST_CASE("Supports of touching objects have no path conflict", "[Print][ConflictChecker]")
{
    const std::string type = GENERATE(as<std::string>{}, "normal(auto)", "tree(auto)");
    CAPTURE(type);
    // Two tables with their tops touching: the supports under the tops stand side by side.
    auto table = [](double x, double leg_depth) {
        return std::vector<ConflictBox>{ { { 24., 24., 2. }, { x, 0., 6. } }, { { 6., leg_depth, 6. }, { x + 9., 9., 0. } } };
    };
    CHECK_FALSE(conflict_of_boxes({ table(0., 6.), table(24., 7.) }, 0., { { "enable_support", "1" }, { "support_type", type } }).has_value());
}

// OrcaSlicer #17335 runs the object steps of Print::process() on the objects together. EdgeSlicer keeps them object by
// object in Low RAM mode, which makes Low RAM the reference here: the G-code must not change.
namespace {

struct MemoryModeScope
{
    MemoryMode previous = memory_mode_setting();
    explicit MemoryModeScope(MemoryMode mode) { set_memory_mode(mode); }
    ~MemoryModeScope() { set_memory_mode(previous); }
};

// Five different objects, one of them with copies at three scales (three PrintObjects of one ModelObject), with walls,
// infill, supports and ironing on.
void make_plate(Slic3r::Model &model, Slic3r::Print &print, DynamicPrintConfig &config, const std::string &density = "15%")
{
    config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" },
                                    { "sparse_infill_density", density }, { "enable_support", "1" },
                                    { "ironing_type", "top" }, { "layer_change_gcode", "G92 E0" } });
    const std::vector<std::pair<TestMesh, Vec3d>> meshes = { { TestMesh::cube_20x20x20, Vec3d(60., 60., 0.) },
                                                             { TestMesh::overhang, Vec3d(120., 60., 0.) },
                                                             { TestMesh::pyramid, Vec3d(180., 60., 0.) },
                                                             { TestMesh::cube_with_hole, Vec3d(60., 150., 0.) } };
    for (const auto &[mesh, offset] : meshes) {
        ModelObject *object = model.add_object();
        object->name        = "object " + std::to_string(model.objects.size());
        object->add_volume(Test::mesh(mesh));
        object->add_instance()->set_offset(offset);
    }
    ModelObject *copies = model.add_object();
    copies->name        = "copies";
    copies->add_volume(make_cube(10., 12., 8.));
    for (double scale : { 1., 1.5, 0.7 }) {
        ModelInstance *instance = copies->add_instance();
        instance->set_offset(Vec3d(130. + 30. * double(copies->instances.size()), 160., 0.));
        instance->set_scaling_factor(Vec3d(scale, scale, scale));
    }
    for (ModelObject *object : model.objects) {
        object->ensure_on_bed();
        print.auto_assign_extruders(object);
    }
    print.set_status_silent();
    print.apply(model, config);
}

// The G-code without its comments (which carry the time of the export).
std::string gcode_moves(Slic3r::Print &print)
{
    std::istringstream in(Test::gcode(print));
    std::string        out, line;
    while (std::getline(in, line))
        if (! line.empty() && line.front() != ';')
            out += line + '\n';
    return out;
}

std::string plate_moves(MemoryMode mode, const std::string &density = "15%")
{
    MemoryModeScope    scope(mode);
    Slic3r::Model      model;
    Slic3r::Print      print;
    DynamicPrintConfig config;
    make_plate(model, print, config, density);
    REQUIRE(print.objects().size() >= 6);
    return gcode_moves(print);
}

} // namespace

TEST_CASE("Objects processed together give the G-code they give one after another", "[Print][ParallelObjects][slow]")
{
    const std::string together = plate_moves(MemoryMode::Normal);
    CHECK(! together.empty());
    CHECK(together == plate_moves(MemoryMode::Low));
    // And again, so that a race would have a second chance to show.
    CHECK(together == plate_moves(MemoryMode::Normal));
}

TEST_CASE("Objects processed together again after a setting change give a fresh slice's G-code", "[Print][ParallelObjects][slow]")
{
    MemoryModeScope    scope(MemoryMode::Normal);
    Slic3r::Model      model;
    Slic3r::Print      print;
    DynamicPrintConfig config;
    make_plate(model, print, config);
    print.process();
    config.set_deserialize_strict({ { "sparse_infill_density", "35%" } });
    print.apply(model, config);
    CHECK(gcode_moves(print) == plate_moves(MemoryMode::Normal, "35%"));
}

TEST_CASE("The status callback is not entered by two objects at once", "[Print][ParallelObjects]")
{
    MemoryModeScope    scope(MemoryMode::Normal);
    Slic3r::Model      model;
    Slic3r::Print      print;
    DynamicPrintConfig config;
    make_plate(model, print, config);
    std::atomic<int> inside { 0 }, most_inside { 0 }, calls { 0 };
    print.set_status_callback([&](const PrintBase::SlicingStatus &) {
        const int now = ++ inside;
        int       most = most_inside.load();
        while (now > most && ! most_inside.compare_exchange_weak(most, now)) {}
        ++ calls;
        -- inside;
    });
    print.process();
    CHECK(calls > 0);
    CHECK(most_inside == 1);
}

// OrcaSlicer #17335 places the seams of up to four objects at once (one at a time in Low RAM mode).
TEST_CASE("Seams placed on sixteen objects at once are the seams placed one object at a time", "[Print][ParallelObjects][Seam][slow]")
{
    const std::string seam = GENERATE(std::string("random"), std::string("aligned"));
    CAPTURE(seam);
    auto moves = [&seam](MemoryMode mode) {
        MemoryModeScope    scope(mode);
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({ { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" },
                                        { "seam_position", seam }, { "layer_change_gcode", "G92 E0" } });
        Slic3r::Model model;
        Slic3r::Print print;
        for (int i = 0; i < 16; ++ i) {
            ModelObject *object = model.add_object();
            object->name        = "cube " + std::to_string(i);
            // Each its own size, so that no object shares another's layers.
            object->add_volume(make_cube(8. + 0.5 * double(i % 4), 8. + 0.5 * double(i / 4), 4. + 0.25 * double(i)));
            object->add_instance()->set_offset(Vec3d(40. + 25. * double(i % 4), 40. + 25. * double(i / 4), 0.));
            object->ensure_on_bed();
            print.auto_assign_extruders(object);
        }
        print.set_status_silent();
        print.apply(model, config);
        REQUIRE(print.objects().size() == 16);
        return gcode_moves(print);
    };
    const std::string together = moves(MemoryMode::Normal);
    CHECK(! together.empty());
    CHECK(together == moves(MemoryMode::Low));
}

// OrcaSlicer #17335: the PrintObjects made from one ModelObject (one per scale here) share its ModelVolume, whose paint
// caches (ModelVolume::get_extruders(), the MM segmentation) the objects now read at once.
TEST_CASE("Copies of a painted object at three scales processed together give the G-code they give one at a time", "[Print][ParallelObjects][slow]")
{
    auto moves = [](MemoryMode mode) {
        MemoryModeScope    scope(mode);
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
        config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#0000FF" };
        config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4 };
        config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
        config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
        config.set_deserialize_strict({ { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" },
                                        { "layer_change_gcode", "G92 E0" } });
        Slic3r::Model model;
        Slic3r::Print print;
        ModelObject  *object = model.add_object();
        object->name         = "painted";
        ModelVolume  *volume = object->add_volume(TriangleMesh(its_make_cube(12., 12., 6.)));
        volume->config.set("extruder", 1);
        // Every other facet in filament 2.
        TriangleSelector selector(volume->mesh());
        for (int f = 0; f < int(volume->mesh().its.indices.size()); f += 2)
            selector.set_facet(f, EnforcerBlockerType(2));
        REQUIRE(volume->mmu_segmentation_facets.set(selector));
        for (double scale : { 1., 1.4, 0.8 }) {
            ModelInstance *instance = object->add_instance();
            instance->set_offset(Vec3d(60. + 40. * double(object->instances.size()), 100., 0.));
            instance->set_scaling_factor(Vec3d(scale, scale, scale));
        }
        object->ensure_on_bed();
        print.auto_assign_extruders(object);
        print.set_status_silent();
        print.apply(model, config);
        REQUIRE(print.objects().size() == 3);
        return gcode_moves(print);
    };
    const std::string together = moves(MemoryMode::Normal);
    CHECK(together.find("T1") != std::string::npos);
    CHECK(together == moves(MemoryMode::Low));
    CHECK(together == moves(MemoryMode::Normal));
}
