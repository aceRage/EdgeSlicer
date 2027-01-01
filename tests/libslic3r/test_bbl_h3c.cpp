#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/NozzleStripModel.hpp"
#include "libslic3r/ToolSlots.hpp"
#include "libslic3r/Utils.hpp"

#include "../fff_print/test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

// Bambu Lab H3C (N10, one extruder with a nine-nozzle rack), imported from Bambu Studio 2.9.1.
// Its start / filament-change templates read placeholders Bambu Studio 2.9.1 added:
// initial_no_support_nozzle_id, fins_extrude_safe_temp, initial_layer_travel_acceleration; and
// its 0.4 machine declares a TPU285 rack slot. These cases slice a cube on this tree's own BBL
// system profiles with the FULL start G-code, so any unresolved placeholder fails the slice.

namespace {

PresetBundle &h3c_bundle()
{
    static PresetBundle *bundle = [] {
        const std::string saved_data_dir = data_dir();
        const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("bbl_h3c_%%%%-%%%%");
        boost::filesystem::create_directories(scratch);
        set_data_dir(scratch.string());
        const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        static PresetBundle library;
        library.load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent);
        auto *b = new PresetBundle();
        b->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent, &library);
        set_data_dir(saved_data_dir);
        return b;
    }();
    return *bundle;
}

DynamicPrintConfig h3c_config(const char *printer, const char *process, const char *filament)
{
    PresetBundle &b = h3c_bundle();
    REQUIRE(b.printers.select_preset_by_name(printer, true));
    REQUIRE(b.prints.select_preset_by_name(process, true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    b.filament_presets = { filament };
    b.set_num_filaments(1, std::vector<std::string>{ "#E01919" });
    b.filament_presets = { filament };
    return b.full_config_secure();
}

std::string slice_cube(const DynamicPrintConfig &cfg, bool bbl = true)
{
    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(Test::mesh(Test::TestMesh::cube_20x20x20));
    object->add_instance();
    object->center_around_origin();
    object->instances.front()->set_offset(Vec3d(165., 160., 0.));
    object->ensure_on_bed();
    print.is_BBL_printer() = bbl;
    print.apply(model, cfg);
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

} // namespace

TEST_CASE("NozzleVolumeType TPU285 keeps Bambu's value and round-trips", "[BblH3C][NozzleVolumeType]")
{
    // Values saved in 3MFs, presets and slice_info: nothing existing may shift.
    STATIC_REQUIRE(int(nvtStandard) == 0);
    STATIC_REQUIRE(int(nvtHighFlow) == 1);
    STATIC_REQUIRE(int(nvtHybrid) == 2);
    STATIC_REQUIRE(int(nvtTPUHighFlow) == 3);
    STATIC_REQUIRE(int(nvtTPU285) == 4);
    STATIC_REQUIRE(int(nvtE3DHighFlow) == 5);

    CHECK(get_nozzle_volume_type_string(nvtTPU285) == "TPU285");
    CHECK(get_nozzle_volume_type_string(nvtE3DHighFlow) == "E3D High Flow");

    for (const char *key : { "nozzle_volume_type", "default_nozzle_volume_type", "extruder_nozzle_volume_type" }) {
        DYNAMIC_SECTION(key) {
            DynamicPrintConfig cfg;
            cfg.set_deserialize_strict({ { key, "Standard,TPU285,E3D High Flow,TPU High Flow" } });
            const auto *opt = cfg.option<ConfigOptionEnumsGeneric>(key);
            REQUIRE(opt != nullptr);
            CHECK(opt->values == std::vector<int>{ 0, 4, 5, 3 });
            CHECK(opt->serialize() == "Standard,TPU285,E3D High Flow,TPU High Flow");

            DynamicPrintConfig back;
            back.set_deserialize_strict({ { key, opt->serialize() } });
            CHECK(back.option<ConfigOptionEnumsGeneric>(key)->values == opt->values);
        }
    }
}

TEST_CASE("H3C machine preset declares the TPU285 rack slot", "[BblH3C]")
{
    PresetBundle &b = h3c_bundle();
    const Preset *printer = b.printers.find_preset("Bambu Lab H3C 0.4 nozzle", false);
    REQUIRE(printer != nullptr);
    const auto *dnvt = printer->config.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type");
    REQUIRE(dnvt != nullptr);
    REQUIRE(dnvt->values.size() == 9);
    for (size_t i = 0; i < dnvt->values.size(); ++i)
        CHECK(dnvt->values[i] == (i == 7 ? int(nvtTPU285) : int(nvtStandard)));
}

TEST_CASE("H3C cube slices with the full Bambu start G-code", "[BblH3C][PrintGCode]")
{
    struct Combo { const char *printer, *process, *filament; double nozzle; };
    const Combo combos[] = {
        { "Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C", 0.4 },
        { "Bambu Lab H3C 0.2 nozzle", "0.10mm Standard @BBL H3C 0.2 nozzle", "Bambu PLA Basic @BBL H3C 0.2 nozzle", 0.2 },
        { "Bambu Lab H3C 0.6 nozzle", "0.30mm Standard @BBL H3C 0.6 nozzle", "Bambu PLA Basic @BBL H3C 0.6 nozzle", 0.6 },
    };
    for (const Combo &c : combos) {
        DYNAMIC_SECTION(c.printer) {
            DynamicPrintConfig cfg = h3c_config(c.printer, c.process, c.filament);
            REQUIRE(cfg.option<ConfigOptionInts>("fins_extrude_safe_temp") != nullptr);
            CHECK(cfg.option<ConfigOptionInts>("fins_extrude_safe_temp")->get_at(0) == 57); // Bambu PLA Basic @base H3C

            std::string gcode;
            REQUIRE_NOTHROW(gcode = slice_cube(cfg));
            REQUIRE(gcode.find(";===== machine: H3C start") != std::string::npos);
            // The whole template ran (the M620.10 nozzle flush lines sit deep in it) and the cube printed.
            CHECK(gcode.find("\nM620.10 ") != std::string::npos);
            // ...and the end template ran after the layers. The config block (which quotes the template text)
            // sits in the header on BBL output, so look for the emitted line, not the quoted one.
            const size_t end_block = gcode.rfind("\n;===== H3C endgcode");
            REQUIRE(end_block != std::string::npos);
            CHECK(end_block > gcode.find("\nM620.10 "));
            // nozzle_diameter_at_nozzle_id[initial_no_support_nozzle_id] resolved to this machine's nozzle:
            // the M620.10 flush line carries it as H<diameter>.
            CHECK(gcode.find("Not a variable name") == std::string::npos);
            const size_t m620 = gcode.find("\nM620.10 A1 ");
            if (m620 != std::string::npos) {
                const std::string line = gcode.substr(m620 + 1, gcode.find('\n', m620 + 1) - m620 - 1);
                INFO(line);
                char buf[16];
                snprintf(buf, sizeof(buf), " H%g ", c.nozzle);
                CHECK(line.find(buf) != std::string::npos);
            }
        }
    }
}

// Owner hand test 2026-11-03: a new H3C project showed two rack nozzles ("0.4, 0.4"). With no rack text in the project
// or the printer preset, a rack machine has its full rack: the H3C nine slots (slot 8 TPU285 on the 0.4, as Bambu Studio
// 2.9.1 shows it), the H2C right extruder six. A saved project rack, a preset rack and Sync still win.
TEST_CASE("Rack machines default to their full rack", "[BblH3C][NozzleRackSlots]")
{
    PresetBundle &b = h3c_bundle();
    auto select = [&b](const char *printer) {
        REQUIRE(b.printers.select_preset_by_name(printer, true));
        b.update_compatible(PresetSelectCompatibleType::Never);
        b.set_rack_nozzle_override({});
        return b.printer_config_with_project_sizes();
    };

    SECTION("H3C 0.4: nine 0.4 slots, slot 8 TPU285")
    {
        const DynamicPrintConfig cfg = select("Bambu Lab H3C 0.4 nozzle");
        CHECK(default_rack_nozzle_text(cfg, 0) == "0.4,0.4,0.4,0.4,0.4,0.4,0.4,0.4:tpu285,0.4");
        const auto racks = extruder_rack_nozzles(cfg);
        REQUIRE(racks.size() == 1);
        REQUIRE(racks[0].size() == 9);
        for (size_t i = 0; i < 9; ++i) {
            INFO("slot " << i + 1);
            CHECK(racks[0][i].diameter == Approx(0.4));
            CHECK(racks[0][i].volume_type == (i == 7 ? nvtTPU285 : nvtStandard));
        }
        CHECK(rack_slot_count(cfg, 0) == 9);
        CHECK(rack_summary(racks[0]) == "9 x 0.4");
    }
    SECTION("H3C 0.2 / 0.6: nine slots of the machine's size; the 0.2 lists one Standard type for the extruder")
    {
        const DynamicPrintConfig c02 = select("Bambu Lab H3C 0.2 nozzle");
        CHECK(default_rack_nozzle_text(c02, 0) == "0.2,0.2,0.2,0.2,0.2,0.2,0.2,0.2,0.2");
        const DynamicPrintConfig c06 = select("Bambu Lab H3C 0.6 nozzle");
        CHECK(default_rack_nozzle_text(c06, 0) == "0.6,0.6,0.6,0.6,0.6,0.6,0.6,0.6:tpu285,0.6");
        CHECK(rack_slot_count(c06, 0) == 9);
    }
    SECTION("H2C: no rack on the left, six of its size on the right")
    {
        const DynamicPrintConfig cfg = select("Bambu Lab H2C 0.4 nozzle");
        CHECK(default_rack_nozzle_text(cfg, 0).empty());
        CHECK(default_rack_nozzle_text(cfg, 1) == "0.4,0.4,0.4,0.4,0.4,0.4");
        const auto racks = extruder_rack_nozzles(cfg);
        REQUIRE(racks.size() == 2);
        CHECK(racks[0].empty());
        CHECK(racks[1].size() == 6);
        CHECK(rack_slot_count(cfg, 1) == 6);
    }
    SECTION("X1C / H2D: no rack")
    {
        for (const char *printer : { "Bambu Lab X1 Carbon 0.4 nozzle", "Bambu Lab H2D 0.4 nozzle" }) {
            INFO(printer);
            const DynamicPrintConfig cfg = select(printer);
            for (const auto &rack : extruder_rack_nozzles(cfg))
                CHECK(rack.empty());
        }
    }
    SECTION("a saved project rack keeps its value")
    {
        select("Bambu Lab H3C 0.4 nozzle");
        REQUIRE(b.set_rack_nozzle_override(0, "0.4, 0.6, 0.2"));
        const auto racks = extruder_rack_nozzles(b.printer_config_with_project_sizes());
        REQUIRE(racks[0].size() == 3);
        CHECK(racks[0][1].diameter == Approx(0.6));
        CHECK(b.rack_nozzle_override(0) == "0.4, 0.6, 0.2");
        // The H2C keeps a saved right rack too.
        select("Bambu Lab H2C 0.4 nozzle");
        REQUIRE(b.set_rack_nozzle_override(1, "0.4,0.8"));
        CHECK(extruder_rack_nozzles(b.printer_config_with_project_sizes())[1].size() == 2);
        b.set_rack_nozzle_override({});
    }
    SECTION("a printer preset's rack text wins over the default")
    {
        DynamicPrintConfig cfg = select("Bambu Lab H3C 0.4 nozzle");
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "0.4,0.2" };
        CHECK(extruder_rack_nozzles(cfg)[0].size() == 2);
    }
    SECTION("Sync replaces the default with the reported nozzles")
    {
        const std::vector<std::string> synced = rack_override_from_reported({ { 0.4, 0.4, 0.6, 0.2 } }, {});
        REQUIRE(synced.size() == 1);
        DynamicPrintConfig cfg = select("Bambu Lab H3C 0.4 nozzle");
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = synced;
        const auto racks = extruder_rack_nozzles(cfg);
        REQUIRE(racks[0].size() == 4);
        CHECK(racks[0][2].diameter == Approx(0.6));
    }
}

// Owner hand test 2026-11-04: the strip and the Extruder Settings dialog showed slot 8 as "0.4 Std" / Standard, with no
// TPU285 in the type list. The default rack carries the type; the strip names it, offers it, and an edit keeps it.
TEST_CASE("The H3C's TPU285 slot reaches the nozzle strip and survives an edit", "[BblH3C][NozzleStrip]")
{
    PresetBundle &b = h3c_bundle();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H3C 0.4 nozzle", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    b.set_rack_nozzle_override({});
    const DynamicPrintConfig cfg = b.printer_config_with_project_sizes();

    NozzleStripInput in = nozzle_strip_input(cfg, false);
    // As the sidebar does: the project's flow type (Standard) for the slots that do not name their own.
    nozzle_strip_set_volume_types(in, { nvtStandard });
    const auto tiles = nozzle_strip_tiles(in);
    REQUIRE(tiles.size() == 9);
    for (size_t i = 0; i < 9; ++i) {
        INFO("slot " << i + 1);
        CHECK(tiles[i].volume_type == (i == 7 ? nvtTPU285 : nvtStandard));
        CHECK(nozzle_flow_short(tiles[i].volume_type) == (i == 7 ? "TPU285" : "Std"));
    }
    CHECK(nozzle_chip_for(tiles, 0, 0.4).flow == "Std/TPU285");

    CHECK(nozzle_strip_printer_has_type(cfg, nvtTPU285));
    for (const char *printer : { "Bambu Lab X1 Carbon 0.4 nozzle", "Bambu Lab H2C 0.4 nozzle" }) {
        INFO(printer);
        REQUIRE(b.printers.select_preset_by_name(printer, true));
        CHECK_FALSE(nozzle_strip_printer_has_type(b.printer_config_with_project_sizes(), nvtTPU285));
    }

    // Editing slot 3 to 0.6 writes the rack with slot 8 still TPU285.
    NozzleStripEdit edit = nozzle_strip_edit_start(in);
    REQUIRE(nozzle_strip_edit_tile(edit, in, tiles[2], 0.6, nvtStandard).empty());
    const std::vector<RackNozzle> rack = parse_rack_nozzles(edit.rack_texts[0]);
    REQUIRE(rack.size() == 9);
    CHECK(rack[2].diameter == Approx(0.6));
    CHECK(rack[7].volume_type == nvtTPU285);
    CHECK(rack[7].volume_given);
    CHECK(validate_rack_nozzle_text(edit.rack_texts[0], 0.4).empty());
}

// Owner request 2026-11-04 (Bambu Studio 2.9.1 rule): a 2.85 mm filament prints only on a TPU285 nozzle, a 1.75 mm one
// never on it. The grouping puts each where it fits; a rack without the needed path refuses the slice.
TEST_CASE("H3C: 2.85 mm filament goes to the TPU285 nozzle, 1.75 mm stays off it", "[BblH3C][TPU285]")
{
    auto group_of = [](const DynamicPrintConfig &cfg) {
        Print print;
        Model model;
        ModelObject *object = model.add_object();
        object->add_volume(Test::mesh(Test::TestMesh::cube_20x20x20));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(165., 160., 0.));
        object->ensure_on_bed();
        print.is_BBL_printer() = true;
        print.apply(model, cfg);
        print.validate();
        print.set_status_silent();
        Test::gcode(print);
        auto group = print.get_layered_nozzle_group_result();
        REQUIRE(group != nullptr);
        auto nozzle = group->get_first_nozzle_for_filament(0);
        REQUIRE(nozzle.has_value());
        return nozzle->volume_type;
    };

    SECTION("Generic TPU (2.85 mm) prints on slot 8, TPU285")
    {
        const DynamicPrintConfig cfg = h3c_config("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Generic TPU(2.85mm) @BBL H3C");
        REQUIRE(cfg.option<ConfigOptionFloats>("filament_diameter")->get_at(0) == Approx(2.85));
        CHECK(group_of(cfg) == nvtTPU285);
    }
    SECTION("Bambu PLA Basic (1.75 mm) prints on a Standard slot")
    {
        const DynamicPrintConfig cfg = h3c_config("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C");
        CHECK(group_of(cfg) == nvtStandard);
    }
    SECTION("validation: the needed nozzle missing from the rack refuses the slice, Bambu's wording")
    {
        DynamicPrintConfig cfg = h3c_config("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Generic TPU(2.85mm) @BBL H3C");
        PrintConfig pc;
        pc.apply(cfg, true);
        CHECK(validate_tpu285_nozzles(pc, { 0 }).empty());
        // A project rack without the TPU285 slot.
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "0.4,0.4,0.4" };
        pc.apply(cfg, true);
        const std::string error = validate_tpu285_nozzles(pc, { 0 });
        CHECK(error.find("The Standard nozzle can not print") == 0);
        CHECK(error.find("2.85") != std::string::npos);
        CHECK(validate_rack_nozzle_diameters(pc, { 0 }) == error);
        // A rack of only TPU285 nozzles cannot print a 1.75 mm filament.
        DynamicPrintConfig pla = h3c_config("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C");
        pla.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "0.4:tpu285,0.4:tpu285" };
        pc.apply(pla, true);
        CHECK(validate_tpu285_nozzles(pc, { 0 }).find("The TPU285 nozzle can not print") == 0);
    }
    SECTION("a printer without the TPU285 path keeps treating 2.85 mm as an ordinary filament")
    {
        DynamicPrintConfig cfg = h3c_config("Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C");
        cfg.option<ConfigOptionFloats>("filament_diameter")->values = { 2.85 };
        PrintConfig pc;
        pc.apply(cfg, true);
        CHECK(validate_tpu285_nozzles(pc, { 0 }).empty());
    }
}

// Owner hand test 2026-11-04: first-layer travels on the H3C were slower than Bambu Studio's. Bambu's processes set
// initial_layer_travel_acceleration (6000, one value per variant), a key we used to drop on load; first-layer travels
// then ran at the initial layer acceleration (M204 S500). The key is ported and wins over first_layer_travel_acceleration.
TEST_CASE("H3C first-layer travels use 6000 mm/s2 like Bambu Studio", "[BblH3C][Accel]")
{
    const DynamicPrintConfig cfg = h3c_config("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C");
    const auto *opt = cfg.option<ConfigOptionFloats>("initial_layer_travel_acceleration");
    REQUIRE(opt != nullptr);
    REQUIRE(opt->values.size() == 3); // Standard, High Flow, TPU285 columns
    for (double v : opt->values)
        CHECK(v == Approx(6000.));
    CHECK(cfg.option<ConfigOptionFloatOrPercent>("first_layer_travel_acceleration")->value == Approx(0.));
    // The default is unset, so printers whose presets lack the key keep their old first-layer travels.
    CHECK(print_config_def.get("initial_layer_travel_acceleration")->get_default_value<ConfigOptionFloats>()->values == std::vector<double>{ 0. });
    const std::string gcode = slice_cube(cfg);
    const size_t layer1 = gcode.find("; CHANGE_LAYER");
    const size_t layer2 = gcode.find("; CHANGE_LAYER", layer1 + 1);
    REQUIRE(layer2 != std::string::npos);
    const std::string first = gcode.substr(layer1, layer2 - layer1);
    CHECK(first.find("\nM204 S6000") != std::string::npos);
    CHECK(first.find("\nM204 S500") != std::string::npos);
}

// Owner decision 2026-11-05 (#854): Bambu Studio writes every spiral lift as one G3 on its printers, also when the
// process turns arc fitting off (the H3C presets do). Ours wrote ~24 short Z-climbing G1 segments per lift there, which
// doubled the G1 count and slowed the time estimate. Non-BBL printers keep the segmented spiral without arc fitting.
TEST_CASE("H3C spiral lifts are G3 arcs with arc fitting off, as in Bambu Studio", "[BblH3C][SpiralLift]")
{
    const DynamicPrintConfig cfg = h3c_config("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C");
    REQUIRE_FALSE(cfg.opt_bool("enable_arc_fitting"));
    auto count = [](const std::string &gcode, const char *what) {
        size_t n = 0;
        for (size_t pos = gcode.find(what); pos != std::string::npos; pos = gcode.find(what, pos + 1))
            ++n;
        return n;
    };
    const std::string bbl = slice_cube(cfg, true);
    const size_t      arcs = count(bbl, "\nG3 Z") + count(bbl, "\nG2 Z");
    CHECK(arcs > 50); // a lift on (nearly) every layer change of the 100 layers
    const std::string other = slice_cube(cfg, false);
    CHECK(count(other, "\nG3 Z") + count(other, "\nG2 Z") == 0);
}

// Owner 2026-11-13: an 8-filament H3C project estimated 5d6h against Bambu Studio 2.9.1's 2d12h52m. Every H3C rack
// hotend keeps its own filament (Bambu Studio handle_hotend_as_extruder), so a change into the hotend that already
// holds the next filament is a ~4 s hotend swap with no flush. Edge charged unload + load (43 s) per change and asked
// the firmware for the full filament-to-filament flush (M620.10 L156 / SYNC T10) every time.
TEST_CASE("H3C: a change into a hotend that already holds the filament flushes nothing", "[BblH3C][HotendAsExtruder]")
{
    PresetBundle &b = h3c_bundle();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H3C 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H3C", true));
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1919E0" });
    b.filament_presets = { "Bambu PLA Basic @BBL H3C", "Bambu PLA Basic @BBL H3C" };
    DynamicPrintConfig cfg = b.full_config_secure();
    REQUIRE(cfg.opt_bool("handle_hotend_as_extruder")); // read from the H3C machine preset
    cfg.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    cfg.set_key_value("flush_volumes_matrix", new ConfigOptionFloats({ 0., 300., 300., 0. }));
    {
        PrintConfig pc;
        pc.apply(cfg, true);
        CHECK(hotend_as_extruder(pc));
    }

    Print print;
    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(0.5f, 0.5f, 0.25f));
        object->add_volume(std::move(cube));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(150. + 30. * i, 160., 0.));
        object->ensure_on_bed();
        object->volumes.front()->config.set("extruder", i + 1);
    }
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.validate();
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);

    // The change_filament template writes "M620.10 A1 ... L<flush_length> ..."; the start G-code's M620.10 A1 has no L.
    size_t      changes = 0, flushes = 0;
    std::string flushed;
    for (size_t pos = gcode.find("\nM620.10 A1 "); pos != std::string::npos; pos = gcode.find("\nM620.10 A1 ", pos + 1)) {
        const std::string line = gcode.substr(pos + 1, gcode.find('\n', pos + 1) - pos - 1);
        if (line.find(" L") == std::string::npos)
            continue;
        ++changes;
        if (line.find(" L0 ") == std::string::npos) {
            ++flushes;
            flushed = line;
        }
    }
    INFO("filament changes: " << changes << ", a flushing one: " << flushed);
    REQUIRE(changes > 5); // both cubes on every layer
    CHECK(flushes == 0);
    CHECK(gcode.find("\nSYNC T5") == std::string::npos);

    // Bambu Studio 2.9.1 pre-heats each rack hotend before its next use and cools it while it idles
    // ("M632 S<f> N R W" / "M104 I<f> S<t> N0 W ;Multi extruder pre heating" / "M633", "M104 I<f> S<t> N0 C ;...pre cooling"),
    // never inside the change_filament_gcode span, and the tower's nozzle change carries no M632 / M633 of its own.
    CHECK(cfg.option<ConfigOptionFloats>("filament_prime_volume")->get_at(0) == Approx(30.)); // Bambu PLA Basic @base H3C
    std::vector<std::string> lines;
    for (size_t start = 0; start < gcode.size();) {
        const size_t end = gcode.find('\n', start);
        lines.emplace_back(gcode.substr(start, (end == std::string::npos ? gcode.size() : end) - start));
        start = end == std::string::npos ? gcode.size() : end + 1;
    }
    size_t pre_heats = 0, pre_cools = 0, inline_m632 = 0, change_spans = 0, inside_span = 0, bad_preheat = 0;
    bool   in_span = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string &l = lines[i];
        if (l == "; FilamentChangeGCodeStart") {
            in_span = true;
            ++change_spans;
        } else if (l == "; FilamentChangeGCodeEnd")
            in_span = false;
        else if (l.rfind("M632 S", 0) == 0 && l.find(" M N") != std::string::npos)
            ++inline_m632;
        else if (l.rfind("M104 I", 0) == 0 && l.find(" N0 W ;Multi extruder pre heating") != std::string::npos) {
            ++pre_heats;
            if (in_span)
                ++inside_span;
            if (i == 0 || lines[i - 1].rfind("M632 S", 0) != 0 || lines[i - 1].find(" N R W") == std::string::npos ||
                i + 1 >= lines.size() || lines[i + 1] != "M633")
                ++bad_preheat;
        } else if (l.rfind("M104 I", 0) == 0 && l.find(" N0 C ;Multi extruder pre cooling") != std::string::npos) {
            ++pre_cools;
            if (in_span)
                ++inside_span;
        }
    }
    INFO("pre-heats " << pre_heats << ", pre-cools " << pre_cools << ", change spans " << change_spans);
    CHECK(gcode.find("\n; MACHINE_START_GCODE_END") != std::string::npos);
    CHECK(change_spans >= changes);
    CHECK(pre_heats > 0);
    CHECK(pre_cools > 0);
    CHECK(bad_preheat == 0);
    CHECK(inside_span == 0);
    CHECK(inline_m632 == 0);
}

// Bambu Studio 20261118 H3C change_filament template (catch-up PR 4, A-H3C-2 / C6): M620.10 R and both M983.3 R read
// new_extruder_retracted_length, how far the incoming filament is retracted. It must match what the slicer itself
// unretracts after the change: the net E of the E-only moves between the change span and the first extrusion.
// (Both are kept per rack hotend, as in Bambu Studio.)
TEST_CASE("H3C: M620.10 R / M983.3 R equal the slicer's own unretract after the change", "[BblH3C][HotendAsExtruder]")
{
    PresetBundle &b = h3c_bundle();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H3C 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H3C", true));
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1919E0" });
    b.filament_presets = { "Bambu PLA Basic @BBL H3C", "Bambu PLA Basic @BBL H3C" };
    DynamicPrintConfig cfg = b.full_config_secure();
    REQUIRE(cfg.opt_bool("handle_hotend_as_extruder"));
    // As the case above: a big flush between the two filaments puts them on two hotends.
    cfg.set_key_value("flush_volumes_matrix", new ConfigOptionFloats({ 0., 300., 300., 0. }));
    const bool tower = GENERATE(true, false);
    cfg.set_key_value("enable_prime_tower", new ConfigOptionBool(tower));

    Print print;
    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(0.5f, 0.5f, 0.25f));
        object->add_volume(std::move(cube));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(150. + 30. * i, 160., 0.));
        object->ensure_on_bed();
        object->volumes.front()->config.set("extruder", i + 1);
    }
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.validate();
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);

    std::vector<std::string> lines;
    for (size_t start = 0; start < gcode.size();) {
        const size_t end = gcode.find('\n', start);
        lines.emplace_back(gcode.substr(start, (end == std::string::npos ? gcode.size() : end) - start));
        start = end == std::string::npos ? gcode.size() : end + 1;
    }
    auto r_of = [](const std::string &line) {
        const size_t r = line.rfind(" R");
        return r == std::string::npos ? -1. : std::atof(line.c_str() + r + 2);
    };
    auto word = [](const std::string &line, char axis, double &value) {
        for (size_t p = line.find(' '); p != std::string::npos; p = line.find(' ', p + 1))
            if (p + 1 < line.size() && line[p + 1] == axis) {
                value = std::atof(line.c_str() + p + 2);
                return true;
            }
        return false;
    };

    struct Change
    {
        std::vector<double> r620, r983;
        double              unretract = 0.;
    };
    std::vector<Change> changes;
    bool                in_span = false, after_span = false;
    for (const std::string &line : lines) {
        if (line == "; FilamentChangeGCodeStart") {
            in_span    = true;
            after_span = false;
            changes.emplace_back();
        } else if (line == "; FilamentChangeGCodeEnd") {
            in_span    = false;
            after_span = true;
        } else if (in_span) {
            if (line.rfind("M620.10 R", 0) == 0)
                changes.back().r620.push_back(r_of(line));
            else if (line.rfind("M983.3 ", 0) == 0 && line.find(" R") != std::string::npos)
                changes.back().r983.push_back(r_of(line));
        } else if (after_span && (line.rfind("G1 ", 0) == 0 || line.rfind("G0 ", 0) == 0)) {
            double e = 0., xy = 0.;
            if (!word(line, 'E', e))
                continue;
            if (word(line, 'X', xy) || word(line, 'Y', xy)) {
                if (e > 0.)
                    after_span = false; // the first extrusion
            } else
                changes.back().unretract += e;
        }
    }
    INFO("prime tower " << tower);
    REQUIRE(changes.size() > 5); // both cubes on every layer
    size_t zeros = 0;
    for (size_t i = 0; i < changes.size(); ++i) {
        const Change &c = changes[i];
        INFO("change " << i);
        REQUIRE(c.r620.size() == 1);
        REQUIRE(c.r983.size() == 2); // the normal and the power-loss-resume branch
        CHECK(c.r983[0] == Approx(c.r620[0]));
        CHECK(c.r983[1] == Approx(c.r620[0]));
        CHECK(c.r620[0] == Approx(c.unretract).margin(1e-3));
        if (c.r620[0] < 1e-3)
            ++zeros;
    }
    // Nothing to give back on the first use of each of the two hotends, as in Bambu Studio. From then on the filament that
    // comes back was parked with the tool change retraction.
    CHECK(zeros == 2);
}

// Rack hotends (H3C, P3C): a change swaps the hotend, and the filament stays in it as it was parked. These cases read the
// sliced plate back and keep the retraction of every hotend, as the printer has it.
namespace {

struct RackPlate
{
    const char              *printer = "H3C";
    const char              *second  = "PLA Basic";        // filament 2, "Bambu <second> @BBL <printer>"; filament 1 is PLA Basic
    double                   second_toolchange = 0.;       // its filament_retract_length_toolchange, 0: the preset's
    bool                     tower = true;
    bool                     by_object = false;
    bool                     both_in_each = false;         // by layer too: walls with filament 1, infill with filament 2
    bool                     one_hotend = false;
    bool                     old_template = false;         // one that names retract_length_toolchange at every change
    std::string              object_retraction;            // the second cube's own retraction length, empty: the filament's
    int                      object_temperature_delta = 0; // the second cube's own nozzle temperature change
    bool                     object_towers = false;        // by object: a prime tower for each cube
};

struct RackChange
{
    int                 filament;
    double              parked;    // the incoming hotend's retraction when the change starts
    std::vector<double> reported;  // M620.10 R, M983.3 R
    double              unretract = 0.; // after the change, up to the first extrusion
};

struct RackPrint
{
    std::vector<RackChange> changes;
    std::string             nozzle_map;
    std::string             gcode;
    double                  deepest = 0.; // the most a hotend was retracted by
};

RackPrint slice_rack_plate(const RackPlate &plate)
{
    PresetBundle     &b    = h3c_bundle();
    const std::string at   = std::string(" @BBL ") + plate.printer;
    const std::string pla  = "Bambu PLA Basic" + at, second = std::string("Bambu ") + plate.second + at;
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab " + std::string(plate.printer) + " 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard" + at, true));
    REQUIRE(b.filaments.find_preset(second) != nullptr);
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1919E0" });
    b.filament_presets     = { pla, second };
    DynamicPrintConfig cfg = b.full_config_secure();
    // A big flush between the two filaments puts them on two hotends.
    cfg.set_key_value("flush_volumes_matrix", new ConfigOptionFloats({ 0., 300., 300., 0. }));
    if (plate.one_hotend)
        cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionInts{ 1 });
    cfg.set_key_value("enable_prime_tower", new ConfigOptionBool(plate.tower || plate.object_towers));
    cfg.set_key_value("prime_tower_per_object", new ConfigOptionBool(plate.object_towers));
    cfg.set_deserialize_strict("print_sequence", plate.by_object ? "by object" : "by layer");
    cfg.set_deserialize_strict({ { "exclude_object", "1" }, { "gcode_label_objects", "1" } });
    if (plate.second_toolchange > 0.) {
        // A filament may carry a value for each flow type.
        const size_t        at = get_config_idx(cfg, ConfigFlowDomain::Filament, 1u);
        std::vector<double> own(at + 1, ConfigOptionFloatsNullable::nil_value());
        own[at] = plate.second_toolchange;
        cfg.set_key_value("filament_retract_length_toolchange", new ConfigOptionFloatsNullable(own));
    }
    if (plate.old_template) {
        std::string      &gcode = cfg.option<ConfigOptionString>("change_filament_gcode")->value;
        const std::string placeholder = "new_extruder_retracted_length";
        for (size_t pos = gcode.find(placeholder); pos != std::string::npos; pos = gcode.find(placeholder))
            gcode.replace(pos, placeholder.size(), "retract_length_toolchange[0]");
    }

    Print print;
    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(0.5f, 0.5f, 0.15f));
        object->add_volume(std::move(cube));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(60. + 100. * i, 100., 0.));
        object->ensure_on_bed();
        if (i == 1 && !plate.object_retraction.empty()) {
            DynamicPrintConfig own;
            own.set_deserialize_strict({ { "obj_retraction_length", plate.object_retraction }, { "obj_z_hop", "0" }, { "obj_wipe", "on" },
                                         { "obj_retract_before_wipe", "50%" } });
            object->config.apply(own);
        }
        if (i == 1 && plate.object_temperature_delta != 0)
            object->config.set_key_value("obj_nozzle_temperature_delta", new ConfigOptionInt(plate.object_temperature_delta));
        // By object: both filaments in each.
        object->volumes.front()->config.set("extruder", plate.by_object || plate.both_in_each ? 1 : i + 1);
        if (plate.by_object || plate.both_in_each)
            for (const char *key : { "sparse_infill_filament", "solid_infill_filament", "top_surface_filament", "bottom_surface_filament" })
                object->config.set(key, 2);
    }
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.validate();
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);

    RackPrint        out;
    out.gcode = gcode;
    std::vector<int> hotend;
    if (const size_t pos = gcode.find("\n; filament_nozzle_map = "); pos != std::string::npos) {
        out.nozzle_map = gcode.substr(pos + 25, gcode.find('\n', pos + 1) - pos - 25);
        hotend         = { std::atoi(out.nozzle_map.c_str()), std::atoi(out.nozzle_map.c_str() + out.nozzle_map.find(',') + 1) };
    }
    REQUIRE(hotend.size() == 2);
    CHECK((hotend[0] == hotend[1]) == plate.one_hotend);

    std::map<int, double> retracted; // by hotend
    int                   filament = 0;
    bool                  in_span = false, after_span = false;
    std::istringstream    in(gcode);
    for (std::string line; std::getline(in, line);) {
        auto word = [&line](const char *axis, double &value) {
            const size_t p = line.find(axis);
            if (p == std::string::npos)
                return false;
            value = std::atof(line.c_str() + p + 2);
            return true;
        };
        double value = 0.;
        if (line == "; FilamentChangeGCodeStart") {
            in_span    = true;
            after_span = false;
        } else if (line == "; FilamentChangeGCodeEnd") {
            in_span    = false;
            after_span = true;
        } else if (in_span) {
            if (line[0] == 'T' && std::isdigit((unsigned char) line[1]))
                filament = std::atoi(line.c_str() + 1);
            if (line.rfind("M620 S", 0) == 0) {
                const int next = std::atoi(line.c_str() + 6);
                out.changes.push_back({ next, retracted[hotend[size_t(next)]], {}, 0. });
            } else if ((line.rfind("M620.10 R", 0) == 0 || line.rfind("M983.3 ", 0) == 0) && word(" R", value))
                out.changes.back().reported.push_back(value);
        } else if (!out.changes.empty() && line.rfind("G1 ", 0) == 0 && word(" E", value)) {
            double     xy    = 0.;
            const bool moves = word(" X", xy) || word(" Y", xy);
            if (moves && value > 0.)
                after_span = false;
            else {
                retracted[hotend[size_t(filament)]] -= value;
                out.deepest = std::max(out.deepest, retracted[hotend[size_t(filament)]]);
                if (after_span)
                    out.changes.back().unretract += value;
            }
            if (moves && value > 0.) // what is left of it is a negative "extra length on restart"
                retracted[hotend[size_t(filament)]] = 0.;
        }
    }
    REQUIRE(out.changes.size() > 5);
    return out;
}

} // namespace

TEST_CASE("Rack hotends: a change gives back what the filament in the new hotend was retracted by", "[BblH3C][HotendAsExtruder][RackRetraction]")
{
    RackPlate plate;
    plate.printer   = GENERATE("H3C", "P3C");
    plate.second    = GENERATE("PVA", "PLA Basic");
    plate.tower     = GENERATE(true, false);
    plate.by_object = GENERATE(false, true);
    if (plate.tower && plate.by_object)
        return;
    // Two PLAs that a tool change retracts by 2 mm (the printer's) and 5 mm.
    if (std::string(plate.second) == "PLA Basic")
        plate.second_toolchange = 5.;
    CAPTURE(plate.printer, plate.second, plate.tower, plate.by_object);
    const RackPrint print = slice_rack_plate(plate);

    // PVA: 12 mm, 2 mm less on restart (filament_retract_restart_extra_toolchange -2).
    const bool   pva           = plate.second_toolchange == 0.;
    const double toolchange[2] = { 2., pva ? 12. : 5. };
    const double extra[2]      = { 0., pva ? -2. : 0. };
    bool         used[2]       = { false, false };
    for (size_t i = 0; i < print.changes.size(); ++i) {
        const RackChange &c = print.changes[i];
        INFO("change " << i << " to filament " << c.filament + 1);
        const double expected = used[c.filament] ? toolchange[c.filament] : 0.;
        CHECK(c.parked == Approx(expected).margin(1e-3));
        REQUIRE(c.reported.size() == 3);
        for (double r : c.reported)
            CHECK(r == Approx(expected).margin(1e-3));
        CHECK(c.unretract == Approx(used[c.filament] ? expected + extra[c.filament] : 0.).margin(1e-3));
        used[c.filament] = true;
    }
    CHECK((used[0] && used[1]));
}

TEST_CASE("Rack hotends: skipping an object leaves the others the retraction of the complete print", "[BblH3C][HotendAsExtruder][RackRetraction]")
{
    RackPlate plate;
    plate.printer      = GENERATE("H3C", "P3C");
    plate.second       = "PVA";
    plate.tower        = false;
    plate.by_object    = GENERATE(false, true);
    plate.both_in_each = true;
    // Without and with the second cube's own retraction (object filament overrides), longer than the 2 mm of a change.
    plate.object_retraction = GENERATE(as<std::string>{}, "", "4");
    CAPTURE(plate.printer, plate.by_object, plate.object_retraction);
    const RackPrint print = slice_rack_plate(plate);

    // How far the hotend is retracted at every extrusion outside the `skipped` object's label blocks, which a printer
    // that skips it drops. A change leaves the hotend with the retraction it names (M620.10 R).
    std::vector<std::string> labels;
    auto                     run = [&](const std::string &skipped) {
        std::map<int, double>                       retracted;
        std::vector<std::pair<std::string, double>> out;
        std::string                                 label, block;
        int                                         filament = 0;
        bool                                        in_span  = false;
        std::istringstream                          in(print.gcode);
        for (std::string line; std::getline(in, line);) {
            const std::string start = "; start printing object, unique label id: ";
            if (line.rfind(start, 0) == 0) {
                label = line.substr(start.size());
                if (std::find(labels.begin(), labels.end(), label) == labels.end())
                    labels.push_back(label);
            } else if (line.rfind("M624", 0) == 0)
                block = label;
            else if (line.rfind("M625", 0) == 0)
                block.clear();
            if (!skipped.empty() && block == skipped)
                continue;
            if (line == "; FilamentChangeGCodeStart" || line == "; FilamentChangeGCodeEnd")
                in_span = line == "; FilamentChangeGCodeStart";
            else if (line[0] == 'T' && line.size() > 1 && std::isdigit((unsigned char) line[1]) && std::atoi(line.c_str() + 1) < 2)
                filament = std::atoi(line.c_str() + 1);
            else if (in_span && line.rfind("M620.10 R", 0) == 0)
                retracted[filament] = std::atof(line.c_str() + 9);
            else if (const size_t e = line.find(" E"); !in_span && line.rfind("G1 ", 0) == 0 && e != std::string::npos) {
                const double value = std::atof(line.c_str() + e + 2);
                if (value > 0. && (line.find(" X") != std::string::npos || line.find(" Y") != std::string::npos))
                    out.emplace_back(block, retracted[filament]);
                else
                    retracted[filament] -= value;
            }
        }
        return out;
    };
    const auto full = run("");
    REQUIRE(labels.size() == 2);
    for (const std::string &skipped : std::vector<std::string>(labels)) {
        INFO("skipping " << skipped);
        auto       expected = full;
        expected.erase(std::remove_if(expected.begin(), expected.end(), [&](const auto &x) { return x.first == skipped; }), expected.end());
        const auto left = run(skipped);
        REQUIRE(left.size() == expected.size());
        double most = 0.;
        for (size_t i = 0; i < left.size(); ++i)
            most = std::max(most, std::abs(left[i].second - expected[i].second));
        CHECK(most < 0.01);
    }
}

TEST_CASE("Rack hotends: two filaments in one hotend share its retraction", "[BblH3C][HotendAsExtruder][RackRetraction]")
{
    RackPlate plate;
    plate.printer    = GENERATE("H3C", "P3C");
    plate.second     = GENERATE("PVA", "PLA Basic");
    plate.tower      = GENERATE(true, false);
    plate.one_hotend = true;
    if (std::string(plate.second) == "PLA Basic")
        plate.second_toolchange = 5.;
    CAPTURE(plate.printer, plate.second, plate.tower);
    const RackPrint print = slice_rack_plate(plate);

    // The outgoing filament's. PVA that shares a hotend is unloaded like any other: the printer's 2 mm.
    const double toolchange[2] = { 2., plate.second_toolchange > 0. ? 5. : 2. };
    for (size_t i = 0; i < print.changes.size(); ++i) {
        const RackChange &c = print.changes[i];
        INFO("change " << i << " to filament " << c.filament + 1);
        const double expected = i == 0 ? 0. : toolchange[print.changes[i - 1].filament];
        CHECK(c.parked == Approx(expected).margin(1e-3));
        for (double r : c.reported)
            CHECK(r == Approx(expected).margin(1e-3));
        CHECK(c.unretract == Approx(expected).margin(1e-3));
    }
}

TEST_CASE("Rack hotends: a change G-code that reports a fixed retraction keeps getting that one back", "[BblH3C][HotendAsExtruder][RackRetraction]")
{
    // The H3C's before 20261118, in saved projects.
    RackPlate plate;
    plate.tower        = GENERATE(true, false);
    plate.old_template = true;
    const RackPrint print = slice_rack_plate(plate);
    for (size_t i = 1; i < print.changes.size(); ++i) {
        INFO("change " << i << " to filament " << print.changes[i].filament + 1);
        for (double r : print.changes[i].reported)
            CHECK(r == Approx(2.));
        CHECK(print.changes[i].unretract == Approx(2.).margin(1e-3));
    }
}

TEST_CASE("Rack hotends: an object's own retraction does not reach the filament change", "[BblH3C][HotendAsExtruder][RackRetraction][ObjectFilamentOverrides][slow]")
{
    RackPlate plate;
    plate.printer      = GENERATE("H3C", "P3C");
    plate.second       = GENERATE("PVA", "PLA Basic");
    plate.tower        = GENERATE(true, false);
    plate.by_object    = GENERATE(false, true);
    plate.both_in_each = true;
    if (plate.tower && plate.by_object)
        return;
    // The second cube retracts by more than a change of filament 1 does, or by less than the filament.
    plate.object_retraction = GENERATE(as<std::string>{}, "4", "0.2");
    CAPTURE(plate.printer, plate.second, plate.tower, plate.by_object, plate.object_retraction);
    const RackPrint print = slice_rack_plate(plate);

    const bool   pva           = std::string(plate.second) == "PVA";
    const double toolchange[2] = { 2., pva ? 12. : 2. };
    const double extra[2]      = { 0., pva ? -2. : 0. };
    bool         used[2]       = { false, false };
    // By object the last wipe of a block retracts its share on top of what every block ends with; it is given back.
    const double deepest       = pva ? 12. : plate.object_retraction == "4" ? 4. : 2.;
    CHECK(print.deepest >= deepest - 1e-3);
    CHECK(print.deepest <= deepest + (plate.by_object && !pva && !plate.object_retraction.empty() ? 0.8 : 0.) + 1e-3);
    for (size_t i = 0; i < print.changes.size(); ++i) {
        const RackChange &c = print.changes[i];
        INFO("change " << i << " to filament " << c.filament + 1);
        const double expected = used[c.filament] ? toolchange[c.filament] : 0.;
        CHECK(c.parked == Approx(expected).margin(1e-3));
        REQUIRE(c.reported.size() == 3);
        for (double r : c.reported)
            CHECK(r == Approx(expected).margin(1e-3));
        CHECK(c.unretract == Approx(used[c.filament] ? expected + extra[c.filament] : 0.).margin(1e-3));
        used[c.filament] = true;
    }
    CHECK((used[0] && used[1]));
}

TEST_CASE("Rack hotends: print by object heats every filament of a cube to that cube's temperature", "[BblH3C][HotendAsExtruder][ObjectFilamentOverrides]")
{
    // Both filaments in each cube, 220 C; the second cube +10. The H3C's and P3C's change G-code sets the filament's own
    // temperature itself, and the pre-heat of the hotend that comes next is written far ahead of its change.
    RackPlate plate;
    plate.printer                  = GENERATE("H3C", "P3C");
    plate.by_object                = true;
    plate.tower                    = false;
    plate.object_towers            = GENERATE(false, true);
    plate.object_temperature_delta = 10;
    CAPTURE(plate.printer, plate.object_towers);
    const RackPrint print = slice_rack_plate(plate);

    std::map<int, int>    target; // by filament (its hotend)
    std::map<int, size_t> right, wrong;
    std::string           first;
    int                   filament = -1;
    double                x        = 0.;
    size_t                number   = 0;
    bool                  started  = false;
    std::istringstream    in(print.gcode);
    for (std::string line; std::getline(in, line);) {
        ++number;
        line.erase(0, std::min(line.find_first_not_of(" \t"), line.size()));
        started |= line == "; MACHINE_START_GCODE_END";
        if (line == "; MACHINE_END_GCODE_START" || line == "; CONFIG_BLOCK_START")
            started = false;
        const std::string code = line.substr(0, line.find(';'));
        if (code[0] == 'T' && code.size() > 1 && std::isdigit((unsigned char) code[1]) && std::atoi(code.c_str() + 1) < 2)
            filament = std::atoi(code.c_str() + 1);
        else if (line.rfind(";VM109 S", 0) == 0)
            target[filament] = std::atoi(line.c_str() + 8); // a change's own wait, read by the printer: the pre-heat stops 10 C short of it
        else if (code.rfind("M104", 0) == 0 || code.rfind("M109", 0) == 0) {
            const size_t s = code.find(" S"), i = code.find(" I");
            if (s != std::string::npos)
                target[i != std::string::npos ? std::atoi(code.c_str() + i + 2) : filament] = std::atoi(code.c_str() + s + 2);
        } else if (code.rfind("G1 ", 0) == 0) {
            if (const size_t pos = code.find(" X"); pos != std::string::npos)
                x = std::atof(code.c_str() + pos + 2);
            const size_t e = code.find(" E");
            if (!started || e == std::string::npos || code[e + 2] == '-' || code.find(" X") == std::string::npos)
                continue;
            // The towers stand beside their cubes and print at the same temperature as the cube.
            const int cube = x > 55. && x < 80. ? 0 : x > 155. && x < 180. ? 1 : -1;
            if (cube < 0)
                continue;
            if (target[filament] == 220 + 10 * cube)
                ++right[cube];
            else if (wrong[cube]++ == 0)
                first += "cube " + std::to_string(cube) + ", filament " + std::to_string(filament) + " at " +
                         std::to_string(target[filament]) + ", line " + std::to_string(number) + "; ";
        }
    }
    INFO(first);
    CHECK(right[0] > 100);
    CHECK(right[1] > 100);
    CHECK(wrong[0] == 0);
    CHECK(wrong[1] == 0);
}
